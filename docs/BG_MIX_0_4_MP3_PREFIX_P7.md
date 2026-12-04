# MP3 prefix decoder preflight (P7)

This opt-in unit-test experiment exercises the existing vendored miniaudio MP3
decoder through its custom VFS callback boundary. It uses the existing
`decode_123.mp3` synthetic fixture and `MiniaudioDecoder::decode` as the
full-file PCM oracle. It does not change the production adapter or playback.

## Reproduced result

On the fixture (65,245 encoded bytes; 44.1 kHz stereo), the smallest
non-final contiguous prefix found by the test that yielded the exact first
1,152 PCM frames was 1,297 available bytes. The VFS callback supplied 1,262
bytes to miniaudio; the difference is the 35-byte ID3 prefix skipped by the
decoder. The returned 2,304 float samples compared exactly to the first
1,152 stereo frames of the full-file decode. One byte less did not produce the
complete requested window. The first full window is one MP3 frame, not a
claim about later frames or an entire track.

At the successful prefix boundary, the sticky source callback status was
`WouldBlock`: miniaudio can return a full requested PCM window while its
compressed-byte reader also probes past currently available bytes. The
caller must retain both facts—requested frame count and source status—and
must not interpret `MA_SUCCESS`, a short read, or a PCM prefix alone as
whole-track or transition readiness. The companion one-byte-short final
source distinguishes source-side `EndOfFile` from non-final `WouldBlock`; the
decoder itself does not preserve that distinction.

The test's VFS denies end-relative seek and reports unknown size for a
non-final source. That avoids fabricating a final length. Miniaudio's MP3
bridge drops the `ma_result` returned by VFS read (`ma_mp3_dr_callback__read`)
and passes only the byte count into dr_mp3. dr_mp3 sets its internal `atEnd`
flag after a zero-byte read (`ma_dr_mp3_decode_next_frame_ex__callbacks`).
Therefore a decoder instance that has observed shortage must be discarded;
this test opens a fresh decoder per immutable prefix. It does not prove that
an already-used decoder can resume after growth. A known-full-length source
can also cause end-relative reads/seeks during MP3 initialization; this test
does not claim support for that mode, hidden index construction, arbitrary
seek, VBR, gapless delay/padding, or malformed ID3 variants.

The experiment is worker/test-thread only. It does not establish earlier
deck readiness, full decoder parity, resampler/WSOLA coverage, transition
readiness, audio output, Android behavior, performance improvement, or safe
production integration. Global analysis remains on the full-file path.

Run on a host with miniaudio enabled:

```sh
bgmedia_tests audio.mp3_prefix_window_experiment
```
