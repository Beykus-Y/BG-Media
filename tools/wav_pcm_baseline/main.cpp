#include "bgmedia/audio/MiniaudioDecoder.hpp"
#include "bgmedia/audio/WavDecoder.hpp"
#include "bgmedia/audio/experimental/PrefixWavDecoder.hpp"
#include "support/PathUtf8.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
constexpr std::size_t kWindowSamples = kFrames * kChannels;
constexpr std::uint64_t kHeaderBytes = 44;
constexpr std::uint64_t kBytesPerFrame = kChannels * sizeof(std::int16_t);
constexpr std::uint64_t kPrefixBytes = 44 + kFrames * kChannels * 2;
constexpr std::uint64_t kFarStartFrame = 88200;
constexpr std::uint64_t kFarStartByte =
    kHeaderBytes + kFarStartFrame * kBytesPerFrame;
constexpr std::uint64_t kFarWindowEndByte =
    kFarStartByte + kFrames * kBytesPerFrame;
constexpr std::size_t kFarStartSample =
    static_cast<std::size_t>(kFarStartFrame) * kChannels;
constexpr float kUnwrittenSample = -123.0f;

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

const char* statusName(ReadStatus status) {
    switch (status) {
    case ReadStatus::Ok: return "Ok";
    case ReadStatus::WouldBlock: return "WouldBlock";
    case ReadStatus::EndOfFile: return "EndOfFile";
    case ReadStatus::Cancelled: return "Cancelled";
    case ReadStatus::Error: return "Error";
    case ReadStatus::Unsupported: return "Unsupported";
    }
    return "Unknown";
}

