#pragma once

#include "bgmedia/audio/experimental/ByteSource.hpp"

namespace bgmedia::experimental {

struct WavInfo {
    std::uint32_t sampleRate = 0;
    std::uint16_t channels = 0;
    std::uint64_t frames = 0;
};

struct FrameRead {
    ReadStatus status = ReadStatus::Error;
    std::size_t frames = 0;
};

// Deliberately narrow prototype: canonical 44-byte RIFF/WAVE PCM16 header,
// mono/stereo, native sample rate. No resampling, no publication to MixEngine.
// Each read is a positional seek; no mutable playback cursor or PCM cache.
class PrefixWavDecoder {
public:
    explicit PrefixWavDecoder(ByteSource& source) : source_(source) {}
    [[nodiscard]] ReadStatus open(std::stop_token stop = {});
    [[nodiscard]] const std::optional<WavInfo>& info() const noexcept { return info_; }
    // Output is interleaved; size must be a whole number of frames. Only the
    // returned complete frames are written. A retry starts at start + frames.
    // EOF means all declared PCM bytes are present; truncated finalized data is Error.
    // A non-Ok status may accompany complete frames already written (including
    // cancellation); the caller decides whether to discard them or resume.
    [[nodiscard]] FrameRead readFrames(std::uint64_t start,
        std::span<float> output, std::stop_token stop = {});
private:
    ByteSource& source_;
    std::optional<WavInfo> info_;
};

} // namespace bgmedia::experimental
