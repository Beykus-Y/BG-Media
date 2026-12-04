# #87 P2 — bounded native PCM windows (experiment)

Base dev: `6c0d94eec55419e6de90a8816f20acea82ac668c`.
See [P0](BG_MIX_0_4_STREAMING_P0.md) and [P1](BG_MIX_0_4_PREFIX_WAV_P1.md).

## Contract and lifetime

`experimental::PcmWindowCache` is a serialized, non-reentrant worker-side
consumer of the positional P1 source/decoder. It is not used by AutoMix or
any render callback. Bind a shared source, then request a nonempty exact
range in native frames (no resampling). An Ok result owns an immutable
window and exposes a subspan for the requested range; keep the owner alive
as long as the span is read. No partial window is published on starvation,
error or cancellation. The caller retries the entire request. A range
crossing logical EOF returns EOF, not a partially filled window. Before
returning a cached hit we also validate the decoder's current source
extent, so final truncation is not masked by cached data.

Contained requests hit an existing window; a partially overlapping
request that is not contained is decoded anew, not stitched across
windows. The index is MRU-first, with eviction of least-recently-used
unpinned windows. Pinned windows are never freed on eviction. If there is
no room, BudgetExceeded is explicit; other status results are WouldBlock,
EndOfFile, Cancelled, Error and Unsupported. Budget rejection can occur
before a missing-range read, and eviction may precede an unsuccessful fill.
No implicit zero padding or fallback to a simpler transition.

Budget is exact allocated interleaved float payload bytes:
`frames * channels * sizeof(float)`, including the requested allocation
during fill and all surviving old-generation windows. A unique float array
has no hidden vector capacity. Admission checks multiplication and
remaining budget before allocating. Every indexed entry has a lifetime
weak reference; on bind/unbind, its index owner is dropped, but a snapshot
held by the caller remains valid and charged until its last strong owner
is released. Old-generation windows cannot hit. Expired records are pruned
before admission; an externally retained weak observer cannot resurrect
an expired allocation. The per-cache budget does not cover metadata,
P1's 4096-byte decoder scratch, other caches, full reference PCM, allocator
overhead or total process RSS. The cache must outlive its budget domain;
a snapshot can outlive the cache, but a new cache is an independent budget.

All lookup, binding, reading, allocation, eviction and ownership release
are worker/control-side operations. A snapshot's const sample data can be
read while its ownership is retained, but shared_ptr operations and cache
calls are not claimed RT-safe. Publication to a render epoch, cross-thread
source synchronization and epoch reclamation are future work.

## Reproduce

```sh
cmake -S . -B build/p2 -DCMAKE_BUILD_TYPE=Release -DBGMEDIA_BUILD_DESKTOP=OFF
cmake --build build/p2 --parallel
build/p2/bin/bgmedia_tests audio.pcm_window_
ctest --test-dir build/p2 --output-on-failure
for i in $(seq 1 10); do
  build/p2/bin/bgmedia_tests audio.pcm_window_repeated_read_measurement
done
```

Five new cases test exact sample equality to a full WavDecoder on
deterministic PCM16 mono/stereo fixtures, overlap/contained windows,
forward/backward seeks, LRU, bounded eviction, pinned and retired
snapshots across bind/unbind, an independently held strong owner, partial
header/frame retry, cancellation before hit and during a multi-block fill,
invalid/unsupported source and logical EOF. Finalized truncation is rejected
even on a previously cached range. Existing P1 tests also remain enabled
(including parity against the real full miniaudio decoder).

Linux x86_64 GCC 14.2 Release: 5/5 P2 tests and 28/28 CTest groups
passed. Separate ASan+UBSan build of the audio-only test runner (without
miniaudio) also passed all 5 P2 tests, no sanitizer findings.

## Same-PCM repeated-read trace

A 3000-frame, 44100 Hz stereo PCM16 fixture (12,044 bytes including header).
Both paths request the same sequence 1000 times:
(100,128), (200,128), (120,64), (100,128), (200,128), where each pair
is (start frame, frame count). Each request checks exact samples against
the full decoder; the reference is decoded before timing. Direct P1 reuses
a 1024-byte output buffer; P2 has a 2048-byte budget and returns a retained
view; no extra output copy. Byte counts are bytes returned by ByteSource,
not physical disk or network traffic.

| Metric | Direct P1 | P2 cache |
| --- | ---: | ---: |
| Requests | 5000 | 5000 |
| Source bytes (including 44-byte header) | 2,304,044 | 1,068 |
| Source read calls | 5001 | 3 |
| Cache hits | N/A | 4998 |
| Peak retained PCM payload (bytes) | 1024 | 2048 |
| Wall time median, ms (10 runs) | 14.6428 | 0.629925 |
| Wall time range, ms | 14.3059–16.0096 | 0.599274–1.03571 |

Raw direct ms: 14.5174, 14.8853, 14.5668, 14.6186, 14.667, 14.9249,
14.5899, 14.3059, 14.6872, 16.0096.
Raw cached ms: 0.599274, 0.631061, 0.720888, 0.605453, 0.700987, 0.630601,
0.602478, 0.629249, 0.619975, 1.03571.

These are local repeated-range measurements after builds finished, direct
then cache in each process, not cold OS cache, device latency, production
throughput, global analysis latency or RSS. The repeated workload favors
cache reuse and **retains more PCM** than direct reads on this trace.

## Not established

Local window equality does not prove global BG Beat or feature-map
equivalence. P0 documents whole-track identity/hash, global tempo,
loudness normalization, vocal/harmonic analysis and candidate ranking;
these still require the existing full path. The next step is to establish
equivalent finalized analysis and a production lifetime/epoch model before
any opt-in playback connection. No MixEngine, planner, AutoMix, session,
JNI, BeyGram, provider, network or RT code changed. Android and audible
playback/device underruns not tested. #87 remains open.