bool exactPcm(std::span<const float> actual, std::span<const float> expected) {
    return actual.size() == expected.size() &&
        std::memcmp(actual.data(), expected.data(), actual.size_bytes()) == 0;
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

Measurement finalizedFullWindow(const std::filesystem::path& path,
                                const AudioData& oracle,
                                std::span<const float> prefixWindow) {
    const MiniaudioDecoder decoder;
    const auto start = Clock::now();
    const auto result = decoder.decode(path);
    const auto stop = Clock::now();
    if (!result.ok || result.audio.sampleRate != oracle.sampleRate ||
        result.audio.channels != oracle.channels ||
        result.audio.samples != oracle.samples ||
        result.audio.samples.size() < prefixWindow.size() ||
        !exactPcm(prefixWindow,
                  std::span<const float>(result.audio.samples).first(prefixWindow.size()))) {
        throw std::runtime_error("final full decode differs bitwise from the prefix window");
    }
    return {elapsedUs(start, stop), result.audio.samples.size() * sizeof(float),
            result.audio.samples.capacity() * sizeof(float), 0};
}

Measurement finalizedFarWindow(const std::filesystem::path& path,
                               const AudioData& oracle,
                               std::span<const float> farWindow) {
    const MiniaudioDecoder decoder;
    const auto start = Clock::now();
    const auto result = decoder.decode(path);
    const auto stop = Clock::now();
    if (!result.ok || result.audio.sampleRate != oracle.sampleRate ||
        result.audio.channels != oracle.channels ||
        result.audio.samples != oracle.samples ||
        result.audio.samples.size() < kFarStartSample + farWindow.size() ||
        !exactPcm(farWindow,
                  std::span<const float>(result.audio.samples)
                      .subspan(kFarStartSample, farWindow.size()))) {
        throw std::runtime_error("final full decode differs bitwise from the far-seek window");
    }
    return {elapsedUs(start, stop), result.audio.samples.size() * sizeof(float),
            result.audio.samples.capacity() * sizeof(float), 0};
}

void stagedAvailability(const std::filesystem::path& path, std::uint64_t fileBytes,
                        const AudioData& oracle) {
    CountingSource source(path);
    PrefixWavDecoder decoder(source);
    std::vector<float> window(kWindowSamples, kUnwrittenSample);

    if (!source.source.publish({kHeaderBytes - 1, fileBytes, false}))
        throw std::runtime_error("cannot publish incomplete-header stage");
    auto started = Clock::now();
    const auto headerStatus = decoder.open();
    auto stopped = Clock::now();
    const auto headerBytes = source.count;
    if (headerStatus != ReadStatus::WouldBlock || headerBytes != kHeaderBytes - 1 ||
        decoder.info()) {
        throw std::runtime_error("incomplete header was not rejected as WouldBlock");
    }
    std::cout << "staged,header_43_nonfinal," << kHeaderBytes - 1
              << ",false," << statusName(headerStatus)
              << ",not_attempted,0,false," << headerBytes << ','
              << elapsedUs(started, stopped) << '\n';

    const auto before4095 = source.count;
    const auto available4095 = kHeaderBytes + 4095 * kBytesPerFrame;
    if (!source.source.publish({available4095, fileBytes, false}))
        throw std::runtime_error("cannot publish 4095-frame stage");
    started = Clock::now();
    const auto reopened = decoder.open();
    std::fill(window.begin(), window.end(), kUnwrittenSample);
    const auto partial = decoder.readFrames(0, window);
    stopped = Clock::now();
    const auto partialBytes = source.count - before4095;
    const auto availableSamples = 4095 * kChannels;
    if (reopened != ReadStatus::Ok || partial.status != ReadStatus::WouldBlock ||
        partial.frames != 4095 ||
        !exactPcm(std::span<const float>(window).first(availableSamples),
                  std::span<const float>(oracle.samples).first(availableSamples)) ||
        !std::all_of(window.begin() + static_cast<std::ptrdiff_t>(availableSamples),
                     window.end(), [](float sample) { return sample == kUnwrittenSample; })) {
        throw std::runtime_error("4095-frame prefix was incorrectly accepted as a full window");
    }
    const bool partialReady = partial.status == ReadStatus::Ok &&
                              partial.frames == kFrames;
    if (partialReady) throw std::runtime_error("partial stage was marked ready");
    std::cout << "staged,pcm_4095_nonfinal," << available4095
              << ",false," << statusName(reopened) << ',' << statusName(partial.status)
              << ',' << partial.frames << ',' << (partialReady ? "true" : "false")
              << ',' << partialBytes << ',' << elapsedUs(started, stopped) << '\n';

    const auto before4096 = source.count;
    const auto available4096 = kHeaderBytes + kFrames * kBytesPerFrame;
    if (!source.source.publish({available4096, fileBytes, false}))
        throw std::runtime_error("cannot publish 4096-frame stage");
    std::fill(window.begin(), window.end(), kUnwrittenSample);
    started = Clock::now();
    const auto complete = decoder.readFrames(0, window);
    stopped = Clock::now();
    const auto completeBytes = source.count - before4096;
    const bool completeReady = complete.status == ReadStatus::Ok &&
                               complete.frames == kFrames;
    if (!completeReady ||
        !exactPcm(window, std::span<const float>(oracle.samples).first(kWindowSamples))) {
        throw std::runtime_error("4096-frame non-final window failed exact PCM validation");
    }
    std::cout << "staged,pcm_4096_nonfinal," << available4096
              << ",false,already_open," << statusName(complete.status) << ','
              << complete.frames << ',' << (completeReady ? "true" : "false")
              << ',' << completeBytes << ',' << elapsedUs(started, stopped) << '\n';

    if (!source.source.publish({fileBytes, fileBytes, true}))
        throw std::runtime_error("cannot finalize staged source");
    // The full decoder arm is intentionally deferred until the staged source
    // is final. It compares the same immutable fixture against the positional
    // window and the ordinary WAV oracle.
    const auto finalFull = finalizedFullWindow(path, oracle, window);
    std::cout << "staged,full_final," << fileBytes
              << ",true,finalized,Ok," << kFrames << ",true,not_counted,"
              << finalFull.us << '\n';
    std::cout << "staged_pcm_oracle=bitwise prefix_vs_full=exact"
                 " full_decoder_source_bytes=not_measured"
                 " api_us=local_call_time_not_arrival_latency"
                 " ready_requires_status_ok_and_exact_4096_frames\n";
}

void farSeekStagedAvailability(const std::filesystem::path& path,
                               std::uint64_t fileBytes,
                               const AudioData& oracle) {
    if (oracle.frameCount() < kFarStartFrame + kFrames)
        throw std::runtime_error("oracle lacks the far-seek window");
    const auto expected = std::span<const float>(oracle.samples)
        .subspan(kFarStartSample, kWindowSamples);

    CountingSource source(path);
    PrefixWavDecoder decoder(source);
    std::vector<float> window(kWindowSamples, kUnwrittenSample);

    const auto beforeHeader = source.count;
    if (!source.source.publish({kHeaderBytes, fileBytes, false}))
        throw std::runtime_error("cannot publish far-seek header-only stage");
    auto started = Clock::now();
    const auto opened = decoder.open();
    auto stopped = Clock::now();
    const auto headerBytes = source.count - beforeHeader;
    if (opened != ReadStatus::Ok || headerBytes != kHeaderBytes ||
        !decoder.info() || decoder.info()->frames != oracle.frameCount()) {
        throw std::runtime_error("far-seek header-only stage did not open the WAV");
    }
    std::cout << "far_seek_staged,header_44_nonfinal," << kHeaderBytes
              << ",false," << statusName(opened)
              << ",not_attempted,0,false," << headerBytes << ','
              << elapsedUs(started, stopped) << '\n';

    const auto beforeEmpty = source.count;
    std::fill(window.begin(), window.end(), kUnwrittenSample);
    started = Clock::now();
    const auto empty = decoder.readFrames(kFarStartFrame, window);
    stopped = Clock::now();
    const auto emptyBytes = source.count - beforeEmpty;
    const bool emptyUntouched = std::all_of(
        window.begin(), window.end(),
        [](float sample) { return sample == kUnwrittenSample; });
    if (empty.status != ReadStatus::WouldBlock || empty.frames != 0 ||
        emptyBytes != 0 || !emptyUntouched) {
        throw std::runtime_error("far seek returned data before the requested window");
    }
    std::cout << "far_seek_staged,seek_before_window_nonfinal," << kHeaderBytes
              << ",false,already_open," << statusName(empty.status) << ','
              << empty.frames << ",false," << emptyBytes << ','
              << elapsedUs(started, stopped) << '\n';

    const auto beforePartial = source.count;
    const auto availablePartial = kFarWindowEndByte - kBytesPerFrame;
    if (!source.source.publish({availablePartial, fileBytes, false}))
        throw std::runtime_error("cannot publish the one-frame-short far window");
    std::fill(window.begin(), window.end(), kUnwrittenSample);
    started = Clock::now();
    const auto partial = decoder.readFrames(kFarStartFrame, window);
    stopped = Clock::now();
    const auto partialBytes = source.count - beforePartial;
    const auto partialSamples = (kFrames - 1) * kChannels;
    const bool partialTailUntouched = std::all_of(
        window.begin() + static_cast<std::ptrdiff_t>(partialSamples),
        window.end(), [](float sample) { return sample == kUnwrittenSample; });
    if (partial.status != ReadStatus::WouldBlock ||
        partial.frames != kFrames - 1 ||
        !exactPcm(std::span<const float>(window).first(partialSamples),
                  expected.first(partialSamples)) ||
        partialBytes != (kFrames - 1) * kBytesPerFrame ||
        !partialTailUntouched) {
        throw std::runtime_error("one-frame-short far window was incorrectly accepted");
    }
    std::cout << "far_seek_staged,pcm_4095_nonfinal," << availablePartial
              << ",false,already_open," << statusName(partial.status) << ','
              << partial.frames << ",false," << partialBytes << ','
              << elapsedUs(started, stopped) << '\n';

    const auto beforeComplete = source.count;
    const auto availableComplete = kFarWindowEndByte;
    if (!source.source.publish({availableComplete, fileBytes, false}) ||
        availableComplete >= fileBytes)
        throw std::runtime_error("cannot publish the non-final far window end");
    std::fill(window.begin(), window.end(), kUnwrittenSample);
    started = Clock::now();
    const auto complete = decoder.readFrames(kFarStartFrame, window);
    stopped = Clock::now();
    const auto completeBytes = source.count - beforeComplete;
    const bool completeReady = complete.status == ReadStatus::Ok &&
                               complete.frames == kFrames;
    if (!completeReady ||
        !exactPcm(window, expected) ||
        completeBytes != kFrames * kBytesPerFrame) {
        throw std::runtime_error("non-final far window failed exact PCM validation");
    }
    std::cout << "far_seek_staged,pcm_4096_nonfinal," << availableComplete
              << ",false,already_open," << statusName(complete.status) << ','
              << complete.frames << ',' << (completeReady ? "true" : "false")
              << ',' << completeBytes << ',' << elapsedUs(started, stopped) << '\n';

    if (!source.source.publish({fileBytes, fileBytes, true}))
        throw std::runtime_error("cannot finalize the far-seek source");
    const auto finalFull = finalizedFarWindow(path, oracle, window);
    std::cout << "far_seek_staged,full_final," << fileBytes
              << ",true,finalized,Ok," << kFrames << ",true,not_counted,"
              << finalFull.us << '\n';
    std::cout << "far_seek_staged_pcm_oracle=bitwise window_vs_oracle=exact"
                 " window_vs_full=exact full_decoder_source_bytes=not_measured"
                 " api_us=local_call_time_not_arrival_latency"
                 " ready_requires_status_ok_and_exact_4096_frames\n";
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
        std::cout << "staged_availability,window_frames=" << kFrames
                  << ",channels=" << kChannels
                  << ",nonfinal_sequence=header_43,pcm_4095,pcm_4096\n"
                  << "section,stage,available_bytes,final,open_status,read_status,frames,"
                     "window_ready,returned_source_bytes,api_us\n";
        stagedAvailability(path, fileBytes, reference.audio);
        std::cout << "far_seek_staged_availability,start_frame=" << kFarStartFrame
                  << ",window_frames=" << kFrames
                  << ",channels=" << kChannels
                  << ",nonfinal_sequence=header_44,seek_before_window,pcm_4095,pcm_4096\n"
                  << "far_seek_section,stage,available_bytes,final,open_status,read_status,"
                     "frames,window_ready,returned_source_bytes,api_us\n";
        farSeekStagedAvailability(path, fileBytes, reference.audio);
    } catch (const std::exception& e) {
        std::cerr << "WAV baseline failed: " << e.what() << '\n';
        return 1;
    }
}
