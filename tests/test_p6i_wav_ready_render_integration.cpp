#include "framework.hpp"

#include "bgmedia/audio/WavDecoder.hpp"
#include "bgmedia/audio/experimental/BoundedWavWindowRenderer.hpp"
#include "bgmedia/audio/experimental/PcmCoverage.hpp"
#include "bgmedia/audio/experimental/PcmWindowCache.hpp"
#include "bgmedia/audio/experimental/WavReadinessCoordinator.hpp"
#include "support/SyntheticSignals.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <thread>

namespace {
using namespace bgmedia;
using namespace bgmedia::experimental;

constexpr std::size_t kFrames = 256;
using Renderer = BoundedWavWindowRenderer<2, kFrames>;

struct WavFixture {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("bgmedia-p6i-growing-wav-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".wav");
    ~WavFixture() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

struct WorkerResult {
    WindowRead read;
    PcmCoverageProof proof;
};

WorkerResult readAndProveOnWorker(PcmWindowCache& cache, std::uint64_t generation,
                                  std::uint64_t start, std::size_t frames) {
    WorkerResult result;
    std::thread worker([&] {
        result.read = cache.read(start, frames);
        if (result.read.owner) {
            const std::shared_ptr<const PcmWindow> one[] = {result.read.owner};
            result.proof = provePcmCoverage(generation, {start, frames, 0, 0},
                                            one, result.read.status);
        } else {
            const std::span<const std::shared_ptr<const PcmWindow>> none;
            result.proof = provePcmCoverage(generation, {start, frames, 0, 0},
                                            none, result.read.status);
        }
    });
    worker.join(); // one serialized worker; no overlap with source publication
    return result;
}

std::uint64_t wavBytesThroughFrame(std::uint64_t frame) {
    return 44 + frame * sizeof(std::int16_t);
}

void publishPrefix(LocalPrefixSource& source, std::uint64_t available,
                   std::uint64_t total) {
    REQUIRE(source.publish({available, total, false}));
    CHECK(!source.extent().final);
}

RangeReadiness readinessFor(WindowStatus status) {
    switch (status) {
    case WindowStatus::Ok: return RangeReadiness::Ready;
    case WindowStatus::WouldBlock: return RangeReadiness::WouldBlock;
    case WindowStatus::EndOfFile: return RangeReadiness::EndOfFile;
    case WindowStatus::Cancelled: return RangeReadiness::Cancelled;
    case WindowStatus::Unsupported: return RangeReadiness::Unsupported;
    case WindowStatus::Error:
    case WindowStatus::BudgetExceeded: return RangeReadiness::Failed;
    }
    return RangeReadiness::Failed;
}

void compareExactBlock(const float* actual, const AudioData& oracle,
                       std::uint64_t start, std::size_t frames) {
    REQUIRE(oracle.channels == 1);
    REQUIRE(start + frames <= oracle.samples.size());
    for (std::size_t i = 0; i < frames; ++i)
        CHECK(actual[i] == oracle.samples[static_cast<std::size_t>(start) + i]);
}
} // namespace

TEST_CASE(audio.p6i_growing_wav_worker_coordinator_and_bounded_render) {
    test::TrackOptions options;
    options.bpm = 119.0;
    options.duration = 3.0;
    const auto generated = test::makeClickTrack(options);
    REQUIRE(generated.audio.channels == 1);

    WavFixture fixture;
    REQUIRE(test::writeWav16(fixture.path, generated.audio));
    const auto oracleResult = WavDecoder{}.decode(fixture.path);
    REQUIRE(oracleResult.ok);
    const auto& oracle = oracleResult.audio;
    REQUIRE(oracle.channels == 1);
    const auto totalBytes = std::filesystem::file_size(fixture.path);
    const auto totalFrames = oracle.samples.size();
    REQUIRE(totalFrames > 1280);

    auto source = std::make_shared<LocalPrefixSource>(fixture.path);
    publishPrefix(*source, 44, totalBytes);
    PcmWindowCache cache(4 * kFrames * sizeof(float));
    cache.bind(source);
    constexpr std::uint64_t generation = 1;

    WavReadinessCoordinator coordinator;
    REQUIRE(coordinator.bind(generation));
    REQUIRE(coordinator.seek({0, kFrames}));
    CHECK(coordinator.recordAnalysis(generation, AnalysisReadiness::AwaitFinal) ==
          CoordinatorApply::Accepted);
    const auto initialAttempt = *coordinator.beginAttempt();

    Renderer renderer(1, oracle.sampleRate);
    REQUIRE(renderer.lockFree());
    renderer.setGeneration(generation);
    std::array<float, kFrames> output{};

    // Only the canonical header is published. The actual cache read and
    // coverage proof run on a worker and report a temporary shortage.
    const auto waiting = readAndProveOnWorker(cache, generation, 0, kFrames);
    REQUIRE(waiting.read.status == WindowStatus::WouldBlock);
    REQUIRE(waiting.proof.status == PcmCoverageStatus::WouldBlock);
    REQUIRE(!waiting.read.owner);
    CHECK(coordinator.recordRange(initialAttempt,
                                  readinessFor(waiting.read.status)) ==
          CoordinatorApply::Accepted);
    CHECK(!coordinator.snapshot().fallbackRequested);
    CHECK(coordinator.snapshot().analysis == AnalysisReadiness::AwaitFinal);
    CHECK(renderer.render(output.data(), output.size()) == Renderer::Result::NoUsableWindow);
    CHECK(renderer.cursor() == 0);

    // A worker retry proves the first exact native-frame block while the
    // source is still growing. It is enough for this bounded sample-copy path
    // and test-side deck readiness, but not for a global-analysis transition.
    publishPrefix(*source, wavBytesThroughFrame(2 * kFrames), totalBytes);
    auto first = readAndProveOnWorker(cache, generation, 0, kFrames);
    REQUIRE(first.read.status == WindowStatus::Ok && first.read.owner);
    REQUIRE(first.proof.status == PcmCoverageStatus::Covered);
    CHECK(cache.retainedBytes() <= cache.budgetBytes());
    CHECK(cache.peakRetainedBytes() <= cache.budgetBytes());
    const auto firstReadyAttempt = *coordinator.beginAttempt();
    CHECK(coordinator.recordRange(firstReadyAttempt,
                                  readinessFor(first.read.status)) ==
          CoordinatorApply::Accepted);
    CHECK(coordinator.recordDeck(firstReadyAttempt, DeckReadiness::Ready) ==
          CoordinatorApply::Accepted);
    const auto initialState = coordinator.snapshot();
    CHECK(initialState.range == RangeReadiness::Ready);
    CHECK(initialState.deck == DeckReadiness::Ready);
    CHECK(initialState.analysis == AnalysisReadiness::AwaitFinal);
    CHECK(initialState.transition == TransitionReadiness::Unknown);
    CHECK(!initialState.canUseExperimentalTransition());
    CHECK(renderer.publish(first.read.owner) == Renderer::PublishResult::Ok);
    first = {}; // release worker-side owners before entering the bounded callback

    CHECK(renderer.render(output.data(), output.size()) == Renderer::Result::Rendered);
    compareExactBlock(output.data(), oracle, 0, kFrames);
    CHECK(renderer.cursor() == kFrames);
    CHECK(!source->extent().final);
    renderer.reclaim();

    // An interactive seek changes both contexts. The callback applies that
    // explicit seek, then repeated starvation leaves the requested cursor fixed.
    constexpr std::uint64_t seekFrame = 1024;
    REQUIRE(coordinator.seek({seekFrame, kFrames}));
    const auto firstSeekAttempt = *coordinator.beginAttempt();
    renderer.requestSeek(seekFrame);
    CHECK(renderer.render(output.data(), output.size()) == Renderer::Result::NoUsableWindow);
    CHECK(renderer.cursor() == seekFrame); // explicit seek applied, no starvation advance

    auto seekWaiting = readAndProveOnWorker(cache, generation, seekFrame, kFrames);
    REQUIRE(seekWaiting.read.status == WindowStatus::WouldBlock);
    REQUIRE(seekWaiting.proof.status == PcmCoverageStatus::WouldBlock);
    CHECK(coordinator.recordRange(firstSeekAttempt,
                                  readinessFor(seekWaiting.read.status)) ==
          CoordinatorApply::Accepted);
    CHECK(!coordinator.snapshot().fallbackRequested);
    CHECK(renderer.render(output.data(), output.size()) == Renderer::Result::NoUsableWindow);
    CHECK(renderer.cursor() == seekFrame);

    // Growing past the sought interval permits one new attempt; results from
    // both the old attempt and old seek must be ignored after readiness.
    publishPrefix(*source, wavBytesThroughFrame(seekFrame + kFrames), totalBytes);
    auto afterSeek = readAndProveOnWorker(cache, generation, seekFrame, kFrames);
    REQUIRE(afterSeek.read.status == WindowStatus::Ok && afterSeek.read.owner);
    REQUIRE(afterSeek.proof.status == PcmCoverageStatus::Covered);
    CHECK(cache.retainedBytes() <= cache.budgetBytes());
    CHECK(cache.peakRetainedBytes() <= cache.budgetBytes());
    const auto readySeekAttempt = *coordinator.beginAttempt();
    CHECK(readySeekAttempt.readAttempt != firstSeekAttempt.readAttempt);
    CHECK(coordinator.recordRange(readySeekAttempt,
                                  readinessFor(afterSeek.read.status)) ==
          CoordinatorApply::Accepted);
    CHECK(coordinator.recordDeck(readySeekAttempt, DeckReadiness::Ready) ==
          CoordinatorApply::Accepted);
    CHECK(coordinator.recordRange(firstSeekAttempt, RangeReadiness::Failed) ==
          CoordinatorApply::Stale);
    CHECK(coordinator.recordRange(firstReadyAttempt, RangeReadiness::WouldBlock) ==
          CoordinatorApply::Stale);
    const auto afterStale = coordinator.snapshot();
    CHECK(afterStale.range == RangeReadiness::Ready);
    CHECK(afterStale.deck == DeckReadiness::Ready);
    CHECK(!afterStale.fallbackRequested);
    CHECK(afterStale.analysis == AnalysisReadiness::AwaitFinal);
    CHECK(!afterStale.canUseExperimentalTransition());

    CHECK(renderer.publish(afterSeek.read.owner) == Renderer::PublishResult::Ok);
    afterSeek = {};
    CHECK(renderer.render(output.data(), output.size()) == Renderer::Result::Rendered);
    compareExactBlock(output.data(), oracle, seekFrame, kFrames);
    CHECK(renderer.cursor() == seekFrame + kFrames);
    CHECK(!source->extent().final);
    renderer.reclaim();

    // Finalize the complete local WAV, read its declared PCM end, and prove
    // terminal/fallback dispatch is latched once in the real coordinator.
    REQUIRE(source->publish({totalBytes, totalBytes, true}));
    REQUIRE(source->extent().final);
    REQUIRE(coordinator.seek({totalFrames, 1}));
    const auto terminalAttempt = *coordinator.beginAttempt();
    const auto terminal = readAndProveOnWorker(cache, generation, totalFrames, 1);
    REQUIRE(terminal.read.status == WindowStatus::EndOfFile);
    REQUIRE(terminal.proof.status == PcmCoverageStatus::EndOfFile);
    CHECK(coordinator.recordRange(terminalAttempt,
                                  readinessFor(terminal.read.status)) ==
          CoordinatorApply::FallbackRequested);
    CHECK(coordinator.recordRange(terminalAttempt, RangeReadiness::EndOfFile) ==
          CoordinatorApply::FallbackAlreadyRequested);
    const auto finalState = coordinator.snapshot();
    CHECK(finalState.fallbackRequested);
    CHECK(finalState.fallbackCause == FallbackCause::RangeEndOfFile);

    std::cout << "P6i local preflight: first_exact_before_final=1 seek_exact=1"
              << " stale_events=ignored cursor_held_on_shortage=1"
              << " transition_gate=await_full_analysis fallback_once=1\n";
}
