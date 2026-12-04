#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace bgmedia::mix::detail {

inline constexpr int kResampleHalfTaps = 24;
inline constexpr int kResamplePhases = 512;
inline constexpr std::size_t kUpsampleWidth = 50; // 44.1 -> 48 kHz
inline constexpr std::size_t kDownsampleWidth = 54; // 48 -> 44.1 kHz
inline constexpr std::size_t kUpsampleTableFloats = (kResamplePhases + 1) * kUpsampleWidth;
inline constexpr std::size_t kDownsampleTableFloats = (kResamplePhases + 1) * kDownsampleWidth;
inline constexpr std::size_t kCoefficientCacheBytes =
    (kUpsampleTableFloats + kDownsampleTableFloats) * sizeof(float);
static_assert(kCoefficientCacheBytes == 213408);

enum class TableRoute { Direct, CacheBuilt, CacheHit };

struct TableView {
    std::span<const float> values;
    std::size_t width = 0;
    TableRoute route = TableRoute::Direct;
};

inline double bessel0(double x) {
    double sum = 1.0;
    double term = 1.0;
    for (int k = 1; k < 40; ++k) {
        term *= (x / (2.0 * k)) * (x / (2.0 * k));
        sum += term;
    }
    return sum;
}

inline std::size_t tableWidth(double cutoff) {
    const double support = kResampleHalfTaps / cutoff;
    return static_cast<std::size_t>(std::ceil(support)) * 2;
}

inline void generateTable(std::span<float> table, std::size_t width,
                          double cutoff,
                          const std::function<void()>& checkpoint) {
    const double beta = 9.0;
    const double i0Beta = bessel0(beta);
    const double support = kResampleHalfTaps / cutoff;
    constexpr double kPi = 3.14159265358979323846;
    for (int phase = 0; phase <= kResamplePhases; ++phase) {
        if (checkpoint && phase % 16 == 0) checkpoint();
        const double fraction = static_cast<double>(phase) / kResamplePhases;
        double sum = 0.0;
        const std::size_t phaseOffset = static_cast<std::size_t>(phase) * width;
        for (std::size_t tap = 0; tap < width; ++tap) {
            const double d = (static_cast<double>(tap) -
                              static_cast<double>(width / 2) + 1.0) - fraction;
            const double x = d * cutoff;
            const double sinc = std::fabs(x) < 1e-12
                ? 1.0 : std::sin(kPi * x) / (kPi * x);
            const double u = d / support;
            const double window = std::fabs(u) >= 1.0
                ? 0.0 : bessel0(beta * std::sqrt(1.0 - u * u)) / i0Beta;
            const double value = sinc * window * cutoff;
            table[phaseOffset + tap] = static_cast<float>(value);
            sum += value;
        }
        if (sum > 0.0) {
            for (std::size_t tap = 0; tap < width; ++tap) {
                table[phaseOffset + tap] /= static_cast<float>(sum);
            }
        }
    }
}

template <std::size_t Width, std::size_t FloatCount>
class TableEntry {
public:
    TableView get(double cutoff, const std::function<void()>& checkpoint) {
        auto state = state_.load(std::memory_order_acquire);
        if (state == kReady) return cacheHit(checkpoint);

        unsigned expected = kEmpty;
        if (state_.compare_exchange_strong(expected, kBuilding,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            struct BuildReset {
                std::atomic<unsigned>& state;
                bool committed = false;
                ~BuildReset() {
                    if (!committed) state.store(kEmpty, std::memory_order_release);
                }
            } reset{state_};
            generateTable(values_, Width, cutoff, checkpoint);
            state_.store(kReady, std::memory_order_release);
            reset.committed = true;
            return view(TableRoute::CacheBuilt);
        }

        // Do not wait behind another worker's table build. The caller can
        // produce the same table in its cancellable local buffer instead.
        if (expected == kReady || state_.load(std::memory_order_acquire) == kReady)
            return cacheHit(checkpoint);
        return {};
    }

    [[nodiscard]] bool ready() const noexcept {
        return state_.load(std::memory_order_acquire) == kReady;
    }

private:
    static constexpr unsigned kEmpty = 0;
    static constexpr unsigned kBuilding = 1;
    static constexpr unsigned kReady = 2;

    TableView view(TableRoute route) const noexcept {
        return {std::span<const float>(values_.data(), values_.size()), Width, route};
    }

    TableView cacheHit(const std::function<void()>& checkpoint) const {
        // Retain the old cancellation-check cadence (one check per 16 phases)
        // even though a warm lookup no longer recomputes any coefficients.
        if (checkpoint) {
            for (int phase = 0; phase <= kResamplePhases; phase += 16) checkpoint();
        }
        return view(TableRoute::CacheHit);
    }

    std::atomic<unsigned> state_{kEmpty};
    std::array<float, FloatCount> values_{};
};

// Fixed memory ceiling: 53,352 coefficients = 213,408 bytes (208.4 KiB).
// No heap allocation or mutex is used for these two supported rate pairs.
class ResampleCoefficientCache {
public:
    TableView table(std::uint32_t sourceRate, std::uint32_t targetRate,
                    const std::function<void()>& checkpoint,
                    std::vector<float>& directStorage) {
        const double ratio = static_cast<double>(targetRate) / sourceRate;
        const double cutoff = std::min(1.0, ratio) * 0.97;
        if (sourceRate == 44100 && targetRate == 48000) {
            auto cached = upsample_.get(cutoff, checkpoint);
            if (!cached.values.empty()) return cached;
        } else if (sourceRate == 48000 && targetRate == 44100) {
            auto cached = downsample_.get(cutoff, checkpoint);
            if (!cached.values.empty()) return cached;
        }

        const std::size_t width = tableWidth(cutoff);
        directStorage.resize(static_cast<std::size_t>(kResamplePhases + 1) * width);
        generateTable(directStorage, width, cutoff, checkpoint);
        return {directStorage, width, TableRoute::Direct};
    }

    [[nodiscard]] bool upsampleReady() const noexcept { return upsample_.ready(); }
    [[nodiscard]] bool downsampleReady() const noexcept { return downsample_.ready(); }

private:
    TableEntry<kUpsampleWidth, kUpsampleTableFloats> upsample_;
    TableEntry<kDownsampleWidth, kDownsampleTableFloats> downsample_;
};

static_assert(sizeof(ResampleCoefficientCache) <= 224u * 1024u,
              "resampler coefficient cache exceeds its fixed memory budget");

} // namespace bgmedia::mix::detail
