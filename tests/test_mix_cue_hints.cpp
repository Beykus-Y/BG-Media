#include "framework.hpp"

#include "bgmedia/mix/MixPlanner.hpp"
#include "bgmedia/mix/MixSession.hpp"

#include <algorithm>
#include <chrono>
#include <thread>
#include <limits>
#include <vector>

namespace {

using bgmedia::AnalysisResult;
using bgmedia::Section;
using bgmedia::SectionKind;
using namespace bgmedia::mix;

struct Fixture {
    AnalysisResult a = makeAnalysis(120.0, 0.0);
    AnalysisResult b = makeAnalysis(60.0, 5.0);
    MixFeatureMap featuresA = makeFeatures(a);
    MixFeatureMap featuresB = makeFeatures(b);
    MixPlanner planner;

    static AnalysisResult makeAnalysis(double duration, double intro) {
        AnalysisResult result;
        result.info.duration = duration;
        result.info.sampleRate = 48000;
        result.info.sourceChannels = 2;
        result.bpm = 120.0;
        Section section;
        section.start = intro;
        section.end = intro + 10.0;
        section.kind = SectionKind::Intro;
        result.sections.push_back(section);
        return result;
    }

    static MixFeatureMap makeFeatures(const AnalysisResult& input) {
        // Synthetic stand-in for the locally measured PCM features. Keep the
        // signal uniform so a source cue cannot receive an incidental bonus.
        MixFeatureMap f;
        f.info.duration = input.info.duration;
        f.info.sampleRate = input.info.sampleRate;
        f.info.sourceChannels = input.info.sourceChannels;
        f.info.fromPcm = true;
        f.audible.audibleEnd = input.info.duration;
        for (double t = 0.0; t < input.info.duration; t += 0.10) {
            MixFeatureFrame frame;
            frame.time = t;
            frame.rms = 0.2f;
            frame.energy = 0.7f;
            frame.momentaryLufs = -18.0f;
            frame.shortTermLufs = -18.0f;
            frame.active = true;
            f.frames.push_back(frame);
        }
        REQUIRE(f.valid());
        return f;
    }

    std::vector<MixCandidate> plans(const PlanRequest& request = {}) const {
        return planner.planCandidates(a, b, &featuresA, &featuresB, request);
    }
};

bool sourceCue(const MixCandidate& candidate) {
    return candidate.rationale.find("source cue; local ranking") != std::string::npos;
}

void expectSamePlans(const std::vector<MixCandidate>& local, const std::vector<MixCandidate>& other) {
    REQUIRE(local.size() == other.size());
    for (std::size_t i = 0; i < local.size(); ++i) {
        CHECK(local[i].transitionStartA == other[i].transitionStartA);
        CHECK(local[i].transitionEndA == other[i].transitionEndA);
        CHECK(local[i].startB == other[i].startB);
        CHECK(local[i].duration == other[i].duration);
        CHECK(local[i].score.totalScore == other[i].score.totalScore);
        CHECK(local[i].rationale == other[i].rationale);
    }
}

} // namespace

TEST_CASE("mix.source_cues_enter_local_ranking_without_skipping_more_audio") {
    const Fixture f;
    const auto local = f.planner.plan(f.a, f.b, &f.featuresA, &f.featuresB, {});
    REQUIRE(local.valid);
    PlanRequest request;
    request.cueHintsA.sourceDuration = f.a.info.duration;
    request.cueHintsA.mixFadeOut = MixCueWindow{local.transitionStartA + 1.2, f.a.info.duration};
    request.cueHintsB.sourceDuration = f.b.info.duration;
    request.cueHintsB.fadeIn = MixCueWindow{1.25, 2.5};
    const auto plans = f.plans(request);
    CHECK(std::any_of(plans.begin(), plans.end(), sourceCue));
    for (const auto& candidate : plans) {
        if (!sourceCue(candidate)) continue;
        CHECK(candidate.startB <= local.startB + 0.02);
        CHECK(candidate.transitionEndA + 0.02 >= local.transitionEndA);
        CHECK(!candidate.score.severeVocalClash);
        CHECK(!candidate.score.prematureDropExit);
    }
}

