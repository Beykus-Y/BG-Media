#include "framework.hpp"
#include "bgmedia/audio/experimental/PrefixWavDecoder.hpp"
#include "bgmedia/audio/experimental/PcmWindowCache.hpp"
#include "bgmedia/audio/experimental/RenderWindowEpochs.hpp"
#include <thread>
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

namespace {
struct CountingSource final : ByteSource {
    LocalPrefixSource local;
    std::size_t bytes = 0, calls = 0;
    explicit CountingSource(const std::filesystem::path& path) : local(path) {}
    SourceExtent extent() const noexcept override { return local.extent(); }
    ByteRead readAt(std::uint64_t offset, std::span<std::byte> output,
                    std::stop_token stop) override {
        auto r = local.readAt(offset, output, stop);
        bytes += r.bytes;
        ++calls;
        return r;
    }
};

std::shared_ptr<CountingSource> completeSource(const Fixture& f) {
    auto source = std::make_shared<CountingSource>(f.full);
    REQUIRE(source->local.publish({f.bytes.size(), f.bytes.size(), true}));
    return source;
}

void checkWindow(const WindowRead& read, const AudioData& reference,
                 std::size_t start, std::size_t frames) {
    REQUIRE(read.status == WindowStatus::Ok);
    REQUIRE(read.owner);
    CHECK(read.samples.size() == frames * reference.channels);
    CHECK(read.owner->channels() == reference.channels);
    CHECK(read.owner->sampleRate() == reference.sampleRate);
    CHECK(std::equal(read.samples.begin(), read.samples.end(),
                     reference.samples.begin() + start * reference.channels));
}
}

TEST_CASE(audio.pcm_window_overlap_seek_and_eviction) {
    for (unsigned channels : {1u, 2u}) {
        Fixture f(channels);
        const auto reference = WavDecoder{}.decode(f.full);
        REQUIRE(reference.ok);
        auto source = completeSource(f);
        const std::size_t windowBytes = 128 * channels * sizeof(float);
        PcmWindowCache cache(2 * windowBytes);
        cache.bind(source);
        auto a = cache.read(100, 128);
        checkWindow(a, reference.audio, 100, 128);
        CHECK(!a.cacheHit);
        auto b = cache.read(180, 128); // overlapping, not contained
        checkWindow(b, reference.audio, 180, 128);
        CHECK(!b.cacheHit);
        const auto before = source->bytes;
        auto sub = cache.read(120, 64);
        checkWindow(sub, reference.audio, 120, 64);
        CHECK(sub.cacheHit && sub.owner == a.owner);
        CHECK(source->bytes == before);
        CHECK(cache.retainedBytes() == 2 * windowBytes);
        CHECK(cache.read(500, 128).status == WindowStatus::BudgetExceeded);
        CHECK(cache.peakRetainedBytes() == 2 * windowBytes);
        b = {};
        auto far = cache.read(900, 128);
        checkWindow(far, reference.audio, 900, 128);
        CHECK(!far.cacheHit);
        CHECK(cache.retainedBytes() == 2 * windowBytes);
        // Independently retained snapshot is still valid after eviction.
        checkWindow(a, reference.audio, 100, 128);
        checkWindow(sub, reference.audio, 120, 64);
        far = {};
        auto back = cache.read(180, 128);
        checkWindow(back, reference.audio, 180, 128);
        CHECK(!back.cacheHit);
        CHECK(cache.peakRetainedBytes() == 2 * windowBytes);
    }
}

