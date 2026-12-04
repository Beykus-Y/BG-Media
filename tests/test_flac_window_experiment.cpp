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
        std::size_t missingCount = 0;
    };
    struct ReadStats {
        std::size_t calls = 0;
        std::uint64_t bytes = 0;
        std::uint64_t uniqueBytes = 0;
        std::size_t missingReads = 0;
        std::uint64_t lastMissingStart = 0;
        std::uint64_t lastMissingEnd = 0;
        std::uint64_t maximumMissingEnd = 0;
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
            if (!atFinalEnd(offset)) missingSpans_.emplace_back(offset, offset + destination.size());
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
        if (!finalEnd) missingSpans_.emplace_back(end, offset + destination.size());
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
        return {readCalls_, bytesRead_, readSpans_.size(), missingSpans_.size()};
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
        const auto missingBegin = missingSpans_.begin() +
            static_cast<std::ptrdiff_t>(checkpoint.missingCount);
        const auto missingCount = static_cast<std::size_t>(missingSpans_.end() - missingBegin);
        const std::uint64_t lastMissingStart = missingCount ? missingBegin[missingCount - 1].first : 0;
        const std::uint64_t lastMissingEnd = missingCount ? missingBegin[missingCount - 1].second : 0;
        std::uint64_t maximumMissingEnd = 0;
        for (auto it = missingBegin; it != missingSpans_.end(); ++it)
            maximumMissingEnd = std::max(maximumMissingEnd, it->second);
        return {readCalls_ - checkpoint.calls, bytesRead_ - checkpoint.bytes, unique,
                missingCount, lastMissingStart, lastMissingEnd, maximumMissingEnd};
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
    std::vector<std::pair<std::uint64_t, std::uint64_t>> missingSpans_;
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

// Caller-side experiment only: retry after a failed read once the monotone
// byte watermark covers the last interval the decoder actually requested.
class MissingRangeRetryGate {
public:
    [[nodiscard]] bool shouldAttempt(std::uint64_t available, bool final,
                                     std::uint64_t seekEpoch) const noexcept {
        if (cancelled_) return false;
        if (!hasAttempt_ || seekEpoch != lastSeekEpoch_) return true;
        if (final && !lastAttemptWasFinal_) return true;
        if (available <= lastAttemptAvailable_ || lastStatus_ != ReadStatus::WouldBlock)
            return false;
        return available >= missingUntil_;
    }

    void noteAttempt(std::uint64_t available, bool final, std::uint64_t seekEpoch,
                     ReadStatus status, std::uint64_t missingUntil) noexcept {
        hasAttempt_ = true;
        lastAttemptAvailable_ = available;
        lastAttemptWasFinal_ = final;
        lastSeekEpoch_ = seekEpoch;
        lastStatus_ = status;
        missingUntil_ = status == ReadStatus::WouldBlock ? missingUntil : 0;
        if (status == ReadStatus::Cancelled) cancelled_ = true;
    }

    void cancel() noexcept { cancelled_ = true; }
    void resumeAfterCancellation() noexcept {
        cancelled_ = false;
        hasAttempt_ = false;
        missingUntil_ = 0;
    }

private:
    bool hasAttempt_ = false;
    bool lastAttemptWasFinal_ = false;
    bool cancelled_ = false;
    std::uint64_t lastAttemptAvailable_ = 0;
    std::uint64_t lastSeekEpoch_ = 0;
    std::uint64_t missingUntil_ = 0;
    ReadStatus lastStatus_ = ReadStatus::Ok;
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
                  << " reread_bytes=" << attemptStats.rereadBytes()
                  << " missing_reads=" << attemptStats.missingReads
                  << " last_missing=" << attemptStats.lastMissingStart << ':'
                  << attemptStats.lastMissingEnd
                  << " max_missing_end=" << attemptStats.maximumMissingEnd << '\n';
    }
    const auto series = growing.statsSince(seriesStart);
    CHECK(attempt == 4);
    std::cout << "FLAC growth total: opens=" << attempt
              << " growths=3 read_calls=" << series.calls
              << " source_bytes=" << series.bytes
              << " unique_bytes=" << series.uniqueBytes
              << " reread_bytes=" << series.rereadBytes() << '\n';
}

