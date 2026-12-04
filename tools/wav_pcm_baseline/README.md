# Synthetic WAV PCM baseline

Opt-in native host benchmark. The Windows workflow runs when this directory or
its workflow changes in a PR, or on explicit dispatch. Normal builds and CTest
do not enable the target.

```sh
python tools/wav_pcm_baseline/generate_fixture.py p6c.wav
cmake -S . -B build/wav-baseline -DCMAKE_BUILD_TYPE=Release -DBGMEDIA_BUILD_TOOLS=ON -DBGMEDIA_BUILD_TESTS=OFF -DBGMEDIA_BUILD_DESKTOP=OFF -DBGMEDIA_BUILD_MINIAUDIO=ON -DBGMEDIA_BUILD_WAV_PCM_BASELINE=ON
cmake --build build/wav-baseline --config Release --target bgmedia_wav_pcm_baseline
```

Run `bgmedia_wav_pcm_baseline p6c.wav` from the generated binary directory (add
`.exe` on Windows). The generator verifies the existing P6c SHA-256. A is the
ordinary full miniaudio call on the final file; B opens the same file behind
a published non-final 4,096-frame prefix. Oracle checking and publication are
outside the timer. The log contains the 31 paired rows and median/nearest-rank
P95 per arm and for paired differences, not limits enforced by a test.

The returned output vector and its capacity are not total PCM peak or RSS.
Callback bytes are recorded only for B, not physical I/O. OS cache state is
uncontrolled. These are decoder-call measurements, not source-arrival time,
deck/transition readiness, first sound, or Android performance.

The same run then prints a deterministic staged-availability check over the
same P6c file: a 43-byte non-final header, a non-final prefix containing 4,095
stereo frames, a non-final prefix containing 4,096 frames, then the final full
extent. No sleeps or network source are involved. At 4,095 frames the decoder
must return `WouldBlock` with 4,095 complete frames and leave the final frame
untouched; the window is not ready. At 4,096 frames it must return `Ok`, and
those PCM samples are compared bitwise with the complete `WavDecoder` oracle.
Only after publishing final does the full miniaudio arm run and compare the
same window bitwise. Per-stage bytes count bytes actually returned by the
positional `ByteSource`; the full decoder does not use that counter. `api_us`
is local call time, not source-arrival latency. The sequence does not measure
first sound, deck/transition readiness, product benefit, Android behavior, RSS,
or total retained PCM.
