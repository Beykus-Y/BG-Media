#include "framework.hpp"

#include "bgmedia/analysis/Analyzer.hpp"
#include "bgmedia/audio/WavDecoder.hpp"
#include "bgmedia/audio/experimental/ByteSource.hpp"
#include "bgmedia/audio/experimental/PcmCoverage.hpp"
#include "bgmedia/audio/experimental/PcmWindowCache.hpp"
#include "bgmedia/mix/MixEngine.hpp"
#include "bgmedia/mix/MixPlanner.hpp"
#include "bgmedia/mix/PcmTrack.hpp"
#include "support/SyntheticSignals.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace {
using namespace bgmedia;
using namespace bgmedia::experimental;
using namespace bgmedia::mix;

struct Fixture {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("bgmedia-p6k-engine-slice-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".wav");
    Fixture() = default;
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;
    Fixture(Fixture&& other) noexcept : path(std::move(other.path)) {
        other.path.clear();
    }
    Fixture& operator=(Fixture&& other) noexcept {
        if (this != &other) {
            cleanup();
            path = std::move(other.path);
            other.path.clear();
        }
        return *this;
    }
    ~Fixture() { cleanup(); }
    void cleanup() noexcept {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    }
};

struct FullTrack {
    Fixture fixture;
    AudioData audio;
    PcmTrack playback;
    AnalysisResult analysis;
};

FullTrack makeFullTrack(double bpm, double offset) {
    test::TrackOptions options;
    options.bpm = bpm;
    options.duration = 16.0;
    options.beatOffset = offset;
    auto synthetic = test::makeClickTrack(options);
    FullTrack track;
    REQUIRE(synthetic.audio.valid());

    // Use a mono canonical WAV so cache and full-decode oracle share precisely
    // the same PCM16 values. Analysis still runs on the complete file.
    track.audio.sampleRate = synthetic.audio.sampleRate;
    track.audio.channels = 1;
    track.audio.samples.resize(synthetic.audio.frameCount());
    for (std::size_t frame = 0; frame < synthetic.audio.frameCount(); ++frame) {
        float mono = 0.0f;
        for (std::uint32_t channel = 0; channel < synthetic.audio.channels; ++channel)
            mono += synthetic.audio.samples[frame * synthetic.audio.channels + channel];
        track.audio.samples[frame] = mono / static_cast<float>(synthetic.audio.channels);
    }
    REQUIRE(test::writeWav16(track.fixture.path, track.audio));
    const auto decoded = WavDecoder{}.decode(track.fixture.path);
    REQUIRE(decoded.ok);
    REQUIRE(decoded.audio.channels == 1);
    track.audio = decoded.audio;
    track.playback = PcmTrack::fromAudio(track.audio, track.audio.sampleRate);

    std::string error;
    const PcmBuffer mono = PcmBuffer::fromAudio(track.audio, &error);
    REQUIRE(mono.valid());
    const AnalysisReport report = Analyzer{}.analyze(mono);
    REQUIRE(report.ok());
    track.analysis = report.result;
    return track;
}

struct ProvenSlice {
    std::uint64_t start = 0;
    WindowRead read;
    PcmCoverageProof proof;
    std::shared_ptr<PcmTrack> compact;
};

ProvenSlice readSlice(const std::filesystem::path& path,
                      const PcmTrack& full,
                      std::uint64_t start,
                      std::size_t frames) {
    auto source = std::make_shared<LocalPrefixSource>(path);
    const auto bytes = std::filesystem::file_size(path);
    REQUIRE(source->publish({bytes, bytes, true}));
    PcmWindowCache cache(frames * sizeof(float));
    cache.bind(source);

    ProvenSlice slice;
    slice.start = start;
    slice.read = cache.read(start, frames);
    REQUIRE(slice.read.status == WindowStatus::Ok);
    REQUIRE(slice.read.owner);
    const std::shared_ptr<const PcmWindow> one[] = {slice.read.owner};
    slice.proof = provePcmCoverage(slice.read.owner->generation(),
                                   {start, frames, 0, 0}, one);
    REQUIRE(slice.proof.status == PcmCoverageStatus::Covered);
    REQUIRE(slice.read.samples.size() == frames);
    REQUIRE(start + frames <= full.frameCount());
    for (std::size_t i = 0; i < frames; ++i) {
        CHECK(slice.read.samples[i] == full.samples[static_cast<std::size_t>(start) + i]);
    }

    slice.compact = std::make_shared<PcmTrack>();
    slice.compact->sampleRate = full.sampleRate;
    slice.compact->channels = full.channels;
    slice.compact->id = full.id;
    slice.compact->samples.assign(slice.read.samples.begin(), slice.read.samples.end());
    CHECK(cache.retainedBytes() == frames * sizeof(float));
    CHECK(cache.peakRetainedBytes() <= cache.budgetBytes());
    return slice;
}

void loadAndStart(MixEngine& engine, const PcmTrack& a, const PcmTrack& b,
                  const MixPlan& plan) {
    REQUIRE(engine.loadDeck(DeckId::A, std::make_shared<PcmTrack>(a), a.id, plan.bpmA));
    REQUIRE(engine.loadDeck(DeckId::B, std::make_shared<PcmTrack>(b), b.id, plan.bpmB));
    REQUIRE(engine.startTransition(plan));
}

std::vector<float> renderTwoBlocks(MixEngine& engine) {
    constexpr std::size_t kFrames = 256;
    std::vector<float> output(kFrames * 2 * 2);
    engine.render(output.data(), kFrames);
    engine.render(output.data() + kFrames * 2, kFrames);
    return output;
}
} // namespace

