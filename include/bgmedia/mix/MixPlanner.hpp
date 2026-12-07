#pragma once

// BG Mix Transition Planner: a deterministic, explainable mapping from two
// BG Beat analysis results (and optional BG Mix 0.3 feature maps) to one
// transition plan. The planner never "decides" silently: every recommendation
// carries reasons and every fallback carries a fallbackReason.

#include "bgmedia/analysis/AnalysisResult.hpp"
#include "bgmedia/mix/MixFeatureMap.hpp"
#include "bgmedia/mix/MixTypes.hpp"

#include <optional>
#include <string>

namespace bgmedia::mix {

// Source-media seconds. The host must bind these windows to the verified
// source asset for this queue occurrence (never to a remix/preview by track ID).
// Duration is an additional mismatch guard, not proof of asset identity.
struct MixCueWindow {
    double start = 0.0;
    double stop = 0.0;
};

struct MixCueHints {
    double sourceDuration = 0.0;
    std::optional<MixCueWindow> fadeIn;
    std::optional<MixCueWindow> fadeOut;
    std::optional<MixCueWindow> mixFadeIn;
    std::optional<MixCueWindow> mixFadeOut;
};

struct PlanRequest {
    TransitionType type = TransitionType::SmartCrossfade;
    // 0 means "choose automatically"; otherwise the manual crossfade length.
    double requestedDuration = 0.0;
    // Current outgoing media position. When negative the planner plans the kind
    // of ending transition an automatic queue advance would use.
    double currentPositionA = -1.0;
    bool autoStart = false;
    std::string trackNameB;
    // Optional candidate seeds only. They are never used as audible bounds.
    MixCueHints cueHintsA;
    MixCueHints cueHintsB;
};

class MixPlanner {
public:
    explicit MixPlanner(PlannerConfig config = {});

    [[nodiscard]] const PlannerConfig& config() const noexcept { return config_; }
    void setConfig(PlannerConfig config) { config_ = config; }

    // Plans a transition from A to B. `a` and `b` must outlive the call.
    [[nodiscard]] MixPlan plan(const AnalysisResult& a, const AnalysisResult& b,
                               const PlanRequest& request) const;

    // Context-aware overload accepting optional BG Mix 0.3 feature maps.
    // When either pointer is null or invalid, the planner deterministically
    // synthesizes a fallback feature map from AnalysisResult alone.
    [[nodiscard]] MixPlan plan(const AnalysisResult& a, const AnalysisResult& b,
                               const MixFeatureMap* featuresA,
                               const MixFeatureMap* featuresB,
                               const PlanRequest& request) const;

    // Evaluates and ranks multiple (Mix-Out, Mix-In, duration, strategy)
    // transition candidates using the musical feature maps of both tracks.
    [[nodiscard]] std::vector<MixCandidate> planCandidates(
        const AnalysisResult& a, const AnalysisResult& b,
        const MixFeatureMap* featuresA,
        const MixFeatureMap* featuresB,
        const PlanRequest& request) const;

    // Chooses the default crossfade length from BG Beat sections/confidence.
    [[nodiscard]] double suggestDuration(const AnalysisResult& a,
                                         const AnalysisResult& b) const;
    // Nearest beat (and downbeat when trusted) in the incoming track at/after
    // `time`. Empty when the analysis has no usable grid.
    [[nodiscard]] static double nearestBeat(const AnalysisResult& analysis,
                                            double time, bool* downbeat,
                                            double* errorMs);

private:
    PlannerConfig config_;
};

} // namespace bgmedia::mix
