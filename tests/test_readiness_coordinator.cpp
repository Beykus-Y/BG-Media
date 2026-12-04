#include "framework.hpp"
#include "bgmedia/audio/experimental/WavReadinessCoordinator.hpp"

#include <cstdint>
#include <limits>

namespace {
using namespace bgmedia::experimental;

TEST_CASE(readiness_coordinator_keeps_range_analysis_deck_transition_separate) {
    WavReadinessCoordinator coordinator;
    REQUIRE(coordinator.bind(17));
    REQUIRE(coordinator.seek({48000, 4096}));
    const auto first = *coordinator.context();

    CHECK(coordinator.recordRange(first, RangeReadiness::Ready) == CoordinatorApply::Accepted);
    CHECK(!coordinator.snapshot().canUseExperimentalTransition());
    CHECK(coordinator.snapshot().deck == DeckReadiness::Unknown);
    CHECK(coordinator.snapshot().transition == TransitionReadiness::Unknown);

    CHECK(coordinator.recordAnalysis(17, AnalysisReadiness::Ready) == CoordinatorApply::Accepted);
    CHECK(coordinator.recordAnalysis(17, AnalysisReadiness::AwaitFinal) == CoordinatorApply::Stale);
    CHECK(coordinator.recordDeck(first, DeckReadiness::Ready) == CoordinatorApply::Accepted);
    CHECK(!coordinator.snapshot().canUseExperimentalTransition());
    CHECK(coordinator.recordTransition(first, TransitionReadiness::Ready) ==
          CoordinatorApply::Accepted);
    CHECK(coordinator.snapshot().canUseExperimentalTransition());

    // Seek creates a fresh exact-window epoch but preserves generation-wide analysis.
    REQUIRE(coordinator.seek({96000, 2048}));
    const auto second = *coordinator.context();
    auto afterSeek = coordinator.snapshot();
    CHECK(afterSeek.analysis == AnalysisReadiness::Ready);
    CHECK(afterSeek.range == RangeReadiness::Unknown);
    CHECK(afterSeek.deck == DeckReadiness::Unknown);
    CHECK(afterSeek.transition == TransitionReadiness::Unknown);
    CHECK(!afterSeek.canUseExperimentalTransition());

    CHECK(coordinator.recordRange(first, RangeReadiness::Ready) == CoordinatorApply::Stale);
    CHECK(coordinator.recordDeck(first, DeckReadiness::Ready) == CoordinatorApply::Stale);
    CHECK(coordinator.recordTransition(first, TransitionReadiness::Ready) == CoordinatorApply::Stale);
    CHECK(coordinator.recordRange(second, RangeReadiness::WouldBlock) == CoordinatorApply::Accepted);
    afterSeek = coordinator.snapshot();
    CHECK(afterSeek.range == RangeReadiness::WouldBlock);
    CHECK(!afterSeek.fallbackRequested);
    CHECK(!afterSeek.canUseExperimentalTransition());
}

TEST_CASE(readiness_coordinator_latches_fallback_once_for_deadline_or_terminal) {
    WavReadinessCoordinator coordinator;
    REQUIRE(coordinator.bind(3));
    REQUIRE(coordinator.seek({0, 512}));
    const auto current = *coordinator.context();

    CHECK(coordinator.recordAnalysis(3, AnalysisReadiness::AwaitFinal) ==
          CoordinatorApply::Accepted);
    CHECK(coordinator.recordRange(current, RangeReadiness::WouldBlock) ==
          CoordinatorApply::Accepted);
    CHECK(!coordinator.snapshot().fallbackRequested);
    CHECK(coordinator.snapshot().range == RangeReadiness::WouldBlock);

    CHECK(coordinator.deadlineExpired(current) == CoordinatorApply::FallbackRequested);
    CHECK(coordinator.snapshot().fallbackCause == FallbackCause::Deadline);
    CHECK(coordinator.deadlineExpired(current) == CoordinatorApply::FallbackAlreadyRequested);
    CHECK(coordinator.recordRange(current, RangeReadiness::EndOfFile) ==
          CoordinatorApply::FallbackAlreadyRequested);
    auto state = coordinator.snapshot();
    CHECK(state.range == RangeReadiness::EndOfFile);
    CHECK(state.fallbackCause == FallbackCause::Deadline); // first cause is stable

    REQUIRE(coordinator.seek({512, 512}));
    const auto afterSeek = *coordinator.context();
    CHECK(coordinator.deadlineExpired(current) == CoordinatorApply::Stale);
    CHECK(coordinator.deadlineExpired(afterSeek) == CoordinatorApply::FallbackAlreadyRequested);
}

TEST_CASE(readiness_coordinator_replacement_rejects_stale_generation_and_resets_binding) {
    WavReadinessCoordinator coordinator;
    REQUIRE(coordinator.bind(91));
    REQUIRE(coordinator.seek({2048, 1024}));
    const auto old = *coordinator.context();
    CHECK(coordinator.recordAnalysis(91, AnalysisReadiness::Ready) == CoordinatorApply::Accepted);
    CHECK(coordinator.recordRange(old, RangeReadiness::Ready) == CoordinatorApply::Accepted);
    CHECK(coordinator.deadlineExpired(old) == CoordinatorApply::FallbackRequested);

    REQUIRE(coordinator.bind(92));
    CHECK(!coordinator.bind(92));
    CHECK(!coordinator.bind(90));
    const auto replaced = coordinator.snapshot();
    CHECK(replaced.sourceGeneration == 92);
    CHECK(replaced.seekEpoch == 0);
    CHECK(!replaced.requiredRange);
    CHECK(replaced.analysis == AnalysisReadiness::Unknown);
    CHECK(!replaced.fallbackRequested);
    CHECK(coordinator.recordAnalysis(91, AnalysisReadiness::Ready) == CoordinatorApply::Stale);
    CHECK(coordinator.recordRange(old, RangeReadiness::Ready) == CoordinatorApply::Stale);

    REQUIRE(coordinator.seek({4096, 1024}));
    const auto current = *coordinator.context();
    CHECK(current.sourceGeneration == 92);
    CHECK(coordinator.recordRange(current, RangeReadiness::Ready) == CoordinatorApply::Accepted);
    CHECK(!coordinator.snapshot().canUseExperimentalTransition());
}

TEST_CASE(readiness_coordinator_rejects_invalid_ranges_without_changing_epoch) {
    WavReadinessCoordinator coordinator;
    CHECK(!coordinator.seek({0, 1}));
    REQUIRE(coordinator.bind(1));
    CHECK(!coordinator.seek({10, 0}));
    CHECK(!coordinator.seek({std::numeric_limits<std::uint64_t>::max(), 1}));
    CHECK(coordinator.snapshot().seekEpoch == 0);
    REQUIRE(coordinator.seek({100, 10}));
    CHECK(coordinator.snapshot().seekEpoch == 1);
}

} // namespace
