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
