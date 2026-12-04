#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <stop_token>

namespace bgmedia::experimental {

// Worker-side contract, not safe for a real-time callback. A source exposes an
// immutable, contiguous prefix [0, availableBytes); sparse ranges are future work.
// Length, if known, describes the entire source, not the currently available prefix.
enum class ReadStatus { Ok, WouldBlock, EndOfFile, Cancelled, Error, Unsupported };

struct SourceExtent {
    std::uint64_t availableBytes = 0;
    std::optional<std::uint64_t> totalBytes;
    bool final = false;
};

struct ByteRead {
    ReadStatus status = ReadStatus::Error;
    std::size_t bytes = 0;
};

class ByteSource {
public:
    virtual ~ByteSource() = default;
    [[nodiscard]] virtual SourceExtent extent() const noexcept = 0;
    // Ok means the entire request was supplied. A short result may contain a
    // prefix followed by WouldBlock/EndOfFile; Error/Cancelled supply no bytes.
    [[nodiscard]] virtual ByteRead readAt(std::uint64_t offset,
        std::span<std::byte> destination, std::stop_token stop = {}) = 0;
};

// Local append-only file with host-published availability. The caller must
// flush the prefix before publishing it, never modify published bytes, and
// serialize publish/read calls on the worker. Seeking never waits for growth.
// No monitoring, network code, or filesystem operations in extent().
class LocalPrefixSource final : public ByteSource {
public:
    explicit LocalPrefixSource(std::filesystem::path path);
    // Monotonic availability; known total cannot change. Final means no more
    // bytes will arrive, including a truncated source (available < known total).
    [[nodiscard]] bool publish(SourceExtent next) noexcept;
    [[nodiscard]] SourceExtent extent() const noexcept override { return extent_; }
    [[nodiscard]] ByteRead readAt(std::uint64_t offset,
        std::span<std::byte> destination, std::stop_token stop = {}) override;
private:
    std::filesystem::path path_;
    SourceExtent extent_;
};

} // namespace bgmedia::experimental
