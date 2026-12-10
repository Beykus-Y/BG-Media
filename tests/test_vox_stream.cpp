#include "framework.hpp"

#include "bgmedia/vox/vox_stream_capi.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>

namespace {

using Stream = std::unique_ptr<bgm_vox_stream, decltype(&bgm_vox_stream_destroy)>;

Stream makeStream(std::uint32_t rate, int mode) {
    bgm_vox_stream* raw = nullptr;
    REQUIRE(bgm_vox_stream_create(rate, mode, &raw) == BGM_VOX_STREAM_OK);
    REQUIRE(raw != nullptr);
    return Stream(raw, bgm_vox_stream_destroy);
}

using Frame = std::array<std::int16_t, 160>;

Frame tone(int amplitude) {
    Frame frame{};
    for (std::size_t i = 0; i < frame.size(); ++i) {
        frame[i] = static_cast<std::int16_t>(i % 40 < 20 ? amplitude : -amplitude);
    }
    return frame;
}

int detect(bgm_vox_stream* stream, const Frame& in) {
    Frame out{};
    int activity = -1;
    CHECK(bgm_vox_stream_process_s16(stream, in.data(), in.size(), out.data(),
                                     out.size(), &activity) == BGM_VOX_STREAM_OK);
    CHECK(out == in);
    return activity;
}

} // namespace

TEST_CASE(vox.stream_bypass_bit_exact_and_overlap) {
    auto stream = makeStream(48000, BGM_VOX_STREAM_BYPASS);
    std::array<std::int16_t, 481> shared{};
    for (std::size_t i = 0; i < shared.size(); ++i) {
        shared[i] = static_cast<std::int16_t>(static_cast<int>(i) * 137 - 32768);
    }
    shared[479] = 32767;
    const auto original = shared;
    int activity = -1;
    CHECK(bgm_vox_stream_process_s16(stream.get(), shared.data(), 480, shared.data() + 1,
                                     480, &activity) == BGM_VOX_STREAM_OK);
    CHECK(std::equal(original.begin(), original.end() - 1, shared.begin() + 1));
    CHECK(activity == BGM_VOX_STREAM_ACTIVITY_DISABLED);
    CHECK(bgm_vox_stream_process_s16(stream.get(), shared.data(), 480, shared.data(),
                                     480, nullptr) == BGM_VOX_STREAM_OK);
    CHECK(std::equal(original.begin(), original.end() - 1, shared.begin() + 1));
}

