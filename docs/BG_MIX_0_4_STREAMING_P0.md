# BG Mix 0.4 — streaming P0 (#87)

Scope: dependency audit and baseline, not a streaming implementation. Reference
revision: `5ef4ed3276503b1add632f2a5ee5aae909e0be67` (dev, including #86).

## Dependency inventory

| Consumer (source) | Actual dependency | Consequence |
| --- | --- | --- |
| `CMakeLists.txt`, `adapters/miniaudio/CMakeLists.txt` | Core is C++20; miniaudio is optional. Main desktop path is `DesktopApp.cpp` → `prepareMixTrack` in `MiniaudioMixLoader.cpp`. | No provider/network dependency is needed in core. |
| `MiniaudioDecoder::decode` | WAV, MP3, FLAC extension gate; native sample rate/channels, float PCM, 8192-frame maximum block (also limited by channels and budget). Reserves length if available; retains all decoded samples. MA_AT_END or successful zero-frame read ends the loop. | Block decoding is not streaming readiness. Existing file API cannot distinguish growing-file starvation from final EOF. |
| `prepareMixTrack` | Full decoded interleaved audio plus full mono PcmBuffer; cache lookup, BG Beat analysis, feature extraction, release mono, then convert to target rate. | Warm cache still requires complete decode and hash; no prefix shortcut. |
| `AudioData.cpp`, `Analyzer.cpp`, `AnalysisCache.cpp` | Mono content hash touches every sample including length/rate/channels; analysis builds spectral features, silence, beat/tempo and sections for complete duration. | Prefix analysis is not equivalent; caching cannot assume a prefix hash identifies the final track. |
| `MixFeatureMap.cpp`, `MixFeatureCache.cpp` | Full source/mono identity and duration; global loudness gating, RMS/onset/novelty percentiles, audible bounds, phrase and cue candidates. | Local FFT windows can be computed incrementally, but global normalization and candidate ranking require final evidence. |
| `VocalDetector.cpp`, `HarmonicAnalyzer.cpp` | Feature frames across whole track; vocal regions and chroma/key over phrase spans, including cue windows. | Do not substitute absent data with silence or neutral scores; preserve global results. |
| `MixPlanner.cpp` | Consumes analysis and feature maps, not PCM. Uses beat grids for residual phase, candidate windows, local tempo, duration/outro, loudness and vocal/harmonic overlap. | Once equivalent metadata exists, planning need not retain all PCM, but candidate windows must have actual data available before execution. |
| `PcmTrack.hpp/.cpp` | Contiguous vector; frame count and duration derived from vector length. Conversion folds channels and uses band-limited sinc; full result allocated before publication. | A short vector cannot masquerade as a complete track. Chunk resampling must preserve filter context and phase. |
| `MixEngine::loadDeck/render` | Control-thread resampling if rates differ, atomic raw pointer publication; old shared owners retired until render epoch acknowledges them. Render reads arbitrary media positions, including seek and transition start. | Preserve epoch lifetime; never grow/reallocate a published vector. Different-rate host callbacks can cause a second full allocation. |
| `TimeStretch.cpp` | WSOLA preallocated stream, ~42 ms window rounded by resolveWindow, half-window hop, search ±max(64, window/10) frames; arbitrary source-window reads and lookahead. | A FIFO alone is insufficient; need pinned range with search, interpolation and overlap context, reset on seek. |
| `MixSession::workerLoop` | Single worker invokes path-based callback; cancellation checkpoints via progress and feature extraction. Publishes Ready only with PCM and analysis; missing features can be built from full PcmTrack. Admission allows two prepared slots. | Split source, analysis and playable-range readiness explicitly, retain cancellation identity and no stale publication. |
| `MixSession::manualSelect/manualNext` (#86) | Immediate cut to prepared item from zero, no musical fade; returns NotReady for unprepared item. | Never accept a partial target as Ready merely because its intro exists. |

Existing memory budgets are admission limits, not measured RSS. Queue snapshot
reports prepared and retired capacities separately (potential overlap); transient
decoder/resampler, analysis and DSP buffers are not fully represented. The
engine callback uses preallocated scratch, overlap and tail buffers; there must
be no decoder, blocking cache miss or filesystem call on that path.

## Decision gate

No safe integrated prefix-ready experiment is established by this audit:
complete-track feature identity, analysis and candidate selection precede Ready,
and PcmTrack conflates available frames with total duration. A WAV range reader
alone would not demonstrate earlier deck readiness without violating these
contracts. Keep the full preparation path unchanged for this P0 slice.

A subsequent opt-in experiment should first define a position-based source
contract with explicit available ranges, final/unknown length, temporary
unavailability, EOF, cancellation and error; then prove one WAV format can
provide equivalent finalized analysis and seekable PCM windows. Worker-only
decode and publication of immutable pinned windows must remain separate from
render, with bounded ownership including retired windows and explicit fallback
when required analysis or range is missing. No changes to planner scoring,
phase alignment, DSP, loudness, or #86 navigation are justified by this audit.

## Reproducing the host baseline

Build Release with miniaudio, tools and tests enabled, desktop disabled:

```sh
cmake -S . -B build/p0 -DCMAKE_BUILD_TYPE=Release -DBGMEDIA_BUILD_DESKTOP=OFF
cmake --build build/p0 --parallel
ctest --test-dir build/p0 --output-on-failure
build/p0/bin/bgmedia_fixturegen /tmp/mix87-fixtures
build/p0/bin/bgmedia_mix_session_baseline /tmp/mix87-fixtures/beat_120.wav /tmp/mix87-fixtures/beat_123.wav /tmp/mix87-cache
build/p0/bin/bgmedia_mix_qa --a /tmp/mix87-fixtures/beat_120.wav --b /tmp/mix87-fixtures/beat_123.wav --no-cache
```

Use a new empty cache directory for each cold run, then repeat with that
directory for warm. The session tool uses the actual desktop loader and
session defaults, with explicit 128/272/400 MiB admission budgets (not the
desktop application's unlimited session default), 48 kHz and 512-frame
offline callbacks. It polls every 1 ms during preparation, captures first
loaded deck and both loaded decks with a valid preview, then disables auto
queue to exercise a 10 s seek and immediate manual next. It does not run an
audio device or wait on network data. The existing mix QA tool independently
runs the planned transition with its own default plan request; plans need
not match the session preview because the requests differ.

### Initial measurements

Linux x86_64, AMD EPYC 9V74, 3 visible CPUs, GCC 14.2, Release.
Original synthetic 24 s fixtures generated from the reference tree:
`beat_120.wav` SHA256 `79d171a884f7573abe05659d21baed64bbd2321b112f6a22e52a76d801fbaa6d`,
`beat_123.wav` SHA256 `b1aaf85b3dc3a566559e0d66c0cbec258f37a0dd68b2b4be6b7c9b232bcc90ed`.
All production libraries were built from the unchanged base. The new
measurement executable was linked against those libraries. These initial
measurements ran concurrently with host builds; timing is noisy, not an
isolated throughput benchmark.

| Run | First deck (ms) | Both + plan (ms) | N+1 after first (ms) |
| --- | ---: | ---: | ---: |
| Cold 1 | 1215.13 | 2523.82 | 1308.69 |
| Cold 2 | 1100.95 | 2050.81 | 949.859 |
| Cold 3 | 1861.91 | 3178.15 | 1316.23 |
| Warm 1 | 626.759 | 1313.23 | 686.467 |
| Warm 2 | 429.014 | 997.843 | 568.829 |
| Warm 3 | 560.887 | 1088.41 | 527.521 |

N+1 median: cold 1308.69 ms, warm 568.829 ms. Three observations are not
enough for a stable P95 estimate. Cold refers to analysis/feature cache,
not OS disk page cache. All six runs exited 0 and reported the same preview:
Phrase-aware, A 15.9482–24 s, B 0.448467–8.30452 s, fade 7.85606 s,
pre-roll 7.90121 s, measured beat phase P95 7.75428 ms (14 pairs).
After 16 blocks, seek to 10 s yielded 10.1707 s; manual next selected ID 2,
playing at 0.309333 s after 30 blocks, idle transition phase. All six had
9,216,000 bytes peak sampled prepared PCM, zero sampled retired PCM, and
zero nonfinite samples. These sampled capacities exclude transient PCM and
are not a total peak. Maximum process RSS across six child processes was
22,156 KiB (Linux Python resource.RUSAGE_CHILDREN high-water mark).
One offline render call exceeded the 10.667 ms block duration (44.0708 ms)
while builds were running; other runs had zero exceedances. This is not
a device underrun counter.

Independent mix QA, same input pair, cache disabled: A prepared in 1137 ms,
B in 1190 ms; Phrase-aware 8.00 s fade, A 14.449–22.648 s, B starts 0.448 s,
5.93 s pre-roll, 2.5% ramp, phase P95 6.3 ms (14 pairs). Rendered 13.93 s
in 0.134 s wall, completed one transition, peak 0.840, zero clipped/nonfinite
samples, longest zero run 247.7 ms (not an underrun measurement), peak process
RSS 27,272 KiB; exit 0.

Not established here: total peak PCM across transient allocations, actual
device underruns or time to first audible output, Android ABI/device behavior,
real licensed music and listening tests, growing-source cancellation/EOF,
or old/new streaming comparison. No streaming algorithm or production
behavior changed. These are open gates for subsequent work, not acceptance
claims for #87.

### Repeat without concurrent builds

After all builds and tests finished, ran the CMake-built
`bgmedia_mix_session_baseline` in 10 independent cold/warm pairs, sequentially
with fresh temporary cache directories, using a fresh Python process to collect
`resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss` for each child.
Same inputs and settings as above. P50 is median; P95 is nearest-rank (with
only 10 observations it is the maximum, not a reliable tail estimate).

| Metric | Cold P50 | Cold P95 | Warm P50 | Warm P95 |
| --- | ---: | ---: | ---: | ---: |
| First deck, ms | 246.88 | 274.12 | 118.63 | 128.37 |
| Both + plan, ms | 537.14 | 585.21 | 246.05 | 257.05 |
| N+1 after first, ms | 291.32 | 311.10 | 126.31 | 142.58 |
| Process peak RSS, KiB | 18154 | 18184 | 21964 | 22076 |

N+1 samples (ms), in run order:
- cold: 311.097, 300.452, 286.685, 274.609, 297.942, 281.164, 299.514, 295.962, 278.276, 275.48.
- warm: 135.309, 131.734, 129.216, 123.41, 120.303, 142.584, 120.934, 118.819, 131.679, 122.2.

All 20 exited 0 with identical preview, seek and manual-next results as
above. Sampled prepared capacity was 9,216,000 bytes and sampled retired
capacity was 0 in every run. Highest render duration: 0.790851 ms cold,
0.094151 ms warm; no calls exceeded block duration, no nonfinite samples.
The session is not playing during the preparation loop, and samples are
rendered offline afterwards; these timings are not device scheduling
measurements. Host CTest completed 28/28 groups (including mix and audio)
in 15.34 s with no failures. No Android or SDL audio-device run was performed.
