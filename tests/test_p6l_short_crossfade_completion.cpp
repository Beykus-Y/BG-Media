#include "framework.hpp"

#include "bgmedia/audio/WavDecoder.hpp"
#include "bgmedia/audio/experimental/PcmCoverage.hpp"
#include "bgmedia/audio/experimental/PcmWindowCache.hpp"
#include "bgmedia/mix/MixEngine.hpp"
#include "support/SyntheticSignals.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace {
using namespace bgmedia;
using namespace bgmedia::experimental;
using namespace bgmedia::mix;

constexpr std::uint32_t kRate = 48000;
constexpr std::size_t kFullFrames = kRate;
constexpr std::size_t kFadeFrames = kRate / 8;
constexpr std::size_t kAfterFrames = 16;
constexpr std::size_t kBlockFrames = 125;
// One frame for linear interpolation, another to avoid the engine's EOF
// de-click on a block ending exactly at the last playable source frame.
constexpr std::size_t kGuardFrames = 2;
constexpr std::size_t kWindowFrames = kFadeFrames + kAfterFrames + kGuardFrames;

struct Fixture {
    std::filesystem::path path;
    explicit Fixture(unsigned seed)
        : path(std::filesystem::temp_directory_path() /
              ("bgmedia-p6l-" + std::to_string(
                  std::chrono::steady_clock::now().time_since_epoch().count()) +
               "-" + std::to_string(seed) + ".wav")) {
        AudioData input;
        input.sampleRate = kRate;
        input.channels = 1;
        input.samples.resize(kFullFrames);
        for (std::size_t frame = 0; frame < kFullFrames; ++frame) {
            const int code = static_cast<int>((frame * (31 + seed) + seed * 103) %
                                              16001) - 8000;
            input.samples[frame] = static_cast<float>(code) / 32768.0f;
        }
        REQUIRE(test::writeWav16(path, input));
    }
    ~Fixture() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

struct DeckInputs {
    std::shared_ptr<PcmTrack> full;
    std::shared_ptr<PcmTrack> bounded;
};

DeckInputs prepare(const Fixture& fixture, std::uint64_t cue,
                   std::uint64_t trackId) {
    auto decoded = WavDecoder{}.decode(fixture.path);
    REQUIRE(decoded.ok);
    REQUIRE(decoded.audio.channels == 1 && decoded.audio.sampleRate == kRate);
    auto full = std::make_shared<PcmTrack>(PcmTrack::fromAudio(decoded.audio, kRate));
    REQUIRE(full->frameCount() == kFullFrames);
    REQUIRE(cue > 0 && cue + kWindowFrames < full->frameCount());

    auto source = std::make_shared<LocalPrefixSource>(fixture.path);
    const auto totalBytes = std::filesystem::file_size(fixture.path);
    // writeWav16 emits mono PCM16 RIFF with a 44-byte data offset.
    const std::uint64_t prefixBytes = 44 + (cue + kWindowFrames) * 2;
    REQUIRE(prefixBytes < totalBytes);
    REQUIRE(source->publish({prefixBytes, totalBytes, false}));
    REQUIRE(!source->extent().final);

    const PcmCoverageRequest required{cue, kFadeFrames + kAfterFrames, 0,
                                      kGuardFrames};
    {
        PcmWindowCache shortCache((kFadeFrames - 1) * sizeof(float));
        shortCache.bind(source);
        const auto shortRead = shortCache.read(cue, kFadeFrames - 1);
        REQUIRE(shortRead.status == WindowStatus::Ok && shortRead.owner);
        const std::shared_ptr<const PcmWindow> windows[] = {shortRead.owner};
        const auto proof = provePcmCoverage(shortRead.owner->generation(),
                                           required, windows);
        // Missing the last fade frame itself, not just post-fade guard data.
        REQUIRE(proof.status == PcmCoverageStatus::Gap);
        REQUIRE(proof.windows.empty());
    }

    PcmWindowCache cache(kWindowFrames * sizeof(float));
    cache.bind(source);
    const auto read = cache.read(cue, kWindowFrames);
    REQUIRE(read.status == WindowStatus::Ok && read.owner);
    REQUIRE(read.owner->startFrame() == cue);
    REQUIRE(read.owner->frameCount() == kWindowFrames);
    const std::shared_ptr<const PcmWindow> windows[] = {read.owner};
    const auto proof = provePcmCoverage(read.owner->generation(), required, windows);
    REQUIRE(proof.status == PcmCoverageStatus::Covered);
    REQUIRE(proof.required.begin == cue);
    REQUIRE(proof.required.end == cue + kWindowFrames);
    REQUIRE(read.samples.size() == kWindowFrames);
    REQUIRE(std::equal(read.samples.begin(), read.samples.end(),
                       full->samples.begin() + static_cast<std::ptrdiff_t>(cue)));
    CHECK(cache.retainedBytes() == kWindowFrames * sizeof(float));
    CHECK(cache.peakRetainedBytes() <= cache.budgetBytes());

    auto bounded = std::make_shared<PcmTrack>();
    bounded->sampleRate = kRate;
    bounded->channels = 1;
    bounded->id = trackId;
    bounded->samples.assign(read.samples.begin(), read.samples.end());
    REQUIRE(bounded->frameCount() == kWindowFrames);
    full->id = trackId;
    return {full, bounded};
}

void start(MixEngine& engine, const std::shared_ptr<PcmTrack>& a,
           const std::shared_ptr<PcmTrack>& b, const MixPlan& plan) {
    // Explicit no-pitch, unity-rate route. Not evidence about default WSOLA.
    engine.setTimeStretch(std::make_shared<LinearResampleStretcher>());
    REQUIRE(engine.loadDeck(DeckId::A, a, a->id, 120.0));
    REQUIRE(engine.loadDeck(DeckId::B, b, b->id, 120.0));
    REQUIRE(engine.startTransition(plan));
}
} // namespace

