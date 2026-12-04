#include "framework.hpp"

#include "miniaudio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace {

using namespace std::chrono_literals;

struct CallbackOwner {
    explicit CallbackOwner(std::atomic<bool>& destroyed) : destroyed(destroyed) {}
    ~CallbackOwner() { destroyed.store(true, std::memory_order_release); }

    std::atomic<bool>& destroyed;
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool release = false;
    std::atomic<unsigned> calls{0};
    std::atomic<unsigned> active{0};
};

void blockingCallback(ma_device* device, void* output, const void*,
                      ma_uint32 frameCount) {
    auto* owner = static_cast<CallbackOwner*>(device->pUserData);
    owner->active.fetch_add(1, std::memory_order_relaxed);
    owner->calls.fetch_add(1, std::memory_order_relaxed);
    std::fill_n(static_cast<float*>(output),
                static_cast<std::size_t>(frameCount) * 2, 0.0f);

    std::unique_lock lock(owner->mutex);
    owner->entered = true;
    owner->changed.notify_all();
    owner->changed.wait(lock, [&] { return owner->release; });
    owner->active.fetch_sub(1, std::memory_order_release);
}

class NullPlaybackDevice {
public:
    ~NullPlaybackDevice() { close(); }

    ma_result open(CallbackOwner* owner) {
        const ma_backend backend = ma_backend_null;
        ma_result result = ma_context_init(&backend, 1, nullptr, &context_);
        if (result != MA_SUCCESS) return result;
        contextReady_ = true;

        ma_device_config config = ma_device_config_init(ma_device_type_playback);
        config.playback.format = ma_format_f32;
        config.playback.channels = 2;
        config.sampleRate = 48000;
        config.periodSizeInFrames = 128;
        config.dataCallback = &blockingCallback;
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

class StopWorker {
public:
    explicit StopWorker(CallbackOwner& owner) : owner_(owner) {}
    ~StopWorker() {
        releaseCallback();
        if (thread_.joinable()) thread_.join();
    }

    template <typename Function>
    void start(Function&& function) {
        thread_ = std::thread(std::forward<Function>(function));
    }

    void join() { thread_.join(); }

private:
    void releaseCallback() {
        {
            std::lock_guard lock(owner_.mutex);
            owner_.release = true;
        }
        owner_.changed.notify_all();
    }

    CallbackOwner& owner_;
    std::thread thread_;
};

} // namespace

TEST_CASE(miniaudio_stop.waits_for_real_null_backend_callback_quiescence) {
    if (!ma_is_backend_enabled(ma_backend_null)) {
        throw bgmedia::test::Skip("miniaudio was built without its Null backend");
    }

    std::atomic<bool> ownerDestroyed{false};
    auto owner = std::make_unique<CallbackOwner>(ownerDestroyed);
    NullPlaybackDevice device;
    const ma_result openResult = device.open(owner.get());
    CHECK(openResult == MA_SUCCESS);

    bool callbackEntered = false;
    {
        std::unique_lock lock(owner->mutex);
        callbackEntered = owner->changed.wait_for(lock, 2s,
                                                   [&] { return owner->entered; });
    }
    if (!callbackEntered) {
        {
            std::lock_guard lock(owner->mutex);
            owner->release = true;
        }
        owner->changed.notify_all();
        (void)device.stop();
        device.close();
        CHECK(callbackEntered);
    }

    std::atomic<bool> stopCallEntered{false};
    std::atomic<bool> stopReturned{false};
    ma_result stopResult = MA_ERROR;
    bool stopCallStarted = false;
    bool stopWasBlockedByCallback = false;
    bool stopCompleted = false;
    {
        StopWorker stopper(*owner);
        stopper.start([&] {
            stopCallEntered.store(true, std::memory_order_release);
            owner->changed.notify_all();
            stopResult = device.stop();
            stopReturned.store(true, std::memory_order_release);
            owner->changed.notify_all();
        });

        {
            std::unique_lock lock(owner->mutex);
            stopCallStarted = owner->changed.wait_for(lock, 2s, [&] {
                return stopCallEntered.load(std::memory_order_acquire);
            });
            if (stopCallStarted) {
                stopWasBlockedByCallback = !owner->changed.wait_for(
                    lock, 100ms,
                    [&] { return stopReturned.load(std::memory_order_acquire); });
            }
            owner->release = true;
        }
        owner->changed.notify_all();

        {
            std::unique_lock lock(owner->mutex);
            stopCompleted = owner->changed.wait_for(lock, 2s, [&] {
                return stopReturned.load(std::memory_order_acquire);
            });
        }
        // The CTest registration also imposes a 15-second process timeout if
        // the backend fails to honor stop after the callback gate is released.
        stopper.join();
    }

    const unsigned callbacksAtStop = owner->calls.load(std::memory_order_acquire);
    const unsigned callbacksStillActive = owner->active.load(std::memory_order_acquire);
    std::this_thread::sleep_for(50ms);
    const unsigned callbacksAfterQuietWindow =
        owner->calls.load(std::memory_order_acquire);
    const bool ownerSurvivedQuiescence = !ownerDestroyed.load(std::memory_order_acquire);

    device.close();
    owner.reset();

    CHECK(stopCallStarted);
    CHECK(stopWasBlockedByCallback);
    CHECK(stopCompleted);
    CHECK(stopResult == MA_SUCCESS);
    CHECK(callbacksStillActive == 0);
    CHECK(callbacksAfterQuietWindow == callbacksAtStop);
    CHECK(ownerSurvivedQuiescence);
    CHECK(ownerDestroyed.load(std::memory_order_acquire));
}