TEST_CASE(audio.flac_missing_range_retry_gate_ab) {
    using namespace bgmedia;
    const auto fixture = std::filesystem::path(BGMEDIA_TEST_FIXTURE_DIR) /
                         "flac_window_synthetic.flac";
    const auto bytes = readFile(fixture);
    const auto oracle = MiniaudioDecoder{}.decode(fixture);
    REQUIRE(oracle.ok);
    const auto totalFrames = oracle.audio.frameCount();
    const auto firstAudioByte = firstAudioFrameOffset(bytes);
    constexpr std::uint64_t target = 33075;
    constexpr std::uint64_t requestedFrames = 1024;
    const auto firstPrefix = firstAudioByte + 256;
    REQUIRE(target + requestedFrames < totalFrames);

    struct FeedEvent { std::uint64_t available; bool final; };
    struct SeriesResult {
        std::uint64_t opens = 0;
        std::uint64_t sourceBytes = 0;
        std::uint64_t firstExactAvailable = 0;
        std::uint64_t skippedGrowths = 0;
        std::uint64_t firstMissingWatermark = 0;
    };

    const auto run = [&](const std::vector<FeedEvent>& feed, bool gated) {
        GrowingFlacBytes source(bytes);
        MissingRangeRetryGate gate;
        SeriesResult summary;
        std::uint64_t lastAttemptAvailable = 0;
        bool hasAttempt = false;
        bool lastAttemptFinal = false;
        std::uint64_t lastSkippedWatermark = 0;
        std::uint64_t seekEpoch = 1;
        for (const auto event : feed) {
            source.publish(event.available, event.final, bytes.size());
            const bool shouldAttempt = gated
                ? gate.shouldAttempt(event.available, event.final, seekEpoch)
                : (!hasAttempt || event.available > lastAttemptAvailable ||
                   (event.final && !lastAttemptFinal));
            if (!shouldAttempt) {
                if (event.available > lastAttemptAvailable &&
                    event.available != lastSkippedWatermark) {
                    ++summary.skippedGrowths;
                    lastSkippedWatermark = event.available;
                }
                continue;
            }

            const auto checkpoint = source.checkpoint();
            const auto result = readWindow(source, target, requestedFrames);
            const auto stats = source.statsSince(checkpoint);
            ++summary.opens;
            summary.sourceBytes += stats.bytes;
            if (summary.opens == 1) summary.firstMissingWatermark = stats.maximumMissingEnd;
            hasAttempt = true;
            lastAttemptAvailable = event.available;
            lastAttemptFinal = event.final;
            if (gated) {
                gate.noteAttempt(event.available, event.final, seekEpoch,
                                 result.callbackStatus, stats.maximumMissingEnd);
            }
            REQUIRE(result.opened);
            CHECK(result.framesRead <= requestedFrames);
            if (result.framesRead != 0) {
                const auto oracleStart = oracle.audio.samples.begin() +
                    static_cast<std::ptrdiff_t>(target * oracle.audio.channels);
                CHECK(std::equal(result.samples.begin(), result.samples.end(), oracleStart));
            }
            if (result.framesRead == requestedFrames) {
                summary.firstExactAvailable = event.available;
                break;
            }
        }
        return summary;
    };

    // Same deterministic publication sequence for both policies. Duplicate
    // notifications at unchanged extents model repeated wakeups, not growth.
    const std::vector<FeedEvent> fineChunks = {
        {firstPrefix, false}, {firstPrefix, false},
        {bytes.size() / 2, false}, {bytes.size() / 2, false},
        {bytes.size() * 3 / 4, false}, {bytes.size() * 3 / 4, false},
        {bytes.size() * 19 / 20, false}, {bytes.size() * 19 / 20, false},
        {bytes.size(), true}, {bytes.size(), true},
    };
    const auto fineBaseline = run(fineChunks, false);
    const auto fineGated = run(fineChunks, true);
    REQUIRE(fineBaseline.firstExactAvailable != 0);
    CHECK(fineGated.firstExactAvailable == fineBaseline.firstExactAvailable);
    CHECK(fineGated.firstExactAvailable < bytes.size());
    CHECK(fineGated.opens < fineBaseline.opens);
    CHECK(fineGated.skippedGrowths > 0);
    CHECK(fineGated.sourceBytes < fineBaseline.sourceBytes);

    // Coarse feed crosses the first observed missing watermark in one jump.
    // It is a deliberately low-opportunity case: the gate should not invent a win.
    const std::vector<FeedEvent> coarseChunks = {
        {firstPrefix, false}, {bytes.size() - 256, false}, {bytes.size(), true},
    };
    const auto coarseBaseline = run(coarseChunks, false);
    const auto coarseGated = run(coarseChunks, true);
    REQUIRE(coarseBaseline.firstExactAvailable != 0);
    CHECK(coarseGated.firstExactAvailable == coarseBaseline.firstExactAvailable);
    CHECK(coarseGated.opens == coarseBaseline.opens);
    CHECK(coarseGated.sourceBytes == coarseBaseline.sourceBytes);

    std::cout << "FLAC missing-range gate: fixture_bytes=" << bytes.size()
              << " target_frame=" << target << " requested_frames=" << requestedFrames
              << " fine_baseline_opens=" << fineBaseline.opens
              << " fine_gate_opens=" << fineGated.opens
              << " fine_baseline_source_bytes=" << fineBaseline.sourceBytes
              << " fine_gate_source_bytes=" << fineGated.sourceBytes
              << " fine_bytes_saved=" << (fineBaseline.sourceBytes - fineGated.sourceBytes)
              << " first_attempt_missing_watermark=" << fineGated.firstMissingWatermark
              << " fine_skipped_growths=" << fineGated.skippedGrowths
              << " first_exact_available_bytes=" << fineGated.firstExactAvailable
              << " bytes_added_to_exact=" << (fineGated.firstExactAvailable - firstPrefix)
              << " coarse_opens=" << coarseBaseline.opens << ':' << coarseGated.opens
              << " coarse_source_bytes=" << coarseBaseline.sourceBytes << ':'
              << coarseGated.sourceBytes
              << " coarse_first_exact_available=" << coarseGated.firstExactAvailable << "\n";
}

