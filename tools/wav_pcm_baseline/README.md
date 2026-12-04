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
