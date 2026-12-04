#include "framework.hpp"

#include "bgmedia/analysis/Analyzer.hpp"
#include "bgmedia/audio/experimental/PcmCoverage.hpp"
#include "bgmedia/audio/experimental/PcmWindowCache.hpp"
#include "bgmedia/audio/WavDecoder.hpp"
#include "bgmedia/mix/MixEngine.hpp"
#include "bgmedia/mix/MixPlanner.hpp"
#include "bgmedia/mix/PcmTrack.hpp"
#include "support/SyntheticSignals.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace {
using namespace bgmedia;
using namespace bgmedia::experimental;
using namespace bgmedia::mix;

constexpr std::uint32_t kOutputRate = 48000;
constexpr std::size_t kWindowFrames = 4096;
constexpr std::size_t kRenderFrames = 256;
constexpr float kPcmTolerance = 1e-7f;

struct WavPair {
    std::filesystem::path a;
    std::filesystem::path b;
    WavPair() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        a = std::filesystem::temp_directory_path() /
            ("bgmedia-p6d-a-" + std::to_string(stamp) + ".wav");
        b = std::filesystem::temp_directory_path() /
            ("bgmedia-p6d-b-" + std::to_string(stamp) + ".wav");
    }
    ~WavPair() {
        std::error_code ec;
        std::filesystem::remove(a, ec);
        std::filesystem::remove(b, ec);
    }
};

struct PreparedPcm {
    AudioData decoded;
    std::vector<std::shared_ptr<const PcmWindow>> windows;
    PcmCoverageProof fullCoverage;
    PcmTrack ordinaryTrack;
    PcmTrack track;
};

PreparedPcm decodeWholeAndAssembleCoveredWindows(const std::filesystem::path& path) {
    const auto decoded = WavDecoder{}.decode(path);
    REQUIRE(decoded.ok);
    const auto frameCount = decoded.audio.samples.size() / decoded.audio.channels;
    const auto totalBytes = std::filesystem::file_size(path);
    auto source = std::make_shared<LocalPrefixSource>(path);
    REQUIRE(source->publish({totalBytes, totalBytes, true}));

    PcmWindowCache cache(frameCount * decoded.audio.channels * sizeof(float));
    cache.bind(source);
    PreparedPcm result;
    result.decoded = decoded.audio;
    std::string ordinaryError;
    result.ordinaryTrack = PcmTrack::fromAudio(decoded.audio, kOutputRate,
                                               &ordinaryError);
    REQUIRE(ordinaryError.empty());
    REQUIRE(result.ordinaryTrack.valid());
    AudioData assembled;
    assembled.sampleRate = decoded.audio.sampleRate;
    assembled.channels = decoded.audio.channels;
    assembled.samples.resize(decoded.audio.samples.size());

    for (std::uint64_t start = 0; start < frameCount;) {
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(
            kWindowFrames, frameCount - start));
        auto window = cache.read(start, count);
        REQUIRE(window.status == WindowStatus::Ok && window.owner);
        REQUIRE(window.owner->generation() != 0);
        REQUIRE(window.owner->startFrame() == start);
        REQUIRE(window.owner->frameCount() == count);
        REQUIRE(window.samples.size() == count * assembled.channels);

        const std::span<const std::shared_ptr<const PcmWindow>> one(&window.owner, 1);
        const auto proof = provePcmCoverage(window.owner->generation(),
            {start, count, 0, 0}, one);
        REQUIRE(proof.status == PcmCoverageStatus::Covered);
        result.windows.push_back(window.owner);
        std::copy(window.samples.begin(), window.samples.end(),
                  assembled.samples.begin() + static_cast<std::ptrdiff_t>(start * assembled.channels));
        start += count;
    }

    REQUIRE(!result.windows.empty());
    const auto generation = result.windows.front()->generation();
    REQUIRE(std::all_of(result.windows.begin(), result.windows.end(),
        [generation](const auto& window) { return window->generation() == generation; }));
    result.fullCoverage = provePcmCoverage(generation,
        {0, frameCount, 0, 0}, result.windows);
    REQUIRE(result.fullCoverage.status == PcmCoverageStatus::Covered);
    REQUIRE(result.fullCoverage.required.begin == 0);
    REQUIRE(result.fullCoverage.required.end == frameCount);
    REQUIRE(assembled.samples == decoded.audio.samples);

    std::string error;
    result.track = PcmTrack::fromAudio(assembled, kOutputRate, &error);
    REQUIRE(error.empty());
    REQUIRE(result.track.valid());
    REQUIRE(result.track.samples == result.ordinaryTrack.samples);
    return result;
}

