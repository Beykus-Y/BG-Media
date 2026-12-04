#include "framework.hpp"

#include "bgmedia/audio/MiniaudioDecoder.hpp"
#include "bgmedia/audio/experimental/ByteSource.hpp"

#include "miniaudio.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace {
using namespace bgmedia::experimental;

class GrowingFlacBytes final : public ByteSource {
public:
    struct Checkpoint {
        std::size_t calls = 0;
        std::uint64_t bytes = 0;
        std::size_t spanCount = 0;
    };
    struct ReadStats {
        std::size_t calls = 0;
        std::uint64_t bytes = 0;
        std::uint64_t uniqueBytes = 0;
        [[nodiscard]] std::uint64_t rereadBytes() const noexcept {
            return bytes - uniqueBytes;
        }
    };

    explicit GrowingFlacBytes(std::vector<std::byte> bytes)
        : bytes_(std::move(bytes)) {}

    SourceExtent extent() const noexcept override { return extent_; }

    void publish(std::uint64_t available, bool final,
                 std::optional<std::uint64_t> totalBytes) {
        REQUIRE(available >= extent_.availableBytes);
        REQUIRE(available <= bytes_.size());
        extent_ = {available, totalBytes, final};
    }

    ByteRead readAt(std::uint64_t offset, std::span<std::byte> destination,
                    std::stop_token stop = {}) override {
        ++readCalls_;
        if (stop.stop_requested()) return {ReadStatus::Cancelled, 0};
        if (cancelArmed_) return {ReadStatus::Cancelled, 0};
        if (destination.empty()) return {ReadStatus::Ok, 0};
        if (offset > std::numeric_limits<std::uint64_t>::max() - destination.size()) {
            return {ReadStatus::Error, 0};
        }

        if (offset >= extent_.availableBytes) {
            return {atFinalEnd(offset) ? ReadStatus::EndOfFile
                                       : ReadStatus::WouldBlock,
                    0};
        }
        const std::uint64_t remaining = extent_.availableBytes - offset;
        const std::size_t count = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining, destination.size()));
        std::copy_n(bytes_.begin() + static_cast<std::ptrdiff_t>(offset), count,
                    destination.begin());
        if (count != 0) {
            bytesRead_ += count;
            readSpans_.emplace_back(offset, offset + count);
        }
        if (count == destination.size()) return {ReadStatus::Ok, count};

        const std::uint64_t end = offset + count;
        const bool finalEnd = extent_.final ||
            (extent_.totalBytes && end >= *extent_.totalBytes);
        return {finalEnd ? ReadStatus::EndOfFile : ReadStatus::WouldBlock,
                count};
    }

    void note(ReadStatus status) noexcept {
        // A decoder may probe EOF while seeking. Keep actionable shortage,
        // cancellation and hard failures above that benign EOF observation.
        if (status == ReadStatus::Cancelled || status == ReadStatus::WouldBlock ||
            status == ReadStatus::Error || status == ReadStatus::Unsupported ||
            callbackStatus_ == ReadStatus::Ok) {
            callbackStatus_ = status;
        }
    }
    void clearCallbackStatus() noexcept { callbackStatus_ = ReadStatus::Ok; }
    [[nodiscard]] ReadStatus callbackStatus() const noexcept { return callbackStatus_; }
    [[nodiscard]] std::size_t readCalls() const noexcept { return readCalls_; }
    void armCancellation() noexcept { cancelArmed_ = true; }
    void clearCancellation() noexcept { cancelArmed_ = false; }
    [[nodiscard]] Checkpoint checkpoint() const noexcept {
        return {readCalls_, bytesRead_, readSpans_.size()};
    }
    [[nodiscard]] ReadStats statsSince(Checkpoint checkpoint) const {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> spans(
            readSpans_.begin() + static_cast<std::ptrdiff_t>(checkpoint.spanCount),
            readSpans_.end());
        std::sort(spans.begin(), spans.end());
        std::uint64_t unique = 0;
        if (!spans.empty()) {
            auto begin = spans.front().first;
            auto end = spans.front().second;
            for (std::size_t i = 1; i < spans.size(); ++i) {
                if (spans[i].first > end) {
                    unique += end - begin;
                    begin = spans[i].first;
                    end = spans[i].second;
                } else {
                    end = std::max(end, spans[i].second);
                }
            }
            unique += end - begin;
        }
        return {readCalls_ - checkpoint.calls, bytesRead_ - checkpoint.bytes, unique};
    }