TEST_CASE(audio.pcm_window_generation_retains_live_snapshots) {
    Fixture oldTrack, newTrack;
    newTrack.bytes[44] = std::byte{0x34};
    newTrack.bytes[45] = std::byte{0x12};
    newTrack.writeFull();
    auto oldRef = WavDecoder{}.decode(oldTrack.full);
    auto newRef = WavDecoder{}.decode(newTrack.full);
    REQUIRE(oldRef.ok && newRef.ok);
    constexpr std::size_t bytes = 64 * 2 * sizeof(float);
    PcmWindowCache cache(bytes);
    cache.bind(completeSource(oldTrack));
    auto held = cache.read(0, 64);
    checkWindow(held, oldRef.audio, 0, 64);
    const auto generation = held.owner->generation();
    cache.bind(completeSource(newTrack));
    CHECK(cache.retainedBytes() == bytes);
    CHECK(cache.read(0, 64).status == WindowStatus::BudgetExceeded);
    checkWindow(held, oldRef.audio, 0, 64);
    auto independent = held.owner;
    held = {};
    CHECK(cache.retainedBytes() == bytes);
    CHECK(cache.read(0, 64).status == WindowStatus::BudgetExceeded);
    independent.reset();
    CHECK(cache.retainedBytes() == 0);
    auto fresh = cache.read(0, 64);
    checkWindow(fresh, newRef.audio, 0, 64);
    CHECK(!fresh.cacheHit && fresh.owner->generation() != generation);
    cache.bind(nullptr);
    CHECK(cache.read(0, 64).status == WindowStatus::Error);
    checkWindow(fresh, newRef.audio, 0, 64);
    CHECK(cache.retainedBytes() == bytes);
    fresh = {};
    CHECK(cache.retainedBytes() == 0);
    CHECK(cache.peakRetainedBytes() == bytes);
}

TEST_CASE(audio.pcm_window_partial_and_error_statuses) {
    Fixture f;
    auto source = std::make_shared<CountingSource>(f.growing);
    PcmWindowCache cache(128);
    cache.bind(source);
    f.appendTo(43);
    REQUIRE(source->local.publish({43, std::nullopt, false}));
    CHECK(cache.read(0, 2).status == WindowStatus::WouldBlock);
    f.appendTo(49);
    REQUIRE(source->local.publish({49, std::nullopt, false}));
    auto missing = cache.read(0, 2);
    CHECK(missing.status == WindowStatus::WouldBlock && !missing.owner && missing.samples.empty());
    CHECK(cache.retainedBytes() == 0);
    CHECK(cache.peakRetainedBytes() == 16);
    auto first = cache.read(0, 1);
    REQUIRE(first.status == WindowStatus::Ok);
    CHECK(first.samples[0] == -1.0f);
    CHECK(cache.read(2999, 1).status == WindowStatus::WouldBlock);
    CHECK(cache.read(3000, 1).status == WindowStatus::WouldBlock);
    f.appendTo(60);
    REQUIRE(source->local.publish({60, std::nullopt, false}));
    auto ready = cache.read(0, 2);
    const auto reference = WavDecoder{}.decode(f.full);
    REQUIRE(reference.ok);
    checkWindow(ready, reference.audio, 0, 2);
    CHECK(!ready.cacheHit);
    std::stop_source stop;
    stop.request_stop();
    CHECK(cache.read(0, 1, stop.get_token()).status == WindowStatus::Cancelled);
    CHECK(cache.read(1, 3, stop.get_token()).status == WindowStatus::Cancelled);
    CHECK(cache.read(0, 17).status == WindowStatus::BudgetExceeded);
    REQUIRE(source->local.publish({60, std::nullopt, true}));
    CHECK(cache.read(0, 1).status == WindowStatus::Error); // even on cached range
    checkWindow(first, reference.audio, 0, 1);
    cache.bind(completeSource(f));
    CHECK(cache.read(3000, 1).status == WindowStatus::EndOfFile);
    CHECK(cache.read(2999, 2).status == WindowStatus::EndOfFile);
    CHECK(cache.read(0, 0).status == WindowStatus::Error);
    f.bytes[20] = std::byte{3};
    f.writeFull();
    cache.bind(completeSource(f));
    CHECK(cache.read(0, 1).status == WindowStatus::Unsupported);
}

