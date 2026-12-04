#include "bgmedia/audio/experimental/AbsolutePcmWindowView.hpp"

#include <limits>
#include <utility>

namespace bgmedia::experimental {
namespace {

AbsolutePcmViewStatus mapCoverage(PcmCoverageStatus status) noexcept {
    switch (status) {
    case PcmCoverageStatus::Covered: return AbsolutePcmViewStatus::Ready;
    case PcmCoverageStatus::WouldBlock: return AbsolutePcmViewStatus::WouldBlock;
    case PcmCoverageStatus::EndOfFile: return AbsolutePcmViewStatus::EndOfFile;
    case PcmCoverageStatus::Cancelled: return AbsolutePcmViewStatus::Cancelled;
    case PcmCoverageStatus::Unsupported: return AbsolutePcmViewStatus::Unsupported;
    case PcmCoverageStatus::Error: return AbsolutePcmViewStatus::Error;
    case PcmCoverageStatus::BudgetExceeded: return AbsolutePcmViewStatus::BudgetExceeded;
    case PcmCoverageStatus::Gap: return AbsolutePcmViewStatus::Gap;
    case PcmCoverageStatus::StaleGeneration: return AbsolutePcmViewStatus::StaleGeneration;
    case PcmCoverageStatus::InvalidRange: return AbsolutePcmViewStatus::InvalidRange;
    }
    return AbsolutePcmViewStatus::Error;
}

} // namespace

AbsolutePcmViewBuild buildAbsolutePcmWindowView(
    AbsolutePcmMetadata metadata, PcmCoverageProof proof) {
    AbsolutePcmViewBuild result;
    result.status = mapCoverage(proof.status);
    if (proof.status != PcmCoverageStatus::Covered) return result;
    if (metadata.generation != proof.generation) {
        result.status = AbsolutePcmViewStatus::StaleGeneration;
        return result;
    }
    if (metadata.sampleRate == 0 ||
        (metadata.channels != 1 && metadata.channels != 2) ||
        metadata.logicalFrameCount == 0) {
        result.status = AbsolutePcmViewStatus::InvalidFormat;
        return result;
    }
    if (proof.required.begin >= proof.required.end) {
        result.status = AbsolutePcmViewStatus::InvalidRange;
        return result;
    }
    if (proof.required.end > metadata.logicalFrameCount) {
        result.status = AbsolutePcmViewStatus::EndOfFile;
        return result;
    }
    for (const auto& window : proof.windows) {
        if (!window || window->generation() != metadata.generation) {
            result.status = AbsolutePcmViewStatus::StaleGeneration;
            return result;
        }
        if (window->sampleRate() != metadata.sampleRate ||
            window->channels() != metadata.channels ||
            window->frameCount() == 0 ||
            window->frameCount() >
                std::numeric_limits<std::uint64_t>::max() - window->startFrame()) {
            result.status = AbsolutePcmViewStatus::InvalidFormat;
            return result;
        }
        const auto samples = window->samples();
        if (window->frameCount() >
                std::numeric_limits<std::size_t>::max() / metadata.channels ||
            samples.size() != window->frameCount() * metadata.channels) {
            result.status = AbsolutePcmViewStatus::InvalidFormat;
            return result;
        }
    }

    result.status = AbsolutePcmViewStatus::Ready;
    result.view = AbsolutePcmWindowView(metadata, std::move(proof));
    return result;
}

AbsolutePcmViewStatus AbsolutePcmWindowView::preflight(
    std::uint64_t expectedGeneration,
    const PcmCoverageRequest& request) const noexcept {
    if (expectedGeneration != metadata_.generation)
        return AbsolutePcmViewStatus::StaleGeneration;
    PcmFrameRange required;
    if (!requiredPcmRange(request, required))
        return AbsolutePcmViewStatus::InvalidRange;
    if (required.end > metadata_.logicalFrameCount)
        return AbsolutePcmViewStatus::EndOfFile;
    if (required.begin < proof_.required.begin || required.end > proof_.required.end)
        return AbsolutePcmViewStatus::WouldBlock;
    return AbsolutePcmViewStatus::Ready;
}

AbsolutePcmViewStatus AbsolutePcmWindowView::sampleAt(
    std::uint64_t expectedGeneration, std::uint64_t frame,
    std::uint16_t channel, float& sample) const noexcept {
    if (expectedGeneration != metadata_.generation)
        return AbsolutePcmViewStatus::StaleGeneration;
    if (channel >= metadata_.channels)
        return AbsolutePcmViewStatus::InvalidFormat;
    if (frame >= metadata_.logicalFrameCount)
        return AbsolutePcmViewStatus::EndOfFile;
    if (frame < proof_.required.begin || frame >= proof_.required.end)
        return AbsolutePcmViewStatus::WouldBlock;

    for (const auto& window : proof_.windows) {
        if (frame < window->startFrame()) continue;
        const auto relative = frame - window->startFrame();
        if (relative >= window->frameCount()) continue;
        const auto index = static_cast<std::size_t>(relative) * metadata_.channels + channel;
        const auto samples = window->samples();
        if (index >= samples.size()) return AbsolutePcmViewStatus::InvalidFormat;
        sample = samples[index];
        return AbsolutePcmViewStatus::Ready;
    }
    // A proof that no longer covers its own interval would violate snapshot
    // immutability; still fail closed instead of returning a zero sample.
    return AbsolutePcmViewStatus::Gap;
}

} // namespace bgmedia::experimental