private:
    bool atFinalEnd(std::uint64_t offset) const noexcept {
        return extent_.final || (extent_.totalBytes && offset >= *extent_.totalBytes);
    }

    std::vector<std::byte> bytes_;
    SourceExtent extent_{};
    ReadStatus callbackStatus_ = ReadStatus::Ok;
    std::size_t readCalls_ = 0;
    std::uint64_t bytesRead_ = 0;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> readSpans_;
    bool cancelArmed_ = false;
};

struct VfsContext {
    ma_vfs_callbacks callbacks{}; // miniaudio treats pVFS as this callback table.
    GrowingFlacBytes* source = nullptr;
};

struct VfsFile {
    GrowingFlacBytes* source = nullptr;
    std::uint64_t cursor = 0;
};

VfsFile* fileOf(ma_vfs_file file) { return static_cast<VfsFile*>(file); }

ma_result vfsOpen(ma_vfs* pVfs, const char*, ma_uint32 mode, ma_vfs_file* out) {
    auto& context = *reinterpret_cast<VfsContext*>(pVfs);
    if ((mode & MA_OPEN_MODE_READ) == 0 || !context.source) return MA_INVALID_ARGS;
    *out = new VfsFile{context.source, 0};
    return MA_SUCCESS;
}

ma_result vfsClose(ma_vfs*, ma_vfs_file file) {
    delete fileOf(file);
    return MA_SUCCESS;
}

ma_result vfsRead(ma_vfs*, ma_vfs_file file, void* destination,
                  std::size_t bytesToRead, std::size_t* bytesRead) {
    auto* input = fileOf(file);
    const ByteRead read = input->source->readAt(
        input->cursor,
        std::span<std::byte>(static_cast<std::byte*>(destination), bytesToRead));
    input->cursor += read.bytes;
    *bytesRead = read.bytes;
    input->source->note(read.status);
    switch (read.status) {
    case ReadStatus::Ok: return MA_SUCCESS;
    case ReadStatus::WouldBlock: return MA_BUSY;
    case ReadStatus::EndOfFile: return MA_AT_END;
    case ReadStatus::Cancelled: return MA_CANCELLED;
    case ReadStatus::Unsupported: return MA_NOT_IMPLEMENTED;
    case ReadStatus::Error: return MA_ERROR;
    }
    return MA_ERROR;
}

ma_result vfsSeek(ma_vfs*, ma_vfs_file file, ma_int64 offset,
                  ma_seek_origin origin) {
    auto* input = fileOf(file);
    std::uint64_t base = 0;
    if (origin == ma_seek_origin_current) {
        base = input->cursor;
    } else if (origin == ma_seek_origin_end) {
        const auto total = input->source->extent().totalBytes;
        if (!total) return MA_NOT_IMPLEMENTED;
        base = *total;
    } else if (origin != ma_seek_origin_start) {
        return MA_INVALID_ARGS;
    }

    if (offset < 0) {
        const auto magnitude = static_cast<std::uint64_t>(-(offset + 1)) + 1;
        if (magnitude > base) return MA_INVALID_ARGS;
        input->cursor = base - magnitude;
    } else {
        const auto magnitude = static_cast<std::uint64_t>(offset);
        if (base > std::numeric_limits<std::uint64_t>::max() - magnitude) {
            return MA_INVALID_ARGS;
        }
        input->cursor = base + magnitude;
    }
    return MA_SUCCESS;
}

ma_result vfsTell(ma_vfs*, ma_vfs_file file, ma_int64* cursor) {
    const auto position = fileOf(file)->cursor;
    if (position > static_cast<std::uint64_t>(std::numeric_limits<ma_int64>::max())) {
        return MA_INVALID_ARGS;
    }
    *cursor = static_cast<ma_int64>(position);
    return MA_SUCCESS;
}