TEST_CASE(audio.flac_missing_range_retry_gate_cancel_final_and_seek) {
    MissingRangeRetryGate gate;
    constexpr std::uint64_t start = 8542;
    constexpr std::uint64_t requiredEnd = 12638;
    REQUIRE(gate.shouldAttempt(start, false, 1));
    gate.noteAttempt(start, false, 1, ReadStatus::WouldBlock, requiredEnd);
    CHECK(!gate.shouldAttempt(start, false, 1)); // duplicate wakeup, no growth
    CHECK(!gate.shouldAttempt(requiredEnd - 1, false, 1));
    CHECK(gate.shouldAttempt(requiredEnd, false, 1));

    gate.noteAttempt(requiredEnd, false, 1, ReadStatus::WouldBlock, requiredEnd + 4096);
    CHECK(gate.shouldAttempt(requiredEnd, true, 1)); // finality is a new input
    gate.noteAttempt(requiredEnd, true, 1, ReadStatus::EndOfFile, requiredEnd + 4096);
    CHECK(!gate.shouldAttempt(requiredEnd, true, 1));
    CHECK(gate.shouldAttempt(requiredEnd, true, 2)); // seek invalidates old watermark

    gate.cancel();
    CHECK(!gate.shouldAttempt(requiredEnd + 8192, false, 3));
    gate.resumeAfterCancellation();
    CHECK(gate.shouldAttempt(requiredEnd + 8192, false, 3));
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

TEST_CASE(audio.flac_nonfinal_seek_cancellation_then_exact_new_epoch) {
    using namespace bgmedia;
    const auto fixture = std::filesystem::path(BGMEDIA_TEST_FIXTURE_DIR) /
                         "flac_window_synthetic.flac";
    const auto bytes = readFile(fixture);
    const auto oracle = MiniaudioDecoder{}.decode(fixture);
    REQUIRE(oracle.ok);

    constexpr std::uint64_t startA = 57;
    constexpr std::uint64_t framesA = 128;
    constexpr std::uint64_t startB = 33075;
    constexpr std::uint64_t framesB = 1024;
    REQUIRE(startA + framesA < startB);
    REQUIRE(startB + framesB < oracle.audio.frameCount());
    // Reuse two publication points from the same-fixture retry-gate experiment:
    // B cannot be read at the half-file mark and is exact at 95%, before EOF.
    const std::uint64_t initial = bytes.size() / 2;
    const std::uint64_t grown = bytes.size() * 19 / 20;
    REQUIRE(firstAudioFrameOffset(bytes) < initial);
    REQUIRE(initial < grown && grown < bytes.size());

    GrowingFlacBytes source(bytes);
    MissingRangeRetryGate gate;
    source.publish(initial, false, bytes.size());

    const auto assertExact = [&](const RangeResult& result, std::uint64_t start,
                                 std::uint64_t frames) {
        REQUIRE(result.opened && result.seekSucceeded);
        REQUIRE(result.framesRead == frames);
        REQUIRE(result.samples.size() == frames * oracle.audio.channels);
        CHECK(std::equal(result.samples.begin(), result.samples.end(),
                         oracle.audio.samples.begin() + static_cast<std::ptrdiff_t>(
                             start * oracle.audio.channels)));
    };

    constexpr std::uint64_t epochA = 1;
    constexpr std::uint64_t cancelledEpochB = 2;
    constexpr std::uint64_t resumedEpochB = 3;
    REQUIRE(gate.shouldAttempt(initial, false, epochA));
    const auto a = readWindow(source, startA, framesA);
    assertExact(a, startA, framesA);
    gate.noteAttempt(initial, false, epochA, a.callbackStatus, 0);
    CHECK(!gate.shouldAttempt(initial, false, epochA));

    // The seek is independent of growth: B gets one attempt at the same extent.
    REQUIRE(gate.shouldAttempt(initial, false, cancelledEpochB));
    const auto checkpoint = source.checkpoint();
    const auto blockedB = readWindow(source, startB, framesB);
    const auto stats = source.statsSince(checkpoint);
    REQUIRE(blockedB.opened);
    REQUIRE(blockedB.callbackStatus == ReadStatus::WouldBlock);
    REQUIRE(blockedB.framesRead < framesB);
    REQUIRE(stats.missingReads > 0 && stats.maximumMissingEnd > initial);
    gate.noteAttempt(initial, false, cancelledEpochB, blockedB.callbackStatus,
                     stats.maximumMissingEnd);
    CHECK(!gate.shouldAttempt(initial, false, cancelledEpochB));

    // Cancellation must survive a subsequent publication on this same source.
    // The existing test-only gate suppresses another open until explicitly resumed.
    const auto cancelledB = readWindow(source, startB, framesB, true);
    REQUIRE(cancelledB.opened);
    REQUIRE(cancelledB.callbackStatus == ReadStatus::Cancelled);
    CHECK(cancelledB.framesRead < framesB);
    gate.noteAttempt(initial, false, cancelledEpochB, cancelledB.callbackStatus, 0);
    const auto readsBeforeGrowth = source.readCalls();
    source.publish(grown, false, bytes.size());
    CHECK(!gate.shouldAttempt(grown, false, cancelledEpochB));
    CHECK(!gate.shouldAttempt(grown, false, resumedEpochB));
    CHECK(source.readCalls() == readsBeforeGrowth);
    REQUIRE(!source.extent().final);

    source.clearCancellation();
    gate.resumeAfterCancellation();
    REQUIRE(gate.shouldAttempt(grown, false, resumedEpochB));
    // Fresh decoder, not a resumption of the cancelled epoch's parser state.
    const auto b = readWindow(source, startB, framesB);
    assertExact(b, startB, framesB);
    CHECK(!source.extent().final);
}