TEST_CASE(audio.pcm_window_late_known_short_total_invalidates_readiness_before_final) {
    Fixture f;
    auto source = std::make_shared<CountingSource>(f.growing);
    PcmWindowCache cache(128);
    cache.bind(source);
    // Two complete stereo frames can be read while the byte length is unknown.
    f.appendTo(44 + 2 * 4);
    REQUIRE(source->local.publish({f.written, std::nullopt, false}));
    const auto oracle = WavDecoder{}.decode(f.full);
    REQUIRE(oracle.ok);
    const auto held = cache.read(0, 2);
    checkWindow(held, oracle.audio, 0, 2);
    const auto waiting = cache.read(2, 1);
    CHECK(waiting.status == WindowStatus::WouldBlock);
    CHECK(!waiting.owner && waiting.samples.empty());

    // A trusted total smaller than the RIFF data end makes this source
    // impossible to complete, even though its producer has not yet finalized.
    // No bytes grow and no binding/generation changes here.
    REQUIRE(source->local.publish({f.written, f.bytes.size() - 1, false}));
    REQUIRE(!source->extent().final);
    const auto callsBefore = source->calls;
    const auto peakBefore = cache.peakRetainedBytes();
    for (const std::uint64_t start : {0, 2}) {
        const auto rejected = cache.read(start, 1);
        CHECK(rejected.status == WindowStatus::Error);
        CHECK(!rejected.cacheHit && !rejected.owner && rejected.samples.empty());
    }
    CHECK(source->calls == callsBefore);
    CHECK(cache.peakRetainedBytes() == peakBefore);
    // This rejects new readiness; it must not invalidate an existing borrow.
    checkWindow(held, oracle.audio, 0, 2);
}

TEST_CASE(audio.pcm_window_repeated_read_measurement) {
    Fixture f;
    auto reference = WavDecoder{}.decode(f.full);
    REQUIRE(reference.ok);
    constexpr std::size_t repetitions = 1000;
    constexpr std::size_t frameBytes = 2 * sizeof(float);
    constexpr std::size_t windowBytes = 128 * frameBytes;
    constexpr std::array<std::pair<std::size_t, std::size_t>, 5> trace{{
        {100, 128}, {200, 128}, {120, 64}, {100, 128}, {200, 128}
    }};
    auto direct = completeSource(f);
    PrefixWavDecoder decoder(*direct);
    std::array<float, 128 * 2> buffer{};
    const auto startDirect = std::chrono::steady_clock::now();
    REQUIRE(decoder.open() == ReadStatus::Ok);
    for (std::size_t i = 0; i < repetitions; ++i) {
        for (const auto& [start, frames] : trace) {
            auto out = std::span(buffer).first(frames * 2);
            auto r = decoder.readFrames(start, out);
            REQUIRE(r.status == ReadStatus::Ok && r.frames == frames);
            CHECK(std::equal(out.begin(), out.end(), reference.audio.samples.begin() + start * 2));
        }
    }
    const auto directMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - startDirect).count();
    auto cached = completeSource(f);
    PcmWindowCache cache(2 * windowBytes);
    cache.bind(cached);
    std::size_t hits = 0;
    const auto startCached = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < repetitions; ++i) {
        for (const auto& [start, frames] : trace) {
            auto r = cache.read(start, frames);
            checkWindow(r, reference.audio, start, frames);
            hits += r.cacheHit ? 1 : 0;
        }
    }
    const auto cachedMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - startCached).count();
    CHECK(hits == repetitions * trace.size() - 2);
    CHECK(direct->bytes == 44 + repetitions * (128 * 4 + 64) * 4);
    CHECK(cached->bytes == 44 + 2 * 128 * 4);
    CHECK(cache.peakRetainedBytes() == 2 * windowBytes);
    std::cout << "PCM window trace: requests=" << repetitions * trace.size()
              << " direct_bytes=" << direct->bytes << " cached_bytes=" << cached->bytes
              << " direct_calls=" << direct->calls << " cached_calls=" << cached->calls
              << " hits=" << hits << " direct_pcm_bytes=" << sizeof(buffer)
              << " cache_peak_pcm_bytes=" << cache.peakRetainedBytes()
              << " direct_ms=" << directMs << " cache_ms=" << cachedMs << '\n';
}

