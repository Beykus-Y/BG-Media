#include "framework.hpp"

#include "bgmedia/audio/experimental/PcmCoverage.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <vector>

namespace {
using namespace bgmedia::experimental;

struct WavFixture {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("bgmedia-pcm-coverage-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".wav");
    std::filesystem::path partialPath = path.string() + ".partial";
    std::vector<std::byte> bytes;

    explicit WavFixture(unsigned frames = 128) {
        auto tag = [&](const char* s) {
            for (int i = 0; i < 4; ++i) bytes.push_back(std::byte(s[i]));
        };
        auto number = [&](std::uint32_t v, unsigned n) {
            for (unsigned i = 0; i < n; ++i)
                bytes.push_back(std::byte((v >> (8 * i)) & 255));
        };
        const auto dataBytes = frames * 2;
        tag("RIFF"); number(36 + dataBytes, 4); tag("WAVE");
        tag("fmt "); number(16, 4); number(1, 2); number(1, 2);
        number(44100, 4); number(88200, 4); number(2, 2); number(16, 2);
        tag("data"); number(dataBytes, 4);
        for (unsigned i = 0; i < frames; ++i) number((i * 251) & 0xffff, 2);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
        REQUIRE(out.good());
    }
    ~WavFixture() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::filesystem::remove(partialPath, ec);
    }
    std::shared_ptr<ByteSource> source() const {
        auto result = std::make_shared<LocalPrefixSource>(path);
        REQUIRE(result->publish({bytes.size(), bytes.size(), true}));
        return result;
    }
};

PcmCoverageRequest request(std::uint64_t start, std::uint64_t count,
                           std::uint64_t before = 0, std::uint64_t after = 0) {
    return {start, count, before, after};
}
}

TEST_CASE(pcm_coverage.checked_global_ranges) {
    PcmFrameRange range;
    CHECK(requiredPcmRange(request(100, 8, 7, 11), range));
    CHECK(range.begin == 93 && range.end == 119);
    CHECK(!requiredPcmRange(request(5, 2, 6, 0), range)); // lookbehind underflow
    CHECK(!requiredPcmRange(request(UINT64_MAX - 1, 2), range));
    CHECK(!requiredPcmRange(request(UINT64_MAX - 2, 1, 0, 2), range));
    CHECK(!requiredPcmRange(request(4, 0), range));
}

TEST_CASE(pcm_coverage.proves_exact_union_and_rejects_gap) {
    WavFixture fixture;
    PcmWindowCache cache(4096);
    cache.bind(fixture.source());
    auto left = cache.read(10, 5);
    auto right = cache.read(15, 5);
    REQUIRE(left.status == WindowStatus::Ok && left.owner);
    REQUIRE(right.status == WindowStatus::Ok && right.owner);
    const std::shared_ptr<const PcmWindow> contiguous[] = {right.owner, left.owner};
    auto proof = provePcmCoverage(left.owner->generation(), request(12, 4, 2, 3), contiguous);
    CHECK(proof.status == PcmCoverageStatus::Covered);
    CHECK(proof.required.begin == 10 && proof.required.end == 19);
    CHECK(proof.windows.size() == 2);

    auto later = cache.read(25, 5);
    REQUIRE(later.owner);
    const std::shared_ptr<const PcmWindow> gap[] = {left.owner, later.owner};
    proof = provePcmCoverage(left.owner->generation(), request(12, 13, 2, 5), gap);
    CHECK(proof.status == PcmCoverageStatus::Gap);
    CHECK(proof.windows.empty()); // no partial snapshot is handed out
}

TEST_CASE(pcm_coverage.wouldblock_eof_and_cancel_are_not_coverage) {
    WavFixture fixture;
    {
        std::ofstream prefix(fixture.partialPath, std::ios::binary | std::ios::trunc);
        prefix.write(reinterpret_cast<const char*>(fixture.bytes.data()), 44);
        REQUIRE(prefix.good());
    }
    auto growing = std::make_shared<LocalPrefixSource>(fixture.partialPath);
    REQUIRE(growing->publish({44, fixture.bytes.size(), false}));
    PcmWindowCache growingCache(4096);
    growingCache.bind(growing);
    CHECK(growingCache.read(0, 1).status == WindowStatus::WouldBlock);
    {
        std::ofstream append(fixture.partialPath, std::ios::binary | std::ios::app);
        append.write(reinterpret_cast<const char*>(fixture.bytes.data() + 44),
                     static_cast<std::streamsize>(fixture.bytes.size() - 44));
        REQUIRE(append.good());
    }
    REQUIRE(growing->publish({fixture.bytes.size(), fixture.bytes.size(), true}));
    CHECK(growingCache.read(0, 1).status == WindowStatus::Ok);

    PcmWindowCache cache(4096);
    cache.bind(fixture.source());
    auto exact = cache.read(127, 1);
    REQUIRE(exact.status == WindowStatus::Ok);
    const std::shared_ptr<const PcmWindow> owner[] = {exact.owner};
    CHECK(provePcmCoverage(exact.owner->generation(), request(127, 1), owner).status ==
          PcmCoverageStatus::Covered);

    const auto pastEof = cache.read(128, 1);
    CHECK(pastEof.status == WindowStatus::EndOfFile);
    CHECK(provePcmCoverage(exact.owner->generation(), request(127, 2), owner,
                           WindowStatus::WouldBlock).status == PcmCoverageStatus::WouldBlock);
    CHECK(provePcmCoverage(exact.owner->generation(), request(127, 2), owner,
                           pastEof.status).status == PcmCoverageStatus::EndOfFile);
    CHECK(provePcmCoverage(exact.owner->generation(), request(127, 2), owner,
                           WindowStatus::Cancelled).status == PcmCoverageStatus::Cancelled);
}

TEST_CASE(pcm_coverage.seek_and_generation_replacement_reject_stale_owner) {
    WavFixture first;
    WavFixture second;
    PcmWindowCache cache(4096);
    cache.bind(first.source());
    auto beforeSeek = cache.read(10, 4);
    REQUIRE(beforeSeek.owner);
    auto afterSeek = cache.read(90, 6);
    REQUIRE(afterSeek.owner);
    const std::shared_ptr<const PcmWindow> seekWindow[] = {afterSeek.owner};
    CHECK(provePcmCoverage(afterSeek.owner->generation(), request(92, 2, 2, 2),
                            seekWindow).status == PcmCoverageStatus::Covered);

    cache.bind(second.source());
    auto current = cache.read(90, 6);
    REQUIRE(current.owner);
    CHECK(current.owner->generation() != beforeSeek.owner->generation());
    const std::shared_ptr<const PcmWindow> mixed[] = {beforeSeek.owner, current.owner};
    auto stale = provePcmCoverage(current.owner->generation(), request(10, 4), mixed);
    CHECK(stale.status == PcmCoverageStatus::StaleGeneration);
    CHECK(stale.windows.empty());
}