TEST_CASE(vox.stream_vad_has_attack_hangover_and_reset) {
    auto stream = makeStream(16000, BGM_VOX_STREAM_VOICE_ACTIVITY);
    auto other = makeStream(16000, BGM_VOX_STREAM_VOICE_ACTIVITY);
    const auto voiced = tone(2300);
    const Frame quiet{};
    auto offsetOnly = quiet;
    offsetOnly.fill(-32768);
    auto impulse = quiet;
    impulse[40] = 32767;
    for (int i = 0; i < 3; ++i) {
        CHECK(detect(stream.get(), offsetOnly) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    }
    CHECK(detect(stream.get(), impulse) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    CHECK(detect(stream.get(), quiet) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    for (int i = 0; i < 2; ++i) {
        CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    }
    CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_CANDIDATE);
    CHECK(detect(other.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    for (int i = 0; i < 20; ++i) {
        CHECK(detect(stream.get(), quiet) == BGM_VOX_STREAM_ACTIVITY_CANDIDATE);
    }
    CHECK(detect(stream.get(), quiet) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_CANDIDATE);
    bgm_vox_stream_reset(stream.get());
    CHECK(detect(stream.get(), quiet) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
}

TEST_CASE(vox.stream_invalid_frame_leaves_state_and_buffers_untouched) {
    bgm_vox_stream* rejected = nullptr;
    CHECK(bgm_vox_stream_create(44100, BGM_VOX_STREAM_BYPASS, &rejected) ==
          BGM_VOX_STREAM_UNSUPPORTED_FORMAT);
    CHECK(rejected == nullptr);
    CHECK(bgm_vox_stream_create(16000, -1, &rejected) == BGM_VOX_STREAM_INVALID_ARGUMENT);
    CHECK(rejected == nullptr);
    CHECK(bgm_vox_stream_create(16000, BGM_VOX_STREAM_BYPASS, nullptr) ==
          BGM_VOX_STREAM_INVALID_ARGUMENT);

    auto stream = makeStream(16000, BGM_VOX_STREAM_VOICE_ACTIVITY);
    const auto voiced = tone(32767);
    CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    Frame out{};
    out.fill(3);
    const auto sentinel = out;
    int activity = 123;
    CHECK(bgm_vox_stream_process_s16(stream.get(), voiced.data(), voiced.size(), out.data(),
                                     out.size() - 1, &activity) == BGM_VOX_STREAM_INVALID_ARGUMENT);
    CHECK(bgm_vox_stream_process_s16(stream.get(), voiced.data(),
                                     std::numeric_limits<std::size_t>::max(), out.data(),
                                     out.size(), &activity) == BGM_VOX_STREAM_INVALID_ARGUMENT);
    CHECK(out == sentinel);
    CHECK(activity == 123);
    CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_CANDIDATE);
}

TEST_CASE(vox.stream_vad_adapts_to_quiet_background_without_modifying_pcm) {
    auto stream = makeStream(16000, BGM_VOX_STREAM_VOICE_ACTIVITY);
    const auto ambient = tone(120);
    const auto rise = tone(180);
    for (int i = 0; i < 256; ++i) {
        CHECK(detect(stream.get(), ambient) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    }
    for (int i = 0; i < 3; ++i) {
        CHECK(detect(stream.get(), rise) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    }
    bgm_vox_stream_reset(stream.get());
    CHECK(detect(stream.get(), rise) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    CHECK(detect(stream.get(), rise) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    CHECK(detect(stream.get(), rise) == BGM_VOX_STREAM_ACTIVITY_CANDIDATE);
}

namespace {

constexpr double kTau = 6.2831853071795864769;

struct ToneProjection {
    double real = 0.0;
    double imaginary = 0.0;

    void add(std::int16_t sample, double phase) {
        real += sample * std::cos(phase);
        imaginary += sample * std::sin(phase);
    }

    double power() const { return real * real + imaginary * imaginary; }
};

} // namespace

TEST_CASE(vox.stream_hum_filter_rejects_tone_without_attenuating_off_band_signal) {
    constexpr std::array<int, 2> modes{
        BGM_VOX_STREAM_HUM_FILTER_50_HZ, BGM_VOX_STREAM_HUM_FILTER_60_HZ};
    constexpr std::array<std::uint32_t, 2> rates{16000, 48000};
    for (const auto rate : rates) {
        const auto count = rate / 100;
        for (const auto mode : modes) {
            auto stream = makeStream(rate, mode);
            const double hum = mode == BGM_VOX_STREAM_HUM_FILTER_50_HZ ? 50.0 : 60.0;
            const std::array<double, 3> frequencies{hum, 170.0, 1130.0};
            std::array<ToneProjection, 3> measuredIn{}, measuredOut{};
            std::array<std::int16_t, 480> in{}, out{};
            // Leave 0.8 s for the filter transient; 0.2 s has whole cycles of every tone.
            for (std::uint32_t block = 0; block < 100; ++block) {
                for (std::uint32_t i = 0; i < count; ++i) {
                    const double time = static_cast<double>(count * block + i) / rate;
                    in[i] = static_cast<std::int16_t>(std::lround(
                        5000 * std::sin(kTau * hum * time) +
                        1700 * std::sin(kTau * frequencies[1] * time) +
                         900 * std::sin(kTau * frequencies[2] * time)));
                }
                int activity = -1;
                REQUIRE(bgm_vox_stream_process_s16(stream.get(), in.data(), count,
                                                  out.data(), out.size(), &activity) ==
                        BGM_VOX_STREAM_OK);
                CHECK(activity == BGM_VOX_STREAM_ACTIVITY_DISABLED);
                if (block < 80) continue;
                for (std::uint32_t i = 0; i < count; ++i) {
                    const double time = static_cast<double>(count * block + i) / rate;
                    for (std::size_t k = 0; k < frequencies.size(); ++k) {
                        const double phase = kTau * frequencies[k] * time;
                        measuredIn[k].add(in[i], phase);
                        measuredOut[k].add(out[i], phase);
                    }
                }
            }
            CHECK(measuredIn[0].power() > 0.0);
            CHECK(measuredOut[0].power() / measuredIn[0].power() < 0.0001); // >40 dB
            for (std::size_t k = 1; k < frequencies.size(); ++k) {
                CHECK(measuredIn[k].power() > 0.0);
                CHECK_NEAR(measuredOut[k].power() / measuredIn[k].power(), 1.0, 0.01);
            }
        }
    }
}

TEST_CASE(vox.stream_hum_filter_overlap_reset_and_rejected_frame) {
    constexpr std::uint32_t rate = 16000, count = rate / 100;
    constexpr int mode = BGM_VOX_STREAM_HUM_FILTER_50_HZ;
    auto stream = makeStream(rate, mode);
    auto reference = makeStream(rate, mode);
    std::array<std::int16_t, count> input{}, output{};
    std::array<std::int16_t, count + 1> shared{};
    // Abrupt full-range signal tests int16 saturation as well as filter history.
    for (std::size_t i = 0; i < input.size(); ++i) {
        input[i] = i < 80 ? 32767 : -32768;
    }
    const auto stepReference = [&] {
        REQUIRE(bgm_vox_stream_process_s16(reference.get(), input.data(), count,
                                          output.data(), count, nullptr) == BGM_VOX_STREAM_OK);
    };
    stepReference();
    const auto fromReset = output;
    std::copy(input.begin(), input.end(), shared.begin());
    REQUIRE(bgm_vox_stream_process_s16(stream.get(), shared.data(), count,
                                      shared.data() + 1, count, nullptr) == BGM_VOX_STREAM_OK);
    CHECK(std::equal(output.begin(), output.end(), shared.begin() + 1));

    const auto saved = shared;
    int activity = -1;
    CHECK(bgm_vox_stream_process_s16(stream.get(), input.data(), count, shared.data(),
                                    count - 1, &activity) == BGM_VOX_STREAM_INVALID_ARGUMENT);
    CHECK(shared == saved);
    CHECK(activity == -1);

    stepReference();
    CHECK(output != fromReset); // A frame boundary is not a reset.
    std::copy(input.begin(), input.end(), shared.begin() + 1);
    REQUIRE(bgm_vox_stream_process_s16(stream.get(), shared.data() + 1, count,
                                      shared.data(), count, nullptr) == BGM_VOX_STREAM_OK);
    CHECK(std::equal(output.begin(), output.end(), shared.begin()));

    bgm_vox_stream_reset(stream.get());
    auto inPlace = input;
    REQUIRE(bgm_vox_stream_process_s16(stream.get(), inPlace.data(), count,
                                      inPlace.data(), count, nullptr) == BGM_VOX_STREAM_OK);
    CHECK(inPlace == fromReset);
}

namespace {

constexpr int kDenoise = BGM_VOX_STREAM_DENOISE;
using MaxFrame = std::array<std::int16_t, 480>;

std::int16_t wideNoise(std::uint32_t& seed) {
    seed = seed * 1664525u + 1013904223u;
    return static_cast<std::int16_t>(static_cast<int>(seed >> 20) - 2048);
}

void calibrate(bgm_vox_stream* stream, std::size_t count, std::uint32_t seed) {
    MaxFrame noise{};
    for (int block = 0; block < 40; ++block) {
        for (std::size_t i = 0; i < count; ++i) noise[i] = wideNoise(seed);
        REQUIRE(bgm_vox_stream_learn_noise_s16(stream, noise.data(), count) == BGM_VOX_STREAM_OK);
    }
}

void denoise(bgm_vox_stream* stream, const std::int16_t* in, std::size_t count,
             std::int16_t* out) {
    int activity = -1;
    REQUIRE(bgm_vox_stream_process_s16(stream, in, count, out, count, &activity) ==
            BGM_VOX_STREAM_OK);
    CHECK(activity == BGM_VOX_STREAM_ACTIVITY_DISABLED);
}

} // namespace

TEST_CASE(vox.stream_denoise_mix_improves_aligned_error_with_bounded_signal_loss) {
    for (const std::uint32_t rate : {16000u, 48000u}) {
        const std::size_t count = rate / 100u;
        auto stream = makeStream(rate, kDenoise);
        auto bypass = makeStream(rate, BGM_VOX_STREAM_BYPASS);
        calibrate(stream.get(), count, 3u);
        std::uint32_t seed = 0x5ca39c01u;
        MaxFrame clean{}, priorClean{}, mix{}, priorRaw{}, raw{}, output{};
        double cleanSquared = 0, inError = 0, outError = 0, outProjection = 0;
        for (std::size_t block = 0; block < 160; ++block) {
            for (std::size_t i = 0; i < count; ++i) {
                const double t = static_cast<double>(count * block + i) / rate;
                const double env = 0.6 + 0.35 * std::sin(kTau * 3.1 * t);
                clean[i] = static_cast<std::int16_t>(std::lround(env *
                    (4200 * std::sin(kTau * 230 * t) + 1750 * std::sin(kTau * 690 * t) +
                     1050 * std::sin(kTau * 1610 * t) + 800 * std::sin(kTau * 3250 * t))));
                mix[i] = static_cast<std::int16_t>(clean[i] + wideNoise(seed));
            }
            denoise(bypass.get(), mix.data(), count, raw.data());
            denoise(stream.get(), mix.data(), count, output.data());
            if (block > 9) {
                for (std::size_t i = 0; i < count; ++i) {
                    const double ref = priorClean[i];
                    const double a = priorRaw[i] - ref, b = output[i] - ref;
                    cleanSquared += ref * ref;
                    inError += a * a;
                    outError += b * b;
                    outProjection += ref * output[i];
                }
            }
            priorRaw = raw;
            priorClean = clean;
        }
        // Compare with actual bypass aligned by one hop, not with a gain-matched proxy.
        const double improvementDb = 10.0 * std::log10(inError / outError);
        const double retainedProjection = outProjection / cleanSquared;
        std::cout << "synthetic mix " << rate << " Hz: aligned error improvement "
                  << improvementDb << " dB; retained signal projection "
                  << retainedProjection << '\n';
        CHECK(improvementDb > 4.0);
        CHECK(retainedProjection > 0.90);
        CHECK(retainedProjection < 1.05);
    }
}

TEST_CASE(vox.stream_denoise_primes_and_flushes_one_hop_at_both_rates) {
    for (const std::uint32_t rate : {16000u, 48000u}) {
        const std::size_t count = rate / 100u;
        auto stream = makeStream(rate, kDenoise);
        MaxFrame first{}, second{}, zero{}, output{};
        first[0] = 32767;
        first[count - 1] = -32768;
        second[1] = 1139;
        second[count - 1] = -2020;
        denoise(stream.get(), first.data(), count, output.data());
        CHECK(output == zero);
        denoise(stream.get(), second.data(), count, output.data());
        CHECK(output == first);
        denoise(stream.get(), zero.data(), count, output.data());
        CHECK(output == second);
    }
}

TEST_CASE(vox.stream_denoise_overlap_reject_and_reset_match_fresh_session) {
    const std::size_t count = 480;
    auto stream = makeStream(48000, kDenoise);
    auto reference = makeStream(48000, kDenoise);
    auto fresh = makeStream(48000, kDenoise);
    auto bypass = makeStream(48000, BGM_VOX_STREAM_BYPASS);
    calibrate(stream.get(), count, 13);
    calibrate(reference.get(), count, 13);

    MaxFrame in{}, expected{}, output{};
    std::array<std::int16_t, 481> shared{};
    std::uint32_t seed = 7u;
    for (auto& sample : in) sample = wideNoise(seed);
    CHECK(bgm_vox_stream_learn_noise_s16(bypass.get(), in.data(), count) ==
          BGM_VOX_STREAM_INVALID_ARGUMENT);
    CHECK(bgm_vox_stream_learn_noise_s16(stream.get(), in.data(), count - 1) ==
          BGM_VOX_STREAM_INVALID_ARGUMENT);
    CHECK(bgm_vox_stream_learn_noise_s16(stream.get(), nullptr, count) ==
          BGM_VOX_STREAM_INVALID_ARGUMENT);

    std::copy(in.begin(), in.end(), shared.begin());
    denoise(stream.get(), shared.data(), count, shared.data() + 1);
    denoise(reference.get(), in.data(), count, expected.data());
    CHECK(std::equal(expected.begin(), expected.end(), shared.begin() + 1));

    const auto saved = shared;
    int activity = 123;
    CHECK(bgm_vox_stream_process_s16(stream.get(), in.data(), count, shared.data(),
                                    count - 1, &activity) == BGM_VOX_STREAM_INVALID_ARGUMENT);
    CHECK(shared == saved);
    CHECK(activity == 123);
    std::copy(in.begin(), in.end(), shared.begin() + 1);
    denoise(stream.get(), shared.data() + 1, count, shared.data());
    denoise(reference.get(), in.data(), count, expected.data());
    CHECK(std::equal(expected.begin(), expected.end(), shared.begin()));
    CHECK(expected != in); // A properly trained session must not be a silent bypass.

    bgm_vox_stream_reset(stream.get());
    output = in;
    denoise(stream.get(), output.data(), count, output.data());
    denoise(fresh.get(), in.data(), count, expected.data());
    CHECK(output == expected);
    output = in;
    denoise(stream.get(), output.data(), count, output.data());
    denoise(fresh.get(), in.data(), count, expected.data());
    CHECK(output == expected);
    CHECK(output == in); // reset discards profile, gain history and priming
}