TEST_CASE(audio.pcm_window_lru_and_cancelled_fill) {
    Fixture f;
    auto source = completeSource(f);
    PcmWindowCache cache(2 * 64 * 2 * sizeof(float));
    cache.bind(source);
    CHECK(!cache.read(0, 64).cacheHit);
    CHECK(!cache.read(64, 64).cacheHit);
    CHECK(cache.read(0, 64).cacheHit); // refresh first range
    CHECK(!cache.read(128, 64).cacheHit); // evict second, not first
    CHECK(cache.read(0, 64).cacheHit);
    CHECK(!cache.read(64, 64).cacheHit);
    CHECK(cache.retainedBytes() == cache.budgetBytes());

    struct CancellingSource final : ByteSource {
        std::shared_ptr<CountingSource> source;
        std::stop_source cancel;
        unsigned payloadReads = 0;
        explicit CancellingSource(std::shared_ptr<CountingSource> s) : source(std::move(s)) {}
        SourceExtent extent() const noexcept override { return source->extent(); }
        ByteRead readAt(std::uint64_t offset, std::span<std::byte> bytes,
                        std::stop_token stop) override {
            if (offset >= 44 && ++payloadReads == 2) cancel.request_stop();
            return source->readAt(offset, bytes, stop);
        }
    };
    auto cancelling = std::make_shared<CancellingSource>(source);
    PcmWindowCache large(2000 * 2 * sizeof(float));
    large.bind(cancelling);
    auto failed = large.read(0, 2000, cancelling->cancel.get_token());
    CHECK(failed.status == WindowStatus::Cancelled && !failed.owner && failed.samples.empty());
    CHECK(large.retainedBytes() == 0);
    CHECK(large.peakRetainedBytes() == large.budgetBytes());
    auto resumed = large.read(0, 2000);
    const auto reference = WavDecoder{}.decode(f.full);
    REQUIRE(reference.ok);
    checkWindow(resumed, reference.audio, 0, 2000);
    CHECK(!resumed.cacheHit);
}

TEST_CASE(audio.render_window_epoch_lifetime_and_backpressure) {
    Fixture f;
    PcmWindowCache cache(3 * 64 * 2 * sizeof(float));
    cache.bind(completeSource(f));
    auto a = cache.read(0, 64);
    REQUIRE(a.status == WindowStatus::Ok);
    RenderWindowEpochs<2> epochs;
    std::cout << "native epoch atomics lock-free=" << epochs.lockFree() << '\n';
    if (!epochs.lockFree()) {
        CHECK(epochs.publish(a.owner) == RenderWindowEpochs<2>::Publish::NotLockFree);
        CHECK(epochs.beginEpoch() == nullptr);
        epochs.endEpoch();
        return;
    }
    using Status = RenderWindowEpochs<2>::Publish;
    epochs.setGeneration(a.owner->generation());
    CHECK(epochs.publish(a.owner) == Status::Ok);
    auto weak = std::weak_ptr<const PcmWindow>(a.owner);
    const auto* captured = epochs.beginEpoch();
    REQUIRE(captured == a.owner.get());
    a = {};
    cache.bind(completeSource(f)); // old cache index removed, slot keeps ownership
    auto b = cache.read(64, 64);
    REQUIRE(b.status == WindowStatus::Ok);
    epochs.setGeneration(b.owner->generation());
    CHECK(epochs.publish(weak.lock()) == Status::StaleGeneration);
    CHECK(epochs.publish(b.owner) == Status::Ok);
    CHECK(epochs.publish(b.owner) == Status::Backpressure);
    epochs.reclaim();
    CHECK(!weak.expired());
    CHECK(captured->samples()[0] == -1.0f);
    CHECK(cache.retainedBytes() == 2 * 64 * 2 * sizeof(float));
    epochs.endEpoch();
    CHECK(!weak.expired()); // no owner release on render
    epochs.reclaim();
    CHECK(weak.expired());
    REQUIRE(epochs.beginEpoch() == b.owner.get());
    epochs.endEpoch();
    epochs.reclaim();
    CHECK(epochs.publish(b.owner) == Status::Ok);
    epochs.setGeneration(b.owner->generation() + 1);
    CHECK(epochs.beginEpoch() == nullptr); // stale queued window consumed
    epochs.endEpoch();
    epochs.reclaim();
    epochs.setGeneration(b.owner->generation());
    CHECK(epochs.publish(b.owner) == Status::Ok);
    REQUIRE(epochs.beginEpoch() == b.owner.get());
    CHECK(epochs.publish(b.owner) == Status::Ok); // second queued slot survives stop
    epochs.requestStop();
    CHECK(epochs.publish(b.owner) == Status::Stopped);
    auto last = std::weak_ptr<const PcmWindow>(b.owner);
    b = {};
    cache.bind(nullptr);
    epochs.reclaim(); // stop cannot invalidate the borrowed pointer
    epochs.endEpoch();
    CHECK(epochs.beginEpoch() == nullptr);
    epochs.endEpoch();
    CHECK(!last.expired());
    epochs.clearAfterJoin(); // simulated consumer now quiescent
    CHECK(last.expired());
    CHECK(cache.retainedBytes() == 0);
}

