#include "framework.hpp"
#include "VoxAecBenchmark.hpp"

namespace {

using namespace bgmedia::test::aec;

enum class OracleControl { Correct, StaleRoute, KeepHistoryOnGap };

// This deliberately given FIR ground truth is a positive control for the
// benchmark, not an algorithm for shipping or estimating a real acoustic path.
Buffer oracle(const Scenario& s, OracleControl control) {
    Buffer history(s.render.size());
    std::size_t cursor = 0;
    std::size_t validSince = 0;
    return run(s, [&](const FrameInput& in, std::span<Pcm> out) {
        if (in.boundary != Boundary::Continuous &&
            !(in.boundary == Boundary::CaptureGap && control == OracleControl::KeepHistoryOnGap)) {
            validSince = cursor;
        }
        const auto& path = in.routeGeneration == 0 || control == OracleControl::StaleRoute
            ? kPathA : kPathB;
        for (std::size_t i = 0; i < in.render.size(); ++i, ++cursor) {
            history[cursor] = in.render[i];
            const Pcm estimate = pathSample(history, cursor, validSince, in.sampleRate, path);
            out[i] = pcm(static_cast<double>(in.capture[i]) - estimate);
        }
    });
}

} // namespace

TEST_CASE(vox.aec_benchmark_distinguishes_oracle_bypass_and_mute) {
    for (const std::uint32_t rate : {16000u, 48000u}) {
        const auto s = makeScenario(rate);
        const auto pass = run(s, [](const FrameInput& f, std::span<Pcm> out) {
            std::copy(f.capture.begin(), f.capture.end(), out.begin());
        });
        const auto reference = oracle(s, OracleControl::Correct);
        CHECK(reference == s.nearClean);
        CHECK(pass == s.capture);
        const auto referenceScore = score(s, reference);
        const auto passScore = score(s, pass);
        const auto muteScore = score(s, Buffer(s.capture.size()));
        for (std::size_t i = 0; i < kEpochs; ++i) {
            CHECK(referenceScore[i].farOnlyErleDb > 50.0);
            CHECK(referenceScore[i].doubleTalkErrorGainDb > 50.0);
            CHECK(referenceScore[i].first200MsErrorGainDb > 50.0);
            CHECK_NEAR(referenceScore[i].doubleTalkVoiceGain, 1.0, 1e-12);
            CHECK_NEAR(referenceScore[i].nearOnlyVoiceGain, 1.0, 1e-12);
            CHECK(referenceScore[i].nearOnlyErrorToSignal == 0.0);
            CHECK(referenceScore[i].quietPeakPcm == 0);
            CHECK_NEAR(passScore[i].farOnlyErleDb, 0.0, 1e-12);
            CHECK_NEAR(passScore[i].doubleTalkErrorGainDb, 0.0, 1e-12);
            // Muting "wins" far-only ERLE but entirely erases near speech.
            CHECK(muteScore[i].farOnlyErleDb > 50.0);
            CHECK(muteScore[i].doubleTalkVoiceGain == 0.0);
            CHECK(muteScore[i].nearOnlyVoiceGain == 0.0);
            CHECK_NEAR(muteScore[i].nearOnlyErrorToSignal, 1.0, 1e-12);
        }
    }
}

TEST_CASE(vox.aec_benchmark_detects_wrong_route_and_stale_history_after_gap) {
    for (const std::uint32_t rate : {16000u, 48000u}) {
        const auto s = makeScenario(rate);
        const auto beforeSwitch = s.frame(kEpochBlocks - 1);
        const auto switchFrame = s.frame(kEpochBlocks);
        const auto beforeGap = s.frame(2 * kEpochBlocks - 1);
        const auto gapFrame = s.frame(2 * kEpochBlocks);
        CHECK(s.frame(0).boundary == Boundary::Begin);
        CHECK(switchFrame.boundary == Boundary::RouteChange);
        CHECK(switchFrame.routeGeneration != beforeSwitch.routeGeneration);
        CHECK(switchFrame.sampleTime - beforeSwitch.sampleTime == s.hop);
        CHECK(gapFrame.boundary == Boundary::CaptureGap);
        CHECK(gapFrame.routeGeneration == beforeGap.routeGeneration);
        CHECK(gapFrame.sampleTime - beforeGap.sampleTime == s.hop + rate * 37u / 1000u);
        CHECK(gapFrame.render.size() == s.hop);
        CHECK(gapFrame.capture.size() == s.hop);

        const auto wrongPath = score(s, oracle(s, OracleControl::StaleRoute));
        CHECK(wrongPath[0].farOnlyErleDb > 50.0);
        CHECK(wrongPath[1].farOnlyErleDb < 6.0);
        const auto retainedHistory = score(s, oracle(s, OracleControl::KeepHistoryOnGap));
        CHECK(retainedHistory[2].farOnlyErleDb > 50.0); // Looks fine once the old tail has died.
        CHECK(retainedHistory[2].first200MsErrorGainDb < 25.0); // But not immediately after the gap.
    }
}

TEST_CASE(vox.aec_benchmark_preserves_alignment_in_its_scoring) {
    const auto s = makeScenario(16000);
    // Falsely treating 10 ms output latency as sample-aligned should not pass.
    Buffer delayed(s.nearClean.size());
    std::copy_n(s.nearClean.begin(), s.nearClean.size() - s.hop,
                delayed.begin() + static_cast<std::ptrdiff_t>(s.hop));
    const auto report = score(s, delayed);
    CHECK(report[0].nearOnlyErrorToSignal > 0.1);
    bool rejected = false;
    try {
        static_cast<void>(score(s, std::span<const Pcm>(delayed).first(delayed.size() - 1)));
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    CHECK(rejected);
}