TEST_CASE(audio.p6k_mix_engine_two_proven_slices_match_full_engine_prefix) {
    auto a = makeFullTrack(120.0, 0.20);
    auto b = makeFullTrack(120.0, 0.35);
    REQUIRE(a.playback.sampleRate == b.playback.sampleRate);
    REQUIRE(a.playback.channels == 1);

    // Whole-file analysis and the existing planner run before any slice is read.
    PlannerConfig config = PlannerConfig::forTransition(TransitionType::Crossfade);
    MixPlanner planner(config);
    PlanRequest request;
    request.type = TransitionType::Crossfade;
    request.requestedDuration = 4.0;
    request.currentPositionA = 4.0;
    const MixPlan plan = planner.plan(a.analysis, b.analysis, request);
    REQUIRE(plan.valid);
    REQUIRE(plan.type == TransitionType::Crossfade);
    REQUIRE(plan.preTransitionSeconds == 0.0);
    REQUIRE(std::abs(plan.tempoRatioAStart - 1.0) < 1e-9);
    REQUIRE(std::abs(plan.tempoRatioAEnd - 1.0) < 1e-9);
    REQUIRE(std::abs(plan.tempoRatioB - 1.0) < 1e-9);
    REQUIRE(plan.tailSendAmount == 0.0f);

    constexpr std::uint64_t kSliceFrames = 8192;
    constexpr std::uint64_t kRenderedFrames = 512;
    const auto rate = static_cast<std::uint64_t>(a.playback.sampleRate);
    const auto cueA = static_cast<std::uint64_t>(std::llround(plan.overallStartA() * rate));
    const auto cueB = static_cast<std::uint64_t>(std::llround(plan.startB * rate));
    const std::uint64_t startA = cueA > 4096 ? cueA - 4096 : 0;
    const std::uint64_t startB = cueB > 4096 ? cueB - 4096 : 0;
    REQUIRE(startA + kSliceFrames <= a.playback.frameCount());
    REQUIRE(startB + kSliceFrames <= b.playback.frameCount());
    REQUIRE(cueA >= startA && cueB >= startB);
    REQUIRE(cueA - startA + kRenderedFrames < kSliceFrames);
    REQUIRE(cueB - startB + kRenderedFrames < kSliceFrames);

    // Two exact worker-proven ranges are the only PCM supplied to the compact
    // engine. The render path is still the real MixEngine with its own WSOLA,
    // EQ, envelope, headroom, and limiter implementation.
    auto sliceA = readSlice(a.fixture.path, a.playback, startA, kSliceFrames);
    auto sliceB = readSlice(b.fixture.path, b.playback, startB, kSliceFrames);
    MixPlan localPlan = plan;
    const double offsetA = static_cast<double>(startA) / rate;
    const double offsetB = static_cast<double>(startB) / rate;
    localPlan.transitionStartA -= offsetA;
    localPlan.transitionEndA -= offsetA;
    if (localPlan.tempoRampStartA >= 0.0) localPlan.tempoRampStartA -= offsetA;
    localPlan.startB -= offsetB;
    localPlan.endB -= offsetB;

    MixEngine fullEngine(rate);
    MixEngine sliceEngine(rate);
    loadAndStart(fullEngine, a.playback, b.playback, plan);
    loadAndStart(sliceEngine, *sliceA.compact, *sliceB.compact, localPlan);
    const auto fullOutput = renderTwoBlocks(fullEngine);
    const auto slicedOutput = renderTwoBlocks(sliceEngine);
    REQUIRE(fullOutput.size() == slicedOutput.size());
    float maxAbsDiff = 0.0f;
    for (std::size_t i = 0; i < fullOutput.size(); ++i) {
        maxAbsDiff = std::max(maxAbsDiff, std::abs(fullOutput[i] - slicedOutput[i]));
    }
    CHECK(maxAbsDiff <= 1e-6f);
    const auto fullState = fullEngine.snapshot();
    const auto sliceState = sliceEngine.snapshot();
    CHECK(fullState.phase == TransitionPhase::Running);
    CHECK(sliceState.phase == TransitionPhase::Running);
    CHECK(fullState.stage == TransitionStage::Mixing);
    CHECK(sliceState.stage == TransitionStage::Mixing);
    CHECK(fullState.crossfadeElapsed > 0.0);
    CHECK(sliceState.crossfadeElapsed > 0.0);
    CHECK(fullState.transitionProgress > 0.0 && fullState.transitionProgress < 1.0);
    CHECK(sliceState.transitionProgress > 0.0 && sliceState.transitionProgress < 1.0);
    CHECK(fullState.outputPeak > 0.0f);

    std::cout << "P6k offline experiment: plan=MixPlanner/Crossfade"
              << " global_analysis=full tracks=2 slices=" << kSliceFrames
              << " frames_each rendered=" << kRenderedFrames
              << " plan_start_A=" << plan.transitionStartA
              << " plan_start_B=" << plan.startB
              << " fade_progress=" << fullState.transitionProgress
              << " max_abs_pcm_diff=" << maxAbsDiff
              << " full_track_required_by_MixEngine_API=1"
              << " no_production_seam=1\n";
}
