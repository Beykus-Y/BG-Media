#include "bgmedia/audio/MiniaudioDecoder.hpp"

#include "miniaudio.h"
#include "framework.hpp"
#include "bgmedia/audio/experimental/ByteSource.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <vector>

namespace {
using bgmedia::experimental::ReadStatus;

struct Source {
    std::vector<std::byte> bytes;
    std::uint64_t available = 0;
    bool final = false;
    ReadStatus status = ReadStatus::Ok;
    std::uint64_t bytesRead = 0;
};
struct File { Source* source; std::uint64_t cursor = 0; };
struct Vfs { ma_vfs_callbacks callbacks{}; Source* source = nullptr; };
File* fileOf(ma_vfs_file f) { return static_cast<File*>(f); }

ma_result openVfs(ma_vfs* vfs, const char*, ma_uint32 mode, ma_vfs_file* out) {
    auto* context = reinterpret_cast<Vfs*>(vfs);
    if (!(mode & MA_OPEN_MODE_READ) || !context->source) return MA_INVALID_ARGS;
    *out = new File{context->source, 0};
    return MA_SUCCESS;
}
ma_result closeVfs(ma_vfs*, ma_vfs_file f) { delete fileOf(f); return MA_SUCCESS; }
ma_result readVfs(ma_vfs*, ma_vfs_file f, void* dst, size_t size, size_t* read) {
    auto* file = fileOf(f); auto& source = *file->source; *read = 0;
    if (file->cursor >= source.available) {
        source.status = source.final ? ReadStatus::EndOfFile : ReadStatus::WouldBlock;
        return source.final ? MA_AT_END : MA_BUSY;
    }
    const auto count = static_cast<size_t>(std::min<std::uint64_t>(
        size, source.available - file->cursor));
    std::copy_n(source.bytes.begin() + static_cast<std::ptrdiff_t>(file->cursor), count,
                static_cast<std::byte*>(dst));
    file->cursor += count; *read = count; source.bytesRead += count;
    if (count != size) source.status = source.final ? ReadStatus::EndOfFile : ReadStatus::WouldBlock;
    return count == size ? MA_SUCCESS : (source.final ? MA_AT_END : MA_BUSY);
}
ma_result seekVfs(ma_vfs*, ma_vfs_file f, ma_int64 offset, ma_seek_origin origin) {
    auto* file = fileOf(f);
    std::uint64_t base = 0;
    if (origin == ma_seek_origin_current) base = file->cursor;
    else if (origin == ma_seek_origin_end) {
        if (!file->source->final) return MA_NOT_IMPLEMENTED;
        base = file->source->bytes.size();
    }
    if (offset < 0) {
        const auto magnitude = static_cast<std::uint64_t>(-(offset + 1)) + 1;
        if (magnitude > base) return MA_INVALID_ARGS;
        file->cursor = base - magnitude;
    } else {
        const auto magnitude = static_cast<std::uint64_t>(offset);
        if (base > std::numeric_limits<std::uint64_t>::max() - magnitude) return MA_INVALID_ARGS;
        file->cursor = base + magnitude;
    }
    return MA_SUCCESS;
}
ma_result tellVfs(ma_vfs*, ma_vfs_file f, ma_int64* cursor) {
    if (fileOf(f)->cursor > static_cast<std::uint64_t>(std::numeric_limits<ma_int64>::max())) return MA_INVALID_ARGS;
    *cursor = static_cast<ma_int64>(fileOf(f)->cursor); return MA_SUCCESS;
}
ma_result infoVfs(ma_vfs*, ma_vfs_file f, ma_file_info* info) {
    auto* source = fileOf(f)->source;
    if (!source->final) return MA_NOT_IMPLEMENTED;
    info->sizeInBytes = source->bytes.size(); return MA_SUCCESS;
}

struct Session { ma_decoder decoder{}; bool initialized = false; ~Session() { if (initialized) ma_decoder_uninit(&decoder); } };
struct Window { bool opened = false; ma_result readResult = MA_ERROR; ma_uint64 frames = 0; ReadStatus sourceStatus = ReadStatus::Ok; std::vector<float> pcm; };
Window decodePrefix(Source& source, ma_uint64 requested) {
    Vfs vfs; vfs.source = &source;
    vfs.callbacks.onOpen = openVfs; vfs.callbacks.onClose = closeVfs;
    vfs.callbacks.onRead = readVfs; vfs.callbacks.onSeek = seekVfs;
    vfs.callbacks.onTell = tellVfs; vfs.callbacks.onInfo = infoVfs;
    Session session; Window result;
    const auto config = ma_decoder_config_init(ma_format_f32, 0, 0);
    result.readResult = ma_decoder_init_vfs(reinterpret_cast<ma_vfs*>(&vfs), "prefix.mp3", &config, &session.decoder);
    result.opened = result.readResult == MA_SUCCESS;
    if (!result.opened) { result.sourceStatus = source.status; return result; }
    session.initialized = true;
    ma_uint32 channels = 0;
    REQUIRE(ma_decoder_get_data_format(&session.decoder, nullptr, &channels, nullptr, nullptr, 0) == MA_SUCCESS);
    result.pcm.resize(static_cast<std::size_t>(requested) * channels);
    source.status = ReadStatus::Ok;
    result.readResult = ma_decoder_read_pcm_frames(&session.decoder, result.pcm.data(), requested, &result.frames);
    result.sourceStatus = source.status;
    result.pcm.resize(static_cast<std::size_t>(result.frames) * channels);
    return result;
}
std::vector<std::byte> readBytes(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary); REQUIRE(in.good());
    const auto size = std::filesystem::file_size(path);
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(in.good()); return bytes;
}
}

