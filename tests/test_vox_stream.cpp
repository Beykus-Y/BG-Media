#include "framework.hpp"

#include "bgmedia/vox/vox_stream_capi.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>

namespace {

using Stream = std::unique_ptr<bgm_vox_stream, decltype(&bgm_vox_stream_destroy)>;

Stream makeStream(std::uint32_t rate, int mode) {
    bgm_vox_stream* raw = nullptr;
    REQUIRE(bgm_vox_stream_create(rate, mode, &raw) == BGM_VOX_STREAM_OK);
    REQUIRE(raw != nullptr);
    return Stream(raw, bgm_vox_stream_destroy);
}

using Frame = std::array<std::int16_t, 160>;

Frame tone(int amplitude) {
    Frame frame{};
    for (std::size_t i = 0; i < frame.size(); ++i) {
        frame[i] = static_cast<std::int16_t>(i % 40 < 20 ? amplitude : -amplitude);
    }
    return frame;
}

int detect(bgm_vox_stream* stream, const Frame& in) {
    Frame out{};
    int activity = -1;
    CHECK(bgm_vox_stream_process_s16(stream, in.data(), in.size(), out.data(),
                                     out.size(), &activity) == BGM_VOX_STREAM_OK);
    CHECK(out == in);
    return activity;
}

} // namespace

TEST_CASE(vox.stream_bypass_bit_exact_and_overlap) {
    auto stream = makeStream(48000, BGM_VOX_STREAM_BYPASS);
    std::array<std::int16_t, 481> shared{};
    for (std::size_t i = 0; i < shared.size(); ++i) {
        shared[i] = static_cast<std::int16_t>(static_cast<int>(i) * 137 - 32768);
    }
    shared[479] = 32767;
    const auto original = shared;
    int activity = -1;
    CHECK(bgm_vox_stream_process_s16(stream.get(), shared.data(), 480, shared.data() + 1,
                                     480, &activity) == BGM_VOX_STREAM_OK);
    CHECK(std::equal(original.begin(), original.end() - 1, shared.begin() + 1));
    CHECK(activity == BGM_VOX_STREAM_ACTIVITY_DISABLED);
    CHECK(bgm_vox_stream_process_s16(stream.get(), shared.data(), 480, shared.data(),
                                     480, nullptr) == BGM_VOX_STREAM_OK);
    CHECK(std::equal(original.begin(), original.end() - 1, shared.begin() + 1));
}

TEST_CASE(vox.stream_vad_has_attack_hangover_and_reset) {
    auto stream = makeStream(16000, BGM_VOX_STREAM_VOICE_ACTIVITY);
    auto other = makeStream(16000, BGM_VOX_STREAM_VOICE_ACTIVITY);
    const auto voiced = tone(2300);
    const Frame quiet{};
    auto offsetOnly = quiet;
    offsetOnly.fill(-32768);
    auto impulse = quiet;
    impulse[40] = 32767;
    for (int i = 0; i < 3; ++i) {
        CHECK(detect(stream.get(), offsetOnly) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    }
    CHECK(detect(stream.get(), impulse) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    CHECK(detect(stream.get(), quiet) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    for (int i = 0; i < 2; ++i) {
        CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    }
    CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_CANDIDATE);
    CHECK(detect(other.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    for (int i = 0; i < 20; ++i) {
        CHECK(detect(stream.get(), quiet) == BGM_VOX_STREAM_ACTIVITY_CANDIDATE);
    }
    CHECK(detect(stream.get(), quiet) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_CANDIDATE);
    bgm_vox_stream_reset(stream.get());
    CHECK(detect(stream.get(), quiet) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
}

TEST_CASE(vox.stream_invalid_frame_leaves_state_and_buffers_untouched) {
    bgm_vox_stream* rejected = nullptr;
    CHECK(bgm_vox_stream_create(44100, BGM_VOX_STREAM_BYPASS, &rejected) ==
          BGM_VOX_STREAM_UNSUPPORTED_FORMAT);
    CHECK(rejected == nullptr);
    CHECK(bgm_vox_stream_create(16000, -1, &rejected) == BGM_VOX_STREAM_INVALID_ARGUMENT);
    CHECK(rejected == nullptr);
    CHECK(bgm_vox_stream_create(16000, BGM_VOX_STREAM_BYPASS, nullptr) ==
          BGM_VOX_STREAM_INVALID_ARGUMENT);

    auto stream = makeStream(16000, BGM_VOX_STREAM_VOICE_ACTIVITY);
    const auto voiced = tone(32767);
    CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    Frame out{};
    out.fill(3);
    const auto sentinel = out;
    int activity = 123;
    CHECK(bgm_vox_stream_process_s16(stream.get(), voiced.data(), voiced.size(), out.data(),
                                     out.size() - 1, &activity) == BGM_VOX_STREAM_INVALID_ARGUMENT);
    CHECK(bgm_vox_stream_process_s16(stream.get(), voiced.data(),
                                     std::numeric_limits<std::size_t>::max(), out.data(),
                                     out.size(), &activity) == BGM_VOX_STREAM_INVALID_ARGUMENT);
    CHECK(out == sentinel);
    CHECK(activity == 123);
    CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    CHECK(detect(stream.get(), voiced) == BGM_VOX_STREAM_ACTIVITY_CANDIDATE);
}

TEST_CASE(vox.stream_vad_adapts_to_quiet_background_without_modifying_pcm) {
    auto stream = makeStream(16000, BGM_VOX_STREAM_VOICE_ACTIVITY);
    const auto ambient = tone(120);
    const auto rise = tone(180);
    for (int i = 0; i < 256; ++i) {
        CHECK(detect(stream.get(), ambient) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    }
    for (int i = 0; i < 3; ++i) {
        CHECK(detect(stream.get(), rise) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    }
    bgm_vox_stream_reset(stream.get());
    CHECK(detect(stream.get(), rise) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    CHECK(detect(stream.get(), rise) == BGM_VOX_STREAM_ACTIVITY_INACTIVE);
    CHECK(detect(stream.get(), rise) == BGM_VOX_STREAM_ACTIVITY_CANDIDATE);
}
