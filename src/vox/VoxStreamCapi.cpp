#include "bgmedia/vox/vox_stream_capi.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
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
};

extern "C" {

int bgm_vox_stream_create(uint32_t sample_rate, int mode, bgm_vox_stream** out_stream) {
    if (out_stream == nullptr) {
        return BGM_VOX_STREAM_INVALID_ARGUMENT;
    }
    *out_stream = nullptr;
    const double humHz = humFrequency(mode);
    if (mode != BGM_VOX_STREAM_BYPASS && mode != BGM_VOX_STREAM_VOICE_ACTIVITY &&
        humHz == 0.0) {
        return BGM_VOX_STREAM_INVALID_ARGUMENT;
    }
    if (sample_rate != 16000 && sample_rate != 48000) {
        return BGM_VOX_STREAM_UNSUPPORTED_FORMAT;
    }
    auto* stream = new (std::nothrow) bgm_vox_stream{sample_rate / 100u, mode};
    if (stream == nullptr) return BGM_VOX_STREAM_OUT_OF_MEMORY;
    if (humHz != 0.0) stream->hum.configure(humHz, sample_rate);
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
    }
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

    if (out != in) {
        std::memmove(out, in, frames * sizeof(*in));
    }
    if (stream->hum.b0 != 0.0) {
        stream->hum.process(out, frames);
    }
    if (activity != nullptr) {
        *activity = detected;
    }
    return BGM_VOX_STREAM_OK;
}

} // extern "C"