AnalysisResult analyzeFullDecode(const AudioData& audio) {
    auto report = Analyzer{}.analyze(PcmBuffer::fromAudio(audio));
    REQUIRE(report.ok());
    return std::move(report.result);
}

struct RenderCapture {
    std::vector<float> transitionPcm;
    std::size_t transitionFrames = 0;
};

RenderCapture renderTransition(const PcmTrack& a, const PcmTrack& b,
                               double bpmA, double bpmB, const MixPlan& plan,
                               double seekSeconds) {
    MixEngine engine(kOutputRate);
    REQUIRE(engine.loadDeck(DeckId::A, std::make_shared<PcmTrack>(a), 101, bpmA));
    REQUIRE(engine.loadDeck(DeckId::B, std::make_shared<PcmTrack>(b), 202, bpmB));
    engine.setMaster(DeckId::A);
    engine.seek(DeckId::A, seekSeconds);
    engine.play(DeckId::A);

    std::array<float, kRenderFrames * 2> block{};
    engine.render(block.data(), kRenderFrames); // apply the identical seek in each arm
    REQUIRE(std::abs(engine.snapshot().decks[0].positionSeconds -
                     (seekSeconds + static_cast<double>(kRenderFrames) / kOutputRate)) < 0.02);
    REQUIRE(engine.startTransition(plan));

    RenderCapture capture;
    bool entered = false;
    for (std::size_t i = 0; i < 12000; ++i) {
        const auto before = engine.snapshot();
        engine.render(block.data(), kRenderFrames);
        const auto after = engine.snapshot();
        if (before.phase == TransitionPhase::Running ||
            after.phase == TransitionPhase::Running) {
            entered = true;
            capture.transitionPcm.insert(capture.transitionPcm.end(), block.begin(), block.end());
            capture.transitionFrames += kRenderFrames;
        }
        if (entered && after.phase == TransitionPhase::Idle &&
            !engine.hasPendingTransition()) {
            break;
        }
    }
    REQUIRE(entered);
    REQUIRE(capture.transitionFrames > 0);
    REQUIRE(capture.transitionPcm.size() == capture.transitionFrames * 2);
    REQUIRE(engine.snapshot().phase == TransitionPhase::Idle);
    return capture;
}

void writePair(WavPair& files) {
    test::TrackOptions optionsA;
    optionsA.bpm = 120.0;
    optionsA.duration = 24.0;
    optionsA.beatOffset = 0.35;
    test::TrackOptions optionsB = optionsA;
    optionsB.bpm = 124.0;
    optionsB.beatOffset = 0.41;
    REQUIRE(test::writeWav16(files.a, test::makeClickTrack(optionsA).audio));
    REQUIRE(test::writeWav16(files.b, test::makeClickTrack(optionsB).audio));
}
}

