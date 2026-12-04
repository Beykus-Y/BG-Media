#pragma once

#include "bgmedia/audio/experimental/RenderWindowEpochs.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

namespace bgmedia::experimental {

namespace detail {

// Atomic seqlock snapshot for the single control-thread seek writer and the
// render-thread reader. The frame stays a full uint64_t; sequence and payload
// are sequentially consistent so a reader cannot combine an old sequence with
// a newer frame. An in-progress/changing snapshot is deferred in one bounded
// read attempt. As with any finite sequence counter, fewer than 2^63 complete
// publishes may occur between a reader's two sequence observations.
class SeekRequestSnapshot {
public:
    struct Read {
        bool stable = false;
        std::uint64_t revision = 0;
        std::uint64_t frame = 0;
    };

    [[nodiscard]] bool lockFree() const noexcept {
        return sequence_.is_lock_free() && frame_.is_lock_free();
    }

    void publish(std::uint64_t frame) noexcept {
        beginPublish();
        writeFrame(frame);
        finishPublish();
    }

    [[nodiscard]] Read read() const noexcept {
        return finishRead(beginRead());
    }

private:
    friend struct BoundedWavWindowRendererTestProbe;

    [[nodiscard]] std::uint64_t beginRead() const noexcept {
        return sequence_.load(std::memory_order_seq_cst);
    }

    [[nodiscard]] Read finishRead(std::uint64_t before) const noexcept {
        if (before & 1U) return {};
        const auto frame = frame_.load(std::memory_order_seq_cst);
        const auto after = sequence_.load(std::memory_order_seq_cst);
        if (before != after || (after & 1U)) return {};
        return {true, after, frame};
    }

    // Split private operations are exposed only to the regression probe so
    // tests can force the precise publication interleaving deterministically.
    void beginPublish() noexcept {
        sequence_.store(writerRevision_ + 1, std::memory_order_seq_cst);
    }
    void writeFrame(std::uint64_t frame) noexcept {
        frame_.store(frame, std::memory_order_seq_cst);
    }
    void finishPublish() noexcept {
        writerRevision_ += 2;
        sequence_.store(writerRevision_, std::memory_order_seq_cst);
    }

    std::atomic<std::uint64_t> sequence_{0};
    std::atomic<std::uint64_t> frame_{0};
    std::uint64_t writerRevision_ = 0; // control writer only
};

struct BoundedWavWindowRendererTestProbe;

} // namespace detail

// Experimental sample-copy callback for already-decoded canonical-WAV windows.
// It is deliberately not a MixEngine, WSOLA, transition, or production host API.
// One callback consumes exactly one immutable window and advances only on success.
template <std::size_t Capacity, std::size_t MaxFramesPerCallback>
class BoundedWavWindowRenderer {
    static_assert(Capacity > 0);
    static_assert(MaxFramesPerCallback > 0);
    static_assert(MaxFramesPerCallback <= std::numeric_limits<std::size_t>::max() / 2);
public:
    enum class Result : std::uint8_t {
        Rendered,
        NoUsableWindow, // empty queue, stale generation, or stopped handoff
        WindowMismatch,
        InvalidRequest,
        NotLockFree,
        SeekDeferred
    };
    using PublishResult = typename RenderWindowEpochs<Capacity>::Publish;

    explicit BoundedWavWindowRenderer(std::uint16_t channels,
                                     std::uint32_t sampleRate) noexcept
        : channels_(channels), sampleRate_(sampleRate), epochs_(),
          lockFree_(epochs_.lockFree() && seekRequest_.lockFree() &&
                    publishedCursor_.is_lock_free()) {}

    [[nodiscard]] bool lockFree() const noexcept { return lockFree_; }

    // Control/publisher thread only. Each window must match this generation.
    void setGeneration(std::uint64_t generation) noexcept {
        epochs_.setGeneration(generation);
    }

    // Single control writer. Render observes one coherent latest request per
    // callback; a request racing the snapshot is deferred to the next callback.
    void requestSeek(std::uint64_t frame) noexcept {
        seekRequest_.publish(frame);
    }

    // Control/publisher thread only. Copies the owner there, never in render().
    [[nodiscard]] PublishResult publish(
        const std::shared_ptr<const PcmWindow>& window) {
        return epochs_.publish(window);
    }

    // Control thread only. Reclaims retired owners away from render().
    void reclaim() noexcept { epochs_.reclaim(); }

    // Render thread only. No allocation, lock, I/O, wait, retry, owning pointer,
    // or host callback. `output` contains exactly frames*channels float samples.
    // On starvation/stale input it emits bounded silence and leaves the cursor
    // unchanged; that result is an underrun, never a latency/performance sample.
    [[nodiscard]] Result render(float* output, std::size_t frames) noexcept {
        if (!output || frames == 0 || frames > MaxFramesPerCallback ||
            (channels_ != 1 && channels_ != 2) || sampleRate_ == 0) {
            return Result::InvalidRequest;
        }
        if (!lockFree_) {
            fillSilence(output, frames);
            return Result::NotLockFree;
        }

        const auto request = seekRequest_.read();
        if (!request.stable) {
            fillSilence(output, frames);
            return Result::SeekDeferred;
        }
        if (request.revision != appliedSeekRevision_) {
            cursor_ = request.frame;
            appliedSeekRevision_ = request.revision;
            publishedCursor_.store(cursor_, std::memory_order_release);
        }

        const PcmWindow* window = epochs_.beginEpoch();
        if (!window) {
            fillSilence(output, frames);
            epochs_.endEpoch();
            return Result::NoUsableWindow;
        }

        if (window->generation() == 0 || window->startFrame() != cursor_ ||
            window->frameCount() != frames || window->channels() != channels_ ||
            window->sampleRate() != sampleRate_ ||
            cursor_ > std::numeric_limits<std::uint64_t>::max() - frames ||
            window->samples().size() != frames * channels_) {
            fillSilence(output, frames);
            epochs_.endEpoch();
            return Result::WindowMismatch;
        }

        const auto input = window->samples();
        for (std::size_t i = 0; i < input.size(); ++i) output[i] = input[i];
        epochs_.endEpoch();
        cursor_ += frames;
        publishedCursor_.store(cursor_, std::memory_order_release);
        return Result::Rendered;
    }

    // Control thread only after the render caller has actually joined or is
    // otherwise quiescent. requestStop alone cannot revoke an active borrow.
    void shutdownAfterRenderJoin() noexcept {
        epochs_.requestStop();
        epochs_.clearAfterJoin();
    }

    // Diagnostic/control read. Only use after callback quiescence for a stable value.
    [[nodiscard]] std::uint64_t cursor() const noexcept {
        return publishedCursor_.load(std::memory_order_acquire);
    }

private:
    friend struct detail::BoundedWavWindowRendererTestProbe;

    void fillSilence(float* output, std::size_t frames) const noexcept {
        const std::size_t samples = frames * channels_;
        for (std::size_t i = 0; i < samples; ++i) output[i] = 0.0f;
    }

    const std::uint16_t channels_;
    const std::uint32_t sampleRate_;
    RenderWindowEpochs<Capacity> epochs_;
    const bool lockFree_;
    detail::SeekRequestSnapshot seekRequest_;
    std::atomic<std::uint64_t> publishedCursor_{0};
    std::uint64_t appliedSeekRevision_ = 0; // render thread only
    std::uint64_t cursor_ = 0;            // render thread only
};

} // namespace bgmedia::experimental
