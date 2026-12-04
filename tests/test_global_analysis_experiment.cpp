#include "framework.hpp"
#include "bgmedia/analysis/Analyzer.hpp"
#include "bgmedia/mix/MixPlanner.hpp"
#include "support/SyntheticSignals.hpp"

#include <algorithm>
#include <cstdio>

namespace {
using namespace bgmedia;

AnalysisResult analyze(const AudioData& audio) {
    auto report = Analyzer{}.analyze(PcmBuffer::fromAudio(audio));
    REQUIRE(report.ok());
    return std::move(report.result);
}

AudioData prefix(const AudioData& audio, double seconds) {
    AudioData result = audio;
    result.samples.resize(static_cast<std::size_t>(seconds * audio.sampleRate) * audio.channels);
    return result;
}

void compare(const char* name, const AudioData& full, const AudioData& partial,
             const AnalysisResult& incoming) {
    auto a = analyze(full);
    auto b = analyze(partial);
    mix::MixPlanner planner;
    mix::PlanRequest request;
    auto pa = planner.plan(a, incoming, request);
    auto pb = planner.plan(b, incoming, request);
    REQUIRE(pa.valid && pb.valid);
    CHECK(a.info.contentHash != b.info.contentHash);
    CHECK(a.info.duration > b.info.duration);
    CHECK(a.beats.size() != b.beats.size());
    CHECK(std::abs(pa.transitionStartA - pb.transitionStartA) > 0.1);
    std::printf("%s full/prefix: duration %.3f/%.3f bpm %.3f/%.3f segments %zu/%zu "
                "silences %zu/%zu active %.4f/%.4f beats %zu/%zu onsets %zu/%zu "
                "plan %d/%d A %.3f..%.3f/%.3f..%.3f B %.3f/%.3f phase95 %.3f/%.3f\n",
        name, a.info.duration, b.info.duration, a.bpm, b.bpm,
        a.tempoSegments.size(), b.tempoSegments.size(), a.silences.size(), b.silences.size(),
        a.activeRatio, b.activeRatio, a.beats.size(), b.beats.size(), a.onsets.size(), b.onsets.size(),
        static_cast<int>(pa.type), static_cast<int>(pb.type), pa.transitionStartA,
        pa.transitionEndA, pb.transitionStartA, pb.transitionEndA, pa.startB, pb.startB,
        pa.phaseP95Ms, pb.phaseP95Ms);
}
}

TEST_CASE(analysis.global_prefix_is_not_full_analysis) {
    test::TrackOptions intro;
    intro.bpm = 120;
    intro.duration = 24;
    const auto incoming = analyze(test::makeClickTrack(intro).audio);
    auto tempo = test::makeTempoChangeTrack(120, 92, 12, 32).audio;
    compare("late tempo", tempo, prefix(tempo, 10), incoming);

    intro.duration = 32;
    intro.silenceStart = 16;
    intro.silenceEnd = 27;
    auto silence = test::makeClickTrack(intro).audio;
    compare("late silence", silence, prefix(silence, 10), incoming);

    intro.duration = 12;
    intro.silenceStart = intro.silenceEnd = -1;
    auto pattern = test::makeClickTrack(intro).audio;
    auto tail = test::makeSyncopatedBassTrack(100, 20).audio;
    REQUIRE(pattern.sampleRate == tail.sampleRate && pattern.channels == tail.channels);
    pattern.samples.insert(pattern.samples.end(), tail.samples.begin(), tail.samples.end());
    compare("late syncopation", pattern, prefix(pattern, 10), incoming);
}