TEST_CASE(audio.render_window_epoch_threaded_stress) {
    Fixture f;
    const auto reference = WavDecoder{}.decode(f.full);
    REQUIRE(reference.ok);
    constexpr std::size_t windowBytes = 64 * 2 * sizeof(float);
    PcmWindowCache cache(4 * windowBytes);
    cache.bind(completeSource(f));
    auto initial = cache.read(0, 64);
    REQUIRE(initial.owner);
    RenderWindowEpochs<3> epochs;
    if (!epochs.lockFree()) return;
    epochs.setGeneration(initial.owner->generation());
    initial = {};
    constexpr unsigned count = 50000;
    const auto offset = [](unsigned i) { return (i % 40) * 64; };
    std::atomic<bool> failed{false};
    std::atomic<unsigned> received{0};
    std::jthread consumer([&](std::stop_token stop) {
        unsigned i = 0;
        while (i < count && !stop.stop_requested()) {
            const auto* window = epochs.beginEpoch();
            const bool present = window != nullptr;
            if (present) {
                if (window->startFrame() != offset(i) || window->samples().size() != 128 ||
                    !std::equal(window->samples().begin(), window->samples().end(),
                                reference.audio.samples.begin() + offset(i) * 2))
                    failed.store(true, std::memory_order_relaxed);
                ++i;
            }
            epochs.endEpoch();
            if (!present) std::this_thread::yield();
        }
        received.store(i, std::memory_order_release);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    unsigned sent = 0;
    while (sent < count && std::chrono::steady_clock::now() < deadline) {
        epochs.reclaim();
        auto next = cache.read(offset(sent), 64);
        if (next.status == WindowStatus::BudgetExceeded) {
            std::this_thread::yield();
            continue;
        }
        if (!next.owner) {
            failed.store(true, std::memory_order_relaxed);
            break;
        }
        const auto status = epochs.publish(next.owner);
        if (status == RenderWindowEpochs<3>::Publish::Ok) ++sent;
        else if (status != RenderWindowEpochs<3>::Publish::Backpressure) {
            failed.store(true, std::memory_order_relaxed);
            break;
        } else std::this_thread::yield();
        if (cache.retainedBytes() > cache.budgetBytes())
            failed.store(true, std::memory_order_relaxed);
    }
    while (received.load(std::memory_order_acquire) < count &&
           std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    epochs.requestStop();
    consumer.request_stop();
    consumer.join();
    epochs.clearAfterJoin();
    CHECK(sent == count);
    CHECK(received.load() == count);
    CHECK(!failed.load());
    CHECK(cache.peakRetainedBytes() <= 4 * windowBytes);
    cache.bind(nullptr);
    CHECK(cache.retainedBytes() == 0);
}
