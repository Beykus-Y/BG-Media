#pragma once

#include "bgmedia/audio/experimental/PrefixWavDecoder.hpp"

#include <list>
#include <memory>

namespace bgmedia::experimental {

enum class WindowStatus { Ok, WouldBlock, EndOfFile, Cancelled, Error, Unsupported, BudgetExceeded };

// A snapshot owns exact native-frame PCM independently of the cache index.
// No mutation after publication. Copying/destroying ownership is not an RT API.
class PcmWindow {
public:
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
    [[nodiscard]] std::uint64_t startFrame() const noexcept { return start_; }
    [[nodiscard]] std::size_t frameCount() const noexcept { return frames_; }
    [[nodiscard]] std::uint16_t channels() const noexcept { return channels_; }
    [[nodiscard]] std::uint32_t sampleRate() const noexcept { return rate_; }
    [[nodiscard]] std::span<const float> samples() const noexcept {
        return {samples_.get(), frames_ * channels_};
    }
private:
    friend class PcmWindowCache;
    PcmWindow(std::uint64_t generation, std::uint64_t start, std::size_t frames,
              const WavInfo& info);
    const std::uint64_t generation_, start_;
    const std::size_t frames_;
    const std::uint16_t channels_;
    const std::uint32_t rate_;
    std::unique_ptr<float[]> samples_;
};

struct WindowRead {
    WindowStatus status = WindowStatus::Error;
    // On Ok this owns a window containing the entire requested range; use
    // samples (a subspan of that window) only while this owner is retained.
    std::shared_ptr<const PcmWindow> owner;
    std::span<const float> samples;
    bool cacheHit = false;
};

// Serialized worker-only cache, including bind/read/destruction. Budget is
// exact allocated float PCM payload bytes, not metadata, decoder scratch or RSS.
// Live external snapshots, including previous generations, consume the same
// budget. No RT publication or epoch reclamation is implemented here.
class PcmWindowCache {
public:
    explicit PcmWindowCache(std::size_t budgetBytes) : budget_(budgetBytes) {}
    PcmWindowCache(const PcmWindowCache&) = delete;
    PcmWindowCache& operator=(const PcmWindowCache&) = delete;

    // Every bind starts a new generation, including rebinding the same source.
    // Unbind with nullptr. Existing snapshots remain immutable and charged.
    void bind(std::shared_ptr<ByteSource> source);
    [[nodiscard]] WindowRead read(std::uint64_t startFrame, std::size_t frames,
                                  std::stop_token stop = {});
    [[nodiscard]] std::size_t retainedBytes() const noexcept;
    [[nodiscard]] std::size_t peakRetainedBytes() const noexcept { return peak_; }
    [[nodiscard]] std::size_t budgetBytes() const noexcept { return budget_; }
private:
    struct Entry {
        std::weak_ptr<const PcmWindow> lifetime;
        std::shared_ptr<const PcmWindow> indexed;
        std::size_t bytes;
    };
    void prune();
    bool reserve(std::size_t bytes);
    const std::size_t budget_;
    std::size_t peak_ = 0;
    std::uint64_t generation_ = 0;
    std::shared_ptr<ByteSource> source_;
    std::optional<PrefixWavDecoder> decoder_;
    std::list<Entry> entries_; // MRU first; retired records have no indexed owner
};

} // namespace bgmedia::experimental
