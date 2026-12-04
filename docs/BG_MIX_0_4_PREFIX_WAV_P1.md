# #87 P1 — local positional WAV experiment

Reference dev: `ba0eb9d763220418cf155c67c370c1697ec9cde6`.
See [P0](BG_MIX_0_4_STREAMING_P0.md) for why first PCM is not deck readiness.

## Contract

The experimental namespace contains `ByteSource`, `LocalPrefixSource`
and `PrefixWavDecoder`. They are additive and not called by playback.
The host flushes the file, publishes an immutable contiguous byte prefix
[0, availableBytes), and may provide the total length or mark the source
final. Both publish and read belong to one serialized worker. Known length
cannot decrease/change; a finalized truncated source produces an error in
the WAV decoder. No polling or waiting for growth is performed by the reader.
A read within the advertised prefix that fails physically is an error.
The contract intentionally excludes sparse ranges and unknown WAV header
sizes; those need a subsequent source implementation/protocol.

Read results carry status and count: Ok (complete request), WouldBlock
(temporarily missing bytes), EndOfFile (logical end), Cancelled, Error,
Unsupported. A partial read can contain valid prefix bytes/frames. Consumers
must use the count and retry at the next position, not equate shortage with
EOF. PCM reads use position in native frames, not a hidden cursor: a seek
to an unavailable position doesn't discard the previous position or block.
A truncated final file is not a successful short WAV.

Supported subset: little-endian RIFF/WAVE with canonical 44-byte header,
16-byte PCM fmt, immediately followed by data, signed 16-bit interleaved
mono/stereo, 1000–768000 Hz, consistent block alignment, byte rate and
declared RIFF/data sizes. Header declares final PCM duration even when
physical file length is unknown. Empty data, inconsistent sizes and
truncation fail. Additional WAV layouts, PCM8/24/32, float, extensible,
RF64 and compressed formats explicitly return Unsupported; existing full
decoders remain unchanged and can be selected by a future opt-in host.
No automatic fallback or readiness indication has been wired into playback.

Header read requires 44 bytes. Decoder retains only metadata; reads use
4096-byte stack scratch and caller-owned output storage; no whole-track
allocation, cache, resampling, or global analysis. The local source opens
and reads the file per request; it may perform filesystem I/O and allocate
in the standard library, so it must never run on an audio callback.
Cancellation is checked before/after each bounded read; it cannot interrupt
an already-blocked OS file operation. The output can contain completed
frames from earlier blocks on cancellation; caller decides whether to keep
them. Published prefixes must never be overwritten or shrunk.

## Reproduce

```sh
cmake -S . -B build/p1 -DCMAKE_BUILD_TYPE=Release -DBGMEDIA_BUILD_DESKTOP=OFF
cmake --build build/p1 --parallel
build/p1/bin/bgmedia_tests audio.prefix_
ctest --test-dir build/p1 --output-on-failure
```

The tests generate canonical deterministic 3000-frame PCM16 WAVs, including
signed extrema, mono and stereo. They use actual append/flush on local files
and byte-position publication, repeat a read after partial header/frame,
seek backwards and forwards, read past available/end, finalize truncation,
reject invalid alignment and distinguish unsupported valid PCM8. They check
known/unknown source length, cancellation before open/read and during a
multi-block read, and resume from completed frames. Both full-file and
incrementally assembled samples are compared **exactly** against the core
WavDecoder and (when built) the actual full miniaudio decoder.

Linux x86_64, GCC 14.2 Release: with a 12,044-byte stereo file, at 47 bytes
available the read returned WouldBlock with zero complete frames. At 49
published bytes it returned precisely one correct stereo frame and
WouldBlock for the remainder of a two-frame request. At that instant the
rest of the file had not been appended. Two observed timings of the
append+publish+read step were 11.2 and 5.5 microseconds (known and unknown
length cases, not a percentile or decoder throughput benchmark). This is
**first correct PCM**, not first audible output or readiness of N+1.
No claim of lower total PCM/RSS for MixSession; the caller's buffer is
outside the prototype's 4096-byte scratch bound.

## Open gates

No production MixEngine, planner, session, AutoMix, JNI, network, or
provider path is modified. No RT use, Android/device testing, compressed
codec seek/preroll, sparse range support, finalized analysis parity or
transition equivalence has been attempted. Before integrating a source
with playback, prove equivalent global analysis/feature identity and
bounded immutable PCM window lifetimes (including retired epochs) with
explicit fallback to the full path, as described in P0. #87 remains open.