ma_result vfsInfo(ma_vfs*, ma_vfs_file file, ma_file_info* info) {
    const auto total = fileOf(file)->source->extent().totalBytes;
    if (!total) return MA_NOT_IMPLEMENTED;
    info->sizeInBytes = *total;
    return MA_SUCCESS;
}

VfsContext makeVfs(GrowingFlacBytes& source) {
    VfsContext context;
    context.source = &source;
    context.callbacks.onOpen = vfsOpen;
    context.callbacks.onClose = vfsClose;
    context.callbacks.onRead = vfsRead;
    context.callbacks.onSeek = vfsSeek;
    context.callbacks.onTell = vfsTell;
    context.callbacks.onInfo = vfsInfo;
    return context;
}

struct DecoderSession {
    ma_decoder decoder{};
    bool initialized = false;
    ~DecoderSession() {
        if (initialized) ma_decoder_uninit(&decoder);
    }
};

struct RangeResult {
    bool opened = false;
    bool seekSucceeded = false;
    std::uint64_t framesRead = 0;
    ReadStatus callbackStatus = ReadStatus::Ok;
    std::vector<float> samples;
};

const char* readStatusName(ReadStatus status) noexcept {
    switch (status) {
    case ReadStatus::Ok: return "Ok";
    case ReadStatus::WouldBlock: return "WouldBlock";
    case ReadStatus::EndOfFile: return "EndOfFile";
    case ReadStatus::Cancelled: return "Cancelled";
    case ReadStatus::Error: return "Error";
    case ReadStatus::Unsupported: return "Unsupported";
    }
    return "Unknown";
}

RangeResult readWindow(GrowingFlacBytes& source, std::uint64_t startFrame,
                       std::uint64_t frameCount, bool cancelBeforeSeek = false) {
    RangeResult result;
    auto context = makeVfs(source);
    DecoderSession session;
    const auto config = ma_decoder_config_init(ma_format_f32, 0, 0);
    result.opened = ma_decoder_init_vfs(reinterpret_cast<ma_vfs*>(&context),
        "synthetic.flac", &config, &session.decoder) == MA_SUCCESS;
    if (!result.opened) {
        result.callbackStatus = source.callbackStatus();
        return result;
    }
    session.initialized = true;

    if (cancelBeforeSeek) source.armCancellation();
    source.clearCallbackStatus();
    result.seekSucceeded = ma_decoder_seek_to_pcm_frame(
        &session.decoder, startFrame) == MA_SUCCESS;
    result.callbackStatus = source.callbackStatus();
    if (!result.seekSucceeded) return result;

    ma_uint32 channels = 0;
    REQUIRE(ma_decoder_get_data_format(&session.decoder, nullptr, &channels,
                                        nullptr, nullptr, 0) == MA_SUCCESS);
    result.samples.resize(static_cast<std::size_t>(frameCount) * channels);
    source.clearCallbackStatus();
    ma_uint64 framesRead = 0;
    (void)ma_decoder_read_pcm_frames(&session.decoder, result.samples.data(),
                                     frameCount, &framesRead);
    result.framesRead = framesRead;
    result.callbackStatus = source.callbackStatus();
    result.samples.resize(static_cast<std::size_t>(framesRead) * channels);
    return result;
}

std::vector<std::byte> readFile(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    REQUIRE(input.good());
    const auto size = std::filesystem::file_size(path);
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    input.read(reinterpret_cast<char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    REQUIRE(input.good());
    return bytes;
}

std::uint64_t firstAudioFrameOffset(const std::vector<std::byte>& bytes) {
    REQUIRE(bytes.size() >= 8 && bytes[0] == std::byte{'f'} &&
            bytes[1] == std::byte{'L'} && bytes[2] == std::byte{'a'} &&
            bytes[3] == std::byte{'C'});
    std::uint64_t offset = 4;
    for (;;) {
        REQUIRE(offset + 4 <= bytes.size());
        const auto header = std::to_integer<std::uint8_t>(bytes[offset]);
        const std::uint32_t length =
            (std::to_integer<std::uint32_t>(bytes[offset + 1]) << 16) |
            (std::to_integer<std::uint32_t>(bytes[offset + 2]) << 8) |
            std::to_integer<std::uint32_t>(bytes[offset + 3]);
        offset += 4;
        REQUIRE(length <= bytes.size() - offset);
        offset += length;
        if ((header & 0x80u) != 0) return offset;
    }
}
}

