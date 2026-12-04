#include "bgmedia/audio/MiniaudioDecoder.hpp"
#include "bgmedia/audio/WavDecoder.hpp"
#include "bgmedia/audio/experimental/PrefixWavDecoder.hpp"
#include "support/PathUtf8.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <span>
#include <stdexcept>
#include <vector>

namespace {
using namespace bgmedia;
using namespace bgmedia::experimental;
using Clock = std::chrono::steady_clock;

constexpr std::size_t kPairs = 31;
constexpr std::size_t kFrames = 4096;
constexpr std::size_t kChannels = 2;
constexpr std::uint64_t kPrefixBytes = 44 + kFrames * kChannels * 2;

struct CountingSource final : ByteSource {
    explicit CountingSource(const std::filesystem::path& path) : source(path) {}
    SourceExtent extent() const noexcept override { return source.extent(); }
    ByteRead readAt(std::uint64_t at, std::span<std::byte> out,
                    std::stop_token stop) override {
        const auto result = source.readAt(at, out, stop);
        count += result.bytes;
        return result;
    }
    LocalPrefixSource source;
    std::uint64_t count = 0;
};

struct Measurement {
    double us = 0.0;
    std::size_t pcmBytes = 0;
    std::size_t pcmCapacityBytes = 0;
    std::uint64_t returnedSourceBytes = 0;
};

double elapsedUs(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration<double, std::micro>(end - start).count();
}

Measurement full(const std::filesystem::path& path, const AudioData& oracle) {
    const MiniaudioDecoder decoder;
    const auto start = Clock::now();
    const auto result = decoder.decode(path);
    const auto stop = Clock::now();
    if (!result.ok || result.audio.sampleRate != oracle.sampleRate ||
        result.audio.channels != oracle.channels ||
        result.audio.samples != oracle.samples) {
        throw std::runtime_error("full decode differs from WAV oracle");
    }
    return {elapsedUs(start, stop), result.audio.samples.size() * sizeof(float),
            result.audio.samples.capacity() * sizeof(float), 0};
}

Measurement prefix(const std::filesystem::path& path, std::uint64_t fileBytes,
                   const AudioData& oracle) {
    CountingSource source(path);
    if (!source.source.publish({kPrefixBytes, fileBytes, false})) {
        throw std::runtime_error("cannot publish the non-final PCM prefix");
    }
    const auto start = Clock::now();
    PrefixWavDecoder decoder(source);
    if (decoder.open() != ReadStatus::Ok) {
        throw std::runtime_error("prefix decode could not open WAV");
    }
    std::vector<float> samples(kFrames * kChannels);
    const auto result = decoder.readFrames(0, samples);
    const auto stop = Clock::now();
    if (!decoder.info() || decoder.info()->channels != oracle.channels ||
        decoder.info()->sampleRate != oracle.sampleRate ||
        result.status != ReadStatus::Ok || result.frames != kFrames ||
        !std::equal(samples.begin(), samples.end(), oracle.samples.begin())) {
        throw std::runtime_error("prefix decode differs from WAV oracle");
    }
    if (source.count != kPrefixBytes) {
        throw std::runtime_error("prefix decoder source-byte accounting differs from requested PCM");
    }
    return {elapsedUs(start, stop), samples.size() * sizeof(float),
            samples.capacity() * sizeof(float), source.count};
}

void summarize(const char* label, std::array<double, kPairs> samples) {
    std::sort(samples.begin(), samples.end());
    constexpr std::size_t p95Rank = (95 * kPairs + 99) / 100;
    std::cout << label << " p50_us=" << samples[kPairs / 2]
              << " p95_us=" << samples[p95Rank - 1] << '\n';
}
} // namespace

int main(int argc, char** argv) {
    const bgmedia::test::Utf8CommandLine args(argc, argv);
    if (args.count != 2) {
        std::cerr << "Usage: bgmedia_wav_pcm_baseline <canonical P6c WAV fixture>\n";
        return 2;
    }
    try {
        const auto path = bgmedia::test::pathFromUtf8(args.values[1]);
        const auto fileBytes = std::filesystem::file_size(path);
        const auto reference = WavDecoder{}.decode(path);
        if (!reference.ok || reference.audio.sampleRate != 44100 ||
            reference.audio.channels != kChannels ||
            reference.audio.frameCount() != 176400 || fileBytes != 705644) {
            throw std::runtime_error("expected the 4-second canonical P6c WAV");
        }

        // Oracle, prefix publication and verification are outside the timed calls.
        // One warmup per arm; the OS page cache is not controlled.
        (void)full(path, reference.audio);
        (void)prefix(path, fileBytes, reference.audio);
        std::array<double, kPairs> fullTimes{}, prefixTimes{}, differences{};
        std::cout << std::fixed << std::setprecision(3)
                  << "fixture=p6c_pcm16_stereo_44100 fixture_bytes=" << fileBytes
                  << " requested_frames=" << kFrames << " pairs=" << kPairs
                  << " timing=decoder_api_only cache=warmup_os_cache_uncontrolled"
                  << " prefix_final=false\n"
                  << "pair,order,full_us,prefix_us,full_pcm_bytes,prefix_pcm_bytes,"
                     "full_output_capacity_bytes,prefix_output_capacity_bytes,"
                     "prefix_source_bytes\n";
        for (std::size_t i = 0; i < kPairs; ++i) {
            Measurement a, b;
            if (i % 2 == 0) {
                a = full(path, reference.audio);
                b = prefix(path, fileBytes, reference.audio);
            } else {
                b = prefix(path, fileBytes, reference.audio);
                a = full(path, reference.audio);
            }
            fullTimes[i] = a.us;
            prefixTimes[i] = b.us;
            differences[i] = a.us - b.us;
            std::cout << i + 1 << ',' << (i % 2 == 0 ? "AB" : "BA") << ','
                      << a.us << ',' << b.us << ',' << a.pcmBytes << ',' << b.pcmBytes
                      << ',' << a.pcmCapacityBytes << ',' << b.pcmCapacityBytes
                      << ',' << b.returnedSourceBytes << '\n';
        }
        summarize("full", fullTimes);
        summarize("prefix", prefixTimes);
        summarize("paired_full_minus_prefix", differences);
        std::cout << "pcm_oracle=exact full_source_bytes=not_measured"
                     " total_pcm_peak=not_measured rss=not_measured"
                     " first_sound=not_measured\n";
    } catch (const std::exception& e) {
        std::cerr << "WAV baseline failed: " << e.what() << '\n';
        return 1;
    }
}
