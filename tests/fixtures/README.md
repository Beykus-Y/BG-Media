# Test fixtures

The files here are **original synthetic test signals**, not third-party music.

`decode_123.wav`, `decode_123.mp3` and `decode_123.flac` are the same 4-second,
44.1 kHz, stereo excerpt of the synthetic 123 BPM click track. They exist to
exercise miniaudio's WAV, MP3 and FLAC paths in `audio.miniaudio_decodes_wav_mp3_flac`.

`flac_window_synthetic.flac` is a one-second, mono, 44.1 kHz excerpt of that
same synthetic signal. It is a small positional FLAC test source for the P7b
experiment and contains no third-party music. Regenerate it with:

```sh
ffmpeg -y -i tests/fixtures/decode_123.wav -t 1 -ac 1 -ar 44100 \
  -c:a flac -compression_level 12 -blocksize 4096 \
  tests/fixtures/flac_window_synthetic.flac
```

The full analysis corpus is generated at test/runtime by
`tools/support/SyntheticSignals.cpp` and is not committed as large WAV files.
Use `bgmedia_fixturegen` to write the same material for manual listening:

```bash
build/windows/bin/bgmedia_fixturegen.exe fixtures
```

`minimal.vrm` is an original, tiny VRM 0.x GLB fixture created for this
repository. It contains a 22-node humanoid rig (21 mapped humanoid bones),
a single unskinned triangle, one material and no textures. It exercises GLB
chunk parsing, node hierarchy, VRM `extensions.VRM`, humanoid mapping, bounds
and the retargeter without depending on any licensed character.

In addition to the straight click tracks, the generated corpus includes
`offbeat_100.wav`, `ternary_66.wav`, `halftime_80.wav`, `shuffle_80.wav`,
`dense_hats_99.wav`, `syncopated_bass_100.wav` and `drift_80.wav`. These
signals cover the metric-level regressions and are original synthetic audio.

To regenerate the three encoded decoder fixtures from the generator output
(requires ffmpeg):

```powershell
ffmpeg -y -i fixtures\beat_123.wav -t 4 -ac 2 -c:a pcm_s16le tests\fixtures\decode_123.wav
ffmpeg -y -i fixtures\beat_123.wav -t 4 -ac 2 -c:a libmp3lame -b:a 128k tests\fixtures\decode_123.mp3
ffmpeg -y -i fixtures\beat_123.wav -t 4 -ac 2 -c:a flac tests\fixtures\decode_123.flac
```

The synthetic signals and fixtures are dedicated to the public domain under
CC0 1.0. The test code itself is covered by the repository MIT license.