TEST_CASE(audio.flac_position_windows_growth_and_shortage) {
    using namespace bgmedia;
    const auto fixture = std::filesystem::path(BGMEDIA_TEST_FIXTURE_DIR) /
                         "flac_window_synthetic.flac";
    const auto bytes = readFile(fixture);
    REQUIRE(bytes.size() < 64 * 1024);

    const DecodeResult oracle = MiniaudioDecoder{}.decode(fixture);
    REQUIRE(oracle.ok);
    REQUIRE(oracle.audio.channels == 1);
    REQUIRE(oracle.audio.sampleRate == 44100);
    const std::uint64_t totalFrames = oracle.audio.frameCount();
    const std::uint64_t firstAudioByte = firstAudioFrameOffset(bytes);
    REQUIRE(firstAudioByte > 42 && firstAudioByte + 2048 < bytes.size());

    // Fixture encoder uses fixed 4096-sample FLAC blocks. Frame four, sample
    // 57 is an interior-frame seek, not a frame-boundary request.
    constexpr std::uint64_t blockTarget = 3 * 4096 + 57;
    REQUIRE(blockTarget < totalFrames);
    CHECK(blockTarget % 4096 == 57);

    GrowingFlacBytes complete(bytes);
    complete.publish(bytes.size(), true, bytes.size());
    const std::pair<std::uint64_t, std::uint64_t> ranges[] = {
        {0, 1536}, {4096, 4096}, {7000, 4096}, {blockTarget, 2048},
        {totalFrames - 512, 512},
    };
    for (const auto& [start, count] : ranges) {
        const RangeResult range = readWindow(complete, start, count);
        REQUIRE(range.opened);
        REQUIRE(range.seekSucceeded);
        REQUIRE(range.framesRead == count);
        CHECK(range.callbackStatus == ReadStatus::Ok);
        CHECK(std::equal(range.samples.begin(), range.samples.end(),
                         oracle.audio.samples.begin() +
                             static_cast<std::ptrdiff_t>(start)));
    }

    // A partial positional source reports WouldBlock separately. The current
    // miniaudio FLAC backend has already consumed parser state, so it is closed
    // after failure and is not resumed.
    const std::uint64_t partialBytes = firstAudioByte + 256;
    const std::uint64_t growthTarget = totalFrames * 3 / 4;
    GrowingFlacBytes growing(bytes);
    growing.publish(partialBytes, false, std::nullopt);
    const RangeResult blocked = readWindow(growing, growthTarget, 1024);
    REQUIRE(blocked.opened);
    CHECK(blocked.callbackStatus == ReadStatus::WouldBlock);
    CHECK(!blocked.seekSucceeded || blocked.framesRead < 1024);

    // Once the same source grows, recreate the decoder outside render and retry
    // from the requested PCM frame. The returned window matches the oracle.
    growing.publish(bytes.size(), true, bytes.size());
    const RangeResult retried = readWindow(growing, growthTarget, 1024);
    REQUIRE(retried.opened && retried.seekSucceeded);
    REQUIRE(retried.framesRead == 1024);
    CHECK(retried.callbackStatus == ReadStatus::Ok);
    CHECK(std::equal(retried.samples.begin(), retried.samples.end(),
                     oracle.audio.samples.begin() +
                         static_cast<std::ptrdiff_t>(growthTarget)));

    // Same visible bytes, now final and truncated: callbacks report EOF. The
    // decoder outcome remains a failed seek/short read, so caller-side status
    // is required to distinguish this from the previous WouldBlock result.
    GrowingFlacBytes truncated(bytes);
    truncated.publish(partialBytes, true, partialBytes);
    const RangeResult ended = readWindow(truncated, growthTarget, 1024);
    REQUIRE(ended.opened);
    CHECK(ended.callbackStatus == ReadStatus::EndOfFile);
    CHECK(!ended.seekSucceeded || ended.framesRead < 1024);
    CHECK(blocked.seekSucceeded == ended.seekSucceeded);
    CHECK(blocked.framesRead == ended.framesRead);

    std::cout << "FLAC window POC: fixture_bytes=" << bytes.size()
              << " first_audio_byte=" << firstAudioByte
              << " exact_ranges=5 interior_frame_seek=1"
              << " partial_callback_status=WouldBlock"
              << " retry_recreated_exact=1 truncated_callback_status=EndOfFile"
              << " decoder_exposes_status=0\n";
}