TEST_CASE(audio.mp3_prefix_window_experiment) {
    using namespace bgmedia;
    const auto path = std::filesystem::path(BGMEDIA_TEST_FIXTURE_DIR) / "decode_123.mp3";
    const auto encoded = readBytes(path);
    const auto oracle = MiniaudioDecoder{}.decode(path);
    REQUIRE(oracle.ok);
    REQUIRE(oracle.audio.channels == 2);
    REQUIRE(oracle.audio.sampleRate == 44100);

    // Verify whether the existing callback decoder can produce an exact first
    // frame before the source is final; it is not a playback-ready claim.
    constexpr std::uint64_t firstWindowFrames = 1152;
    std::uint64_t firstExactAt = 0;
    std::uint64_t readAtFirstExact = 0;
    Window prefix;
    for (std::uint64_t available = 32; available < encoded.size(); available += 128) {
        Source candidate{encoded, available, false};
        auto result = decodePrefix(candidate, firstWindowFrames);
        if (result.opened && result.frames == firstWindowFrames &&
            result.pcm.size() == firstWindowFrames * oracle.audio.channels &&
            std::equal(result.pcm.begin(), result.pcm.end(), oracle.audio.samples.begin())) {
            firstExactAt = available;
            readAtFirstExact = candidate.bytesRead;
            prefix = std::move(result);
            break;
        }
    }
    REQUIRE(firstExactAt > 32);
    for (std::uint64_t available = 32; available < firstExactAt; ++available) {
        Source candidate{encoded, available, false};
        auto result = decodePrefix(candidate, firstWindowFrames);
        if (result.opened && result.frames == firstWindowFrames &&
            result.pcm.size() == firstWindowFrames * oracle.audio.channels &&
            std::equal(result.pcm.begin(), result.pcm.end(), oracle.audio.samples.begin())) {
            firstExactAt = available;
            readAtFirstExact = candidate.bytesRead;
            prefix = std::move(result);
            break;
        }
    }
    REQUIRE(firstExactAt < encoded.size());
    REQUIRE(readAtFirstExact < encoded.size());
    std::cout << "MP3 staged-prefix fixture_bytes=" << encoded.size()
              << " first_exact_available_bytes=" << firstExactAt
              << " bytes_read=" << readAtFirstExact
              << " requested_pcm_frames=" << firstWindowFrames << '\n';
    // The decoder's VFS bridge can report a full first frame while it has
    // already probed beyond the prefix; retain WouldBlock separately.
    CHECK(prefix.sourceStatus == ReadStatus::WouldBlock);

    // A new decoder over an incomplete source may fail or return short PCM,
    // but it must not claim the complete requested window.
    Source shortSource{encoded, firstExactAt - 1, false};
    const auto shortWindow = decodePrefix(shortSource, firstWindowFrames);
    CHECK(!shortWindow.opened || shortWindow.frames < firstWindowFrames);
    CHECK(shortSource.status == ReadStatus::WouldBlock || !shortWindow.opened);

    Source truncatedFinal{encoded, firstExactAt - 1, true};
    const auto finalShortWindow = decodePrefix(truncatedFinal, firstWindowFrames);
    CHECK(!finalShortWindow.opened || finalShortWindow.frames < firstWindowFrames);
    CHECK(truncatedFinal.status == ReadStatus::EndOfFile || !finalShortWindow.opened);
}
