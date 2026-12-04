#include "bgmedia/audio/experimental/PcmCoverage.hpp"

#include <algorithm>
#include <limits>

namespace bgmedia::experimental {
namespace {
PcmCoverageStatus translate(WindowStatus status) noexcept {
    switch (status) {
    case WindowStatus::Ok: return PcmCoverageStatus::Covered;
    case WindowStatus::WouldBlock: return PcmCoverageStatus::WouldBlock;
    case WindowStatus::EndOfFile: return PcmCoverageStatus::EndOfFile;
    case WindowStatus::Cancelled: return PcmCoverageStatus::Cancelled;
    case WindowStatus::Error: return PcmCoverageStatus::Error;
    case WindowStatus::Unsupported: return PcmCoverageStatus::Unsupported;
    case WindowStatus::BudgetExceeded: return PcmCoverageStatus::BudgetExceeded;
    }
    return PcmCoverageStatus::Error;
}

bool windowRange(const PcmWindow& window, PcmFrameRange& range) noexcept {
    const auto count = static_cast<std::uint64_t>(window.frameCount());
    if (count > std::numeric_limits<std::uint64_t>::max() - window.startFrame())
        return false;
    range = {window.startFrame(), window.startFrame() + count};
    return range.begin < range.end;
}
} // namespace

bool requiredPcmRange(const PcmCoverageRequest& request,
                      PcmFrameRange& out) noexcept {
    if (request.frameCount == 0 || request.lookBehindFrames > request.startFrame)
        return false;
    const auto begin = request.startFrame - request.lookBehindFrames;
    if (request.frameCount > std::numeric_limits<std::uint64_t>::max() - request.startFrame)
        return false;
    const auto primaryEnd = request.startFrame + request.frameCount;
    if (request.lookAheadFrames > std::numeric_limits<std::uint64_t>::max() - primaryEnd)
        return false;
    out = {begin, primaryEnd + request.lookAheadFrames};
    return out.begin < out.end;
}

PcmCoverageProof provePcmCoverage(
    std::uint64_t expectedGeneration, const PcmCoverageRequest& request,
    std::span<const std::shared_ptr<const PcmWindow>> windows,
    WindowStatus readStatus) {
    PcmCoverageProof proof;
    proof.generation = expectedGeneration;
    if (!requiredPcmRange(request, proof.required)) {
        proof.status = PcmCoverageStatus::InvalidRange;
        return proof;
    }

    if (readStatus != WindowStatus::Ok) {
        proof.status = translate(readStatus);
        return proof;
    }

    std::vector<PcmFrameRange> ranges;
    ranges.reserve(windows.size());
    for (const auto& window : windows) {
        if (!window) {
            proof.status = PcmCoverageStatus::Gap;
            return proof;
        }
        if (window->generation() != expectedGeneration) {
            proof.status = PcmCoverageStatus::StaleGeneration;
            return proof;
        }
        PcmFrameRange range;
        if (!windowRange(*window, range)) {
            proof.status = PcmCoverageStatus::InvalidRange;
            return proof;
        }
        ranges.push_back(range);
    }
    std::sort(ranges.begin(), ranges.end(), [](const auto& a, const auto& b) {
        return a.begin < b.begin || (a.begin == b.begin && a.end > b.end);
    });

    auto coveredUntil = proof.required.begin;
    for (const auto& range : ranges) {
        if (range.end <= coveredUntil) continue;
        if (range.begin > coveredUntil) break;
        coveredUntil = range.end;
        if (coveredUntil >= proof.required.end) break;
    }
    if (coveredUntil < proof.required.end) {
        proof.status = PcmCoverageStatus::Gap;
        return proof;
    }

    proof.status = PcmCoverageStatus::Covered;
    proof.windows.assign(windows.begin(), windows.end());
    return proof;
}

} // namespace bgmedia::experimental
