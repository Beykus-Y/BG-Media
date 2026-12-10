#pragma once

// Test-only baseline for a sparse, fixed linear loudspeaker-to-mic path.
// No production target, no AEC safety or performance claims.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace bgmedia::test::aec_experiment {

using Sample = std::int16_t;

// Blindly fit at most two taps on a 1 ms delay grid using only render/capture.
// Accept only when a later, disjoint holdout improves capture prediction.
class SparseEchoCanceller {
public:
    explicit SparseEchoCanceller(std::uint32_t rate)
        : perMs_(samplesPerMs(rate)), stride_(perMs_ / 16),
          renderFit_(perMs_ * kFitBufferMs), captureFit_(perMs_ * kFitBufferMs),
          ring_(perMs_ * (kMaxDelayMs + 1)) {}

    void reset() {
        cursor_ = 0;
        nextFit_ = kFitWindowMs * perMs_;
        hasFit_ = false;
        fit_ = Fit{};
    }

    void process(std::span<const Sample> render, std::span<const Sample> capture,
                 std::span<Sample> out) {
        if (render.size() != perMs_ * 10 || capture.size() != render.size() ||
            out.size() != render.size()) {
            throw std::invalid_argument("AEC prototype: expected equal 10 ms frames");
        }
        for (std::size_t i = 0; i < render.size(); ++i, ++cursor_) {
            const auto renderValue = render[i];
            const auto captured = capture[i];
            if (cursor_ < renderFit_.size()) {
                renderFit_[cursor_] = renderValue;
                captureFit_[cursor_] = captured;
            }
            ring_[cursor_ % ring_.size()] = renderValue;
            if (hasFit_) {
                const double echo = fit_.g1 * delayed(fit_.d1) + fit_.g2 * delayed(fit_.d2);
                const double clean = std::clamp(static_cast<double>(captured) - echo,
                                                -32768.0, 32767.0);
                out[i] = static_cast<Sample>(std::lround(clean));
            } else {
                out[i] = captured;
            }
        }
        if (!hasFit_ && cursor_ == nextFit_ && cursor_ <= renderFit_.size()) {
            fitAvailable();
            nextFit_ += kRetryMs * perMs_;
        }
    }

    [[nodiscard]] bool locked() const { return hasFit_; }

private:
    static constexpr std::size_t kMinDelayMs = 10;
    static constexpr std::size_t kMaxDelayMs = 100;
    static constexpr std::size_t kFitWindowMs = 160;
    static constexpr std::size_t kHoldoutMs = 50;
    static constexpr std::size_t kRetryMs = 80;
    static constexpr std::size_t kFitBufferMs = 800;
    static constexpr double kMinRenderPower = 64.0 * 64.0;

    struct Fit {
        std::size_t d1 = 0;
        std::size_t d2 = 0;
        double g1 = 0.0;
        double g2 = 0.0;
    };

    static std::size_t samplesPerMs(std::uint32_t rate) {
        if (rate != 16000u && rate != 48000u) throw std::invalid_argument("AEC prototype rate");
        return rate / 1000u;
    }

    [[nodiscard]] double delayed(std::size_t delay) const {
        return cursor_ < delay ? 0.0 : ring_[(cursor_ - delay) % ring_.size()];
    }

    [[nodiscard]] double trainingRender(std::size_t cursor, std::size_t delay) const {
        return cursor < delay ? 0.0 : renderFit_[cursor - delay];
    }

    [[nodiscard]] double predicted(std::size_t cursor, const Fit& fit) const {
        return fit.g1 * trainingRender(cursor, fit.d1) +
               fit.g2 * trainingRender(cursor, fit.d2);
    }

    [[nodiscard]] Fit selectTap(std::size_t start, std::size_t end, const Fit& residual) const {
        double best = 0.0;
        Fit tap;
        const double count = static_cast<double>((end - start) / stride_);
        for (std::size_t delay = kMinDelayMs; delay <= kMaxDelayMs; ++delay) {
            const auto d = delay * perMs_;
            const auto delta = std::max(d, residual.d1) - std::min(d, residual.d1);
            if (residual.g1 != 0.0 && delta < 3 * perMs_) continue;
            double dot = 0.0, power = 0.0;
            for (std::size_t n = start; n < end; n += stride_) {
                const double r = trainingRender(n, d);
                const double y = captureFit_[n] - predicted(n, residual);
                dot += r * y;
                power += r * r;
            }
            if (power < count * kMinRenderPower) continue;
            const double merit = dot * dot / power;
            if (merit > best) {
                best = merit;
                tap.d1 = d;
                tap.g1 = dot / power;
            }
        }
        return tap;
    }

    [[nodiscard]] Fit jointFit(std::size_t a, std::size_t b, const Fit& f1, const Fit& f2) const {
        double p = 0.0, q = 0.0, pq = 0.0, pY = 0.0, qY = 0.0;
        for (std::size_t n = a; n < b; n += stride_) {
            const double x = trainingRender(n, f1.d1), z = trainingRender(n, f2.d1);
            p += x * x;
            q += z * z;
            pq += x * z;
            pY += x * captureFit_[n];
            qY += z * captureFit_[n];
        }
        const double det = p * q - pq * pq;
        if (det <= 0.05 * p * q) return f1;
        return {f1.d1, f2.d1, (pY * q - qY * pq) / det, (qY * p - pY * pq) / det};
    }

    [[nodiscard]] double holdoutError(std::size_t from, const Fit& f) const {
        double error = 0.0;
        for (std::size_t n = from; n < cursor_; n += stride_) {
            const double y = captureFit_[n] - predicted(n, f);
            error += y * y;
        }
        return error;
    }

    [[nodiscard]] bool plausible(const Fit& f) const {
        return std::abs(f.g1) >= 0.05 && std::abs(f.g1) + std::abs(f.g2) <= 1.4 &&
               std::abs(f.g1) <= 1.1 && std::abs(f.g2) <= 1.1;
    }

    void fitAvailable() {
        const std::size_t first = cursor_ - kFitWindowMs * perMs_;
        const std::size_t verifyFrom = cursor_ - kHoldoutMs * perMs_;
        const Fit one = selectTap(first, verifyFrom, Fit{});
        const Fit other = selectTap(first, verifyFrom, one);
        const Fit two = other.g1 != 0.0 ? jointFit(first, verifyFrom, one, other) : one;

        const double raw = holdoutError(verifyFrom, Fit{});
        double best = 0.90 * raw;
        if (plausible(one)) {
            const double error = holdoutError(verifyFrom, one);
            if (error < best) {
                best = error;
                fit_ = one;
                hasFit_ = true;
            }
        }
        if (plausible(two) && two.d2 != 0) {
            const double error = holdoutError(verifyFrom, two);
            if (error < 0.98 * best) {
                fit_ = two;
                hasFit_ = true;
            }
        }
    }

    const std::size_t perMs_;
    const std::size_t stride_;
    std::vector<Sample> renderFit_;
    std::vector<Sample> captureFit_;
    std::vector<Sample> ring_;
    std::size_t cursor_ = 0;
    std::size_t nextFit_ = kFitWindowMs * perMs_;
    bool hasFit_ = false;
    Fit fit_{};
};

} // namespace bgmedia::test::aec_experiment