TEST_CASE(audio.flac_same_window_reopen_read_byte_accounting) {
    using namespace bgmedia;
    const auto fixture = std::filesystem::path(BGMEDIA_TEST_FIXTURE_DIR) /
                         "flac_window_synthetic.flac";
    const auto bytes = readFile(fixture);
    const auto oracle = MiniaudioDecoder{}.decode(fixture);
    REQUIRE(oracle.ok);
    const auto totalFrames = oracle.audio.frameCount();
    const auto firstAudioByte = firstAudioFrameOffset(bytes);
    const auto target = totalFrames * 3 / 4;
    constexpr std::uint64_t requestedFrames = 1024;
    REQUIRE(target + requestedFrames < totalFrames);

    GrowingFlacBytes growing(bytes);
    const std::uint64_t firstPrefix = firstAudioByte + 256;
    const std::uint64_t growths[] = {
        firstPrefix,
        std::max<std::uint64_t>(firstPrefix, bytes.size() / 2),
        std::max<std::uint64_t>(firstPrefix, bytes.size() * 3 / 4),
        bytes.size(),
    };
    growing.publish(growths[0], false, bytes.size());
    const auto seriesStart = growing.checkpoint();
    std::uint64_t attempt = 0;
    for (std::size_t growthIndex = 0; growthIndex < std::size(growths); ++growthIndex) {
        const auto available = growths[growthIndex];
        if (growthIndex != 0) {
            growing.publish(available, available == bytes.size(), bytes.size());
        }
        const auto attemptStart = growing.checkpoint();
        const auto result = readWindow(growing, target, requestedFrames);
        const auto attemptStats = growing.statsSince(attemptStart);
        ++attempt;
        REQUIRE(result.opened);
        CHECK(result.framesRead <= requestedFrames);
        if (result.framesRead != 0) {
            const auto oracleStart = oracle.audio.samples.begin() +
                static_cast<std::ptrdiff_t>(target * oracle.audio.channels);
            CHECK(result.samples.size() == result.framesRead * oracle.audio.channels);
            CHECK(std::equal(result.samples.begin(), result.samples.end(), oracleStart));
        }
        // Every attempt targets the same PCM range with a fresh decoder open.
        if (attempt == std::size(growths)) {
            REQUIRE(result.seekSucceeded);
            REQUIRE(result.framesRead == requestedFrames);
            CHECK(result.callbackStatus == ReadStatus::Ok);
            CHECK(std::equal(result.samples.begin(), result.samples.end(),
                oracle.audio.samples.begin() + static_cast<std::ptrdiff_t>(
                    target * oracle.audio.channels)));
        }
        std::cout << "FLAC growth reopen: attempt=" << attempt
                  << " available_bytes=" << available
                  << " status=" << readStatusName(result.callbackStatus)
                  << " seek=" << result.seekSucceeded
                  << " frames=" << result.framesRead
                  << " read_calls=" << attemptStats.calls
                  << " source_bytes=" << attemptStats.bytes
                  << " unique_bytes=" << attemptStats.uniqueBytes
                  << " reread_bytes=" << attemptStats.rereadBytes() << '\n';
    }
    const auto series = growing.statsSince(seriesStart);
    CHECK(attempt == 4);
    std::cout << "FLAC growth total: opens=" << attempt
              << " growths=3 read_calls=" << series.calls
              << " source_bytes=" << series.bytes
              << " unique_bytes=" << series.uniqueBytes
              << " reread_bytes=" << series.rereadBytes() << '\n';
}

