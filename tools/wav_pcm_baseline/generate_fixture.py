"""Generate the synthetic BG-Media P6c fixture; no external audio."""
import hashlib
import pathlib
import struct
import sys
import wave

path = pathlib.Path(sys.argv[1])
with wave.open(str(path), "wb") as wav:
    wav.setnchannels(2)
    wav.setsampwidth(2)
    wav.setframerate(44100)
    frames = bytearray()
    for i in range(176400):
        sample = int(12000 * (((i % 882) / 881) * 2 - 1))
        frames += struct.pack("<hh", sample, -sample)
    wav.writeframes(frames)
digest = hashlib.sha256(path.read_bytes()).hexdigest()
expected = "5f5edc5f18906f416248932c56e5c4e617bebbbf76c453fa481bcfb52740af5b"
if digest != expected:
    raise SystemExit(f"unexpected synthetic WAV SHA-256: {digest}")
print(f"fixture_sha256={digest}")
