#include "bgmedia/vox/vox_stream_capi.h"

extern "C" {
#include "kiss_fftr.h"
}

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

namespace {

constexpr std::uint64_t kInitialNoise = 32 * 32;
constexpr std::uint64_t kMinActivityPower = 150 * 150;
constexpr std::uint64_t kMaxEstimatedNoise = 256 * 256;
constexpr unsigned kAttackFrames = 3;
constexpr unsigned kHangoverFrames = 20;
constexpr double kTwoPi = 6.2831853071795864769;
constexpr double kHumQ = 8.0;

double humFrequency(int mode) noexcept {
    if (mode == BGM_VOX_STREAM_HUM_FILTER_50_HZ) return 50.0;
    if (mode == BGM_VOX_STREAM_HUM_FILTER_60_HZ) return 60.0;
    return 0.0;
}

struct HumNotch {
    double b0 = 0.0;
    double b1 = 0.0;
    double a2 = 0.0;
    double z1 = 0.0;
    double z2 = 0.0;

    void configure(double hz, std::uint32_t rate) noexcept {
        // Normalized second-order notch. b2 = b0 and a1 = b1.
        const double w = kTwoPi * hz / rate;
        const double alpha = std::sin(w) / (2.0 * kHumQ);
        b0 = 1.0 / (1.0 + alpha);
        b1 = -2.0 * std::cos(w) * b0;
        a2 = (1.0 - alpha) * b0;
    }

    void reset() noexcept { z1 = z2 = 0.0; }

    void process(std::int16_t* pcm, std::size_t count) noexcept {
        // Transposed direct form II; carry unclipped history across frames.
        for (std::size_t i = 0; i < count; ++i) {
            const double x = pcm[i];
            const double y = b0 * x + z1;
            z1 = b1 * (x - y) + z2;
            z2 = b0 * x - a2 * y;
            const double bounded = std::clamp(y, -32768.0, 32767.0);
            pcm[i] = static_cast<std::int16_t>(bounded + (bounded >= 0.0 ? 0.5 : -0.5));
        }
        // Snap only negligible residuals to zero on long silence; avoid denormals.
        if (std::abs(z1) < 1e-10 && std::abs(z2) < 1e-10) reset();
    }
};

// Stream analysis/synthesis uses the already vendored float KissFFT. Power-of-two
// plans avoid KissFFT's generic-radix scratch allocation during processing.
struct BroadbandDenoiser {
    static constexpr std::size_t kMaxHop = 480;
    static constexpr std::size_t kMaxFft = 1024;
    static constexpr std::size_t kMaxBins = kMaxFft / 2 + 1;
    static constexpr unsigned kMinNoiseSpectra = 9;
    static constexpr float kGainFloor = 0.30f;
    static constexpr float kNoiseBias = 1.25f;

    explicit BroadbandDenoiser(std::size_t hop) noexcept :
        hop_(hop), fftSize_(hop == 160 ? 512 : 1024), bins_(fftSize_ / 2 + 1),
        forward_(kiss_fftr_alloc(static_cast<int>(fftSize_), 0, nullptr, nullptr)),
        inverse_(kiss_fftr_alloc(static_cast<int>(fftSize_), 1, nullptr, nullptr)) {
        for (std::size_t i = 0; i < 2 * hop_; ++i) {
            // Periodic sqrt-Hann: w^2(i) + w^2(i + hop) = 1.
            window_[i] = static_cast<float>(std::sin(kTwoPi * static_cast<double>(i) /
                                                   (4.0 * static_cast<double>(hop_))));
        }
        gains_.fill(1.0f);
    }

    ~BroadbandDenoiser() {
        kiss_fftr_free(forward_);
        kiss_fftr_free(inverse_);
    }

    [[nodiscard]] bool ready() const noexcept {
        return forward_ != nullptr && inverse_ != nullptr;
    }

    void reset() noexcept {
        noise_.fill(0.0f);
        gains_.fill(1.0f);
        previous_.fill(0);
        tail_.fill(0.0f);
        noiseSpectra_ = 0;
        haveNoisePrevious_ = false;
        primed_ = false;
    }

