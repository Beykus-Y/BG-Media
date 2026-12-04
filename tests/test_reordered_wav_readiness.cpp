#include "framework.hpp"

#include "bgmedia/audio/experimental/BoundedWavWindowRenderer.hpp"
#include "bgmedia/audio/experimental/PcmCoverage.hpp"
#include "bgmedia/audio/experimental/PcmWindowCache.hpp"
#include "bgmedia/audio/experimental/WavReadinessCoordinator.hpp"
#include "support/SyntheticSignals.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

namespace {
using namespace bgmedia;
using namespace bgmedia::experimental;

constexpr std::size_t kBlock = 256;
constexpr std::uint32_t kRate = 48000;
constexpr std::uint64_t kSeekA = 4 * kBlock;
constexpr std::uint64_t kSeekB = 6 * kBlock;
using Renderer = BoundedWavWindowRenderer<2, kBlock>;

struct Fixture {
    std::filesystem::path path;
    std::shared_ptr<LocalPrefixSource> source;

    explicit Fixture(unsigned index)
        : path(std::filesystem::temp_directory_path() /
              ("bgmedia-reordered-wav-" + std::to_string(
                  std::chrono::steady_clock::now().time_since_epoch().count()) +
               "-" + std::to_string(index) + ".wav")) {
        AudioData audio;
        audio.channels = 1;
        audio.sampleRate = kRate;
        audio.samples.resize(12 * kBlock);
        for (std::size_t i = 0; i < audio.samples.size(); ++i) {
            const int value = static_cast<int>((i * (29 + index)) % 12001) - 6000;
            audio.samples[i] = static_cast<float>(value) / 32768.0f;
        }
        REQUIRE(test::writeWav16(path, audio));
        const auto size = std::filesystem::file_size(path);
        // The entire requested prefix is available, but this WAV is not final.
        const std::uint64_t prefix = 44 + (kSeekB + kBlock) * 2;
        REQUIRE(prefix < size);
        source = std::make_shared<LocalPrefixSource>(path);
        REQUIRE(source->publish({prefix, size, false}));
    }
    ~Fixture() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

struct Completion {
    WavReadContext context;
    WindowRead window;
    PcmCoverageProof proof;
};

Completion readOnWorker(PcmWindowCache& cache, WavReadContext context) {
    Completion result{context, {}, {}};
    std::thread worker([&] {
        result.window = cache.read(context.range.startFrame, kBlock);
        if (!result.window.owner) return;
        const std::shared_ptr<const PcmWindow> windows[] = {result.window.owner};
        result.proof = provePcmCoverage(context.sourceGeneration,
            {context.range.startFrame, context.range.frameCount, 0, 0}, windows,
            result.window.status);
    });
    worker.join();
    // Decode is real; delivery is intentionally held by this deterministic
    // test, rather than relying on thread scheduling to reorder completions.
    REQUIRE(result.window.status == WindowStatus::Ok && result.window.owner);
    REQUIRE(result.proof.status == PcmCoverageStatus::Covered);
    REQUIRE(result.window.owner->generation() == context.sourceGeneration);
    REQUIRE(result.window.samples.size() == kBlock);
    return result;
}

void expectWaiting(Renderer& renderer, std::uint64_t frame) {
    std::array<float, kBlock> output;
    output.fill(0.75f);
    CHECK(renderer.render(output.data(), output.size()) == Renderer::Result::NoUsableWindow);
    CHECK(renderer.cursor() == frame);
    CHECK(std::all_of(output.begin(), output.end(), [](float v) { return v == 0.0f; }));
}
} // namespace

TEST_CASE(audio.reordered_wav_aba_stale_completions_cannot_ready_replacement) {
    const Fixture a(1);
    const Fixture b(2);
    // Holds four immutable blocks simultaneously: initial A, old A seek,
    // intermediate B seek, and the final A selection.
    PcmWindowCache cache(4 * kBlock * sizeof(float));
    WavReadinessCoordinator coordinator;
    Renderer renderer(1, kRate);
    REQUIRE(renderer.lockFree());

    const auto select = [&](const Fixture& fixture, std::uint64_t generation,
                            std::uint64_t frame) {
        cache.bind(fixture.source);
        REQUIRE(coordinator.bind(generation));
        renderer.setGeneration(generation);
        REQUIRE(coordinator.seek({frame, kBlock}));
        renderer.requestSeek(frame);
    };
    const auto attempt = [&] {
        const auto token = coordinator.beginAttempt();
        REQUIRE(token.has_value());
        return *token;
    };

    select(a, 1, 0);
    {
        const auto first = readOnWorker(cache, attempt());
        REQUIRE(coordinator.recordRange(first.context, RangeReadiness::Ready) ==
                CoordinatorApply::Accepted);
        REQUIRE(coordinator.recordDeck(first.context, DeckReadiness::Ready) ==
                CoordinatorApply::Accepted);
        REQUIRE(renderer.publish(first.window.owner) == Renderer::PublishResult::Ok);
        std::array<float, kBlock> output{};
        REQUIRE(renderer.render(output.data(), output.size()) == Renderer::Result::Rendered);
        REQUIRE(renderer.cursor() == kBlock);
        renderer.reclaim();
    }

    REQUIRE(coordinator.seek({kSeekA, kBlock}));
    renderer.requestSeek(kSeekA);
    const auto oldA = readOnWorker(cache, attempt());
    select(b, 2, kSeekB);
    const auto intermediateB = readOnWorker(cache, attempt());
    select(a, 3, kSeekA);
    // Match old A's source object and absolute interval, but not its generation.
    const auto latest = readOnWorker(cache, attempt());
    REQUIRE(oldA.context.range == latest.context.range);
    REQUIRE(oldA.context.sourceGeneration != latest.context.sourceGeneration);
    CHECK(renderer.cursor() == kBlock);
    expectWaiting(renderer, kSeekA); // only the final explicit seek is confirmed

    const auto reject = [&](const Completion& delayed) {
        CHECK(coordinator.recordRange(delayed.context, RangeReadiness::Ready) ==
              CoordinatorApply::Stale);
        CHECK(coordinator.recordDeck(delayed.context, DeckReadiness::Ready) ==
              CoordinatorApply::Stale);
        CHECK(coordinator.recordAnalysis(delayed.context.sourceGeneration,
                                         AnalysisReadiness::Ready) == CoordinatorApply::Stale);
        CHECK(coordinator.recordRange(delayed.context, RangeReadiness::Failed) ==
              CoordinatorApply::Stale);
        // Independent renderer defense, especially when the old A window
        // matches the final seek numerically and is still alive.
        CHECK(renderer.publish(delayed.window.owner) == Renderer::PublishResult::StaleGeneration);
        const auto state = coordinator.snapshot();
        CHECK(state.sourceGeneration == latest.context.sourceGeneration);
        CHECK(state.range == RangeReadiness::Unknown);
        CHECK(state.deck == DeckReadiness::Unknown);
        CHECK(state.analysis == AnalysisReadiness::Unknown);
        CHECK(!state.fallbackRequested);
        CHECK(!state.canUseExperimentalTransition());
        expectWaiting(renderer, kSeekA);
    };
    reject(intermediateB); // reverse delivery order
    reject(oldA);

    REQUIRE(coordinator.recordRange(latest.context, RangeReadiness::Ready) ==
            CoordinatorApply::Accepted);
    CHECK(coordinator.snapshot().deck == DeckReadiness::Unknown);
    REQUIRE(coordinator.recordDeck(latest.context, DeckReadiness::Ready) ==
            CoordinatorApply::Accepted);
    CHECK(coordinator.snapshot().deck == DeckReadiness::Ready);
    CHECK(!coordinator.snapshot().canUseExperimentalTransition());
    REQUIRE(renderer.publish(latest.window.owner) == Renderer::PublishResult::Ok);
    std::array<float, kBlock> output{};
    REQUIRE(renderer.render(output.data(), output.size()) == Renderer::Result::Rendered);
    CHECK(std::equal(output.begin(), output.end(), latest.window.samples.begin()));
    CHECK(renderer.cursor() == kSeekA + kBlock);
}
