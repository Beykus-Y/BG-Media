# BG Mix #87 P5b — full-file feature extraction parity baseline

Base: dev `9fd62451336c34eb7323e5eab8732e7c44f39cc8` (contains P3b #92 and
P4a #93). This test-only slice does not use unmerged P4b #94 or P5a #95.

## Actual consumer

`MixSession::workerLoop` prepares an ordinary full `PcmTrack` and, when no
feature map is supplied, calls `MixFeatureExtractor::extractFromTrack`.
`MixPlanner` consumes the resulting maps: vocal regions and frame scores affect
candidate starts, vocal safety and handoff scoring; harmonic compatibility
affects candidate scoring; the planner also queries cues, phrases, audible
bounds, loudness, and window summaries. This test follows those same public
APIs but does not connect positional PCM to production playback or AutoMix.

## Independent routes and fixtures

Two deterministic 12-second stereo fixtures combine a 120 BPM generated beat,
pitched triads and a synthetic multi-harmonic lead with gentle vibrato. They are
written once as PCM16 WAV, then read through separate paths:

1. Existing `WavDecoder` decodes the complete file.
2. `LocalPrefixSource` publishes the complete finalized file and
   `PcmWindowCache` reads contiguous 16,384-frame windows in one generation.

Each decoded result independently enters `PcmTrack::fromAudio`, `Analyzer`,
`MixFeatureExtractor::extractFromTrack`, and finally
`MixPlanner::plan(..., featuresA, featuresB, ...)`. The test first verifies
sample-for-sample equality of the independently decoded interleaved PCM; it
does not copy one route's analysis, map, or plan into the other.

## Pinned observations

Both routes agree for the checked analysis fields, feature fields, and plan
fields within the tolerances below.

| Scenario | Detected keys / lead regions | Selected plan | Start A → end A | Start B | Harmonic / vocal safety score |
|---|---|---|---:|---:|---:|
| A minor vocal → C major instrumental | 8A / 1 region; 8B / 0 regions | PhraseAware, SmoothBlend | 4.3528 → 12.0000 s | 0.354834 s | 0.600714 / 0.812699 |
| A minor vocal → F-sharp major vocal | 8A / 1 region; 2B / 1 region | SmartCrossfade, VocalHandoff | 8.3543 → 12.0000 s | 0.354862 s | 0.370434 / 0.830339 |

The assertions cover exact decoded float PCM, analysis content/config hashes,
tempo and beat-grid fields; feature-map source/config identity and dimensions;
vocal detector metadata, regions and confidence; harmonic key, global chroma,
segments and confidence; loudness and audible bounds; selected per-frame energy,
band shares, vocal/harmonic scores and pitch classes; plus plan type/strategy,
windows, rate fields, phase state, selected score fields and alternative count.
Hashes, enums, booleans, dimensions, candidate counts, and key indices are exact.
Time and double-valued plan fields use `1e-9`; analysis confidence and frame/map
scores use `1e-6`; loudness fields use `1e-5`. Bar, phrase, and cue payloads are
not compared field-by-field here; only their counts are checked. In addition to
route-to-route comparison, the selected scenario baseline pins type/strategy
exactly, transition start and incoming start within 50 ms/20 ms respectively,
and harmonic/vocal safety scores within 0.03. Those wider absolute tolerances
allow small platform-level analyzer variation while still catching a changed
candidate or materially different score; they are not timing guarantees.

These fixtures produce a useful signal for two key classes and vocal regions,
and the selected plans differ across the two scenarios. They do not establish
general musical correctness or parity for all formats, decoders, feature
configurations, vocal model versions, or sources. In particular, the default
`MusicVocalModel` path is exercised; `SpectralProxy`, external stems, and other
custom detectors are outside this baseline.

## Incomplete source boundary

A separate test publishes only half the WAV bytes while declaring the full
total byte size and marking the source non-final (`final=false`). A whole-track
`PcmWindowCache::read` returns `WouldBlock`, with no owner or PCM span. The test
does not make a feature map or plan from that partial result.

No prefix readiness or feature parity follows from full-window parity. The
current extractor normalizes per-track energy and novelty, builds cue/phrase
summaries and audible bounds, and runs full-map vocal/harmonic passes. Those
outputs depend on whole-track context; P3b's `GlobalAnalysisGate` likewise
requires a final source for globally scoped BG Beat analysis. A future streaming
path must prove complete, same-generation coverage for each required analysis
and feature input, or retain the existing full-file path. This test does not
define the minimal PCM support for arbitrary detector or DSP windows.

## Reproduction

```sh
build/bin/bgmedia_tests mix.feature_parity_
ctest --test-dir build --output-on-failure
```

The focused checks are part of the existing `bgmedia.mix` CTest group. No
production source, render callback, AutoMix code, Android/JNI integration,
network adapter, or BeyGram code is changed by this slice.