    void learn(const std::int16_t* input) noexcept {
        if (haveNoisePrevious_) {
            analyse(noisePrevious_.data(), input);
            // Average the initial calibration; then adapt only when the host
            // explicitly sends more known noise from the current route.
            const float weight = noiseSpectra_ < kMinNoiseSpectra
                ? 1.0f / static_cast<float>(noiseSpectra_ + 1)
                : 0.10f;
            for (std::size_t i = 0; i < bins_; ++i) {
                noise_[i] += weight * (power(i) - noise_[i]);
            }
            if (noiseSpectra_ < kMinNoiseSpectra) ++noiseSpectra_;
        }
        std::copy_n(input, hop_, noisePrevious_.begin());
        haveNoisePrevious_ = true;
    }

    void process(const std::int16_t* input, std::int16_t* output) noexcept {
        haveNoisePrevious_ = false;  // do not join non-adjacent calibration hops
        analyse(previous_.data(), input);
        // Read the complete input before writing output; supports either direction
        // of partial overlap as well as an in-place call.
        std::copy_n(input, hop_, previous_.begin());
        if (noiseSpectra_ >= kMinNoiseSpectra) {
            for (std::size_t i = 0; i < bins_; ++i) {
                const float p = power(i);
                const float target = noise_[i] <= 0.0f ? 1.0f
                    : (p > 0.0f ? std::max(kGainFloor, 1.0f - kNoiseBias * noise_[i] / p)
                                : kGainFloor);
                // Restore useful signal faster than we deepen attenuation.
                const float weight = target > gains_[i] ? 0.85f : 0.30f;
                gains_[i] += weight * (target - gains_[i]);
                spectrum_[i].r *= gains_[i];
                spectrum_[i].i *= gains_[i];
            }
        }
        kiss_fftri(inverse_, spectrum_.data(), time_.data());
        const float scale = 1.0f / static_cast<float>(fftSize_);
        for (std::size_t i = 0; i < hop_; ++i) {
            const float sample = tail_[i] + scale * time_[i] * window_[i];
            const float bounded = std::clamp(sample, -32768.0f, 32767.0f);
            output[i] = primed_ ? static_cast<std::int16_t>(std::round(bounded)) : 0;
            tail_[i] = scale * time_[hop_ + i] * window_[hop_ + i];
        }
        primed_ = true;
    }

private:
    void analyse(const std::int16_t* previous, const std::int16_t* input) noexcept {
        for (std::size_t i = 0; i < hop_; ++i) {
            time_[i] = static_cast<float>(previous[i]) * window_[i];
            time_[hop_ + i] = static_cast<float>(input[i]) * window_[hop_ + i];
        }
        std::fill(time_.begin() + static_cast<std::ptrdiff_t>(2 * hop_),
                  time_.begin() + static_cast<std::ptrdiff_t>(fftSize_), 0.0f);
        kiss_fftr(forward_, time_.data(), spectrum_.data());
    }

    [[nodiscard]] float power(std::size_t i) const noexcept {
        return spectrum_[i].r * spectrum_[i].r + spectrum_[i].i * spectrum_[i].i;
    }

    const std::size_t hop_;
    const std::size_t fftSize_;
    const std::size_t bins_;
    kiss_fftr_cfg forward_;
    kiss_fftr_cfg inverse_;
    std::array<float, kMaxHop * 2> window_{};
    std::array<float, kMaxFft> time_{};
    std::array<kiss_fft_cpx, kMaxBins> spectrum_{};
    std::array<float, kMaxBins> noise_{};
    std::array<float, kMaxBins> gains_{};
    std::array<float, kMaxHop> tail_{};
    std::array<std::int16_t, kMaxHop> previous_{};
    std::array<std::int16_t, kMaxHop> noisePrevious_{};
    unsigned noiseSpectra_ = 0;
    bool haveNoisePrevious_ = false;
    bool primed_ = false;
};

// Equal to variance in PCM16 units. Integer sums cannot overflow for <=480 samples.
std::uint64_t acPower(const std::int16_t* samples, std::size_t n) noexcept {
    std::int64_t sum = 0;
    std::uint64_t squareSum = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const std::int64_t sample = samples[i];
        sum += sample;
        squareSum += static_cast<std::uint64_t>(sample * sample);
    }
    const auto count = static_cast<std::uint64_t>(n);
    return (count * squareSum - static_cast<std::uint64_t>(sum * sum)) / (count * count);
}

} // namespace

