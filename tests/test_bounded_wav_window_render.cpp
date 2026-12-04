#include "framework.hpp"

#include "bgmedia/audio/WavDecoder.hpp"
#include "bgmedia/audio/experimental/BoundedWavWindowRenderer.hpp"
#include "bgmedia/audio/experimental/PcmCoverage.hpp"
#include "bgmedia/audio/experimental/PcmWindowCache.hpp"
#include "support/SyntheticSignals.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>

namespace bgmedia::experimental::detail {
struct BoundedWavWindowRendererTestProbe {
    static std::uint64_t beginRead(const SeekRequestSnapshot& snapshot) noexcept {
        return snapshot.beginRead();
    }
    static SeekRequestSnapshot::Read finishRead(
        const SeekRequestSnapshot& snapshot, std::uint64_t before) noexcept {
        return snapshot.finishRead(before);
    }
    static void beginPublish(SeekRequestSnapshot& snapshot) noexcept {
        snapshot.beginPublish();
    }
    static void writeFrame(SeekRequestSnapshot& snapshot,
                           std::uint64_t frame) noexcept {
        snapshot.writeFrame(frame);
    }
    static void finishPublish(SeekRequestSnapshot& snapshot) noexcept {
        snapshot.finishPublish();
    }
    template <typename Renderer>
    static void beginSeekPublish(Renderer& renderer, std::uint64_t frame) noexcept {
        renderer.seekRequest_.beginPublish();
        renderer.seekRequest_.writeFrame(frame);
    }
    template <typename Renderer>
    static void finishSeekPublish(Renderer& renderer) noexcept {
        renderer.seekRequest_.finishPublish();
    }
};
} // namespace bgmedia::experimental::detail

