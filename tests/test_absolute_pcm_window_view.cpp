#include "framework.hpp"

#include "bgmedia/audio/WavDecoder.hpp"
#include "bgmedia/audio/experimental/AbsolutePcmWindowView.hpp"
#include "bgmedia/audio/experimental/PcmWindowCache.hpp"
#include "support/SyntheticSignals.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <vector>

namespace {
using namespace bgmedia;
using namespace bgmedia::experimental;

struct Fixture {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("bgmedia-absolute-pcm-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".wav");
    std::filesystem::path partial = path.string() + ".partial";
    ~Fixture() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::filesystem::remove(partial, ec);
    }
};

struct ConsumerState {
    std::uint64_t cursor = 777;
    double checksum = 13.0;
    unsigned commits = 4;
};

bool consume(AbsolutePcmViewStatus status, const AbsolutePcmWindowView* view,
             std::uint64_t generation, const PcmCoverageRequest& request,
             ConsumerState& state) {
    if (status != AbsolutePcmViewStatus::Ready || !view ||
        view->preflight(generation, request) != AbsolutePcmViewStatus::Ready)
        return false;
    double local = 0.0;
    const auto end = request.startFrame + request.frameCount;
    for (auto frame = request.startFrame; frame < end; ++frame) {
        for (std::uint16_t channel = 0; channel < view->metadata().channels; ++channel) {
            float sample = -99.0f;
            if (view->sampleAt(generation, frame, channel, sample) !=
                AbsolutePcmViewStatus::Ready)
                return false;
            local += sample;
        }
    }
    state.checksum += local;
    state.cursor = end;
    ++state.commits;
    return true;
}

void runParity(std::uint16_t channels) {
    constexpr std::uint32_t rate = 44100;
    constexpr std::size_t frames = 16000;
    AudioData input;
    input.channels = channels;
    input.sampleRate = rate;
    input.samples.resize(frames * channels);
    for (std::size_t frame = 0; frame < frames; ++frame) {
        for (std::uint16_t channel = 0; channel < channels; ++channel) {
            const int code = static_cast<int>((frame * 37 + channel * 7919) % 50001) - 25000;
            input.samples[frame * channels + channel] = static_cast<float>(code) / 32768.0f;
        }
    }
    Fixture fixture;
    REQUIRE(test::writeWav16(fixture.path, input));
    const auto decoded = WavDecoder{}.decode(fixture.path);
    REQUIRE(decoded.ok);
    REQUIRE(decoded.audio.channels == channels);
    REQUIRE(decoded.audio.frameCount() == frames);

    std::optional<AbsolutePcmWindowView> persistentView;
    std::uint64_t generation = 0;
    constexpr std::uint64_t base = 12000;
    {
        auto source = std::make_shared<LocalPrefixSource>(fixture.path);
        const auto totalBytes = std::filesystem::file_size(fixture.path);
        REQUIRE(source->publish({totalBytes, totalBytes, true}));
        PcmWindowCache cache(8192);
        cache.bind(source);
        auto left = cache.read(base - 2, 10);
        auto right = cache.read(base + 6, 8);
        REQUIRE(left.status == WindowStatus::Ok && left.owner);
        REQUIRE(right.status == WindowStatus::Ok && right.owner);
        generation = left.owner->generation();
        REQUIRE(right.owner->generation() == generation);
        const std::shared_ptr<const PcmWindow> snapshots[] = {left.owner, right.owner};
        auto proof = provePcmCoverage(generation, {base, 6, 2, 4}, snapshots);
        REQUIRE(proof.status == PcmCoverageStatus::Covered);
        REQUIRE(proof.required.begin == base - 2);
        REQUIRE(proof.required.end == base + 10);
        AbsolutePcmMetadata metadata{generation, rate, channels, frames, true};
        auto built = buildAbsolutePcmWindowView(metadata, std::move(proof));
        REQUIRE(built.status == AbsolutePcmViewStatus::Ready && built.view);
        persistentView.emplace(std::move(*built.view));
    } // source, cache and their indexes are destroyed; the view still owns snapshots
    REQUIRE(persistentView);
    const auto& view = *persistentView;

    // Exact view samples match the independently full-decoded canonical WAV.
    for (std::uint64_t frame = base - 2; frame < base + 10; ++frame) {
        for (std::uint16_t channel = 0; channel < channels; ++channel) {
            float actual = -99.0f;
            CHECK(view.sampleAt(generation, frame, channel, actual) == AbsolutePcmViewStatus::Ready);
            CHECK(actual == decoded.audio.samples[frame * channels + channel]);
        }
    }
    CHECK(view.preflight(generation, {base, 6, 2, 4}) == AbsolutePcmViewStatus::Ready);
    CHECK(view.preflight(generation, {base + 3, 3, 1, 2}) == AbsolutePcmViewStatus::Ready);
    CHECK(view.preflight(generation, {base - 3, 2, 0, 0}) == AbsolutePcmViewStatus::WouldBlock);

    ConsumerState state;
    REQUIRE(consume(AbsolutePcmViewStatus::Ready, &view, generation,
                   {base, 6, 2, 4}, state));
    CHECK(state.cursor == base + 6);
    CHECK(state.commits == 5);

    const auto unchanged = state;
    CHECK(!consume(AbsolutePcmViewStatus::WouldBlock, &view, generation,
                   {base - 3, 2, 0, 0}, state));
    CHECK(state.cursor == unchanged.cursor && state.checksum == unchanged.checksum &&
          state.commits == unchanged.commits);
    CHECK(view.preflight(generation + 1, {base, 6, 2, 4}) ==
          AbsolutePcmViewStatus::StaleGeneration);
    float sentinel = 123.0f;
    CHECK(view.sampleAt(generation + 1, base, 0, sentinel) ==
          AbsolutePcmViewStatus::StaleGeneration);
    CHECK(sentinel == 123.0f);
    CHECK(view.sampleAt(generation, base, channels, sentinel) ==
          AbsolutePcmViewStatus::InvalidFormat);
    CHECK(sentinel == 123.0f);
    CHECK(view.sampleAt(generation, frames, 0, sentinel) == AbsolutePcmViewStatus::EndOfFile);
    CHECK(sentinel == 123.0f);
    CHECK(view.preflight(generation, {UINT64_MAX - 2, 8, 0, 0}) ==
          AbsolutePcmViewStatus::InvalidRange);
    CHECK(state.cursor == unchanged.cursor); // rejected requests did not move it
}
}

