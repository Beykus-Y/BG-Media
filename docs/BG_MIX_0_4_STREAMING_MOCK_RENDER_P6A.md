# Streaming mock-render experiment (P6a)

This is a test-only vertical slice. It exercises the existing experimental
components from a growing local canonical WAV through `PcmWindowCache`, exact
PCM coverage proof, and `RenderWindowEpochs` into a mock consumer. It is not
connected to production playback, AutoMix, DSP, JNI, Android, or a real audio
callback.

## Fixture and result

The fixture is a deterministic 4-second, mono, 44.1 kHz, 16-bit PCM WAV made
from the shared click-track signal. A normal `WavDecoder` decodes the complete
file as the reference. The experiment appends the same file in stages and
compares each requested window sample-for-sample against that reference.

The test confirmed two adjacent 4,096-frame windows (8,192 frames total).
The first complete PCM window was available after 8,236 bytes had been
appended/published: the 44-byte canonical header plus 4,096 16-bit samples.
Two local append/publish/read runs printed 31.808 and 31.207 microseconds,
respectively, from the start of the first append through successful cache
read. These are host-side fixture observations, not a latency guarantee or a
deck-readiness measurement.

With only the first window present, requesting the second returned
`WouldBlock`; exact coverage proof for both windows also returned `WouldBlock`.
The empty mock-render fallback left the cursor and rendered-start list
unchanged. Once the second window arrived, the exact contiguous interval was
proven and both windows were published. A generation change after acquiring
the first window let that immutable borrow finish; the mock consumer held only
a raw const pointer. Owner weak references remained live through the epoch and
expired only after control-side `reclaim()`. The queued old-generation window
then fell back empty and did not advance the cursor. An explicit seek to frame
12,288 in the new generation produced a window matching the full decoder and
was consumed at exactly that frame. The sequence of consumed starts was
`0, 12288`.

After the source supplied all bytes but was still marked non-final, the global
analysis gate continued to return `AwaitFinalSource`, despite the two already
confirmed PCM windows. After final publication it returned the same content
hash as analysis of the ordinary full-file decode. Thus this experiment does
not treat local PCM coverage as proof that global analysis or a complete mix
plan is ready.

## Scope and limitations

The source is a deterministic local growing-file fixture, not an HTTP or
provider stream. It covers canonical PCM16 WAV only. The mock consumer is
single-threaded and does not output audio; this test does not prove platform
callback behavior, scheduling, underruns, transition quality, or production
readiness. The 4,096-frame windows are fixture choices and do not establish
WSOLA overlap, lookahead, resampler, or other DSP access requirements. The
existing full-analysis fallback remains required until a separate proof shows
when every global input is complete and current.

Run the focused test with:

```sh
bgmedia_tests audio.streaming_mock_render_
```