TEST_CASE("mix.source_cues_fall_back_on_malformed_or_mismatched_asset") {
    Fixture f;
    const auto local = f.plans();
    REQUIRE(!local.empty());
    PlanRequest request;
    request.cueHintsA.sourceDuration = f.a.info.duration;
    request.cueHintsA.mixFadeOut =
        MixCueWindow{std::numeric_limits<double>::quiet_NaN(), f.a.info.duration};
    request.cueHintsA.fadeOut = MixCueWindow{110.0, 109.0};
    request.cueHintsB.sourceDuration = 30.0;  // A different audio asset.
    request.cueHintsB.mixFadeIn = MixCueWindow{1.25, 2.5};
    expectSamePlans(local, f.plans(request));

    request.cueHintsB.sourceDuration = f.b.info.duration;
    request.cueHintsB.mixFadeIn = MixCueWindow{1.25, 20.0};
    expectSamePlans(local, f.plans(request));

    request.cueHintsB.mixFadeIn = MixCueWindow{1.25, 2.5};
    f.featuresB.info.fromPcm = false;
    expectSamePlans(f.plans(), f.plans(request));
}

TEST_CASE("mix.source_cues_leave_explicit_and_live_control_unchanged") {
    const Fixture f;
    PlanRequest local;
    PlanRequest hinted;
    hinted.cueHintsB.sourceDuration = f.b.info.duration;
    hinted.cueHintsB.mixFadeIn = MixCueWindow{1.25, 2.5};

    local.requestedDuration = hinted.requestedDuration = 7.0;
    expectSamePlans(f.plans(local), f.plans(hinted));

    local.requestedDuration = hinted.requestedDuration = 0.0;
    local.currentPositionA = hinted.currentPositionA = 70.0;
    expectSamePlans(f.plans(local), f.plans(hinted));

    local.currentPositionA = hinted.currentPositionA = -1.0;
    local.type = hinted.type = TransitionType::DirectCut;
    expectSamePlans(f.plans(local), f.plans(hinted));
}

TEST_CASE("mix.source_cues_win_local_ranking_and_reach_scheduled_playback") {
    Fixture f;
    f.b.sections = Fixture::makeAnalysis(f.b.info.duration, 9.0).sections;
    for (auto& frame : f.featuresB.frames) {
        if (frame.time >= 9.5) {
            frame.energy = 0.0f;
            frame.active = false;
        }
    }

    auto run = [&](bool withHint) {
        constexpr std::uint32_t rate = 8000;
        MixEngine engine(rate);
        MixSession session(engine, [&](const std::filesystem::path& path, PreparedMixTrack& out,
                                       std::string&, auto) {
            const bool incoming = path.filename() == "incoming.wav";
            const auto& analysis = incoming ? f.b : f.a;
            auto pcm = std::make_shared<PcmTrack>();
            pcm->sampleRate = rate;
            pcm->channels = 2;
            pcm->samples.assign(static_cast<std::size_t>(analysis.info.duration * rate * 2), 0.1f);
            out.audio = std::move(pcm);
            out.analysis = std::make_shared<AnalysisResult>(analysis);
            out.features = std::make_shared<MixFeatureMap>(incoming ? f.featuresB : f.featuresA);
            return true;
        });
        MixCueHints hints;
        if (withHint) {
            hints.sourceDuration = f.b.info.duration;
            hints.mixFadeIn = MixCueWindow{1.25, 2.5};
        }
        session.addTrack("outgoing.wav");
        session.addTrack("incoming.wav", hints);
        std::vector<float> audio(160);
        const auto pump = [&] {
            session.update();
            engine.render(audio.data(), 80);
        };
        for (int i = 0; i < 500 && !session.snapshot().preview.valid; ++i) {
            pump();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        session.play();
        pump();
        const auto planned = session.snapshot().preview;
        REQUIRE(planned.valid);
        CHECK(sourceCue(planned.alternatives.front()) == withHint);
        REQUIRE(session.seekDeck(DeckId::A, planned.overallStartA()));
        for (int i = 0; i < 10 && !session.snapshot().hasExecutedPlan; ++i) pump();
        const auto snap = session.snapshot();
        REQUIRE(snap.hasExecutedPlan);
        CHECK(snap.engine.phase == TransitionPhase::Running);
        CHECK_NEAR(snap.executed.startB, planned.startB, 1e-4);
        CHECK_NEAR(snap.executed.transitionStartA, planned.transitionStartA, 1e-4);
        CHECK_NEAR(snap.executed.duration, planned.duration, 1e-4);
        return snap.executed.startB;
    };

    CHECK_NEAR(run(false), 9.0, 1e-3);
    CHECK_NEAR(run(true), 1.25, 1e-3);
}
