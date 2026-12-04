# #87 P3b — global analysis readiness

Base: 9b5958b8644702792c00b3bfddd411ba79a5b503 (P2). This is an isolated
experiment using the existing Analyzer and analysis-only MixPlanner overload.
No feature map from PCM, production transition, or playback is evaluated.

## Reproduce

Build Release with desktop off and run `bgmedia_tests analysis.global_`.
The tests use original SyntheticSignals fixtures, default Analyzer config and
default planner request (automatic end transition). Incoming is the same 24 s
120 BPM click track in every comparison. Outgoing is 32 s; the prefix is the
actual first 10 s, not zero-filled or padded. The late tempo change starts
at 12 s (120 to 92 BPM), late silence at 16–27 s, and late syncopation at
12 s (100 BPM tail). No data is reordered or invented.

Linux x86_64 GCC 14.2 Release observations (full / prefix):

| Case | BPM | Segments | Silences | Active ratio | Beats | Onsets |
|---|---|---|---|---|---|---|
| Late tempo | 100.608 / 120.004 | 2 / 1 | 0 / 0 | 1 / 1 | 54 / 20 | 187 / 64 |
| Late silence | 120.008 / 120.007 | 1 / 1 | 1 / 0 | .6513 / 1 | 40 / 20 | 137 / 66 |
| Late syncopation | 108.706 / 120.007 | 2 / 1 | 0 / 0 | 1 / 1 | 57 / 20 | 197 / 66 |

| Case | Mode full / prefix | A window seconds full / prefix | B start seconds full / prefix | phase P95 ms full / prefix |
|---|---|---|---|---|
| Late tempo | Crossfade / PhraseAware | 16–32 / 2.456–10 | 0 / .448 | 0 / 10.197 |
| Late silence | Crossfade / PhraseAware | 26–32 / 2.456–10 | .448 / .448 | 0 / 10.232 |
| Late syncopation | Crossfade / PhraseAware | 16–32 / 2.456–10 | 0 / .448 | 0 / 10.232 |

A zero phase field does not establish measured alignment; fallback may
leave it unset. The near-identical silence BPM and identical B start do
not imply equivalent analysis. Duration and content fingerprint differ
in every case. Tempo, activity, beat/onset grid and planning results can
depend on evidence outside the available range. The tests assert material
differences with margins rather than pinning every floating-point value.

## Conservative experimental gate

GlobalAnalysisGate binds a source and caller-provided generation; the
caller must replace the binding on track/source replacement and compare
the generation before accepting any result. It waits for explicit finality
even when all declared bytes are available. It decodes the entire canonical
PCM16 WAV with P1, builds the existing sanitized mono PcmBuffer, and calls
the unchanged Analyzer. It never accepts a caller's partial result, never
synthesizes missing PCM and never reuses results across sources.
Unsupported input or insufficient PCM allocation budget returns
FullPathRequired; cancellation/truncation return explicit failure.
No production fallback has been wired in. The requested payload budget
includes interleaved and mono PCM; it excludes Analyzer's internal
allocations, metadata, allocator overhead and total RSS.

The gate test compares a finalized generated WAV with WavDecoder +
Analyzer: content/config hashes, duration, BPM, every beat timestamp,
and selected plan mode, positions and phase P95 are equal on that fixture.
Incomplete source, all bytes without finality, insufficient budget,
cancellation, truncated final source and replacement generation are
tested. The gate intentionally requires full PCM; it is not incremental
analysis and does not claim bounded total analysis memory.

## Remaining evidence

P0 documents global normalization, feature-map candidate selection,
harmonic/vocal analysis and full-source fingerprints. We have not
proved equivalent feature maps, arbitrary sparse window reconstruction,
all AnalysisResult fields, cache reuse, or audible transitions. A future
implementation needs finalized equivalent global evidence (including
configuration and source identity), equivalent feature-map inputs and
safe render-epoch window publication before opt-in production integration.
Android/device, network and production playback are untouched.