TEST_CASE(audio.p6l_short_unity_crossfade_completes_with_proven_bounded_pcm) {
    // Exactly representable cue seconds and duration; integer input positions.
    constexpr std::uint64_t cueA = kRate / 4;
    constexpr std::uint64_t cueB = kRate / 8;
    const Fixture fixtureA(7);
    const Fixture fixtureB(19);
    const auto a = prepare(fixtureA, cueA, 101);
    const auto b = prepare(fixtureB, cueB, 202);

    MixPlan fullPlan;
    fullPlan.valid = true;
    fullPlan.type = TransitionType::Crossfade;
    fullPlan.pitchLock = false;
    fullPlan.duration = 0.125;
    fullPlan.transitionStartA = 0.25;
    fullPlan.transitionEndA = fullPlan.transitionStartA + fullPlan.duration;
    fullPlan.startB = 0.125;
    fullPlan.endB = fullPlan.startB + fullPlan.duration;
    MixPlan localPlan = fullPlan;
    localPlan.transitionStartA = 0.0;
    localPlan.transitionEndA = localPlan.duration;
    localPlan.startB = 0.0;
    localPlan.endB = localPlan.duration;

    MixEngine oracle(kRate);
    MixEngine bounded(kRate);
    start(oracle, a.full, b.full, fullPlan);
    start(bounded, a.bounded, b.bounded, localPlan);
    std::array<float, kBlockFrames * 2> expected{};
    std::array<float, kBlockFrames * 2> actual{};
    float worst = 0.0f;
    const auto compare = [&](std::size_t frames) {
        REQUIRE(frames <= kBlockFrames);
        oracle.render(expected.data(), frames);
        bounded.render(actual.data(), frames);
        for (std::size_t i = 0; i < frames * 2; ++i) {
            REQUIRE(std::isfinite(expected[i]) && std::isfinite(actual[i]));
            worst = std::max(worst, std::abs(expected[i] - actual[i]));
        }
    };
    for (std::size_t cursor = 0; cursor < kFadeFrames - 1;) {
        const auto frames = std::min(kBlockFrames, kFadeFrames - 1 - cursor);
        compare(frames);
        cursor += frames;
        CHECK(oracle.snapshot().phase == TransitionPhase::Running);
        CHECK(bounded.snapshot().phase == TransitionPhase::Running);
        CHECK(oracle.completedTransitions() == 0);
        CHECK(bounded.completedTransitions() == 0);
    }
    CHECK(oracle.snapshot().outputFrames == kFadeFrames - 1);
    CHECK(bounded.snapshot().outputFrames == kFadeFrames - 1);
    CHECK(oracle.snapshot().outputPeak > 0.0f);

    compare(1);
    for (const MixEngine* engine : {&oracle, &bounded}) {
        const auto state = engine->snapshot();
        CHECK(state.outputFrames == kFadeFrames);
        CHECK(state.completedTransitions == 1);
        CHECK(state.phase == TransitionPhase::Idle);
        CHECK(state.master == DeckId::B);
        CHECK(!engine->hasPendingTransition());
    }
    compare(kAfterFrames);
    CHECK(oracle.snapshot().outputPeak > 0.0f);
    CHECK(bounded.snapshot().outputPeak > 0.0f);
    CHECK(oracle.completedTransitions() == 1 && bounded.completedTransitions() == 1);
    CHECK(worst <= 1e-6f);
}
