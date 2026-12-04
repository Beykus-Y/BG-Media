#include "bgmedia/audio/experimental/PrefixWavDecoder.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace bgmedia::experimental {
namespace {
constexpr std::uint64_t headerSize = 44;
std::uint32_t u16(const std::byte* p) {
    return std::to_integer<std::uint32_t>(p[0]) |
           (std::to_integer<std::uint32_t>(p[1]) << 8);
}
std::uint32_t u32(const std::byte* p) {
    return u16(p) | (u16(p + 2) << 16);
}
bool tag(const std::byte* p, const char* s) {
    return std::memcmp(p, s, 4) == 0;
}
} // namespace

ReadStatus PrefixWavDecoder::open(std::stop_token stop) {
    info_.reset();
    std::array<std::byte, headerSize> header{};
    const auto r = source_.readAt(0, header, stop);
    if (r.status != ReadStatus::Ok)
        return r.status == ReadStatus::EndOfFile ? ReadStatus::Error : r.status;
    if (r.bytes != header.size()) return ReadStatus::Error;
    const auto* p = header.data();
    if (!tag(p, "RIFF") || !tag(p + 8, "WAVE")) return ReadStatus::Unsupported;
    // Legal but noncanonical WAV layouts are explicitly unsupported.
    if (!tag(p + 12, "fmt ") || u32(p + 16) != 16 ||
        !tag(p + 36, "data") || u16(p + 20) != 1 || u16(p + 34) != 16)
        return ReadStatus::Unsupported;
    const auto channels = u16(p + 22);
    const auto rate = u32(p + 24);
    if (channels != 1 && channels != 2) return ReadStatus::Unsupported;
    const auto align = channels * 2;
    const auto dataBytes = u32(p + 40);
    if (rate < 1000 || rate > 768000 || u16(p + 32) != align ||
        u32(p + 28) != rate * align || dataBytes % align != 0 || dataBytes == 0 ||
        static_cast<std::uint64_t>(u32(p + 4)) != 36ull + dataBytes)
        return ReadStatus::Error;
    const auto extent = source_.extent();
    if (extent.totalBytes && *extent.totalBytes < headerSize + dataBytes)
        return ReadStatus::Error;
    if (extent.final && extent.availableBytes < headerSize + dataBytes)
        return ReadStatus::Error;
    if (stop.stop_requested()) return ReadStatus::Cancelled;
    info_ = WavInfo{rate, static_cast<std::uint16_t>(channels), dataBytes / align};
    return ReadStatus::Ok;
}

FrameRead PrefixWavDecoder::readFrames(std::uint64_t start,
    std::span<float> output, std::stop_token stop) {
    if (stop.stop_requested()) return {ReadStatus::Cancelled, 0};
    if (!info_ || output.size() % info_->channels != 0) return {ReadStatus::Error, 0};
    const auto channels = info_->channels;
    const auto align = channels * 2u;
    const auto extent = source_.extent();
    const auto end = headerSize + info_->frames * align;
    if ((extent.totalBytes && *extent.totalBytes < end) ||
        (extent.final && extent.availableBytes < end))
        return {ReadStatus::Error, 0};
    if (output.empty()) return {ReadStatus::Ok, 0};
    if (start >= info_->frames)
        return {extent.availableBytes >= end ? ReadStatus::EndOfFile : ReadStatus::WouldBlock, 0};
    const auto wanted = std::min<std::uint64_t>(output.size() / channels, info_->frames - start);
    std::array<std::byte, 4096> scratch{};
    std::size_t done = 0;
    while (done < wanted) {
        if (stop.stop_requested()) return {ReadStatus::Cancelled, done};
        const auto count = std::min<std::uint64_t>(wanted - done, scratch.size() / align);
        const auto bytes = static_cast<std::size_t>(count * align);
        const auto r = source_.readAt(headerSize + (start + done) * align,
                                      std::span(scratch).first(bytes), stop);
        if (r.bytes > bytes || (r.status == ReadStatus::Ok && r.bytes != bytes))
            return {ReadStatus::Error, done};
        if (r.status == ReadStatus::Cancelled || r.status == ReadStatus::Error ||
            r.status == ReadStatus::Unsupported)
            return {r.status, done};
        if (stop.stop_requested()) return {ReadStatus::Cancelled, done};
        const auto frames = r.bytes / align;
        for (std::size_t i = 0; i < frames * channels; ++i) {
            const auto raw = u16(scratch.data() + i * 2);
            const auto value = static_cast<int>(raw) - (raw >= 32768 ? 65536 : 0);
            output[done * channels + i] = static_cast<float>(value) / 32768.0f;
        }
        done += frames;
        if (r.status != ReadStatus::Ok)
            return {r.status == ReadStatus::EndOfFile ? ReadStatus::Error : r.status, done};
    }
    return {done < output.size() / channels ? ReadStatus::EndOfFile : ReadStatus::Ok, done};
}
} // namespace bgmedia::experimental