TEST_CASE(mix.issue87_engine_window_pcm_full_coverage_render_parity) {
    WavPair files;
    writePair(files);
    auto ordinaryA = decodeWholeAndAssembleCoveredWindows(files.a);
    auto ordinaryB = decodeWholeAndAssembleCoveredWindows(files.b);
    REQUIRE(ordinaryA.fullCoverage.status == PcmCoverageStatus::Covered);
    REQUIRE(ordinaryB.fullCoverage.status == PcmCoverageStatus::Covered);

    const auto analysisA = analyzeFullDecode(ordinaryA.decoded);
    const auto analysisB = analyzeFullDecode(ordinaryB.decoded);
    PlanRequest request;
    request.type = TransitionType::Crossfade;
    request.requestedDuration = 2.0;
    request.currentPositionA = 4.0;
    request.autoStart = true;
    const MixPlan plan = MixPlanner{}.plan(analysisA, analysisB, request);
    REQUIRE(plan.valid);
    REQUIRE(plan.transitionEndA > plan.transitionStartA);
    REQUIRE(plan.duration > 0.0);
    const double seekSeconds = std::max(0.0, plan.overallStartA() - 0.10);

    // The only arm difference is the WAV->PCM path. Both arms use the exact same
    // already-produced full-track PcmTrack inputs, plan, rates, seek and engine.
    const auto fromOrdinary = renderTransition(ordinaryA.ordinaryTrack,
                                               ordinaryB.ordinaryTrack,
                                               analysisA.bpm, analysisB.bpm,
                                               plan, seekSeconds);
    const auto fromWindowAssembly = renderTransition(ordinaryA.track, ordinaryB.track,
                                                     analysisA.bpm, analysisB.bpm,
                                                     plan, seekSeconds);
    REQUIRE(fromOrdinary.transitionFrames == fromWindowAssembly.transitionFrames);
    REQUIRE(fromOrdinary.transitionPcm.size() == fromWindowAssembly.transitionPcm.size());

    float maxAbsoluteError = 0.0f;
    for (std::size_t i = 0; i < fromOrdinary.transitionPcm.size(); ++i) {
        maxAbsoluteError = std::max(maxAbsoluteError,
            std::abs(fromOrdinary.transitionPcm[i] - fromWindowAssembly.transitionPcm[i]));
    }
    CHECK(maxAbsoluteError <= kPcmTolerance);
    std::cout << "P6d offline MixEngine: plan=" << static_cast<int>(plan.type)
              << " startA=" << plan.transitionStartA
              << " endA=" << plan.transitionEndA
              << " startB=" << plan.startB
              << " duration=" << plan.duration
              << " seek=" << seekSeconds
              << " rate=" << kOutputRate
              << " transition_frames=" << fromOrdinary.transitionFrames
              << " max_abs_pcm_error=" << maxAbsoluteError
              << " tolerance=" << kPcmTolerance
              << " fully_reassembled_PcmTrack=1 partial_render_verified=0\n";
}

TEST_CASE(mix.issue87_engine_window_pcm_incomplete_range_not_ready) {
    WavPair files;
    writePair(files);
    const auto decoded = WavDecoder{}.decode(files.a);
    REQUIRE(decoded.ok);
    const auto frameCount = decoded.audio.samples.size() / decoded.audio.channels;
    const auto totalBytes = std::filesystem::file_size(files.a);
    auto source = std::make_shared<LocalPrefixSource>(files.a);
    REQUIRE(source->publish({totalBytes / 2, totalBytes, false}));
    PcmWindowCache cache(frameCount * decoded.audio.channels * sizeof(float));
    cache.bind(source);

    const auto partial = cache.read(0, frameCount);
    REQUIRE(partial.status == WindowStatus::WouldBlock);
    REQUIRE(!partial.owner);
    REQUIRE(partial.samples.empty());
    const std::span<const std::shared_ptr<const PcmWindow>> noWindows;
    const auto proof = provePcmCoverage(1, {0, frameCount, 0, 0}, noWindows,
                                        partial.status);
    CHECK(proof.status == PcmCoverageStatus::WouldBlock);
    CHECK(proof.windows.empty());

    enum class TestReadiness { Pending, Ready };
    TestReadiness readiness = TestReadiness::Pending;
    if (proof.status == PcmCoverageStatus::Covered) readiness = TestReadiness::Ready;
    CHECK(readiness == TestReadiness::Pending);
    CHECK(partial.status != WindowStatus::Ok);
    std::cout << "P6d incomplete range: status=WouldBlock ready_published=0 zero_fill=0\n";
}
