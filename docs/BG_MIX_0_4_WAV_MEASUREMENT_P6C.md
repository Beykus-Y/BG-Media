# P6c: full WAV versus first PCM window baseline

## Scope and input

This is a host-side baseline for later A/B work. It does not modify the decoder, cache, playback, planner, or CMake. It compares the existing full-file `MiniaudioDecoder` API against the experimental `PrefixWavDecoder` on the same canonical PCM WAV and verifies the limited output against the full decode.

The input was generated locally, without external audio: 4 seconds, stereo PCM16 little-endian, 44,100 Hz, 176,400 frames. Each channel is an opposing deterministic ramp repeated every 882 samples. The file is exactly 705,644 bytes; SHA-256 is `5f5edc5f18906f416248932c56e5c4e617bebbbf76c453fa481bcfb52740af5b`.

Recreate the fixture with Python's standard library:

```sh
python3 - <<'PY'
import struct, wave
path = "/tmp/bgmedia_p6c_synthetic.wav"
with wave.open(path, "wb") as w:
    w.setnchannels(2)
    w.setsampwidth(2)
    w.setframerate(44100)
    frames = bytearray()
    for i in range(176400):
        sample = int(12000 * (((i % 882) / 881) * 2 - 1))
        frames += struct.pack("<hh", sample, -sample)
    w.writeframes(frames)
PY
sha256sum /tmp/bgmedia_p6c_synthetic.wav
```

## Method

Build was configured from dev `541d4d129d0df1b906b7e85ac85a8d1e0165dbf7` using:

```sh
cmake -S . -B /tmp/bgmedia-p6c-build \
  -DBGMEDIA_BUILD_TESTS=ON -DBGMEDIA_BUILD_DESKTOP=OFF \
  -DBGMEDIA_FETCH_SDL3=OFF -DBGMEDIA_FETCH_VOX_DEPS=OFF
cmake --build /tmp/bgmedia-p6c-build --target bgmedia_tests -j2
```

An untracked temporary C++ driver linked `libbgmedia_miniaudio.a` and `libbgmedia_core.a`. It decoded the full WAV once to establish the oracle, warmed each path once, then ran 31 interleaved full/limited measurements (alternating order). It timed each call with `steady_clock`; full calls included opening and decoding the entire file, while limited calls included opening the WAV header and reading the first 4,096 frames after the caller had published the complete local source. Every limited output was compared sample-for-sample to the corresponding full-decode prefix. P50 is the middle sorted observation; P95 uses nearest-rank (`ceil(0.95*N)`). The full driver is included below so the timing run can be repeated without adding a repository harness.

The limited path's source-byte count comes from the `ByteSource` wrapper and is the exact number of bytes returned to the decoder. Separate one-call Linux `strace` observations counted successful `read`/`pread64` return values for this file; syscall tracing was not enabled during timing. Kernel reads include stream buffering/re-reads and do not mean physical storage traffic.

## Results

| Path | Run A P50 / P95 | Run B P50 / P95 | Input and output bytes/frames |
| --- | ---: | ---: | --- |
| Full `MiniaudioDecoder::decode` | 157.377 / 389.027 µs | 147.813 / 200.672 µs | Input file is 705,644 B; output is 176,400 frames / 1,411,200 B float PCM |
| First `PrefixWavDecoder` window | 16.364 / 25.088 µs | 16.295 / 28.483 µs | ByteSource returned 16,428 B; output is 4,096 frames / 32,768 B float PCM |

The first complete correct 4,096-frame PCM block had the same P50/P95 as its limited-path call in each run. The block is about 92.9 ms of audio. This measures when that requested PCM block is returned by the decoder API; it does not measure first sound or device output. The limited block matched the full decoder exactly.

Timing is not stable enough here to serve as a performance claim: full-path P95 moved between runs, and page-cache and host scheduling were uncontrolled. No speedup percentage or cold/warm-cache conclusion is drawn. The repeatable baseline from this experiment is bytes and exact PCM parity; treat the timings as diagnostic observations only.

For one separately traced call, `strace -f -yy -e trace=read,pread64` observed 714,968 successful file-read bytes (176 calls) for the full path and 40,955 (5 calls) for the limited path. The latter exceeds the 16,428 bytes returned by `ByteSource` because local stream reads buffer more bytes than the source API supplies to the decoder. Both numbers are Linux syscall observations, not disk I/O counters.

## Limits

- Timings are two runs of the same documented driver, each with one path warmup and 31 interleaved observations. The OS page-cache state was not inspected or controlled; these are not cold-cache results. Both runs are recorded to show the observed spread.
- The decoder input is a local file with its entire extent published. This measures prefix access behavior, not a network source or a deck's readiness.
- The full decoder API returns only after whole-file decoding. It does not expose a timestamp for its internal first decoded sample, so no full-versus-first-sample latency comparison is claimed.
- No RSS, device underruns, actual audio output, WSOLA, or production playback were measured. The sample and measurements do not predict other WAV encodings, file systems, or Android behavior.
- No benchmark harness or production code is added by this slice; the timing driver is included below as documentation for reproduction.

## Checks

