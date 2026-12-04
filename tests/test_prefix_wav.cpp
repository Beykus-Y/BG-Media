#include "framework.hpp"
#include "bgmedia/audio/experimental/PrefixWavDecoder.hpp"
#include "bgmedia/audio/WavDecoder.hpp"
#if defined(BGMEDIA_HAVE_MINIAUDIO) && BGMEDIA_HAVE_MINIAUDIO
#include "bgmedia/audio/MiniaudioDecoder.hpp"
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <vector>

namespace {
using namespace bgmedia;
using namespace bgmedia::experimental;

struct Fixture {
    std::filesystem::path dir = std::filesystem::temp_directory_path() /
        ("bgmedia-prefix-wav-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::path full = dir / "full.wav";
    std::filesystem::path growing = dir / "growing.wav";
    std::vector<std::byte> bytes;
    std::size_t written = 0;
    explicit Fixture(unsigned channels = 2) {
        std::filesystem::create_directories(dir);
        auto tag = [&](const char* s) { for (int i = 0; i < 4; ++i) bytes.push_back(std::byte(s[i])); };
        auto number = [&](unsigned v, unsigned n) {
            for (unsigned i = 0; i < n; ++i) bytes.push_back(std::byte((v >> (8 * i)) & 255));
        };
        constexpr unsigned frames = 3000;
        const unsigned size = frames * channels * 2;
        tag("RIFF"); number(36 + size, 4); tag("WAVE");
        tag("fmt "); number(16, 4); number(1, 2); number(channels, 2);
        number(44100, 4); number(44100 * channels * 2, 4);
        number(channels * 2, 2); number(16, 2); tag("data"); number(size, 4);
        for (unsigned i = 0; i < frames * channels; ++i)
            number((i == 0 ? 32768u : i == 1 ? 32767u : i * 7919u) & 65535, 2);
        writeFull();
    }
    ~Fixture() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    void writeFull() {
        std::ofstream f(full, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        REQUIRE(f.good());
    }
    void appendTo(std::size_t end) {
        REQUIRE(end >= written && end <= bytes.size());
        std::ofstream f(growing, std::ios::binary | std::ios::app);
        f.write(reinterpret_cast<const char*>(bytes.data() + written),
                static_cast<std::streamsize>(end - written));
        f.close();
        REQUIRE(f.good());
        written = end;
    }
};
}

TEST_CASE(audio.prefix_wav_full_matches_existing_decoders) {
    for (unsigned channels : {1u, 2u}) {
        Fixture f(channels);
        LocalPrefixSource source(f.full);
        REQUIRE(source.publish({f.bytes.size(), f.bytes.size(), true}));
        PrefixWavDecoder decoder(source);
        REQUIRE(decoder.open() == ReadStatus::Ok);
        REQUIRE(decoder.info());
        CHECK(decoder.info()->channels == channels);
        CHECK(decoder.info()->sampleRate == 44100);
        CHECK(decoder.info()->frames == 3000);
        std::vector<float> pcm(3000 * channels);
        auto read = decoder.readFrames(0, pcm);
        CHECK(read.status == ReadStatus::Ok);
        CHECK(read.frames == 3000);
        const auto reference = WavDecoder{}.decode(f.full);
        REQUIRE(reference.ok);
        CHECK(pcm == reference.audio.samples);
#if defined(BGMEDIA_HAVE_MINIAUDIO) && BGMEDIA_HAVE_MINIAUDIO
        const auto mainPath = MiniaudioDecoder{}.decode(f.full);
        REQUIRE(mainPath.ok);
        CHECK(pcm == mainPath.audio.samples);
#endif
        std::array<float, 2> frame{};
        CHECK(decoder.readFrames(3000, std::span(frame).first(channels)).status == ReadStatus::EndOfFile);
    }
}

TEST_CASE(audio.prefix_wav_growing_seek_retry_and_eof) {
    for (bool known : {false, true}) {
        Fixture f;
        const auto total = known ? std::optional<std::uint64_t>(f.bytes.size()) : std::nullopt;
        LocalPrefixSource source(f.growing);
        PrefixWavDecoder decoder(source);
        f.appendTo(12);
        REQUIRE(source.publish({12, total, false}));
        CHECK(decoder.open() == ReadStatus::WouldBlock);
        CHECK(!decoder.info());
        f.appendTo(43);
        REQUIRE(source.publish({43, total, false}));
        CHECK(decoder.open() == ReadStatus::WouldBlock);
        f.appendTo(47); // 44-byte header + incomplete 4-byte stereo frame
        REQUIRE(source.publish({47, total, false}));
        REQUIRE(decoder.open() == ReadStatus::Ok);
        std::array<float, 4> output{99, 99, 99, 99};
        auto r = decoder.readFrames(0, output);
        CHECK(r.status == ReadStatus::WouldBlock);
        CHECK(r.frames == 0);
        CHECK(output[0] == 99);
        const auto firstStart = std::chrono::steady_clock::now();
        f.appendTo(49); // one complete frame and one byte of the next
        REQUIRE(source.publish({49, total, false}));
        r = decoder.readFrames(0, output);
        CHECK(r.status == ReadStatus::WouldBlock);
        CHECK(r.frames == 1);
        CHECK(output[0] == -1.0f);
        CHECK(output[1] == 32767.0f / 32768.0f);
        CHECK(output[2] == 99);
        std::cout << "prefix WAV first correct frame: published=49 of " << f.bytes.size()
                  << " bytes, append+publish+read us="
                  << std::chrono::duration<double, std::micro>(
                         std::chrono::steady_clock::now() - firstStart).count() << '\n';
        CHECK(decoder.readFrames(2000, output).status == ReadStatus::WouldBlock);
        CHECK(decoder.readFrames(3000, output).status == ReadStatus::WouldBlock);
        f.appendTo(44 + 4 * 2002);
        REQUIRE(source.publish({f.written, total, false}));
        r = decoder.readFrames(1, output);
        CHECK(r.status == ReadStatus::Ok && r.frames == 2);
        const auto reference = WavDecoder{}.decode(f.full);
        REQUIRE(reference.ok);
        CHECK(std::equal(output.begin(), output.end(), reference.audio.samples.begin() + 2));
        r = decoder.readFrames(2000, output);
        CHECK(r.status == ReadStatus::Ok && r.frames == 2);
        CHECK(std::equal(output.begin(), output.end(), reference.audio.samples.begin() + 4000));
        r = decoder.readFrames(0, output);
        CHECK(r.status == ReadStatus::Ok && r.frames == 2);
        CHECK(std::equal(output.begin(), output.end(), reference.audio.samples.begin()));
        f.appendTo(f.bytes.size());
        REQUIRE(source.publish({f.written, total, true}));
        CHECK(source.extent().totalBytes == f.bytes.size());
        r = decoder.readFrames(2999, output);
        CHECK(r.status == ReadStatus::EndOfFile && r.frames == 1);
        CHECK(output[0] == reference.audio.samples[5998]);
        CHECK(output[1] == reference.audio.samples[5999]);
        CHECK(decoder.readFrames(3000, output).status == ReadStatus::EndOfFile);
        CHECK(!source.publish({f.written - 1, f.bytes.size(), true}));
    }
}

TEST_CASE(audio.prefix_wav_corrupt_unsupported_and_cancelled) {
    Fixture f;
    LocalPrefixSource source(f.growing);
    PrefixWavDecoder decoder(source);
    f.appendTo(44);
    REQUIRE(source.publish({44, f.bytes.size(), false}));
    std::stop_source cancel;
    cancel.request_stop();
    CHECK(decoder.open(cancel.get_token()) == ReadStatus::Cancelled);
    CHECK(!decoder.info());
    REQUIRE(decoder.open() == ReadStatus::Ok);
    std::array<float, 2> frame{99, 99};
    CHECK(decoder.readFrames(0, frame, cancel.get_token()).status == ReadStatus::Cancelled);
    CHECK(frame[0] == 99);
    REQUIRE(source.publish({44, f.bytes.size(), true}));
    CHECK(decoder.readFrames(0, frame).status == ReadStatus::Error);
    CHECK(decoder.open() == ReadStatus::Error);
    LocalPrefixSource truncated(f.growing);
    REQUIRE(truncated.publish({12, std::nullopt, true}));
    PrefixWavDecoder badHeader(truncated);
    CHECK(badHeader.open() == ReadStatus::Error);
    f.bytes[32] = std::byte{1}; // bad block align
    f.writeFull();
    LocalPrefixSource malformed(f.full);
    REQUIRE(malformed.publish({f.bytes.size(), f.bytes.size(), true}));
    PrefixWavDecoder bad(malformed);
    CHECK(bad.open() == ReadStatus::Error);
    // Valid PCM8 is outside the prototype but the full decoder supports it.
    f.bytes[32] = std::byte{2};
    f.bytes[34] = std::byte{8};
    for (unsigned i = 0; i < 4; ++i)
        f.bytes[28 + i] = std::byte((88200u >> (8 * i)) & 255);
    f.writeFull();
    LocalPrefixSource unsupported(f.full);
    REQUIRE(unsupported.publish({f.bytes.size(), f.bytes.size(), true}));
    PrefixWavDecoder other(unsupported);
    CHECK(other.open() == ReadStatus::Unsupported);
    CHECK(WavDecoder{}.decode(f.full).ok);
#if defined(BGMEDIA_HAVE_MINIAUDIO) && BGMEDIA_HAVE_MINIAUDIO
    CHECK(MiniaudioDecoder{}.decode(f.full).ok);
#endif
    LocalPrefixSource broken(f.dir / "missing.wav");
    REQUIRE(broken.publish({44, f.bytes.size(), false}));
    PrefixWavDecoder missing(broken);
    CHECK(missing.open() == ReadStatus::Error);
}

TEST_CASE(audio.prefix_source_extent_and_cancellation) {
    Fixture f;
    LocalPrefixSource source(f.growing);
    f.appendTo(12);
    REQUIRE(source.publish({12, std::nullopt, false}));
    std::array<std::byte, 8> bytes{};
    auto r = source.readAt(8, bytes);
    CHECK(r.status == ReadStatus::WouldBlock && r.bytes == 4);
    CHECK(!source.publish({11, std::nullopt, false}));
    REQUIRE(source.publish({12, f.bytes.size(), false}));
    CHECK(!source.publish({12, f.bytes.size() + 1, false}));
    CHECK(!source.publish({12, std::nullopt, false}));
    CHECK(source.readAt(f.bytes.size(), bytes).status == ReadStatus::EndOfFile);
    CHECK(source.readAt(12, bytes).status == ReadStatus::WouldBlock);
    std::stop_source stop;
    stop.request_stop();
    CHECK(source.readAt(0, bytes, stop.get_token()).status == ReadStatus::Cancelled);
    REQUIRE(source.publish({12, f.bytes.size(), true}));
    r = source.readAt(8, bytes);
    CHECK(r.status == ReadStatus::EndOfFile && r.bytes == 4);
    CHECK(!source.publish({12, f.bytes.size(), false}));
}

TEST_CASE(audio.prefix_wav_cancel_between_blocks) {
    Fixture f;
    LocalPrefixSource local(f.full);
    REQUIRE(local.publish({f.bytes.size(), f.bytes.size(), true}));
    // Simulate a host stop arriving at a later worker read, not an RT callback.
    struct CancellingSource final : ByteSource {
        LocalPrefixSource& local;
        std::stop_source& cancel;
        unsigned payloadReads = 0;
        CancellingSource(LocalPrefixSource& source, std::stop_source& token)
            : local(source), cancel(token) {}
        SourceExtent extent() const noexcept override { return local.extent(); }
        ByteRead readAt(std::uint64_t offset, std::span<std::byte> output,
                        std::stop_token token) override {
            if (offset >= 44 && ++payloadReads == 2) cancel.request_stop();
            return local.readAt(offset, output, token);
        }
    };
    std::stop_source cancel;
    CancellingSource source(local, cancel);
    PrefixWavDecoder decoder(source);
    REQUIRE(decoder.open() == ReadStatus::Ok);
    std::vector<float> output(6000, 99);
    const auto r = decoder.readFrames(0, output, cancel.get_token());
    CHECK(r.status == ReadStatus::Cancelled && r.frames == 1024);
    CHECK(output[2048] == 99);
    const auto resumed = decoder.readFrames(r.frames, std::span(output).subspan(2048));
    CHECK(resumed.status == ReadStatus::Ok && resumed.frames == 1976);
    const auto reference = WavDecoder{}.decode(f.full);
    REQUIRE(reference.ok);
    CHECK(output == reference.audio.samples);
}

TEST_CASE(audio.prefix_wav_incremental_pcm_equals_full) {
    Fixture f;
    LocalPrefixSource source(f.growing);
    PrefixWavDecoder decoder(source);
    f.appendTo(44);
    REQUIRE(source.publish({44, std::nullopt, false}));
    REQUIRE(decoder.open() == ReadStatus::Ok);
    std::vector<float> pcm(6000, 99);
    std::size_t consumed = 0;
    while (f.written < f.bytes.size()) {
        f.appendTo(std::min(f.written + 513, f.bytes.size()));
        REQUIRE(source.publish({f.written, std::nullopt, f.written == f.bytes.size()}));
        const auto r = decoder.readFrames(consumed, std::span(pcm).subspan(consumed * 2));
        consumed += r.frames;
        CHECK(consumed == (f.written - 44) / 4);
        CHECK(r.status == (consumed == 3000 ? ReadStatus::Ok : ReadStatus::WouldBlock));
    }
    CHECK(consumed == 3000);
    const auto reference = WavDecoder{}.decode(f.full);
    REQUIRE(reference.ok);
    CHECK(pcm == reference.audio.samples);
#if defined(BGMEDIA_HAVE_MINIAUDIO) && BGMEDIA_HAVE_MINIAUDIO
    const auto mainPath = MiniaudioDecoder{}.decode(f.full);
    REQUIRE(mainPath.ok);
    CHECK(pcm == mainPath.audio.samples);
#endif
}
