#pragma once

#include "bgmedia/audio/experimental/PcmWindowCache.hpp"

#include <array>
#include <atomic>
#include <cassert>

namespace bgmedia::experimental {

// SPSC FIFO handoff: one serialized control publisher, one serialized render
// consumer. No producer overwrite of a queued or acquired slot. One window
// per callback epoch; an empty epoch is permitted. This is not a mixer API.
template <std::size_t Capacity>
class RenderWindowEpochs {
    static_assert(Capacity > 0);
    enum State : unsigned { Free, Published, Retired };
    struct Slot {
        std::atomic<unsigned> state{Free};
        std::shared_ptr<const PcmWindow> owner;
    };
public:
    enum class Publish { Ok, Backpressure, StaleGeneration, Invalid, Stopped, NotLockFree };

    RenderWindowEpochs() noexcept
        : lockFree_(generation_.is_lock_free() && stopped_.is_lock_free()) {
        for (const auto& slot : slots_) lockFree_ = lockFree_ && slot.state.is_lock_free();
    }
    RenderWindowEpochs(const RenderWindowEpochs&) = delete;
    RenderWindowEpochs& operator=(const RenderWindowEpochs&) = delete;

    [[nodiscard]] bool lockFree() const noexcept { return lockFree_; }

    // Control only. Changing generation invalidates queued old windows;
    // an already entered epoch may finish using its immutable snapshot.
    void setGeneration(std::uint64_t generation) noexcept {
        generation_.store(generation, std::memory_order_release);
    }

    // Control only, including owner copy/destruction. Cache's retained-byte
    // budget still charges owners in all published, acquired and retired slots.
    [[nodiscard]] Publish publish(const std::shared_ptr<const PcmWindow>& owner) {
        if (!lockFree_) return Publish::NotLockFree;
        if (stopped_.load(std::memory_order_acquire)) return Publish::Stopped;
        if (!owner) return Publish::Invalid;
        if (owner->generation() != generation_.load(std::memory_order_acquire))
            return Publish::StaleGeneration;
        reclaim();
        auto& slot = slots_[write_];
        if (slot.state.load(std::memory_order_acquire) != Free) return Publish::Backpressure;
        slot.owner = owner;
        slot.state.store(Published, std::memory_order_release);
        write_ = (write_ + 1) % Capacity;
        return Publish::Ok;
    }

    // Render only. Exactly one begin/end pair, no nesting. Returned pointer
    // is borrowed until endEpoch, including when generation changes mid-call.
    // No owning shared_ptr operation, allocator, lock, retry loop or I/O.
    [[nodiscard]] const PcmWindow* beginEpoch() noexcept {
        assert(!entered_);
        entered_ = true;
        if (!lockFree_ || stopped_.load(std::memory_order_acquire)) return nullptr;
        auto& slot = slots_[read_];
        if (slot.state.load(std::memory_order_acquire) != Published) return nullptr;
        acquired_ = true;
        const auto* window = slot.owner.get();
        return window->generation() == generation_.load(std::memory_order_acquire)
            ? window : nullptr;
    }

    void endEpoch() noexcept {
        assert(entered_);
        if (acquired_) {
            // All reads of this slot and its PCM happen-before publisher
            // observes Retired with acquire. Do not touch slot afterwards.
            slots_[read_].state.store(Retired, std::memory_order_release);
            read_ = (read_ + 1) % Capacity;
            acquired_ = false;
        }
        entered_ = false;
    }

    // Control only; release of owners is never performed by render.
    void reclaim() noexcept {
        for (auto& slot : slots_) {
            if (slot.state.load(std::memory_order_acquire) == Retired) {
                slot.owner.reset();
                slot.state.store(Free, std::memory_order_relaxed);
            }
        }
    }

    void requestStop() noexcept { stopped_.store(true, std::memory_order_release); }

    // Control only AFTER requestStop and external render join/quiescence.
    // Stop alone is not a join and cannot revoke a borrowed snapshot.
    // Destructor has the same external quiescence requirement.
    void clearAfterJoin() noexcept {
        assert(stopped_.load(std::memory_order_acquire));
        assert(!entered_);
        for (auto& slot : slots_) {
            slot.owner.reset();
            slot.state.store(Free, std::memory_order_relaxed);
        }
    }
private:
    std::array<Slot, Capacity> slots_{};
    std::atomic<std::uint64_t> generation_{0};
    std::atomic<bool> stopped_{false};
    bool lockFree_;
    std::size_t write_ = 0; // publisher only
    std::size_t read_ = 0;  // consumer only
    bool entered_ = false;
    bool acquired_ = false;
};
}
