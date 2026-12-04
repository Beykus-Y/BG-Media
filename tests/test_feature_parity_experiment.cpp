#include "framework.hpp"

#include "bgmedia/analysis/Analyzer.hpp"
#include "bgmedia/audio/experimental/PcmWindowCache.hpp"
#include "bgmedia/audio/WavDecoder.hpp"
#include "bgmedia/mix/MixFeatureMap.hpp"
#include "bgmedia/mix/MixPlanner.hpp"
#include "support/SyntheticSignals.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <memory>
#include <string>

namespace {
using namespace bgmedia;
using namespace bgmedia::experimental;
using namespace bgmedia::mix;

constexpr std::uint32_t kRate = 44100;
constexpr double kDuration = 12.0;

struct WavFile {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("bgmedia-feature-parity-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".wav");
    ~WavFile() { std::error_code ec; std::filesystem::remove(path, ec); }
};

AudioData makeTrack(double root, double third, double fifth,
                    double vocalStart, double vocalEnd) {
    test::TrackOptions options;
    options.bpm = 120.0;
    options.duration = kDuration;
    options.beatOffset = 0.35;
    const AudioData rhythm = test::makeClickTrack(options).audio;
    REQUIRE(rhythm.sampleRate == kRate && rhythm.channels > 0);
    const std::size_t frames = rhythm.samples.size() / rhythm.channels;

    AudioData audio;
    audio.sampleRate = rhythm.sampleRate;
    audio.channels = 2;
    audio.samples.resize(frames * audio.channels);
    double voicePhase = 0.0;
    constexpr double pi = 3.14159265358979323846;
    for (std::size_t i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / kRate;
        double backing = 0.0;
        for (std::uint32_t ch = 0; ch < rhythm.channels; ++ch)
            backing += rhythm.samples[i * rhythm.channels + ch];
        backing /= rhythm.channels;

        const double chord =
            0.16 * std::sin(2.0 * pi * root * t) +
            0.12 * std::sin(2.0 * pi * third * t) +
            0.11 * std::sin(2.0 * pi * fifth * t) +
            0.04 * std::sin(4.0 * pi * root * t);
        double voice = 0.0;
        if (t >= vocalStart && t < vocalEnd) {
            const double vibrato = 1.0 + 0.008 * std::sin(2.0 * pi * 5.5 * t);
            voicePhase += 2.0 * pi * 220.0 * vibrato / kRate;
            voice = 0.25 * std::sin(voicePhase) + 0.34 * std::sin(2.0 * voicePhase) +
                    0.42 * std::sin(3.0 * voicePhase) + 0.28 * std::sin(4.0 * voicePhase) +
                    0.18 * std::sin(5.0 * voicePhase) + 0.12 * std::sin(6.0 * voicePhase);
        }
        const float mono = static_cast<float>(std::clamp(0.30 * backing + chord +
                                                         0.28 * voice, -0.92, 0.92));
        // Slightly different channel weighting exercises the real interleaved
        // stereo extraction path while keeping a centered, mono-compatible mix.
        audio.samples[i * 2] = mono;
        audio.samples[i * 2 + 1] = static_cast<float>(0.94 * mono +
            0.025 * std::sin(2.0 * pi * third * t));
    }
    return audio;
}

struct Prepared {
    AudioData decoded;
    PcmTrack track;
    AnalysisResult analysis;
    MixFeatureMap features;
};

Prepared prepareFromAudio(AudioData audio) {
    Prepared prepared;
    prepared.decoded = std::move(audio);
    std::string error;
    prepared.track = PcmTrack::fromAudio(prepared.decoded, kRate, &error);
    REQUIRE(prepared.track.valid());
    auto report = Analyzer{}.analyze(PcmBuffer::fromAudio(prepared.decoded));
    REQUIRE(report.ok());
    prepared.analysis = std::move(report.result);
    prepared.features = MixFeatureExtractor{}.extractFromTrack(prepared.track,
                                                                prepared.analysis);
    REQUIRE(prepared.features.valid());
    return prepared;
}

Prepared prepareOrdinary(const WavFile& file) {
    const DecodeResult decoded = WavDecoder{}.decode(file.path);
    REQUIRE(decoded.ok);
    return prepareFromAudio(decoded.audio);
}

Prepared preparePositionally(const WavFile& file) {
    auto source = std::make_shared<LocalPrefixSource>(file.path);
    const auto bytes = std::filesystem::file_size(file.path);
    REQUIRE(source->publish({bytes, bytes, true}));

    const std::uint64_t frames = kRate * static_cast<std::uint64_t>(kDuration);
    constexpr std::size_t windowFrames = 16384;
    const std::size_t channels = 2;
    PcmWindowCache cache(static_cast<std::size_t>(frames) * channels * sizeof(float));
    cache.bind(source);
    AudioData audio;
    audio.sampleRate = kRate;
    audio.channels = static_cast<std::uint32_t>(channels);
    audio.samples.resize(static_cast<std::size_t>(frames) * channels);

    std::uint64_t next = 0;
    std::uint64_t generation = 0;
    while (next < frames) {
        const auto count = static_cast<std::size_t>(
            std::min<std::uint64_t>(windowFrames, frames - next));
        auto read = cache.read(next, count);
        REQUIRE(read.status == WindowStatus::Ok && read.owner);
        CHECK(read.owner->startFrame() == next);
        CHECK(read.owner->frameCount() == count);
        CHECK(read.owner->channels() == channels);
        CHECK(read.owner->sampleRate() == kRate);
        if (next == 0) generation = read.owner->generation();
        CHECK(read.owner->generation() == generation);
        CHECK(read.samples.size() == count * channels);
        std::copy(read.samples.begin(), read.samples.end(),
                  audio.samples.begin() + static_cast<std::ptrdiff_t>(next * channels));
        next += count;
    }
    REQUIRE(next == frames);
    return prepareFromAudio(std::move(audio));
}

void compareNear(double actual, double expected, double tolerance = 1e-6) {
    CHECK(std::abs(actual - expected) <= tolerance);
}

void compareAnalysis(const AnalysisResult& a, const AnalysisResult& b) {
    CHECK(a.info.contentHash == b.info.contentHash);
    CHECK(a.info.configHash == b.info.configHash);
    compareNear(a.info.duration, b.info.duration, 1e-9);
    compareNear(a.bpm, b.bpm, 1e-9);
    compareNear(a.bpmConfidence, b.bpmConfidence, 1e-7);
    compareNear(a.beatPhaseConfidence, b.beatPhaseConfidence, 1e-7);
    CHECK(a.beatsPerBar == b.beatsPerBar);
    CHECK(a.beats.size() == b.beats.size());
    CHECK(a.onsets.size() == b.onsets.size());
    CHECK(a.bassAccents.size() == b.bassAccents.size());
    CHECK(a.tempoSegments.size() == b.tempoSegments.size());
    for (std::size_t i = 0; i < a.beats.size(); ++i)
        compareNear(a.beats[i].time, b.beats[i].time, 1e-9);
}

void compareMaps(const MixFeatureMap& a, const MixFeatureMap& b) {
    CHECK(a.valid() && b.valid());
    CHECK(a.info.fromPcm && b.info.fromPcm);
    CHECK(a.info.contentHash == b.info.contentHash);
    CHECK(a.info.analysisConfigHash == b.info.analysisConfigHash);
    CHECK(a.info.featureConfigHash == b.info.featureConfigHash);
    CHECK(a.info.vocalDetectorKind == b.info.vocalDetectorKind);
    CHECK(a.info.harmonicAnalyzeVersion == b.info.harmonicAnalyzeVersion);
    compareNear(a.info.duration, b.info.duration, 1e-9);
    CHECK(a.info.sampleRate == b.info.sampleRate);
    CHECK(a.info.sourceChannels == b.info.sourceChannels);
    CHECK(a.frames.size() == b.frames.size());
    CHECK(a.bars.size() == b.bars.size());
    CHECK(a.phrases.size() == b.phrases.size());
    CHECK(a.mixOutCandidates.size() == b.mixOutCandidates.size());
    CHECK(a.mixInCandidates.size() == b.mixInCandidates.size());

    CHECK(a.vocal.available == b.vocal.available);
    CHECK(a.vocal.detectorKind == b.vocal.detectorKind);
    CHECK(a.vocal.modelVersion == b.vocal.modelVersion);
    CHECK(a.vocal.modelChecksum == b.vocal.modelChecksum);
    compareNear(a.vocal.meanConfidence, b.vocal.meanConfidence, 1e-6);
    compareNear(a.vocal.activeRatio, b.vocal.activeRatio, 1e-6);
    CHECK(a.vocal.regions.size() == b.vocal.regions.size());
    for (std::size_t i = 0; i < a.vocal.regions.size(); ++i) {
        compareNear(a.vocal.regions[i].start, b.vocal.regions[i].start, 1e-9);
        compareNear(a.vocal.regions[i].end, b.vocal.regions[i].end, 1e-9);
        compareNear(a.vocal.regions[i].score, b.vocal.regions[i].score, 1e-6);
        compareNear(a.vocal.regions[i].confidence, b.vocal.regions[i].confidence, 1e-6);
        CHECK(a.vocal.regions[i].leadLikely == b.vocal.regions[i].leadLikely);
    }

    CHECK(a.harmony.available == b.harmony.available);
    CHECK(a.harmony.keyIndex == b.harmony.keyIndex);
    CHECK(a.harmony.isMinor == b.harmony.isMinor);
    CHECK(a.harmony.camelotCode == b.harmony.camelotCode);
    compareNear(a.harmony.keyConfidence, b.harmony.keyConfidence, 1e-6);
    compareNear(a.harmony.tonalness, b.harmony.tonalness, 1e-6);
    CHECK(a.harmony.segments.size() == b.harmony.segments.size());
    for (std::size_t i = 0; i < a.harmony.globalChroma.size(); ++i)
        compareNear(a.harmony.globalChroma[i], b.harmony.globalChroma[i], 1e-6);
    for (std::size_t i = 0; i < a.harmony.segments.size(); ++i) {
        CHECK(a.harmony.segments[i].keyIndex == b.harmony.segments[i].keyIndex);
        CHECK(a.harmony.segments[i].isMinor == b.harmony.segments[i].isMinor);
        compareNear(a.harmony.segments[i].start, b.harmony.segments[i].start, 1e-9);
        compareNear(a.harmony.segments[i].end, b.harmony.segments[i].end, 1e-9);
        compareNear(a.harmony.segments[i].confidence, b.harmony.segments[i].confidence, 1e-6);
        compareNear(a.harmony.segments[i].tonalness, b.harmony.segments[i].tonalness, 1e-6);
    }

    CHECK(a.loudness.gatedValid == b.loudness.gatedValid);
    compareNear(a.loudness.integratedLufs, b.loudness.integratedLufs, 1e-5);
    compareNear(a.loudness.loudnessRangeLu, b.loudness.loudnessRangeLu, 1e-5);
    compareNear(a.audible.audibleStart, b.audible.audibleStart, 1e-9);
    compareNear(a.audible.audibleEnd, b.audible.audibleEnd, 1e-9);

    for (std::size_t i = 0; i < a.frames.size(); ++i) {
        const auto& x = a.frames[i];
        const auto& y = b.frames[i];
        compareNear(x.time, y.time, 1e-9);
        compareNear(x.energy, y.energy, 1e-6);
        compareNear(x.lowShare, y.lowShare, 1e-6);
        compareNear(x.midShare, y.midShare, 1e-6);
        compareNear(x.highShare, y.highShare, 1e-6);
        compareNear(x.vocalScore, y.vocalScore, 1e-6);
        compareNear(x.vocalConfidence, y.vocalConfidence, 1e-6);
        compareNear(x.harmonicSalience, y.harmonicSalience, 1e-6);
        CHECK(x.dominantPitchClass == y.dominantPitchClass);
        CHECK(x.active == y.active);
    }
}

void comparePlans(const MixPlan& a, const MixPlan& b) {
    CHECK(a.valid && b.valid);
    CHECK(a.type == b.type);
    CHECK(a.requestedType == b.requestedType);
    CHECK(a.strategy == b.strategy);
    CHECK(a.fallbackReason == b.fallbackReason);
    compareNear(a.duration, b.duration, 1e-9);
    compareNear(a.transitionStartA, b.transitionStartA, 1e-9);
    compareNear(a.transitionEndA, b.transitionEndA, 1e-9);
    compareNear(a.startB, b.startB, 1e-9);
    compareNear(a.endB, b.endB, 1e-9);
    compareNear(a.tempoRatioAEnd, b.tempoRatioAEnd, 1e-9);
    compareNear(a.tempoRatioB, b.tempoRatioB, 1e-9);
    CHECK(a.beatAligned == b.beatAligned);
    CHECK(a.phaseMeasured == b.phaseMeasured);
    CHECK(a.phasePairs == b.phasePairs);
    compareNear(a.phaseP95Ms, b.phaseP95Ms, 1e-6);
    compareNear(a.scoreBreakdown.harmonicScore, b.scoreBreakdown.harmonicScore, 1e-6);
    compareNear(a.scoreBreakdown.vocalSafetyScore, b.scoreBreakdown.vocalSafetyScore, 1e-6);
    compareNear(a.scoreBreakdown.harmonicClashRisk, b.scoreBreakdown.harmonicClashRisk, 1e-6);
    compareNear(a.scoreBreakdown.vocalClashRisk, b.scoreBreakdown.vocalClashRisk, 1e-6);
    compareNear(a.confidence, b.confidence, 1e-6);
    CHECK(a.alternatives.size() == b.alternatives.size());
}

void runPair(const char* label, const AudioData& sourceA, const AudioData& sourceB,
             MixPlan& ordinaryPlan, MixPlan& positionalPlan,
             Prepared& ordinaryA, Prepared& ordinaryB) {
    WavFile fileA, fileB;
    REQUIRE(test::writeWav16(fileA.path, sourceA));
    REQUIRE(test::writeWav16(fileB.path, sourceB));
    ordinaryA = prepareOrdinary(fileA);
    ordinaryB = prepareOrdinary(fileB);
    Prepared positionedA = preparePositionally(fileA);
    Prepared positionedB = preparePositionally(fileB);

    CHECK(ordinaryA.decoded.samples == positionedA.decoded.samples);
    CHECK(ordinaryB.decoded.samples == positionedB.decoded.samples);
    compareAnalysis(ordinaryA.analysis, positionedA.analysis);
    compareAnalysis(ordinaryB.analysis, positionedB.analysis);
    compareMaps(ordinaryA.features, positionedA.features);
    compareMaps(ordinaryB.features, positionedB.features);

    PlanRequest request;
    request.type = TransitionType::SmartCrossfade;
    request.trackNameB = label;
    const MixPlanner planner;
    ordinaryPlan = planner.plan(ordinaryA.analysis, ordinaryB.analysis,
                                &ordinaryA.features, &ordinaryB.features, request);
    positionalPlan = planner.plan(positionedA.analysis, positionedB.analysis,
                                   &positionedA.features, &positionedB.features, request);
    comparePlans(ordinaryPlan, positionalPlan);
    std::cout << "P5b " << label << ": A key=" << ordinaryA.features.harmony.camelotCode
              << " vocal_regions=" << ordinaryA.features.vocal.regions.size()
              << " B key=" << ordinaryB.features.harmony.camelotCode
              << " vocal_regions=" << ordinaryB.features.vocal.regions.size()
              << " strategy=" << static_cast<int>(ordinaryPlan.strategy)
              << " type=" << static_cast<int>(ordinaryPlan.type)
              << " startA=" << ordinaryPlan.transitionStartA
              << " endA=" << ordinaryPlan.transitionEndA
              << " startB=" << ordinaryPlan.startB
              << " harmonic=" << ordinaryPlan.scoreBreakdown.harmonicScore
              << " vocal=" << ordinaryPlan.scoreBreakdown.vocalSafetyScore << '\n';
}
} // namespace

TEST_CASE(mix.feature_parity_full_coverage_tracks_and_plan) {
    auto amVocal = makeTrack(220.00, 261.63, 329.63, 2.0, 7.5);
    auto cInstrumental = makeTrack(261.63, 329.63, 392.00, kDuration + 1.0, kDuration + 2.0);
    auto fsVocal = makeTrack(185.00, 233.08, 277.18, 2.0, 7.5);

    MixPlan relativeOrdinary, relativePositional;
    Prepared ordinaryA, ordinaryB;
    runPair("relative-major handoff", amVocal, cInstrumental,
            relativeOrdinary, relativePositional, ordinaryA, ordinaryB);
    REQUIRE(ordinaryA.features.harmony.available);
    REQUIRE(ordinaryB.features.harmony.available);
    CHECK(ordinaryA.features.vocal.available);
    CHECK(ordinaryA.features.vocal.detectorKind == VocalDetectorKind::MusicVocalModel);
    CHECK(!ordinaryA.features.vocal.regions.empty());
    CHECK(ordinaryA.features.harmony.camelotCode == "8A");
    CHECK(ordinaryB.features.harmony.camelotCode == "8B");
    CHECK(relativeOrdinary.type == TransitionType::PhraseAware);
    CHECK(relativeOrdinary.strategy == MixStrategyKind::SmoothBlend);
    compareNear(relativeOrdinary.transitionStartA, 4.3528, 0.05);
    compareNear(relativeOrdinary.startB, 0.354834, 0.02);
    compareNear(relativeOrdinary.scoreBreakdown.harmonicScore, 0.600714, 0.03);
    compareNear(relativeOrdinary.scoreBreakdown.vocalSafetyScore, 0.812699, 0.03);

    MixPlan clashOrdinary, clashPositional;
    Prepared clashA, clashB;
    runPair("distant-key vocal overlap", amVocal, fsVocal,
            clashOrdinary, clashPositional, clashA, clashB);
    REQUIRE(clashA.features.harmony.available && clashB.features.harmony.available);
    CHECK(clashA.features.harmony.camelotCode == "8A");
    CHECK(clashB.features.harmony.camelotCode == "2B");
    CHECK(clashB.features.vocal.available);
    CHECK(clashOrdinary.type == TransitionType::SmartCrossfade);
    CHECK(clashOrdinary.strategy == MixStrategyKind::VocalHandoff);
    compareNear(clashOrdinary.transitionStartA, 8.3543, 0.05);
    compareNear(clashOrdinary.startB, 0.354862, 0.02);
    compareNear(clashOrdinary.scoreBreakdown.harmonicScore, 0.370434, 0.03);
    compareNear(clashOrdinary.scoreBreakdown.vocalSafetyScore, 0.830339, 0.03);
    CHECK(relativeOrdinary.type != clashOrdinary.type);
    CHECK(relativeOrdinary.scoreBreakdown.harmonicScore >
          clashOrdinary.scoreBreakdown.harmonicScore + 0.15f);
}

TEST_CASE(mix.feature_parity_partial_positioned_pcm_is_not_ready) {
    WavFile file;
    const AudioData audio = makeTrack(220.0, 261.63, 329.63, 2.0, 7.5);
    REQUIRE(test::writeWav16(file.path, audio));
    auto source = std::make_shared<LocalPrefixSource>(file.path);
    const auto bytes = std::filesystem::file_size(file.path);
    REQUIRE(source->publish({bytes / 2, bytes, false}));

    constexpr std::size_t frameCount = static_cast<std::size_t>(kRate * kDuration);
    PcmWindowCache cache(frameCount * 2 * sizeof(float));
    cache.bind(source);
    auto incomplete = cache.read(0, frameCount);
    CHECK(incomplete.status == WindowStatus::WouldBlock);
    CHECK(!incomplete.owner);
    CHECK(incomplete.samples.empty());
    // No MixFeatureMap or plan is produced from a partial window. Whole-track
    // percentiles, vocal regions, harmonic chroma and planner candidates lack
    // an established parity contract until the full interval is available.
}
