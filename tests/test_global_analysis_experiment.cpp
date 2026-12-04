#include "framework.hpp"
#include "bgmedia/analysis/Analyzer.hpp"
#include "bgmedia/mix/MixPlanner.hpp"
#include "support/SyntheticSignals.hpp"

#include <algorithm>
#include <cstdio>
#include <string_view>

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
    CHECK(pa.type != pb.type);
    if (std::string_view(name) == "late silence") {
        CHECK(a.silences.size() > b.silences.size());
        CHECK(a.activeRatio < b.activeRatio - 0.2);
    } else {
        CHECK(std::abs(a.bpm - b.bpm) > 5.0);
        CHECK(a.tempoSegments.size() > b.tempoSegments.size());
    }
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

#include "bgmedia/audio/experimental/GlobalAnalysisGate.hpp"
#include "bgmedia/audio/WavDecoder.hpp"
#include <chrono>
#include <filesystem>

TEST_CASE(analysis.global_gate_requires_final_and_preserves_generation) {
    using namespace bgmedia::experimental;
    const auto path = std::filesystem::temp_directory_path() /
        ("bgmedia-gate-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".wav");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(path, ec); }
    } cleanup{path};
    auto track = test::makeTempoChangeTrack(120, 92, 12, 24);
    REQUIRE(test::writeWav16(path, track.audio));
    auto source = std::make_shared<LocalPrefixSource>(path);
    const auto bytes = std::filesystem::file_size(path);
    REQUIRE(source->publish({bytes / 2, bytes, false}));
    GlobalAnalysisGate gate(source, 7);
    auto partial = gate.analyzeFinal(64 * 1024 * 1024);
    CHECK(partial.status == GlobalAnalysisStatus::AwaitFinalSource && !partial.analysis);
    REQUIRE(source->publish({bytes, bytes, false}));
    CHECK(gate.analyzeFinal(64 * 1024 * 1024).status == GlobalAnalysisStatus::AwaitFinalSource);
    REQUIRE(source->publish({bytes, bytes, true}));
    CHECK(gate.analyzeFinal(1).status == GlobalAnalysisStatus::FullPathRequired);
    std::stop_source stop;
    stop.request_stop();
    CHECK(gate.analyzeFinal(64 * 1024 * 1024, Analyzer{}, stop.get_token()).status ==
          GlobalAnalysisStatus::Cancelled);
    auto ready = gate.analyzeFinal(64 * 1024 * 1024);
    REQUIRE(ready.status == GlobalAnalysisStatus::Ready && ready.analysis);
    CHECK(ready.generation == 7);
    auto decoded = WavDecoder{}.decode(path);
    REQUIRE(decoded.ok);
    auto full = analyze(decoded.audio);
    CHECK(ready.analysis->info.contentHash == full.info.contentHash);
    CHECK(ready.analysis->info.configHash == full.info.configHash);
    CHECK(ready.analysis->info.duration == full.info.duration);
    CHECK(ready.analysis->bpm == full.bpm);
    CHECK(ready.analysis->beats.size() == full.beats.size());
    for (std::size_t i = 0; i < full.beats.size(); ++i)
        CHECK(ready.analysis->beats[i].time == full.beats[i].time);
    mix::MixPlanner planner;
    const auto expected = planner.plan(full, full, {});
    const auto actual = planner.plan(*ready.analysis, full, {});
    CHECK(expected.valid && actual.valid);
    CHECK(expected.type == actual.type);
    CHECK(expected.transitionStartA == actual.transitionStartA);
    CHECK(expected.transitionEndA == actual.transitionEndA);
    CHECK(expected.startB == actual.startB);
    CHECK(expected.phaseP95Ms == actual.phaseP95Ms);
    auto replacement = std::make_shared<LocalPrefixSource>(path);
    REQUIRE(replacement->publish({44, bytes, false}));
    GlobalAnalysisGate next(replacement, 8);
    auto waiting = next.analyzeFinal(64 * 1024 * 1024);
    CHECK(waiting.generation == 8 && !waiting.analysis);
    CHECK(waiting.status == GlobalAnalysisStatus::AwaitFinalSource);
    REQUIRE(replacement->publish({44, bytes, true}));
    CHECK(next.analyzeFinal(64 * 1024 * 1024).status == GlobalAnalysisStatus::Error);
}
