# Resampler coefficient cache (A7)

At `3bbf520`, `PcmTrack::resampled` rebuilt its Kaiser-windowed sinc polyphase
coefficient vector on each rate conversion. The render callback does not call
this function: `MixEngine.cpp` resamples when decks are prepared on the control
side, while `render()` only reads prepared PCM.

This change caches immutable coefficient tables only for 44.1→48 kHz and
48→44.1 kHz. The table formula, 24 half-taps, 512 phases, cutoff, normalization,
interpolation and output convolution remain the same. Other sample-rate pairs
retain per-call table generation. A warm cache lookup still invokes the same
33 cancellation checkpoints used by the old phase-generation loop, preserving
the existing cancellation cadence; a competing worker does not wait for a
table build and instead generates a cancellable local table.

## Bounds and threading

The two fixed tables contain 53,352 floats, 213,408 bytes (208.4 KiB) total;
the complete cache object, including atomic state and alignment, is compile-time
capped at 224 KiB. It lives in a fixed-size cache with no heap allocation. A table is written by
one worker while its state is `Building`, then published with a release store
and consumed after an acquire load. Published data is never changed. No lock is
used. The cache is not accessed from `MixEngine::render`; that callback has no
new allocations, locks or coefficient work.

If cancellation interrupts the first build, the cache claim resets without
publishing partial data. A later worker can retry. If another worker is already
building a table, callers take the existing direct-generation path rather than
waiting. This bounds resident cache memory but can temporarily add one local
table allocation per contending conversion.

## Verification

The new deterministic test compares complete output vectors for both cached
directions against a direct-table reference, checks pre-cache representative
PCM values, exact table equality and pointer reuse, direct fallback for an
unlisted pair, both distinct rate entries, the 213,408-byte cap and cancelled
initialization followed by successful retry. The existing
`mix.pcm_resampler_can_cancel_in_inner_loop` test also verifies the warm path
keeps its previous cancellation-check cadence.

An opt-in, standalone table-only benchmark can be compiled without CMake:

```sh
g++ -std=c++20 -O3 -DNDEBUG -I. tools/resample_coefficient_bench.cpp -o /tmp/resample_coefficient_bench
/tmp/resample_coefficient_bench
```

On Linux x86_64, GCC 14.2, AMD EPYC 9V74 (three CPUs visible), 40 samples per
direction reported:

| Pair | Table floats | Direct build + allocation P50 / P95 | Warm table lookup P50 / P95 |
| --- | ---: | ---: | ---: |
| 44.1→48 kHz | 25,650 | 1,722 / 2,340 μs | 6.05 / 7.41 ns |
| 48→44.1 kHz | 27,702 | 1,864 / 1,994 μs | 5.49 / 6.10 ns |

The timings cover only coefficient-table preparation and lookup. They exclude
the PCM convolution, output allocation, cache initialization and caller
checkpoint callback; the lookup includes the benchmark's no-inline wrapper to
prevent compiler hoisting. They are one host microbenchmark, not a CI threshold
or an end-to-end speedup claim. No Android benchmark was run.