On Linux, a clean build of `bgmedia_tests` from the stated dev SHA succeeded. The focused existing tests `audio.prefix_wav_full_matches_existing_decoders` and `audio.prefix_wav_growing_seek_retry_and_eof` passed. The latter's growing-source fixture also prints its own first-correct-frame timing; that is a separate test observation and is not mixed into the table above.

## Timing driver

Save this as `/tmp/p6c_wav_bench.cpp` and compile/run after the build above:

```sh
c++ -O3 -DNDEBUG -std=c++20 -Iinclude -Isrc \
  -Iadapters/miniaudio/include -Ithird_party/miniaudio \
  /tmp/p6c_wav_bench.cpp \
  /tmp/bgmedia-p6c-build/adapters/miniaudio/libbgmedia_miniaudio.a \
  /tmp/bgmedia-p6c-build/libbgmedia_core.a -ldl -o /tmp/p6c_wav_bench
/tmp/p6c_wav_bench /tmp/bgmedia_p6c_synthetic.wav
```

```cpp
#include "bgmedia/audio/MiniaudioDecoder.hpp"
#include "bgmedia/audio/experimental/PrefixWavDecoder.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <vector>

using namespace bgmedia;
using namespace bgmedia::experimental;

struct CountSource final : ByteSource {
    LocalPrefixSource local;
    std::size_t bytes = 0;
    explicit CountSource(const std::filesystem::path& path) : local(path) {}
    SourceExtent extent() const noexcept override { return local.extent(); }
    ByteRead readAt(std::uint64_t offset, std::span<std::byte> output,
                    std::stop_token stop = {}) override {
        auto result = local.readAt(offset, output, stop);
        bytes += result.bytes;
        return result;
    }
};

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::filesystem::path path = argv[1];
    constexpr std::size_t repeats = 31, prefixFrames = 4096;
    MiniaudioDecoder fullDecoder;
    const auto oracle = fullDecoder.decode(path);
    if (!oracle.ok || oracle.audio.channels != 2 || oracle.audio.sampleRate != 44100) return 3;

    std::vector<double> fullUs, limitedUs;
    std::size_t sourceBytes = 0, fullPcmBytes = 0, limitedPcmBytes = 0;
    auto full = [&] {
        const auto start = std::chrono::steady_clock::now();
        const auto result = fullDecoder.decode(path);
        const auto end = std::chrono::steady_clock::now();
        if (!result.ok || result.audio.samples != oracle.audio.samples) return -1.0;
        fullPcmBytes = result.audio.samples.size() * sizeof(float);
        return std::chrono::duration<double, std::micro>(end - start).count();
    };
    auto limited = [&] {
        CountSource source(path);
        const auto size = std::filesystem::file_size(path);
        if (!source.local.publish({size, size, true})) return -1.0;
        PrefixWavDecoder decoder(source);
        const auto start = std::chrono::steady_clock::now();
        if (decoder.open() != ReadStatus::Ok || !decoder.info()) return -1.0;
        std::vector<float> pcm(prefixFrames * decoder.info()->channels);
        const auto read = decoder.readFrames(0, pcm);
        const auto end = std::chrono::steady_clock::now();
        if (read.status != ReadStatus::Ok || read.frames != prefixFrames ||
            !std::equal(pcm.begin(), pcm.end(), oracle.audio.samples.begin())) return -1.0;
        sourceBytes = source.bytes;
        limitedPcmBytes = pcm.size() * sizeof(float);
        return std::chrono::duration<double, std::micro>(end - start).count();
    };

    if (full() < 0 || limited() < 0) return 4; // untimed path warmups
    for (std::size_t i = 0; i < repeats; ++i) {
        if (i % 2 == 0) { fullUs.push_back(full()); limitedUs.push_back(limited()); }
        else { limitedUs.push_back(limited()); fullUs.push_back(full()); }
    }
    auto stats = [](std::vector<double> values) {
        std::sort(values.begin(), values.end());
        return std::pair{values[values.size() / 2],
            values[static_cast<std::size_t>(std::ceil(0.95 * values.size()) - 1)]};
    };
    const auto f = stats(fullUs), l = stats(limitedUs);
    const auto frames = oracle.audio.samples.size() / oracle.audio.channels;
    std::cout << "format=PCM16_LE channels=2 sample_rate=44100 duration_frames=" << frames
              << " file_bytes=" << std::filesystem::file_size(path) << " repeats=" << repeats
              << " cache_condition=warmup_then_interleaved_repeated_file_reads_OS_cache_uncontrolled\n";
    std::cout << "full p50_us=" << f.first << " p95_us=" << f.second
              << " input_file_bytes=" << std::filesystem::file_size(path)
              << " returned_frames=" << frames << " returned_pcm_bytes=" << fullPcmBytes << "\n";
    std::cout << "limited p50_us=" << l.first << " p95_us=" << l.second
              << " source_bytes_returned=" << sourceBytes << " returned_frames=" << prefixFrames
              << " returned_pcm_bytes=" << limitedPcmBytes
              << " first_correct_pcm_p50_us=" << l.first
              << " first_correct_pcm_p95_us=" << l.second
              << " pcm_matches_full_prefix=1\n";
}
```