TEST_CASE(audio.flac_known_length_truncation_cancel_and_declared_eof) {
    using namespace bgmedia;
    const auto fixture = std::filesystem::path(BGMEDIA_TEST_FIXTURE_DIR) /
                         "flac_window_synthetic.flac";
    const auto bytes = readFile(fixture);
    const auto oracle = MiniaudioDecoder{}.decode(fixture);
    REQUIRE(oracle.ok);
    const auto totalFrames = oracle.audio.frameCount();
    const auto firstAudioByte = firstAudioFrameOffset(bytes);
    const auto target = totalFrames * 3 / 4;
    constexpr std::uint64_t requestedFrames = 1024;
    const std::uint64_t cutInsideStream = firstAudioByte + 256;
    REQUIRE(target + requestedFrames <= totalFrames);
    REQUIRE(target < totalFrames);

    GrowingFlacBytes waiting(bytes);
    waiting.publish(cutInsideStream, false, bytes.size());
    const auto blocked = readWindow(waiting, target, requestedFrames);
    REQUIRE(blocked.opened);
    CHECK(blocked.callbackStatus == ReadStatus::WouldBlock);
    CHECK(!blocked.seekSucceeded || blocked.framesRead < requestedFrames);

    // Same available prefix and declared full-file size, but final=true: EOF
    // is reported inside the known FLAC stream, not at its declared end.
    GrowingFlacBytes truncatedKnownLength(bytes);
    truncatedKnownLength.publish(cutInsideStream, true, bytes.size());
    const auto truncated = readWindow(truncatedKnownLength, target, requestedFrames);
    REQUIRE(truncated.opened);
    CHECK(truncated.callbackStatus == ReadStatus::EndOfFile);
    CHECK(!truncated.seekSucceeded || truncated.framesRead < requestedFrames);
    CHECK(blocked.seekSucceeded == truncated.seekSucceeded);
    CHECK(blocked.framesRead == truncated.framesRead);

    // Cancellation is delivered by the cooperative source callback; the
    // backend may surface only a failed/short operation, so the side status
    // remains necessary. Clear cancellation and reopen to prove clean PCM.
    GrowingFlacBytes cancelledSource(bytes);
    cancelledSource.publish(bytes.size(), true, bytes.size());
    const auto cancelled = readWindow(cancelledSource, target, requestedFrames, true);
    REQUIRE(cancelled.opened);
    CHECK(cancelled.callbackStatus == ReadStatus::Cancelled);
    CHECK(cancelled.framesRead < requestedFrames);
    cancelledSource.clearCancellation();
    const auto afterCancel = readWindow(cancelledSource, target, requestedFrames);
    REQUIRE(afterCancel.opened && afterCancel.seekSucceeded);
    REQUIRE(afterCancel.framesRead == requestedFrames);
    CHECK(std::equal(afterCancel.samples.begin(), afterCancel.samples.end(),
        oracle.audio.samples.begin() + static_cast<std::ptrdiff_t>(
            target * oracle.audio.channels)));

    // A request exactly at the declared PCM end is a legal empty read. It is
    // different from an EOF callback inside the declared compressed length.
    GrowingFlacBytes complete(bytes);
    complete.publish(bytes.size(), true, bytes.size());
    const auto atEnd = readWindow(complete, totalFrames, 1);
    REQUIRE(atEnd.opened && atEnd.seekSucceeded);
    CHECK(atEnd.framesRead == 0);
    CHECK(atEnd.samples.empty());
    CHECK(atEnd.callbackStatus == ReadStatus::EndOfFile);
    std::cout << "FLAC EOF boundary: declared_frames=" << totalFrames
              << " at_declared_end_frames_read=" << atEnd.framesRead
              << " callback_status=" << readStatusName(atEnd.callbackStatus)
              << " truncated_request_start=" << target
              << " truncated_request_count=" << requestedFrames
              << " truncated_known_length_status=" << readStatusName(truncated.callbackStatus)
              << " truncated_window_frames=" << truncated.framesRead
              << " cancelled_status=" << readStatusName(cancelled.callbackStatus)
              << " retry_exact=" << (afterCancel.samples == std::vector<float>(
                    oracle.audio.samples.begin() + static_cast<std::ptrdiff_t>(
                        target * oracle.audio.channels),
                    oracle.audio.samples.begin() + static_cast<std::ptrdiff_t>(
                        (target + requestedFrames) * oracle.audio.channels))) << '\n';
}
