#include "bgmedia/audio/experimental/ByteSource.hpp"

#include <algorithm>
#include <fstream>
#include <limits>
#include <utility>

namespace bgmedia::experimental {

LocalPrefixSource::LocalPrefixSource(std::filesystem::path path)
    : path_(std::move(path)) {}

bool LocalPrefixSource::publish(SourceExtent next) noexcept {
    if (next.availableBytes < extent_.availableBytes ||
        (next.totalBytes && next.availableBytes > *next.totalBytes) ||
        (extent_.totalBytes && next.totalBytes != extent_.totalBytes) ||
        (extent_.final && (!next.final || next.availableBytes != extent_.availableBytes))) {
        return false;
    }
    if (next.final && !next.totalBytes) next.totalBytes = next.availableBytes;
    extent_ = next;
    return true;
}

ByteRead LocalPrefixSource::readAt(std::uint64_t offset,
    std::span<std::byte> destination, std::stop_token stop) {
    if (stop.stop_requested()) return {ReadStatus::Cancelled, 0};
    if (destination.empty()) return {ReadStatus::Ok, 0};
    const auto shortStatus = extent_.final ||
        (extent_.totalBytes && offset >= *extent_.totalBytes)
        ? ReadStatus::EndOfFile : ReadStatus::WouldBlock;
    if (offset >= extent_.availableBytes) return {shortStatus, 0};
    const auto count = std::min<std::uint64_t>(destination.size(), extent_.availableBytes - offset);
    if (offset > static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max()) ||
        count > static_cast<std::uint64_t>(std::numeric_limits<std::streamsize>::max())) {
        return {ReadStatus::Error, 0};
    }
    std::ifstream input(path_, std::ios::binary);
    if (!input.seekg(static_cast<std::streamoff>(offset)) ||
        !input.read(reinterpret_cast<char*>(destination.data()), static_cast<std::streamsize>(count))) {
        // A failure inside a published prefix is a broken source contract, not starvation.
        return {ReadStatus::Error, 0};
    }
    if (stop.stop_requested()) return {ReadStatus::Cancelled, 0};
    if (count == destination.size()) return {ReadStatus::Ok, static_cast<std::size_t>(count)};
    const bool atEnd = extent_.final || (extent_.totalBytes && extent_.availableBytes == *extent_.totalBytes);
    return {atEnd ? ReadStatus::EndOfFile : ReadStatus::WouldBlock, static_cast<std::size_t>(count)};
}

} // namespace bgmedia::experimental
