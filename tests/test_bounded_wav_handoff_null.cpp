#include "framework.hpp"

#include "bgmedia/audio/experimental/BoundedWavWindowRenderer.hpp"
#include "bgmedia/audio/experimental/PcmWindowCache.hpp"
#include "miniaudio.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace bgmedia::experimental;

constexpr std::size_t kFrames = 256;
constexpr std::uint32_t kRate = 48000;
using Renderer = BoundedWavWindowRenderer<2, kFrames>;

void writeU16(std::ofstream& out, std::uint16_t value) {
    const char bytes[] = {static_cast<char>(value),
                          static_cast<char>(value >> 8)};
    out.write(bytes, sizeof(bytes));
}
void writeU32(std::ofstream& out, std::uint32_t value) {
    const char bytes[] = {static_cast<char>(value),
                          static_cast<char>(value >> 8),
                          static_cast<char>(value >> 16),
                          static_cast<char>(value >> 24)};
    out.write(bytes, sizeof(bytes));
}

struct WavFixture {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("bgmedia-handoff-null-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".wav");
    std::vector<std::int16_t> pcm = [] {
        std::vector<std::int16_t> values(4096);
        for (std::size_t i = 0; i < values.size(); ++i) {
            const auto value = static_cast<int>((i * 997) % 60001) - 30000;
            values[i] = static_cast<std::int16_t>(value);
        }
        return values;
    }();
    std::vector<float> fullRoute = [] (const std::vector<std::int16_t>& values) {
        std::vector<float> decoded;
        decoded.reserve(values.size());
        for (const auto value : values) {
            decoded.push_back(static_cast<float>(value) / 32768.0f);
        }
        return decoded;
    }(pcm);

    WavFixture() {
        std::ofstream out(path, std::ios::binary);
        out.write("RIFF", 4);
        writeU32(out, 36 + static_cast<std::uint32_t>(pcm.size() * 2));
        out.write("WAVEfmt ", 8);
        writeU32(out, 16);
        writeU16(out, 1);
        writeU16(out, 1);
        writeU32(out, kRate);
        writeU32(out, kRate * 2);
        writeU16(out, 2);
        writeU16(out, 16);
        out.write("data", 4);
        writeU32(out, static_cast<std::uint32_t>(pcm.size() * 2));
        for (const auto value : pcm) writeU16(out, static_cast<std::uint16_t>(value));
        out.close();
        if (!out) throw bgmedia::test::Failure("could not write synthetic WAV fixture");
    }

    ~WavFixture() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

struct EventOrder {
    std::atomic<std::uint64_t> next{0};
    std::uint64_t mark() noexcept {
        return next.fetch_add(1, std::memory_order_seq_cst) + 1;
    }
};

struct ProgressiveOwner {
    ProgressiveOwner(Renderer& renderer, const std::vector<float>& full,
                     EventOrder& order, std::atomic<bool>& destroyed)
        : renderer(renderer), full(full), order(order), destroyed(destroyed) {}
    ~ProgressiveOwner() { destroyed.store(true, std::memory_order_release); }

    Renderer& renderer;
    const std::vector<float>& full;
    EventOrder& order;
    std::atomic<bool>& destroyed;
    std::mutex mutex;
    std::condition_variable changed;
    bool firstBlockHeld = false;
    bool releaseFirstBlock = false;
    std::atomic<bool> terminal{false};
    std::atomic<unsigned> callbacks{0};
    std::atomic<unsigned> active{0};
    std::atomic<unsigned> exits{0};
    std::atomic<std::uint64_t> lastExitSequence{0};
    std::atomic<bool> exactFirstBlock{false};
};

void progressiveCallback(ma_device* device, void* output, const void*,
                         ma_uint32 frameCount) {
    auto* owner = static_cast<ProgressiveOwner*>(device->pUserData);
    auto* samples = static_cast<float*>(output);
    owner->active.fetch_add(1, std::memory_order_relaxed);
    const unsigned call = owner->callbacks.fetch_add(1, std::memory_order_relaxed);

    if (call == 0) {
        bool exact = false;
        if (frameCount == kFrames) {
            const auto result = owner->renderer.render(samples, frameCount);
            exact = result == Renderer::Result::Rendered &&
                std::equal(samples, samples + kFrames, owner->full.begin());
        } else {
            std::fill_n(samples, static_cast<std::size_t>(frameCount), 0.0f);
        }
        owner->exactFirstBlock.store(exact, std::memory_order_release);
        {
            std::unique_lock lock(owner->mutex);
            owner->firstBlockHeld = true;
            owner->changed.notify_all();
            // Test-only barrier lets the control thread begin ma_device_stop
            // while this actual miniaudio callback is still in flight.
            owner->changed.wait_for(lock, 4s,
                                    [&] { return owner->releaseFirstBlock; });
        }
    } else {
        std::fill_n(samples, static_cast<std::size_t>(frameCount), 0.0f);
    }

    owner->active.fetch_sub(1, std::memory_order_release);
    owner->exits.fetch_add(1, std::memory_order_relaxed);
    owner->lastExitSequence.store(owner->order.mark(), std::memory_order_release);
}

struct LegacyOwner {
    LegacyOwner(const std::vector<float>& samples, EventOrder& order,
                std::atomic<unsigned>& oldActive, std::size_t resumeFrame)
        : samples(samples), order(order), oldActive(oldActive),
          cursor(resumeFrame) {}

    const std::vector<float>& samples;
    EventOrder& order;
    std::atomic<unsigned>& oldActive;
    std::atomic<std::size_t> cursor;
    std::atomic<std::size_t> firstStartFrame{0};
    std::atomic<unsigned> callbacks{0};
    std::atomic<unsigned> oldActiveAtFirst{99};
    std::atomic<std::uint64_t> firstCallbackSequence{0};
    std::atomic<bool> firstBlockMatches{false};
    std::mutex mutex;
    std::condition_variable changed;
};

void legacyFullRouteCallback(ma_device* device, void* output, const void*,
                             ma_uint32 frameCount) {
    auto* owner = static_cast<LegacyOwner*>(device->pUserData);
    auto* out = static_cast<float*>(output);
    const auto start = owner->cursor.fetch_add(frameCount, std::memory_order_relaxed);
    const auto count = static_cast<std::size_t>(frameCount);
    const auto available = start < owner->samples.size()
        ? std::min(count, owner->samples.size() - start) : 0;
    std::copy_n(owner->samples.data() + std::min(start, owner->samples.size()),
                available, out);
    std::fill(out + available, out + count, 0.0f);

    const unsigned call = owner->callbacks.fetch_add(1, std::memory_order_relaxed);
    if (call == 0) {
        owner->oldActiveAtFirst.store(owner->oldActive.load(std::memory_order_acquire),
                                      std::memory_order_release);
        owner->firstStartFrame.store(start, std::memory_order_relaxed);
        owner->firstBlockMatches.store(
            count != 0 && available == count &&
                std::equal(out, out + count, owner->samples.data() + start),
            std::memory_order_relaxed);
        {
            std::lock_guard lock(owner->mutex);
            owner->firstCallbackSequence.store(owner->order.mark(),
                                               std::memory_order_release);
        }
        owner->changed.notify_all();
    }
}

class NullPlaybackDevice {
public:
    ~NullPlaybackDevice() { close(); }

    ma_result start(ma_device_data_proc callback, void* owner) {
        const ma_backend backend = ma_backend_null;
        ma_result result = ma_context_init(&backend, 1, nullptr, &context_);
        if (result != MA_SUCCESS) return result;
        contextReady_ = true;
        ma_device_config config = ma_device_config_init(ma_device_type_playback);
        config.playback.format = ma_format_f32;
        config.playback.channels = 1;
        config.sampleRate = kRate;
        config.periodSizeInFrames = static_cast<ma_uint32>(kFrames);
        config.periods = 1;
        config.dataCallback = callback;
        config.pUserData = owner;
        result = ma_device_init(&context_, &config, &device_);
        if (result != MA_SUCCESS) return result;
        deviceReady_ = true;
        result = ma_device_start(&device_);
        if (result == MA_SUCCESS) started_ = true;
        return result;
    }

    ma_result stop() {
        if (!started_) return MA_SUCCESS;
        const ma_result result = ma_device_stop(&device_);
        if (result == MA_SUCCESS) started_ = false;
        return result;
    }

    void close() {
        if (started_) (void)stop();
        if (deviceReady_) {
            ma_device_uninit(&device_);
            deviceReady_ = false;
        }
        if (contextReady_) {
            ma_context_uninit(&context_);
            contextReady_ = false;
        }
    }

private:
    ma_context context_{};
    ma_device device_{};
    bool contextReady_ = false;
    bool deviceReady_ = false;
    bool started_ = false;
};

} // namespace

TEST_CASE(audio.bounded_wav_handoff_null.real_device_stop_orders_fallback) {
    if (!ma_is_backend_enabled(ma_backend_null)) {
        std::cout << "BGMEDIA_NULL_BACKEND_SKIPPED: miniaudio Null backend is disabled\n";
        return;
    }
    WavFixture wav;
    REQUIRE(std::filesystem::file_size(wav.path) == 44 + wav.pcm.size() * 2);

    auto source = std::make_shared<LocalPrefixSource>(wav.path);
    const auto totalBytes = std::filesystem::file_size(wav.path);
    REQUIRE(source->publish({44 + kFrames * sizeof(std::int16_t), totalBytes, false}));
    PcmWindowCache cache(kFrames * sizeof(float));
    cache.bind(source);
    WindowRead first;
    std::thread loader([&] { first = cache.read(0, kFrames); });
    loader.join();
    REQUIRE(first.status == WindowStatus::Ok);
    REQUIRE(first.owner);
    REQUIRE(!source->extent().final);

    Renderer renderer(1, kRate);
    REQUIRE(renderer.lockFree());
    renderer.setGeneration(first.owner->generation());
    auto lateReadyWindow = first.owner;
    REQUIRE(renderer.publish(first.owner) == Renderer::PublishResult::Ok);
    first = {};

    EventOrder order;
    std::atomic<bool> oldOwnerDestroyed{false};
    auto oldOwner = std::make_shared<ProgressiveOwner>(
        renderer, wav.fullRoute, order, oldOwnerDestroyed);
    NullPlaybackDevice progressiveDevice;
    const ma_result progressiveStart =
        progressiveDevice.start(&progressiveCallback, oldOwner.get());
    REQUIRE(progressiveStart == MA_SUCCESS);

    bool firstCallbackHeld = false;
    {
        std::unique_lock lock(oldOwner->mutex);
        firstCallbackHeld = oldOwner->changed.wait_for(
            lock, 3s, [&] { return oldOwner->firstBlockHeld; });
    }
    if (!firstCallbackHeld) {
        {
            std::lock_guard lock(oldOwner->mutex);
            oldOwner->releaseFirstBlock = true;
        }
        oldOwner->changed.notify_all();
        (void)progressiveDevice.stop();
        progressiveDevice.close();
        CHECK(firstCallbackHeld);
    }

    enum class Route { Progressive, Stopping, Legacy };
    Route route = Route::Progressive;
    unsigned fallbackStarts = 0;
    unsigned duplicateFallbacks = 0;
    unsigned lateReadyEvents = 0;
    unsigned ignoredLateReady = 0;
    bool stopWasBlocked = false;
    bool firstBlockWasExact = oldOwner->exactFirstBlock.load(std::memory_order_acquire);
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> stopReturned{false};
    std::thread releaseGate([&] {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (!stopRequested.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        if (stopRequested.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(75ms);
            stopWasBlocked = !stopReturned.load(std::memory_order_acquire);
        }
        {
            std::lock_guard lock(oldOwner->mutex);
            oldOwner->releaseFirstBlock = true;
        }
        oldOwner->changed.notify_all();
    });

    auto requestFallback = [&] {
        if (route != Route::Progressive) {
            ++duplicateFallbacks;
            return false;
        }
        route = Route::Stopping;
        oldOwner->terminal.store(true, std::memory_order_release);
        stopRequested.store(true, std::memory_order_release);
        const ma_result stopped = progressiveDevice.stop();
        stopReturned.store(true, std::memory_order_release);
        const auto stopSequence = order.mark();
        releaseGate.join();
        if (stopped != MA_SUCCESS) return false;
        const auto lastOldExit =
            oldOwner->lastExitSequence.load(std::memory_order_acquire);
        const auto oldActiveAtStop = oldOwner->active.load(std::memory_order_acquire);
        const bool ownerAliveAtStop = !oldOwnerDestroyed.load(std::memory_order_acquire);
        // The old callback is quiescent; the renderer cursor is the first
        // frame it has not already handed to the device.
        const auto resumeFrame = static_cast<std::size_t>(renderer.cursor());

        progressiveDevice.close();
        renderer.shutdownAfterRenderJoin();
        renderer.reclaim();
        const auto oldOwnerAliveAfterUninit =
            !oldOwnerDestroyed.load(std::memory_order_acquire);

        route = Route::Legacy;
        LegacyOwner legacyOwner(wav.fullRoute, order, oldOwner->active, resumeFrame);
        NullPlaybackDevice legacyDevice;
        ++fallbackStarts;
        const ma_result legacyStart =
            legacyDevice.start(&legacyFullRouteCallback, &legacyOwner);
        bool newCallbackObserved = false;
        if (legacyStart == MA_SUCCESS) {
            std::unique_lock lock(legacyOwner.mutex);
            newCallbackObserved = legacyOwner.changed.wait_for(
                lock, 3s, [&] {
                    return legacyOwner.firstCallbackSequence.load(std::memory_order_acquire) != 0;
                });
        }
        const auto newSequence =
            legacyOwner.firstCallbackSequence.load(std::memory_order_acquire);
        const auto oldExitSequence = lastOldExit;
        const bool noOverlap = legacyOwner.oldActiveAtFirst.load() == 0;
        const bool ordered = oldExitSequence < stopSequence &&
                             stopSequence < newSequence;
        const auto firstFullFrame =
            legacyOwner.firstStartFrame.load(std::memory_order_relaxed);
        const bool firstFullBlockExact =
            legacyOwner.firstBlockMatches.load(std::memory_order_relaxed);
        legacyDevice.close();
        oldOwner.reset();
        const bool ownerReleasedAfterUninit =
            oldOwnerDestroyed.load(std::memory_order_acquire);

        CHECK(stopped == MA_SUCCESS);
        CHECK(stopWasBlocked);
        CHECK(oldActiveAtStop == 0);
        CHECK(ownerAliveAtStop);
        CHECK(oldOwnerAliveAfterUninit);
        CHECK(ownerReleasedAfterUninit);
        CHECK(ordered);
        CHECK(noOverlap);
        CHECK(newCallbackObserved);
        CHECK(resumeFrame == kFrames); // old route rendered exactly one PCM block
        CHECK(firstFullFrame != 0);   // a legacy restart from the beginning is wrong
        CHECK(firstFullFrame == resumeFrame);
        CHECK(firstFullBlockExact);
        return true;
    };

    const bool firstFallbackStarted = requestFallback();
    ++lateReadyEvents;
    const bool lateReadyAccepted = route == Route::Progressive &&
        renderer.publish(lateReadyWindow) == Renderer::PublishResult::Ok;
    if (!lateReadyAccepted) ++ignoredLateReady;
    const bool secondFallbackStarted = requestFallback();

    CHECK(firstBlockWasExact);
    CHECK(!source->extent().final);
    CHECK(firstFallbackStarted);
    CHECK(!secondFallbackStarted);
    CHECK(fallbackStarts == 1);
    CHECK(duplicateFallbacks == 1);
    CHECK(lateReadyEvents == 1);
    CHECK(ignoredLateReady == 1);
    CHECK(route == Route::Legacy);
    std::cout << "headless Null handoff: partial_exact=1 old_exit_before_new=1"
              << " legacy_starts=1 legacy_start_frame=" << kFrames
              << " duplicate_fallback=ignored"
              << " late_ready=ignored physical_silence=not_tested\n";
}
