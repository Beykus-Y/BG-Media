# P7c: FLAC reopen read accounting and EOF boundary

This test-only experiment extends the existing synthetic FLAC positional-window harness. It does not modify production decoding, CMake, miniaudio, playback, or Android code.

## Repeated reads across growth

Fixture: `flac_window_synthetic.flac`, 24,715 bytes, mono 44.1 kHz, 44,100 PCM frames. The test asks for PCM frames `[33,075, 34,099)` four times, each with a new miniaudio decoder. The source knows the full declared byte length from the first attempt while only a prefix is published:

| Open | Available compressed bytes | Callback | Frames | Source calls | Bytes returned | Unique source offsets | Re-read bytes |
| ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: |
| 1 | 8,542 | `WouldBlock` | 0 | 75 | 3,675 | 306 | 3,369 |
| 2 | 12,357 | `WouldBlock` | 0 | 82 | 113,124 | 4,121 | 109,003 |
| 3 | 18,536 | `WouldBlock` | 0 | 27 | 30,724 | 10,300 | 20,424 |
| 4 | 24,715 | `Ok` | 1,024 | 14 | 12,338 | 9,659 | 2,679 |
| **Total** | three growths | — | **1,024 exact** | **198** | **159,861** | **15,171** | **144,690** |

The source-byte column sums bytes actually returned by `ByteSource::readAt` to miniaudio callbacks, including metadata and seeks. “Unique source offsets” is the union of byte ranges delivered over the whole series; re-read bytes are total delivered minus that union. Thus the total includes repeats within an open as well as across reopened decoders. The total re-read count is greater than the sum of per-open re-read counts because it also counts bytes seen in earlier opens. Each attempt starts from a new decoder and a fresh output vector; partial attempts published no frames, and the final 1,024 samples match the full-file decoder oracle exactly. No timing or physical disk-I/O claim is made.

## EOF, shortage and cancellation

At the same source prefix (`availableBytes=8,542`, `totalBytes=24,715`), a non-final source reports `WouldBlock` for a request beginning at PCM frame 33,075. Marking that exact prefix final while keeping the known full declared length reports `EndOfFile`; it returns zero frames because the requested range lies inside the declared 44,100-frame stream but its compressed data is absent. A request beginning at frame 44,100, exactly the declared PCM end, also returns zero frames and an EOF callback; that zero-frame result is legal because its requested start is at the known PCM end. The callback status alone does not distinguish these two EOF outcomes: the caller must compare the requested frame interval and returned frame count against the declared PCM frame count. The current miniaudio FLAC decode path does not expose the VFS callback status directly, so this distinction remains caller-side evidence, not a backend result.

The test also arms a cooperative source callback cancellation during the same window request. The callback side-channel records `Cancelled`; after clearing cancellation, a fresh decoder returns the exact oracle range. It does not establish safe in-place resumption of a cancelled or starved decoder.

Run the focused tests with:

```sh
bgmedia_tests audio.flac_same_window_reopen_read_byte_accounting
bgmedia_tests audio.flac_known_length_truncation_cancel_and_declared_eof
```

All observations use this one deterministic fixture and test-side positional source. They do not establish behavior for other FLAC profiles, network input, production readiness, memory bounds, or real playback.