TEST_CASE(audio.absolute_pcm_view_exact_ranges_and_lifetime_mono_stereo) {
    runParity(1);
    runParity(2);
}

TEST_CASE(audio.absolute_pcm_view_gap_wouldblock_and_true_eof_fail_closed) {
    Fixture fixture;
    AudioData audio;
    audio.channels = 1;
    audio.sampleRate = 44100;
    audio.samples.assign(128, 0.25f);
    REQUIRE(test::writeWav16(fixture.path, audio));
    const auto totalBytes = std::filesystem::file_size(fixture.path);

    // A parseable header with no published data is temporary shortage.
    {
        std::ifstream in(fixture.path, std::ios::binary);
        std::vector<char> header(44);
        in.read(header.data(), 44);
        REQUIRE(in.gcount() == 44);
        std::ofstream out(fixture.partial, std::ios::binary | std::ios::trunc);
        out.write(header.data(), 44);
        REQUIRE(out.good());
    }
    auto growing = std::make_shared<LocalPrefixSource>(fixture.partial);
    REQUIRE(growing->publish({44, totalBytes, false}));
    PcmWindowCache growingCache(4096);
    growingCache.bind(growing);
    const auto unavailable = growingCache.read(10, 4);
    REQUIRE(unavailable.status == WindowStatus::WouldBlock);
    const std::span<const std::shared_ptr<const PcmWindow>> none;
    auto pendingProof = provePcmCoverage(1, {10, 4, 0, 0}, none, unavailable.status);
    auto pendingView = buildAbsolutePcmWindowView({1, 44100, 1, 128, false},
                                                  std::move(pendingProof));
    CHECK(pendingView.status == AbsolutePcmViewStatus::WouldBlock);
    CHECK(!pendingView.view);

    PcmWindowCache cache(4096);
    auto source = std::make_shared<LocalPrefixSource>(fixture.path);
    REQUIRE(source->publish({totalBytes, totalBytes, true}));
    cache.bind(source);
    auto a = cache.read(10, 4);
    auto b = cache.read(20, 4);
    REQUIRE(a.owner && b.owner);
    const std::shared_ptr<const PcmWindow> gapped[] = {a.owner, b.owner};
    auto gapProof = provePcmCoverage(a.owner->generation(), {10, 15, 0, 0}, gapped);
    REQUIRE(gapProof.status == PcmCoverageStatus::Gap);
    auto gapView = buildAbsolutePcmWindowView(
        {a.owner->generation(), 44100, 1, 128, true}, std::move(gapProof));
    CHECK(gapView.status == AbsolutePcmViewStatus::Gap);
    CHECK(!gapView.view);
    ConsumerState state;
    const auto initial = state;
    CHECK(!consume(gapView.status, nullptr, a.owner->generation(),
                   {10, 15, 0, 0}, state));
    CHECK(state.cursor == initial.cursor && state.checksum == initial.checksum &&
          state.commits == initial.commits);

    const auto eof = cache.read(128, 1);
    CHECK(eof.status == WindowStatus::EndOfFile);
    auto eofProof = provePcmCoverage(a.owner->generation(), {127, 2, 0, 0},
                                     std::span<const std::shared_ptr<const PcmWindow>>{},
                                     eof.status);
    auto eofView = buildAbsolutePcmWindowView(
        {a.owner->generation(), 44100, 1, 128, true}, std::move(eofProof));
    CHECK(eofView.status == AbsolutePcmViewStatus::EndOfFile);
    CHECK(!eofView.view);
    CHECK(state.cursor == initial.cursor && state.checksum == initial.checksum &&
          state.commits == initial.commits);
}
