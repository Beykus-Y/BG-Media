// Offline host-path baseline; no device or downloader involved.
#include "bgmedia/audio/MiniaudioMixLoader.hpp"
#include "support/PathUtf8.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <thread>

using namespace bgmedia;
using namespace bgmedia::mix;
using Clock = std::chrono::steady_clock;

int main(int argc, char** argv) {
    bgmedia::test::Utf8CommandLine args(argc, argv);
    if (args.count != 4) {
        std::cerr << "usage: bgmedia_mix_session_baseline A.wav B.wav cache-dir\n";
        return 2;
    }
    constexpr std::size_t block = 512;
    constexpr unsigned rate = 48000;
    constexpr std::uint64_t mib = 1024 * 1024;
    MixTrackLoadOptions options;
    options.cacheDirectory = bgmedia::test::pathFromUtf8(args.values[3]);
    options.maxPcmBytes = 128 * mib;
    MixEngine engine(rate);
    MixSession session(engine, [&](const auto& path, auto& out, auto& error, auto progress) {
        return prepareMixTrack(path, options, out, error, progress);
    }, MixPlanner{}, {128 * mib, 272 * mib, 400 * mib});
    const auto a = session.addTrack(bgmedia::test::pathFromUtf8(args.values[1]));
    const auto b = session.addTrack(bgmedia::test::pathFromUtf8(args.values[2]));
    if (!a || !b) return 2;

    float output[block * 2]{};
    std::uint64_t peakPrepared = 0, peakRetired = 0, overBudget = 0, nonfinite = 0;
    double maxRenderMs = 0;
    auto pump = [&] {
        session.update();
        const auto start = Clock::now();
        engine.render(output, block);
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        maxRenderMs = std::max(maxRenderMs, ms);
        if (ms > 1000.0 * block / rate) ++overBudget;
        for (float sample : output) if (!std::isfinite(sample)) ++nonfinite;
        auto s = session.snapshot();
        peakPrepared = std::max(peakPrepared, s.preparedPcmBytes);
        peakRetired = std::max(peakRetired, s.retiredPcmBytes);
        return s;
    };
    const auto start = Clock::now();
    double firstReady = -1;
    MixSessionSnapshot s;
    for (;;) {
        s = pump();
        const double elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        for (const auto& q : s.queue) {
            if (q.state == QueueState::Failed) {
                std::cerr << q.error << '\n';
                return 1;
            }
        }
        if (firstReady < 0 && (s.engine.decks[0].trackId == a || s.engine.decks[1].trackId == a)) {
            firstReady = elapsed;
            std::cout << "first_deck_ms=" << elapsed << '\n';
        }
        if (s.preview.valid && s.engine.decks[0].loaded && s.engine.decks[1].loaded) {
            std::cout << "both_decks_plan_ms=" << elapsed
                      << " after_first_ms=" << elapsed - firstReady << '\n';
            break;
        }
        if (elapsed > 120000) {
            std::cerr << "preparation timeout: " << s.status << '\n';
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto& p = s.preview;
    std::cout << "plan type=" << transitionTypeName(p.type)
              << " A=" << p.transitionStartA << ".." << p.transitionEndA
              << " B=" << p.startB << ".." << p.endB << " fade=" << p.duration
              << " preroll=" << p.preTransitionSeconds << " phase_measured=" << p.phaseMeasured
              << " phase_p95_ms=" << p.phaseP95Ms << " phase_pairs=" << p.phasePairs << '\n';
    session.setAutoQueue(false);
    session.play();
    const auto master = s.engine.master;
    for (int i = 0; i < 16; ++i) s = pump();
    if (!session.seekDeck(master, 10.0)) return 1;
    for (int i = 0; i < 16; ++i) s = pump();
    const auto seekPosition = s.engine.decks[deckIndex(master)].positionSeconds;
    std::cout << "seek_10s_after_16_blocks=" << seekPosition << '\n';
    if (seekPosition < 9.9 || seekPosition > 10.3) return 1;
    if (session.manualNext() != MixSession::ManualSelectResult::Accepted) return 1;
    for (int i = 0; i < 30; ++i) s = pump();
    const auto& selected = s.engine.decks[deckIndex(s.engine.master)];
    std::cout << "manual_next_id=" << selected.trackId << " position=" << selected.positionSeconds
              << " phase=" << static_cast<int>(s.engine.phase) << '\n';
    std::cout << "peak_sampled_prepared_bytes=" << peakPrepared
              << " peak_sampled_retired_bytes=" << peakRetired
              << " render_max_ms=" << maxRenderMs
              << " render_over_block_duration=" << overBudget
              << " nonfinite_samples=" << nonfinite << " device_underruns=unmeasured\n";
    return selected.trackId == b && selected.playing && selected.positionSeconds < 0.45 &&
           s.engine.phase == TransitionPhase::Idle && nonfinite == 0 ? 0 : 1;
}
