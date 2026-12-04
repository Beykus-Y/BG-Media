#pragma once

#include <cstdint>
#include <limits>
#include <optional>

namespace bgmedia::experimental {

// Pure control-side state for the canonical WAV streaming experiment.
// No worker is created, no I/O is performed, and this is not an RT interface.
struct ExactPcmRange {
    std::uint64_t startFrame = 0;
    std::uint64_t frameCount = 0;
    friend bool operator==(const ExactPcmRange&, const ExactPcmRange&) = default;
};

struct WavReadContext {
    std::uint64_t sourceGeneration = 0;
    std::uint64_t seekEpoch = 0;
    std::uint64_t readAttempt = 0;
    ExactPcmRange range{};
    friend bool operator==(const WavReadContext&, const WavReadContext&) = default;
};

enum class RangeReadiness { Unknown, Ready, WouldBlock, EndOfFile, Failed, Unsupported, Cancelled };
enum class AnalysisReadiness { Unknown, Ready, AwaitFinal, FullPathRequired, Failed, Cancelled };
enum class DeckReadiness { Unknown, Ready, Failed, Cancelled };
enum class TransitionReadiness { Unknown, Ready, Rejected, Cancelled };

enum class FallbackCause {
    Deadline,
    RangeEndOfFile,
    RangeFailure,
    AnalysisUnavailable,
    DeckFailure,
    TransitionRejected
};

enum class CoordinatorApply {
    Accepted,
    Stale,
    FallbackRequested,
    FallbackAlreadyRequested,
    Invalid
};

struct WavReadinessSnapshot {
    bool bound = false;
    std::uint64_t sourceGeneration = 0;
    std::uint64_t seekEpoch = 0;
    std::optional<ExactPcmRange> requiredRange;
    RangeReadiness range = RangeReadiness::Unknown;
    AnalysisReadiness analysis = AnalysisReadiness::Unknown;
    DeckReadiness deck = DeckReadiness::Unknown;
    TransitionReadiness transition = TransitionReadiness::Unknown;
    bool fallbackRequested = false;
    std::optional<FallbackCause> fallbackCause;

    // A ready PCM range alone can never imply deck or transition readiness.
    [[nodiscard]] bool canUseExperimentalTransition() const noexcept {
        return bound && requiredRange.has_value() && !fallbackRequested &&
               range == RangeReadiness::Ready && analysis == AnalysisReadiness::Ready &&
               deck == DeckReadiness::Ready && transition == TransitionReadiness::Ready;
    }
};

// Fake worker events are applied serially by the control side. Source analysis
// is generation-scoped and survives seeks; range, deck and transition reports
// are scoped to both the source generation and the exact seek/range context.
// Fallback is an at-most-once request per source binding. Replace the binding
// to begin a new fallback lifetime. This coordinator does not choose or run the
// fallback path itself.
class WavReadinessCoordinator {
public:
    [[nodiscard]] bool bind(std::uint64_t sourceGeneration) noexcept {
        // Generation tokens must not be reused or rolled backward, otherwise
        // an old queued event could alias a later binding.
        if (bound_ && sourceGeneration <= sourceGeneration_) return false;
        bound_ = true;
        sourceGeneration_ = sourceGeneration;
        seekEpoch_ = 0;
        readAttempt_ = 0;
        hasReadAttempt_ = false;
        requiredRange_.reset();
        range_ = RangeReadiness::Unknown;
        analysis_ = AnalysisReadiness::Unknown;
        deck_ = DeckReadiness::Unknown;
        transition_ = TransitionReadiness::Unknown;
        fallbackRequested_ = false;
        fallbackCause_.reset();
        return true;
    }

    // Each seek creates a new epoch and invalidates seek-scoped events, while
    // retaining analysis tied only to the unchanged source generation.
    [[nodiscard]] bool seek(ExactPcmRange range) noexcept {
        if (!bound_ || range.frameCount == 0 ||
            range.startFrame > std::numeric_limits<std::uint64_t>::max() - range.frameCount ||
            seekEpoch_ == std::numeric_limits<std::uint64_t>::max()) return false;
        ++seekEpoch_;
        requiredRange_ = range;
        readAttempt_ = 0;
        hasReadAttempt_ = false;
        range_ = RangeReadiness::Unknown;
        deck_ = DeckReadiness::Unknown;
        transition_ = TransitionReadiness::Unknown;
        return true;
    }

    [[nodiscard]] std::optional<WavReadContext> context() const noexcept {
        if (!bound_ || !requiredRange_ || !hasReadAttempt_) return std::nullopt;
        return WavReadContext{sourceGeneration_, seekEpoch_, readAttempt_, *requiredRange_};
    }

    // Start a distinct positional read attempt for the current exact range.
    // Late results from an earlier retry in the same seek epoch are stale.
    // A new attempt resets only range/deck/transition state; source-wide
    // analysis remains valid, while fallback stays latched for this binding.
    [[nodiscard]] std::optional<WavReadContext> beginAttempt() noexcept {
        if (!bound_ || !requiredRange_ || readAttempt_ ==
                std::numeric_limits<std::uint64_t>::max()) return std::nullopt;
        ++readAttempt_;
        hasReadAttempt_ = true;
        range_ = RangeReadiness::Unknown;
        deck_ = DeckReadiness::Unknown;
        transition_ = TransitionReadiness::Unknown;
        return context();
    }

