#include "framework.hpp"
#include "VoxAecBenchmark.hpp"
#include "VoxAecSparsePrototype.hpp"

#include <iomanip>
#include <sstream>

namespace {

using namespace bgmedia::test::aec;
using bgmedia::test::aec_experiment::SparseEchoCanceller;

} // namespace

TEST_CASE(vox.aec_sparse_prototype_recovers_after_route_change_and_capture_gap) {
    for (const std::uint32_t rate : {16000u, 48000u}) {
        const auto s = makeScenario(rate);
        SparseEchoCanceller canceller(rate);
        std::array<std::size_t, kEpochs> lockedAtMs{};
        std::size_t block = 0;
        const auto out = run(s, [&](const FrameInput& frame, std::span<Pcm> pcmOut) {
            const std::size_t epoch = block / kEpochBlocks;
            const std::size_t local = block % kEpochBlocks;
            if (frame.boundary != Boundary::Continuous) canceller.reset();
            canceller.process(frame.render, frame.capture, pcmOut);
            if (local == 0) {
                CHECK(!canceller.locked());
                CHECK(std::equal(pcmOut.begin(), pcmOut.end(), frame.capture.begin()));
            }
            if (canceller.locked() && lockedAtMs[epoch] == 0) lockedAtMs[epoch] = (local + 1) * 10;
            ++block;
        });
        const auto report = score(s, out);
        std::ostringstream details;
        details << std::fixed << std::setprecision(2);
        for (std::size_t epoch = 0; epoch < kEpochs; ++epoch) {
            const auto& m = report[epoch];
            details << "\n  " << rate << " Hz epoch " << epoch
                    << ": lock " << lockedAtMs[epoch] << " ms; ERLE "
                    << m.farOnlyErleDb << " dB; double-talk gain "
                    << m.doubleTalkErrorGainDb << " dB; first200 gain "
                    << m.first200MsErrorGainDb << " dB; near/double voice gain "
                    << m.nearOnlyVoiceGain << '/' << m.doubleTalkVoiceGain;
        }
        // Print before assertions so a negative experiment is reproducible too.
        std::cout << details.str() << '\n';
        for (std::size_t epoch = 0; epoch < kEpochs; ++epoch) {
            const auto& m = report[epoch];
            CHECK(lockedAtMs[epoch] > 0 && lockedAtMs[epoch] <= 320);
            CHECK(m.farOnlyErleDb > 6.0);
            CHECK(m.doubleTalkErrorGainDb > 2.0);
            // While gathering reference, post-reset bypass is fine; stale
            // cancellation or attenuation must not make early speech worse.
            CHECK(m.first200MsErrorGainDb >= -0.5);
            CHECK(m.doubleTalkVoiceGain > 0.90 && m.doubleTalkVoiceGain < 1.10);
            CHECK(m.nearOnlyVoiceGain > 0.98 && m.nearOnlyVoiceGain < 1.02);
            CHECK(m.nearOnlyErrorToSignal < 0.01);
            CHECK(m.quietPeakPcm == 0);
        }
    }
}

TEST_CASE(vox.aec_sparse_prototype_leaves_independent_clean_speech_unchanged) {
    for (const std::uint32_t rate : {16000u, 48000u}) {
        auto s = makeScenario(rate);
        // Keep the independent, audible render signal but give it no echo path.
        s.capture = s.nearClean;
        SparseEchoCanceller canceller(rate);
        const auto out = run(s, [&](const FrameInput& frame, std::span<Pcm> pcmOut) {
            if (frame.boundary != Boundary::Continuous) canceller.reset();
            canceller.process(frame.render, frame.capture, pcmOut);
            CHECK(!canceller.locked());
        });
        CHECK(out == s.nearClean);
    }
}