namespace {
using namespace bgmedia;
using namespace bgmedia::experimental;

constexpr std::size_t kBlockFrames = 256;
using Renderer = BoundedWavWindowRenderer<2, kBlockFrames>;
static_assert(noexcept(std::declval<Renderer&>().render(nullptr, kBlockFrames)));

struct WavFixture {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("bgmedia-p6f-bounded-wav-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".wav");
    ~WavFixture() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

struct WorkerRead {
    WindowRead read;
    PcmCoverageProof coverage;
};

WorkerRead readOnWorker(PcmWindowCache& cache, std::uint64_t generation,
                        std::uint64_t start, std::size_t frames) {
    WorkerRead result;
    std::thread worker([&] {
        result.read = cache.read(start, frames);
        if (result.read.owner) {
            const std::shared_ptr<const PcmWindow> one[] = {result.read.owner};
            result.coverage = provePcmCoverage(generation,
                {start, frames, 0, 0}, one, result.read.status);
        } else {
            const std::span<const std::shared_ptr<const PcmWindow>> none;
            result.coverage = provePcmCoverage(generation,
                {start, frames, 0, 0}, none, result.read.status);
        }
    });
    worker.join(); // only the serialized worker owns cache read/decode state
    return result;
}

std::uint64_t publishedBytesForFrame(std::uint64_t frame) {
    // test::writeWav16 emits canonical PCM16 RIFF with a 44-byte data offset.
    return 44 + frame * sizeof(std::int16_t);
}

void publishPrefix(LocalPrefixSource& source, std::uint64_t bytes,
                   std::uint64_t totalBytes) {
    REQUIRE(source.publish({bytes, totalBytes, false}));
    CHECK(!source.extent().final);
}

void compareBlock(const float* actual, const AudioData& oracle,
                  std::uint64_t startFrame, std::size_t frames) {
    REQUIRE(oracle.channels == 1);
    REQUIRE(startFrame + frames <= oracle.samples.size());
    for (std::size_t i = 0; i < frames; ++i) {
        CHECK(actual[i] == oracle.samples[static_cast<std::size_t>(startFrame) + i]);
    }
}
}

TEST_CASE(audio.bounded_wav_window_callback_progressive_rollover_shortage_seek_stale) {
    test::TrackOptions options;
    options.bpm = 117.0;
    options.duration = 3.0;
    const auto signal = test::makeClickTrack(options);
    REQUIRE(signal.audio.channels == 1);

    WavFixture fixture;
    REQUIRE(test::writeWav16(fixture.path, signal.audio));
    // Oracle is fully decoded before the progressive source is exposed.
    const auto oracle = WavDecoder{}.decode(fixture.path);
    REQUIRE(oracle.ok);
    REQUIRE(oracle.audio.channels == 1);
    const auto totalBytes = std::filesystem::file_size(fixture.path);
    const auto totalFrames = oracle.audio.samples.size();
    REQUIRE(totalFrames >= 5 * kBlockFrames);

    auto source = std::make_shared<LocalPrefixSource>(fixture.path);
    publishPrefix(*source, 44, totalBytes);
    const std::size_t windowBytes = kBlockFrames * sizeof(float);
    PcmWindowCache cache(4 * windowBytes);
    cache.bind(source);
    std::uint64_t sourceGeneration = 1; // first bind of a fresh cache

    Renderer renderer(1, oracle.audio.sampleRate);
    REQUIRE(renderer.lockFree());
    renderer.setGeneration(sourceGeneration);
    std::array<float, kBlockFrames> output{};

    // Header is parseable, but no PCM range is published yet. WouldBlock is
    // a starvation observation; it is not final EOF and it moves no cursor.
    auto unavailable = readOnWorker(cache, sourceGeneration, 0, kBlockFrames);
    REQUIRE(unavailable.read.status == WindowStatus::WouldBlock);
    REQUIRE(unavailable.coverage.status == PcmCoverageStatus::WouldBlock);
    REQUIRE(!unavailable.read.owner);
    output.fill(0.75f);
    CHECK(renderer.render(output.data(), output.size()) == Renderer::Result::NoUsableWindow);
    CHECK(std::all_of(output.begin(), output.end(), [](float v) { return v == 0.0f; }));
    CHECK(renderer.cursor() == 0);

    // Publish two adjacent blocks while the source itself remains non-final.
    publishPrefix(*source, publishedBytesForFrame(2 * kBlockFrames), totalBytes);
    auto first = readOnWorker(cache, sourceGeneration, 0, kBlockFrames);
    auto second = readOnWorker(cache, sourceGeneration, kBlockFrames, kBlockFrames);
    REQUIRE(first.read.status == WindowStatus::Ok && first.read.owner);
    REQUIRE(second.read.status == WindowStatus::Ok && second.read.owner);
    REQUIRE(first.coverage.status == PcmCoverageStatus::Covered);
    REQUIRE(second.coverage.status == PcmCoverageStatus::Covered);
    REQUIRE(first.read.owner->generation() == sourceGeneration);
    REQUIRE(second.read.owner->generation() == sourceGeneration);
    const std::shared_ptr<const PcmWindow> pair[] = {
        first.read.owner, second.read.owner};
    const auto wholeBlockCoverage = provePcmCoverage(sourceGeneration,
        {0, 2 * kBlockFrames, 0, 0}, pair);
    REQUIRE(wholeBlockCoverage.status == PcmCoverageStatus::Covered);
    REQUIRE(wholeBlockCoverage.required.begin == 0);
    REQUIRE(wholeBlockCoverage.required.end == 2 * kBlockFrames);
    CHECK(renderer.publish(first.read.owner) == Renderer::PublishResult::Ok);
    CHECK(renderer.publish(second.read.owner) == Renderer::PublishResult::Ok);
    first = {};
    second = {};

    CHECK(renderer.render(output.data(), output.size()) == Renderer::Result::Rendered);
    compareBlock(output.data(), oracle.audio, 0, kBlockFrames);
    CHECK(renderer.cursor() == kBlockFrames);
    renderer.reclaim();
    CHECK(renderer.render(output.data(), output.size()) == Renderer::Result::Rendered);
    compareBlock(output.data(), oracle.audio, kBlockFrames, kBlockFrames);
    CHECK(renderer.cursor() == 2 * kBlockFrames);
    renderer.reclaim();

    // No third window exists yet: silence is bounded and the play cursor holds.
    output.fill(0.75f);
    CHECK(renderer.render(output.data(), output.size()) == Renderer::Result::NoUsableWindow);
    CHECK(std::all_of(output.begin(), output.end(), [](float v) { return v == 0.0f; }));
    CHECK(renderer.cursor() == 2 * kBlockFrames);

    publishPrefix(*source, publishedBytesForFrame(3 * kBlockFrames), totalBytes);
    auto third = readOnWorker(cache, sourceGeneration,
                              2 * kBlockFrames, kBlockFrames);
    REQUIRE(third.coverage.status == PcmCoverageStatus::Covered);
    CHECK(renderer.publish(third.read.owner) == Renderer::PublishResult::Ok);
    third = {};
    CHECK(renderer.render(output.data(), output.size()) == Renderer::Result::Rendered);
    compareBlock(output.data(), oracle.audio, 2 * kBlockFrames, kBlockFrames);
    CHECK(renderer.cursor() == 3 * kBlockFrames);
    renderer.reclaim();

    // Queue a valid old-generation block, then rebind the same non-final source
    // and seek. The old immutable block must be retired silently, never consumed.
    publishPrefix(*source, publishedBytesForFrame(4 * kBlockFrames), totalBytes);
    auto stale = readOnWorker(cache, sourceGeneration,
                              3 * kBlockFrames, kBlockFrames);
    REQUIRE(stale.coverage.status == PcmCoverageStatus::Covered);
    const auto staleOwner = stale.read.owner;
    CHECK(renderer.publish(staleOwner) == Renderer::PublishResult::Ok);
    stale = {};

    cache.bind(source);
    ++sourceGeneration;
    renderer.setGeneration(sourceGeneration);
    const auto cursorBeforeDeferredSeek = renderer.cursor();
    detail::BoundedWavWindowRendererTestProbe::beginSeekPublish(
        renderer, 3 * kBlockFrames);
    output.fill(0.75f);
    CHECK(renderer.render(output.data(), output.size()) == Renderer::Result::SeekDeferred);
    CHECK(std::all_of(output.begin(), output.end(), [](float v) { return v == 0.0f; }));
    CHECK(renderer.cursor() == cursorBeforeDeferredSeek);
    detail::BoundedWavWindowRendererTestProbe::finishSeekPublish(renderer);
    // Two close requests are last-writer-wins and each gets one revision.
    renderer.requestSeek(3 * kBlockFrames);
    renderer.requestSeek(4 * kBlockFrames);
    publishPrefix(*source, publishedBytesForFrame(5 * kBlockFrames), totalBytes);
    auto afterSeek = readOnWorker(cache, sourceGeneration,
                                  4 * kBlockFrames, kBlockFrames);
    REQUIRE(afterSeek.coverage.status == PcmCoverageStatus::Covered);
    REQUIRE(afterSeek.read.owner->generation() == sourceGeneration);
    CHECK(renderer.publish(staleOwner) == Renderer::PublishResult::StaleGeneration);

    output.fill(0.75f);
    CHECK(renderer.render(output.data(), output.size()) == Renderer::Result::NoUsableWindow);
    CHECK(std::all_of(output.begin(), output.end(), [](float v) { return v == 0.0f; }));
    CHECK(renderer.cursor() == 4 * kBlockFrames); // seek applied; stale block did not advance it
    renderer.reclaim();

    CHECK(renderer.publish(afterSeek.read.owner) == Renderer::PublishResult::Ok);
    afterSeek = {};
    CHECK(renderer.render(output.data(), output.size()) == Renderer::Result::Rendered);
    compareBlock(output.data(), oracle.audio, 4 * kBlockFrames, kBlockFrames);
    CHECK(renderer.cursor() == 5 * kBlockFrames);
    renderer.reclaim();

    publishPrefix(*source, publishedBytesForFrame(6 * kBlockFrames), totalBytes);
    auto nextAfterSeek = readOnWorker(cache, sourceGeneration,
                                      5 * kBlockFrames, kBlockFrames);
    REQUIRE(nextAfterSeek.coverage.status == PcmCoverageStatus::Covered);
    CHECK(renderer.publish(nextAfterSeek.read.owner) == Renderer::PublishResult::Ok);
    nextAfterSeek = {};
    CHECK(renderer.render(output.data(), output.size()) == Renderer::Result::Rendered);
    compareBlock(output.data(), oracle.audio, 5 * kBlockFrames, kBlockFrames);
    CHECK(renderer.cursor() == 6 * kBlockFrames); // seek revision was not reapplied
    renderer.reclaim();
    CHECK(!source->extent().final);

    std::cout << "P6f bounded WAV callback: rate=" << oracle.audio.sampleRate
              << " channels=1 block_frames=" << kBlockFrames
              << " two_window_rollover=sample_exact shortage=cursor_held"
              << " seek_frame=" << 4 * kBlockFrames
              << " stale_generation_rejected=1 source_final=0"
              << " underruns_are_not_latency_samples=1\n";
    renderer.shutdownAfterRenderJoin();
}

TEST_CASE(audio.bounded_wav_seek_snapshot_interleaving_keeps_full_frame) {
    using Probe = detail::BoundedWavWindowRendererTestProbe;
    detail::SeekRequestSnapshot snapshot;
    REQUIRE(snapshot.lockFree());
    snapshot.publish(41);

    // Reader observes revision N; the sole writer starts N+1 and changes the
    // frame before publishing its even revision. Validation must defer rather
    // than accept the new frame under the old revision.
    const auto oldRevision = Probe::beginRead(snapshot);
    REQUIRE(oldRevision == 2);
    Probe::beginPublish(snapshot);
    Probe::writeFrame(snapshot, std::numeric_limits<std::uint64_t>::max());
    const auto raced = Probe::finishRead(snapshot, oldRevision);
    CHECK(!raced.stable);
    Probe::finishPublish(snapshot);

    const auto committed = snapshot.read();
    REQUIRE(committed.stable);
    CHECK(committed.revision == 4);
    CHECK(committed.frame == std::numeric_limits<std::uint64_t>::max());
    const auto repeated = snapshot.read();
    CHECK(repeated.stable);
    CHECK(repeated.revision == committed.revision);
    CHECK(repeated.frame == committed.frame);

    // Two nearby publications preserve all 64 frame bits and expose only the
    // latest coherent request; no packing/truncation is used.
    snapshot.publish(0x8000000000000001ULL);
    snapshot.publish(0xFFFFFFFFFFFFFFFEULL);
    const auto latest = snapshot.read();
    CHECK(latest.stable);
    CHECK(latest.revision == 8);
    CHECK(latest.frame == 0xFFFFFFFFFFFFFFFEULL);

    // Exercise the same single-writer/multiple-reader overlap on real threads.
    // In this fresh snapshot, every committed frame encodes its revision.
    detail::SeekRequestSnapshot concurrent;
    std::atomic<bool> writerDone{false};
    std::atomic<bool> readerReady{false};
    std::atomic<std::uint64_t> stableReads{0};
    std::atomic<bool> tornPair{false};
    std::thread reader([&] {
        const auto initial = concurrent.read();
        if (initial.stable) stableReads.fetch_add(1, std::memory_order_relaxed);
        readerReady.store(true, std::memory_order_release);
        while (!writerDone.load(std::memory_order_acquire)) {
            const auto value = concurrent.read();
            if (!value.stable) continue;
            stableReads.fetch_add(1, std::memory_order_relaxed);
            if (value.frame != value.revision / 2) {
                tornPair.store(true, std::memory_order_relaxed);
                break;
            }
        }
    });
    while (!readerReady.load(std::memory_order_acquire)) std::this_thread::yield();
    for (std::uint64_t frame = 1; frame <= 20000; ++frame) {
        concurrent.publish(frame);
        if ((frame & 255U) == 0) std::this_thread::yield();
    }
    writerDone.store(true, std::memory_order_release);
    reader.join();
    CHECK(stableReads.load(std::memory_order_relaxed) > 0);
    CHECK(!tornPair.load(std::memory_order_relaxed));
}
