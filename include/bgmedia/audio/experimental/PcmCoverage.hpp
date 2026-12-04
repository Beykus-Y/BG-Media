#pragma once

#include "bgmedia/audio/experimental/PcmWindowCache.hpp"

#include <memory>
#include <span>
#include <vector>

namespace bgmedia::experimental {

// Worker-side proof that immutable native-frame windows cover a complete
// consumer interval. This is not a DSP lookahead policy or an RT API.
struct PcmFrameRange {
    std::uint64_t begin = 0; // inclusive native frame
    std::uint64_t end = 0;   // exclusive native frame
};

struct PcmCoverageRequest {
    std::uint64_t startFrame = 0;
    std::uint64_t frameCount = 0;
    std::uint64_t lookBehindFrames = 0;
    std::uint64_t lookAheadFrames = 0;
};

enum class PcmCoverageStatus {
    Covered,
    WouldBlock,
    EndOfFile,
    Cancelled,
    Error,
    Unsupported,
    BudgetExceeded,
    Gap,
    StaleGeneration,
    InvalidRange
};

struct PcmCoverageProof {
    PcmCoverageStatus status = PcmCoverageStatus::Error;
    PcmFrameRange required{};
    std::uint64_t generation = 0;
    // Present only for Covered. Owning these snapshots keeps their immutable
    // PCM alive; callers must not infer coverage outside required.
    std::vector<std::shared_ptr<const PcmWindow>> windows;
};

// Computes [start-lookBehind, start+frameCount+lookAhead) with checked
// arithmetic. Zero-length requests and underflow/overflow are invalid.
[[nodiscard]] bool requiredPcmRange(const PcmCoverageRequest& request,
                                    PcmFrameRange& out) noexcept;

// Verifies gap-free coverage from one generation. readStatus preserves the
// positional source's WouldBlock/EOF distinction when a full proof is absent.
// This function allocates and is strictly worker/control-side.
[[nodiscard]] PcmCoverageProof provePcmCoverage(
    std::uint64_t expectedGeneration, const PcmCoverageRequest& request,
    std::span<const std::shared_ptr<const PcmWindow>> windows,
    WindowStatus readStatus = WindowStatus::Ok);

} // namespace bgmedia::experimental
