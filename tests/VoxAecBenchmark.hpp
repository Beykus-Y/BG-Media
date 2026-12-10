#pragma once

// Synthetic AEC fixture; no production DSP or external recordings.
#include "support/VoxSynthetic.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace bgmedia::test::aec {

using Pcm = std::int16_t;
using Buffer = std::vector<Pcm>;
inline constexpr std::size_t kEpochBlocks = 240;
inline constexpr std::size_t kEpochs = 3;

enum class Boundary { Begin, Continuous, RouteChange, CaptureGap };
enum class Phase { DoubleTalk, FarOnly, Transition, NearOnly, Quiet, Carryover };

struct FrameInput {
    std::span<const Pcm> render;   // PCM as sent to the simulated speaker
    std::span<const Pcm> capture;  // quantized mic mix
    std::uint32_t sampleRate;
    std::uint64_t sampleTime;      // start sample on shared synthetic clock
    unsigned routeGeneration;
    Boundary boundary;
};

struct Tap {
    std::size_t delayMs;
    int gainQ10;
};

// The negative second tap in A and changed delays in B avoid a repeated
// fixed-delay attenuation test; these values are fixture truth, not AEC hints.
inline constexpr std::array<Tap, 2> kPathA{{{31, 512}, {49, -160}}};
inline constexpr std::array<Tap, 2> kPathB{{{47, 680}, {73, 140}}};

struct Scenario {
    std::uint32_t sampleRate;
    std::size_t hop;
    Buffer render;
    Buffer nearClean;
    Buffer echo;
    Buffer capture;

    [[nodiscard]] FrameInput frame(std::size_t block) const {
        const std::size_t offset = block * hop;
        if (block >= kEpochs * kEpochBlocks) throw std::out_of_range("AEC fixture block");
        constexpr std::size_t routeBlock = kEpochBlocks;
        constexpr std::size_t gapBlock = 2 * kEpochBlocks;
        const Boundary boundary = block == 0 ? Boundary::Begin
            : block == routeBlock ? Boundary::RouteChange
            : block == gapBlock ? Boundary::CaptureGap : Boundary::Continuous;
        const auto timestamp = static_cast<std::uint64_t>(offset +
            (block >= gapBlock ? sampleRate * 37u / 1000u : 0u));
        return {
            std::span<const Pcm>(render).subspan(offset, hop),
            std::span<const Pcm>(capture).subspan(offset, hop),
            sampleRate, timestamp, block < routeBlock ? 0u : 1u, boundary,
        };
    }
};

inline Phase phase(std::size_t localBlock) {
    if (localBlock < 60) return Phase::DoubleTalk;
    if (localBlock < 130) return Phase::FarOnly;
    if (localBlock < 140) return Phase::Transition;
    if (localBlock < 200) return Phase::NearOnly;
    if (localBlock < 220) return Phase::Quiet;
    return Phase::Carryover; // leave a real render tail just before each reset
}

inline Pcm pcm(double v) {
    return static_cast<Pcm>(std::lround(std::clamp(v, -32768.0, 32767.0)));
}

inline Pcm pathSample(const Buffer& render, std::size_t sample, std::size_t validSince,
                      std::uint32_t rate, const std::array<Tap, 2>& path) {
    int sum = 0;
    for (const Tap& tap : path) {
        const std::size_t delay = tap.delayMs * rate / 1000u;
        if (sample - validSince >= delay) sum += render[sample - delay] * tap.gainQ10;
    }
    return pcm(static_cast<double>(sum) / 1024.0);
}