struct bgm_vox_stream {
    std::size_t frameSamples;
    int mode;
    std::uint64_t noisePower = kInitialNoise;
    unsigned consecutive = 0;
    unsigned hangover = 0;
    HumNotch hum{};
    std::unique_ptr<BroadbandDenoiser> denoiser{};
};

extern "C" {

int bgm_vox_stream_create(uint32_t sample_rate, int mode, bgm_vox_stream** out_stream) {
    if (out_stream == nullptr) {
        return BGM_VOX_STREAM_INVALID_ARGUMENT;
    }
    *out_stream = nullptr;
    const double humHz = humFrequency(mode);
    if (mode != BGM_VOX_STREAM_BYPASS && mode != BGM_VOX_STREAM_VOICE_ACTIVITY &&
        mode != BGM_VOX_STREAM_DENOISE && humHz == 0.0) {
        return BGM_VOX_STREAM_INVALID_ARGUMENT;
    }
    if (sample_rate != 16000 && sample_rate != 48000) {
        return BGM_VOX_STREAM_UNSUPPORTED_FORMAT;
    }
    auto* stream = new (std::nothrow) bgm_vox_stream{sample_rate / 100u, mode};
    if (stream == nullptr) return BGM_VOX_STREAM_OUT_OF_MEMORY;
    if (humHz != 0.0) stream->hum.configure(humHz, sample_rate);
    if (mode == BGM_VOX_STREAM_DENOISE) {
        stream->denoiser.reset(new (std::nothrow) BroadbandDenoiser(stream->frameSamples));
        if (stream->denoiser == nullptr || !stream->denoiser->ready()) {
            delete stream;
            return BGM_VOX_STREAM_OUT_OF_MEMORY;
        }
    }
    *out_stream = stream;
    return BGM_VOX_STREAM_OK;
}

void bgm_vox_stream_destroy(bgm_vox_stream* stream) {
    delete stream;
}

void bgm_vox_stream_reset(bgm_vox_stream* stream) {
    if (stream != nullptr) {
        stream->noisePower = kInitialNoise;
        stream->consecutive = 0;
        stream->hangover = 0;
        stream->hum.reset();
        if (stream->denoiser) stream->denoiser->reset();
    }
}

int bgm_vox_stream_learn_noise_s16(bgm_vox_stream* stream, const int16_t* noise, size_t frames) {
    if (stream == nullptr || !stream->denoiser || noise == nullptr || frames != stream->frameSamples) {
        return BGM_VOX_STREAM_INVALID_ARGUMENT;
    }
    stream->denoiser->learn(noise);
    return BGM_VOX_STREAM_OK;
}

int bgm_vox_stream_process_s16(bgm_vox_stream* stream, const int16_t* in,
                               size_t frames, int16_t* out, size_t out_capacity,
                               int* activity) {
    if (stream == nullptr || in == nullptr || out == nullptr ||
        frames != stream->frameSamples || out_capacity < frames) {
        return BGM_VOX_STREAM_INVALID_ARGUMENT;
    }

    int detected = BGM_VOX_STREAM_ACTIVITY_DISABLED;
    if (stream->mode == BGM_VOX_STREAM_VOICE_ACTIVITY) {
        const auto power = acPower(in, frames);
        const auto threshold = std::max(kMinActivityPower, stream->noisePower * 4);
        const bool above = power >= threshold;
        if (above && stream->consecutive < kAttackFrames) {
            ++stream->consecutive;
        } else if (!above) {
            stream->consecutive = 0;
        }
        if (stream->consecutive == kAttackFrames || (above && stream->hangover != 0)) {
            stream->hangover = kHangoverFrames;
        }
        detected = stream->hangover != 0
            ? BGM_VOX_STREAM_ACTIVITY_CANDIDATE : BGM_VOX_STREAM_ACTIVITY_INACTIVE;
        if (!above && stream->hangover != 0) {
            --stream->hangover;
        } else if (!above) {
            const auto limited = std::min(power, kMaxEstimatedNoise);
            stream->noisePower = (31 * stream->noisePower + limited) / 32;
        }
    }

    if (stream->denoiser) {
        stream->denoiser->process(in, out);
    } else {
        if (out != in) {
            std::memmove(out, in, frames * sizeof(*in));
        }
        if (stream->hum.b0 != 0.0) {
            stream->hum.process(out, frames);
        }
    }
    if (activity != nullptr) {
        *activity = detected;
    }
    return BGM_VOX_STREAM_OK;
}

} // extern "C"
