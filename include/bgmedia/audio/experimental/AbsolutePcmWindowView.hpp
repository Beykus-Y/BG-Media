#pragma once

#include "bgmedia/audio/experimental/PcmCoverage.hpp"

#include <cstdint>
#include <optional>
#include <utility>

namespace bgmedia::experimental {

enum class AbsolutePcmViewStatus {
    Ready,
    WouldBlock,
    EndOfFile,
    InvalidRange,
    InvalidFormat,
    Gap,
    StaleGeneration,
    Cancelled,
    Unsupported,
    Error,
    BudgetExceeded
};

struct AbsolutePcmMetadata {
    std::uint64_t generation = 0;
    std::uint32_t sampleRate = 0;
    std::uint16_t channels = 0;
    std::uint64_t logicalFrameCount = 0;
    bool final = false;
};

struct AbsolutePcmViewBuild;
[[nodiscard]] AbsolutePcmViewBuild buildAbsolutePcmWindowView(
    AbsolutePcmMetadata metadata, PcmCoverageProof proof);

// Immutable read-only access to an exactly proven interval in absolute native
// frame coordinates. The proof owns PcmWindow snapshots, so this view remains
// valid after cache eviction/destruction. It allocates and is not an RT API.
class AbsolutePcmWindowView {
public:
    [[nodiscard]] const AbsolutePcmMetadata& metadata() const noexcept {
        return metadata_;
    }
    [[nodiscard]] PcmFrameRange coveredRange() const noexcept {
        return proof_.required;
    }

    // Validate a consumer's entire interval (including lookaround) before it
    // mutates state. Uncovered in-file frames are WouldBlock; logical EOF is
    // never represented by synthesized zeros.
    [[nodiscard]] AbsolutePcmViewStatus preflight(
        std::uint64_t expectedGeneration,
        const PcmCoverageRequest& request) const noexcept;

    // Writes `sample` only on Ready. `frame` is an absolute native-frame index.
    [[nodiscard]] AbsolutePcmViewStatus sampleAt(
        std::uint64_t expectedGeneration, std::uint64_t frame,
        std::uint16_t channel, float& sample) const noexcept;

private:
    friend AbsolutePcmViewBuild buildAbsolutePcmWindowView(
        AbsolutePcmMetadata metadata, PcmCoverageProof proof);
    AbsolutePcmWindowView(AbsolutePcmMetadata metadata, PcmCoverageProof proof)
        : metadata_(metadata), proof_(std::move(proof)) {}

    AbsolutePcmMetadata metadata_;
    PcmCoverageProof proof_;
};

class AbsolutePcmViewBuild {
public:
    AbsolutePcmViewStatus status = AbsolutePcmViewStatus::Error;
    std::optional<AbsolutePcmWindowView> view;
};

// Consume a proof so the view owns its existing snapshots without duplicating
// PCM storage or the cache's byte budget accounting.
[[nodiscard]] AbsolutePcmViewBuild buildAbsolutePcmWindowView(
    AbsolutePcmMetadata metadata, PcmCoverageProof proof);

} // namespace bgmedia::experimental