inline Scenario makeScenario(std::uint32_t rate) {
    if (rate != 16000u && rate != 48000u) throw std::invalid_argument("AEC fixture sample rate");
    const std::size_t hop = rate / 100u;
    const std::size_t perEpoch = kEpochBlocks * hop;
    const std::size_t size = perEpoch * kEpochs;
    Scenario s{rate, hop, Buffer(size), Buffer(size), Buffer(size), Buffer(size)};
    for (std::size_t epoch = 0; epoch < kEpochs; ++epoch) {
        const auto nearModel = voxsynth::makeSpeech(rate, 2.8, 193 + epoch);
        const auto farModel = voxsynth::makeSpeech(rate, 2.8, 653 + epoch);
        const auto bed = voxsynth::makeNoise(voxsynth::NoiseKind::White, rate, perEpoch,
                                            7521 + epoch);
        const std::size_t base = epoch * perEpoch;
        for (std::size_t local = 0; local < perEpoch; ++local) {
            const std::size_t i = base + local;
            const auto part = phase(local / hop);
            // Shift the voice generator past its leading 250 ms quiet interval;
            // otherwise the reset window would not exercise double talk.
            const auto modelIndex = local + 30 * hop;
            if (part == Phase::FarOnly || part == Phase::DoubleTalk || part == Phase::Carryover) {
                s.render[i] = pcm(23000.0 * farModel.samples[modelIndex] +
                                  720.0 * bed[local]);
            }
            if (part == Phase::NearOnly || part == Phase::DoubleTalk) {
                s.nearClean[i] = pcm(19000.0 * nearModel.samples[modelIndex]);
            }
            s.echo[i] = pathSample(s.render, i, base, rate, epoch == 0 ? kPathA : kPathB);
            const int sum = static_cast<int>(s.nearClean[i]) + s.echo[i];
            if (sum < -32768 || sum > 32767) throw std::logic_error("AEC fixture clipped");
            s.capture[i] = static_cast<Pcm>(sum);
        }
    }
    return s;
}

// Candidate sees only stimulus and metadata; clean/echo truths stay in scoring.
template <class Process>
Buffer run(const Scenario& s, Process&& process) {
    Buffer out(s.capture.size());
    for (std::size_t block = 0; block < kEpochs * kEpochBlocks; ++block) {
        const std::size_t offset = block * s.hop;
        process(s.frame(block), std::span<Pcm>(out).subspan(offset, s.hop));
    }
    return out;
}

struct EpochScore {
    double farOnlyErleDb;           // echo / processed energy in far-only period
    double doubleTalkErrorGainDb;  // raw / processed error vs clean near-end speech
    double doubleTalkVoiceGain;    // signed projection on the near-end speech
    double nearOnlyVoiceGain;
    double nearOnlyErrorToSignal;
    double first200MsErrorGainDb;  // immediate double talk incl. route/gap recovery
    int quietPeakPcm;
};

inline double ratioDb(double before, double after) {
    // At most a one-PCM-count-squared floor per measurement, no infinities.
    return 10.0 * std::log10(std::max(1.0, before) / std::max(1.0, after));
}

inline std::array<EpochScore, kEpochs> score(const Scenario& s, std::span<const Pcm> out) {
    if (out.size() != s.capture.size()) throw std::invalid_argument("AEC output is not aligned");
    std::array<EpochScore, kEpochs> result{};
    const std::size_t perEpoch = kEpochBlocks * s.hop;
    for (std::size_t epoch = 0; epoch < kEpochs; ++epoch) {
        double farEcho = 0.0, farOut = 0.0;
        double doubleInErr = 0.0, doubleOutErr = 0.0, doubleNear = 0.0, doubleDot = 0.0;
        double nearPower = 0.0, nearDot = 0.0, nearErr = 0.0;
        double earlyInErr = 0.0, earlyOutErr = 0.0;
        int quietPeak = 0;
        for (std::size_t local = 0; local < perEpoch; ++local) {
            const std::size_t i = epoch * perEpoch + local;
            const std::size_t block = local / s.hop;
            const double n = s.nearClean[i], e = s.echo[i], y = out[i];
            const double error = y - n;
            switch (phase(block)) {
                case Phase::FarOnly:
                    farEcho += e * e;
                    farOut += y * y;
                    break;
                case Phase::DoubleTalk:
                    doubleInErr += e * e;
                    doubleOutErr += error * error;
                    doubleNear += n * n;
                    doubleDot += y * n;
                    if (block < 20) {
                        earlyInErr += e * e;
                        earlyOutErr += error * error;
                    }
                    break;
                case Phase::NearOnly:
                    nearPower += n * n;
                    nearDot += y * n;
                    nearErr += error * error;
                    break;
                case Phase::Quiet:
                    quietPeak = std::max(quietPeak, std::abs(static_cast<int>(out[i])));
                    break;
                case Phase::Transition:
                case Phase::Carryover:
                    break;
            }
        }
        if (std::min({farEcho, doubleNear, nearPower, earlyInErr}) <= 1.0) {
            throw std::logic_error("AEC fixture lacks valid scoring excitation");
        }
        result[epoch] = {ratioDb(farEcho, farOut),
                         ratioDb(doubleInErr, doubleOutErr), doubleDot / doubleNear,
                         nearDot / nearPower, nearErr / nearPower,
                         ratioDb(earlyInErr, earlyOutErr), quietPeak};
    }
    return result;
}

} // namespace bgmedia::test::aec