    [[nodiscard]] CoordinatorApply recordRange(const WavReadContext& context,
                                                RangeReadiness status) noexcept {
        if (!matches(context)) return CoordinatorApply::Stale;
        if (status == RangeReadiness::Unknown) return CoordinatorApply::Invalid;
        if (range_ == RangeReadiness::Ready && status != RangeReadiness::Ready)
            return CoordinatorApply::Stale;
        if (isTerminal(range_) && status != range_) return CoordinatorApply::Stale;
        range_ = status;
        switch (status) {
            case RangeReadiness::EndOfFile:
                return requestFallback(FallbackCause::RangeEndOfFile);
            case RangeReadiness::Failed:
            case RangeReadiness::Unsupported:
                return requestFallback(FallbackCause::RangeFailure);
            default:
                return CoordinatorApply::Accepted;
        }
    }

    // Analysis has no seek dependency. A WouldBlock/prefix wait is represented
    // as AwaitFinal and is not terminal; seek does not discard a Ready report.
    [[nodiscard]] CoordinatorApply recordAnalysis(std::uint64_t sourceGeneration,
                                                  AnalysisReadiness status) noexcept {
        if (!bound_ || sourceGeneration != sourceGeneration_) return CoordinatorApply::Stale;
        if (status == AnalysisReadiness::Unknown) return CoordinatorApply::Invalid;
        // Full analysis is immutable for this source generation. Do not let a
        // delayed AwaitFinal/cancel/failure event downgrade a proven result.
        if (analysis_ == AnalysisReadiness::Ready && status != AnalysisReadiness::Ready)
            return CoordinatorApply::Stale;
        analysis_ = status;
        if (status == AnalysisReadiness::FullPathRequired ||
            status == AnalysisReadiness::Failed)
            return requestFallback(FallbackCause::AnalysisUnavailable);
        return CoordinatorApply::Accepted;
    }

    [[nodiscard]] CoordinatorApply recordDeck(const WavReadContext& context,
                                               DeckReadiness status) noexcept {
        if (!matches(context)) return CoordinatorApply::Stale;
        if (status == DeckReadiness::Unknown) return CoordinatorApply::Invalid;
        if (deck_ == DeckReadiness::Ready && status != DeckReadiness::Ready)
            return CoordinatorApply::Stale;
        if (deck_ == DeckReadiness::Failed || deck_ == DeckReadiness::Cancelled)
            return status == deck_ ? CoordinatorApply::Accepted : CoordinatorApply::Stale;
        deck_ = status;
        if (status == DeckReadiness::Failed)
            return requestFallback(FallbackCause::DeckFailure);
        return CoordinatorApply::Accepted;
    }

    [[nodiscard]] CoordinatorApply recordTransition(const WavReadContext& context,
                                                     TransitionReadiness status) noexcept {
        if (!matches(context)) return CoordinatorApply::Stale;
        if (status == TransitionReadiness::Unknown) return CoordinatorApply::Invalid;
        if (transition_ == TransitionReadiness::Ready && status != TransitionReadiness::Ready)
            return CoordinatorApply::Stale;
        if (transition_ == TransitionReadiness::Rejected ||
            transition_ == TransitionReadiness::Cancelled)
            return status == transition_ ? CoordinatorApply::Accepted : CoordinatorApply::Stale;
        transition_ = status;
        if (status == TransitionReadiness::Rejected)
            return requestFallback(FallbackCause::TransitionRejected);
        return CoordinatorApply::Accepted;
    }

    [[nodiscard]] CoordinatorApply deadlineExpired(const WavReadContext& context) noexcept {
        if (!matches(context)) return CoordinatorApply::Stale;
        return requestFallback(FallbackCause::Deadline);
    }

    [[nodiscard]] WavReadinessSnapshot snapshot() const noexcept {
        return {bound_, sourceGeneration_, seekEpoch_, requiredRange_, range_, analysis_, deck_,
                transition_, fallbackRequested_, fallbackCause_};
    }

private:
    [[nodiscard]] bool matches(const WavReadContext& context) const noexcept {
        return bound_ && requiredRange_ && hasReadAttempt_ &&
               context.sourceGeneration == sourceGeneration_ &&
               context.seekEpoch == seekEpoch_ && context.readAttempt == readAttempt_ &&
               context.range == *requiredRange_;
    }

    [[nodiscard]] static bool isTerminal(RangeReadiness status) noexcept {
        return status == RangeReadiness::EndOfFile || status == RangeReadiness::Failed ||
               status == RangeReadiness::Unsupported || status == RangeReadiness::Cancelled;
    }

    [[nodiscard]] CoordinatorApply requestFallback(FallbackCause cause) noexcept {
        if (fallbackRequested_) return CoordinatorApply::FallbackAlreadyRequested;
        fallbackRequested_ = true;
        fallbackCause_ = cause;
        return CoordinatorApply::FallbackRequested;
    }

    bool bound_ = false;
    std::uint64_t sourceGeneration_ = 0;
    std::uint64_t seekEpoch_ = 0;
    std::uint64_t readAttempt_ = 0;
    bool hasReadAttempt_ = false;
    std::optional<ExactPcmRange> requiredRange_;
    RangeReadiness range_ = RangeReadiness::Unknown;
    AnalysisReadiness analysis_ = AnalysisReadiness::Unknown;
    DeckReadiness deck_ = DeckReadiness::Unknown;
    TransitionReadiness transition_ = TransitionReadiness::Unknown;
    bool fallbackRequested_ = false;
    std::optional<FallbackCause> fallbackCause_;
};

} // namespace bgmedia::experimental
