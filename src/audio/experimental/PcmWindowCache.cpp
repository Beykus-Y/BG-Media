#include "bgmedia/audio/experimental/PcmWindowCache.hpp"

#include <algorithm>
#include <limits>
#include <new>
#include <utility>

namespace bgmedia::experimental {
namespace {
WindowStatus translate(ReadStatus status) {
    switch (status) {
    case ReadStatus::Ok: return WindowStatus::Ok;
    case ReadStatus::WouldBlock: return WindowStatus::WouldBlock;
    case ReadStatus::EndOfFile: return WindowStatus::EndOfFile;
    case ReadStatus::Cancelled: return WindowStatus::Cancelled;
    case ReadStatus::Unsupported: return WindowStatus::Unsupported;
    case ReadStatus::Error: return WindowStatus::Error;
    }
    return WindowStatus::Error;
}
WindowRead result(WindowStatus status) { return {status, {}, {}, false}; }
WindowRead view(std::shared_ptr<const PcmWindow> owner, std::uint64_t start,
                std::size_t frames, bool hit) {
    const auto offset = static_cast<std::size_t>(start - owner->startFrame());
    auto samples = owner->samples().subspan(offset * owner->channels(),
                                           frames * owner->channels());
    return {WindowStatus::Ok, std::move(owner), samples, hit};
}
}

PcmWindow::PcmWindow(std::uint64_t generation, std::uint64_t start,
                     std::size_t frames, const WavInfo& info)
    : generation_(generation), start_(start), frames_(frames),
      channels_(info.channels), rate_(info.sampleRate),
      samples_(std::make_unique<float[]>(frames * channels_)) {}

void PcmWindowCache::bind(std::shared_ptr<ByteSource> source) {
    decoder_.reset();
    source_ = std::move(source);
    ++generation_;
    for (auto& entry : entries_) entry.indexed.reset();
    prune();
    if (source_) decoder_.emplace(*source_);
}

std::size_t PcmWindowCache::retainedBytes() const noexcept {
    std::size_t bytes = 0;
    for (const auto& entry : entries_)
        if (!entry.lifetime.expired()) bytes += entry.bytes;
    return bytes;
}

void PcmWindowCache::prune() {
    entries_.remove_if([](const Entry& e) { return e.lifetime.expired(); });
}

bool PcmWindowCache::reserve(std::size_t bytes) {
    if (bytes > budget_) return false;
    prune();
    // Drop LRU index owners only when they have no external strong readers.
    // Retired weak records stay until actual lifetime ends (a weak observer
    // may acquire a strong ref before removal of the index owner).
    while (retainedBytes() > budget_ - bytes) {
        auto it = std::find_if(entries_.rbegin(), entries_.rend(), [](const Entry& e) {
            return e.indexed && e.indexed.use_count() == 1;
        });
        if (it == entries_.rend()) return false;
        it->indexed.reset();
        prune();
    }
    return true;
}

WindowRead PcmWindowCache::read(std::uint64_t start, std::size_t frames,
                               std::stop_token stop) {
    if (stop.stop_requested()) return result(WindowStatus::Cancelled);
    if (!decoder_ || frames == 0) return result(WindowStatus::Error);
    if (!decoder_->info()) {
        const auto status = decoder_->open(stop);
        if (status != ReadStatus::Ok) return result(translate(status));
    }
    const auto info = *decoder_->info();
    // Revalidate final source extent even on a hit; cached PCM must not
    // disguise a source finalized with missing data.
    const auto valid = decoder_->readFrames(start, {}, stop);
    if (valid.status != ReadStatus::Ok) return result(translate(valid.status));
    if (start >= info.frames || frames > info.frames - start) {
        // P1 distinguishes logical EOF from a temporarily unavailable end.
        float probe[2]{};
        const auto end = decoder_->readFrames(info.frames, std::span(probe).first(info.channels), stop);
        return result(translate(end.status));
    }
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        const auto& w = it->indexed;
        if (!w || start < w->startFrame() || start - w->startFrame() > w->frameCount()) continue;
        const auto offset = static_cast<std::size_t>(start - w->startFrame());
        if (frames > w->frameCount() - offset) continue;
        if (stop.stop_requested()) return result(WindowStatus::Cancelled);
        auto hit = view(w, start, frames, true);
        entries_.splice(entries_.begin(), entries_, it);
        return hit;
    }
    const std::size_t frameBytes = info.channels * sizeof(float);
    if (frames > budget_ / frameBytes) return result(WindowStatus::BudgetExceeded);
    const std::size_t bytes = frames * frameBytes;
    if (!reserve(bytes)) return result(WindowStatus::BudgetExceeded);
    try {
        auto window = std::shared_ptr<PcmWindow>(new PcmWindow(generation_, start, frames, info));
        // Charge the new allocation, even if the decoder cannot complete it.
        peak_ = std::max(peak_, retainedBytes() + bytes);
        const auto read = decoder_->readFrames(start, {window->samples_.get(), frames * info.channels}, stop);
        if (read.status != ReadStatus::Ok) return result(translate(read.status));
        if (read.frames != frames) return result(WindowStatus::Error);
        if (stop.stop_requested()) return result(WindowStatus::Cancelled);
        entries_.push_front({window, window, bytes});
        return view(std::move(window), start, frames, false);
    } catch (const std::bad_alloc&) {
        return result(WindowStatus::Error);
    }
}
} // namespace bgmedia::experimental
