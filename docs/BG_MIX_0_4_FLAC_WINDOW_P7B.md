# Native FLAC positional-window experiment (P7b)

This standalone unit-test experiment uses the repository's synthetic one-second
mono FLAC fixture. A full `MiniaudioDecoder` decode is the PCM oracle. The
experimental path opens the same compressed bytes through miniaudio's public
custom VFS callbacks, seeks to PCM frame offsets, and reads selected windows.
No production playback, AutoMix, render, vendor library, or Android code is
changed.

## Verified on the fixture

- Fixture size is 24,715 bytes; the first audio frame starts at byte 8,286.
- Five requested windows, including overlapping ranges, matched the full-file
  oracle sample-for-sample.
- The fixture has 4,096-sample FLAC blocks. The request at frame 12,345 is 57
  samples into its block, so the test covers an interior-frame seek.
- With bytes available only through byte 8,542, a later seek/read encounters a
  source-side `WouldBlock`. After publishing the complete source, the test
  closes that decoder, creates a new one, retries at the same PCM frame, and
  confirms exact sample parity.
- With the same available byte prefix marked final and truncated, the VFS
  callback records `EndOfFile`. The decoder-facing seek/read outcome is the
  same failure/short-read as for `WouldBlock`.

## Callback boundary

The test maps `ByteSource::readAt` through miniaudio's public VFS read/seek/tell
callbacks. Those callbacks can carry a status, but miniaudio's FLAC adapter
converts its internal read callback to a byte count and discards the callback's
`ma_result`. The test therefore keeps a sticky status beside the decoder and
uses it to distinguish temporary shortage from a final truncated source. The
decoder itself does not expose that distinction. The failed decoder is
discarded; this experiment does not claim that resuming its partially consumed
FLAC state is safe.

The harness runs on a worker/test thread, not a render callback. It covers this
one deterministic native FLAC fixture and does not establish streaming
readiness, bounded production memory, audio output, or behavior for other FLAC
profiles and containers. It records fixture bytes and frame offsets only; no
latency claim is made.

Run the focused test with:

```sh
bgmedia_tests audio.flac_position_windows_growth_and_shortage
```
