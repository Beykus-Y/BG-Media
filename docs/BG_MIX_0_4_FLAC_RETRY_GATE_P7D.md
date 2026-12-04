# P7d: FLAC missing-range retry gate

This test-only experiment evaluates one caller-side policy on the existing deterministic fixture. It does not change decoder code, miniaudio/VFS integration, playback, CMake, or Android. The local experiment is based on P7c PR #103 at `c9a6b9a9ccadfd0458cf450c72daf7843d3acb11`; it is intentionally not published separately while that test file is unmerged.

## Policy and comparison

Each `WouldBlock` callback records the byte interval not supplied by the positional source. The experimental gate remembers the maximum end offset among all such intervals observed in that open and retries only after the monotone available-byte watermark reaches it. A duplicate notification at an unchanged watermark never reopens. A finality change permits one classification retry, a new seek epoch invalidates the prior watermark, and cancellation blocks attempts until explicit resume. The baseline retries once at every distinct newly published extent. Both policies receive the same extents and decode the same target range; every returned PCM sample is checked against the full-file `MiniaudioDecoder` oracle.

Fixture: `flac_window_synthetic.flac`, 24,715 compressed bytes, mono 44.1 kHz, 44,100 PCM frames. Target: `[33,075, 34,099)` (1,024 frames). First prefix is 8,542 bytes. Fine feed publishes that prefix, 50%, 75%, 95%, and full size, with duplicate notifications between growths. The first attempt observed missing intervals through byte **23,434**, so the gate retried at the ordinary 95% watermark (**23,479**) without waiting for finality.

| Fine feed | Opens before exact PCM | Callback bytes read | First exact PCM watermark |
| --- | ---: | ---: | ---: |
| Baseline, retry every new extent | 4 | 159,861 | 23,479 bytes |
| Missing-range gate | 2 | 16,013 | 23,479 bytes |

Both first produced exact PCM after the same **14,937 newly published bytes** beyond the first prefix; the gate removed two failed opens and 143,848 bytes of repeated callback reads on this feed. These are bytes returned to decoder callbacks, not disk I/O or elapsed time. No latency timer was collected.

The coarse feed publishes 8,542 bytes, then 24,459 bytes, then final size. Both policies open twice, read 16,013 callback bytes, and reach the same first exact PCM watermark (24,459 bytes): **no improvement** when each growth already crosses the observed gaps.

Repeated no-growth notifications do not cause retries. The focused policy test also verifies waiting until the observed missing watermark, a same-byte finality change, EOF de-duplication, a new seek epoch, and cancellation followed by explicit resume. Existing P7c tests continue to cover actual fixture cancellation, truncation versus `WouldBlock`, legal declared-end reads, and exact PCM after a fresh open.

## Limits

This policy reduced redundant retries in the tested delivery schedule, but did not make the decoder produce PCM earlier than the same 95% input watermark. The maximum observed gap can be driven by any miniaudio callback read, including a read whose relationship to the requested PCM window the decoder does not expose. The experiment therefore does not prove that this byte watermark is a general readiness boundary. The callback status is also a test-side side channel; the current miniaudio FLAC API does not return it as a resumable decoder result. Keep native FLAC off by default for growing sources until the decoder adapter can report a semantically reliable required range and the same policy is validated across seek targets and FLAC profiles.

Reproduce on the local P7d commit, which is based on the unmerged PR #103 head:

```sh
cmake -S . -B /tmp/bgmedia-p7d-build -DBGMEDIA_BUILD_TESTS=ON -DBGMEDIA_BUILD_DESKTOP=OFF -DBGMEDIA_FETCH_SDL3=OFF -DBGMEDIA_FETCH_VOX_DEPS=OFF
cmake --build /tmp/bgmedia-p7d-build --target bgmedia_tests -j2
/tmp/bgmedia-p7d-build/bin/bgmedia_tests audio.flac_same_window_reopen_read_byte_accounting
/tmp/bgmedia-p7d-build/bin/bgmedia_tests audio.flac_missing_range_retry_gate_ab
/tmp/bgmedia-p7d-build/bin/bgmedia_tests audio.flac_missing_range_retry_gate_cancel_final_and_seek
```
