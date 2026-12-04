#include "framework.hpp"

#include "bgmedia/analysis/Analyzer.hpp"
#include "bgmedia/audio/experimental/GlobalAnalysisGate.hpp"
#include "bgmedia/audio/experimental/PcmCoverage.hpp"
#include "bgmedia/audio/experimental/RenderWindowEpochs.hpp"
#include "bgmedia/audio/WavDecoder.hpp"
#include "support/SyntheticSignals.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <vector>

namespace {
using namespace bgmedia;
using namespace bgmedia::experimental;

struct Files {
    std::filesystem::path full = std::filesystem::temp_directory_path() /
        ("bgmedia-p6a-full-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".wav");
    std::filesystem::path growing = full.string() + ".growing";
    ~Files() {
        std::error_code ec;
        std::filesystem::remove(full, ec);
        std::filesystem::remove(growing, ec);
    }
};

void appendPublished(std::ofstream& output, const std::vector<std::byte>& wav,
                     std::size_t& written, std::size_t end) {
    REQUIRE(end >= written && end <= wav.size());
    output.write(reinterpret_cast<const char*>(wav.data() + written),
                 static_cast<std::streamsize>(end - written));
    output.flush();
    REQUIRE(output.good());
    written = end;
}
}

TEST_CASE(audio.streaming_mock_render_growing_wav_coverage_seek_lifetime) {
    using Status = RenderWindowEpochs<2>::Publish;
    constexpr std::uint32_t sampleRate = 44100;
    constexpr std::size_t windowFrames = 4096;
    constexpr std::uint64_t firstTwoFrames = windowFrames * 2;
    constexpr std::uint64_t seekFrame = windowFrames * 3;

    test::TrackOptions options;
    options.bpm = 120.0;
    options.duration = 4.0;
    const auto sourceTrack = test::makeClickTrack(options);
    REQUIRE(sourceTrack.audio.sampleRate == sampleRate);

    Files files;
    REQUIRE(test::writeWav16(files.full, sourceTrack.audio));
    std::ifstream fullInput(files.full, std::ios::binary);
    REQUIRE(fullInput.good());
    const auto totalBytes = static_cast<std::size_t>(std::filesystem::file_size(files.full));
    std::vector<std::byte> wav(totalBytes);
    fullInput.read(reinterpret_cast<char*>(wav.data()), static_cast<std::streamsize>(wav.size()));
    REQUIRE(fullInput.good());
    const DecodeResult fullDecoded = WavDecoder{}.decode(files.full);
    REQUIRE(fullDecoded.ok);
    REQUIRE(fullDecoded.audio.channels == 1);
    const auto totalFrames = fullDecoded.audio.samples.size();

    std::ofstream growing(files.growing, std::ios::binary | std::ios::trunc);
    REQUIRE(growing.good());
    auto source = std::make_shared<LocalPrefixSource>(files.growing);
    REQUIRE(source->publish({0, totalBytes, false}));
    PcmWindowCache cache(totalFrames * sizeof(float));
    cache.bind(source);
    RenderWindowEpochs<2> handoff;
    REQUIRE(handoff.lockFree());

    // Header alone is insufficient; publish the header and first exact window.
    CHECK(cache.read(0, windowFrames).status == WindowStatus::WouldBlock);
    std::size_t written = 0;
    constexpr std::size_t headerBytes = 44;
    const std::size_t firstWindowEnd = headerBytes + windowFrames * sizeof(std::int16_t);
    const auto firstChunkStart = std::chrono::steady_clock::now();
    appendPublished(growing, wav, written, firstWindowEnd);
    REQUIRE(source->publish({written, totalBytes, false}));
    auto first = cache.read(0, windowFrames);
    const auto firstWindowUs = std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - firstChunkStart).count();
    REQUIRE(first.status == WindowStatus::Ok && first.owner);
    CHECK(first.owner->startFrame() == 0);
    CHECK(first.owner->frameCount() == windowFrames);
    CHECK(first.samples.size() == windowFrames);
    CHECK(std::equal(first.samples.begin(), first.samples.end(),
                     fullDecoded.audio.samples.begin()));

    auto missingSecond = cache.read(windowFrames, windowFrames);
    CHECK(missingSecond.status == WindowStatus::WouldBlock);
    CHECK(!missingSecond.owner && missingSecond.samples.empty());
    std::shared_ptr<const PcmWindow> onlyFirst[] = {first.owner};
    const auto firstGeneration = first.owner->generation();
    handoff.setGeneration(firstGeneration);
    auto notReady = provePcmCoverage(firstGeneration,
        {0, firstTwoFrames, 0, 0}, onlyFirst, missingSecond.status);
    CHECK(notReady.status == PcmCoverageStatus::WouldBlock);
    CHECK(notReady.windows.empty());

    // Empty mock render is a no-op fallback: no cursor movement and no start.
    std::uint64_t cursor = 0;
    std::size_t fallbackEpochs = 0;
    std::array<std::uint64_t, 4> renderedStarts{};
    std::size_t renderedCount = 0;
    const PcmWindow* empty = handoff.beginEpoch();
    if (empty == nullptr) ++fallbackEpochs;
    handoff.endEpoch();
    CHECK(fallbackEpochs == 1);
    CHECK(cursor == 0 && renderedCount == 0);

    // The source grows to exactly the two-window interval. The successful
    // proof holds both owners and proves there is no gap in global frame space.
    const std::size_t secondWindowEnd = headerBytes + firstTwoFrames * sizeof(std::int16_t);
    appendPublished(growing, wav, written, secondWindowEnd);
    REQUIRE(source->publish({written, totalBytes, false}));
    auto second = cache.read(windowFrames, windowFrames);
    REQUIRE(second.status == WindowStatus::Ok && second.owner);
    CHECK(second.owner->startFrame() == windowFrames);
    CHECK(std::equal(second.samples.begin(), second.samples.end(),
                     fullDecoded.audio.samples.begin() + windowFrames));
    std::shared_ptr<const PcmWindow> twoWindows[] = {first.owner, second.owner};
    auto covered = provePcmCoverage(firstGeneration,
        {0, firstTwoFrames, 0, 0}, twoWindows);
    REQUIRE(covered.status == PcmCoverageStatus::Covered);
    CHECK(covered.required.begin == 0 && covered.required.end == firstTwoFrames);
    REQUIRE(covered.windows.size() == 2);
    CHECK(handoff.publish(covered.windows[0]) == Status::Ok);
    CHECK(handoff.publish(covered.windows[1]) == Status::Ok);
    const std::weak_ptr<const PcmWindow> weakFirst = first.owner;
    const std::weak_ptr<const PcmWindow> weakSecond = second.owner;

    // From here the mock consumer only borrows raw const pointers. Remove all
    // worker/test strong owners and the P2 cache index before consuming.
    covered.windows.clear();
    onlyFirst[0].reset();
    twoWindows[0].reset();
    twoWindows[1].reset();
    first = {};
    second = {};
    cache.bind(nullptr);
    REQUIRE(!weakFirst.expired() && !weakSecond.expired());

    const PcmWindow* captured = handoff.beginEpoch();
    REQUIRE(captured != nullptr);
    CHECK(captured->startFrame() == cursor);
    CHECK(std::equal(captured->samples().begin(), captured->samples().end(),
                     fullDecoded.audio.samples.begin()));
    renderedStarts[renderedCount++] = captured->startFrame();
    cursor += captured->frameCount();
    // A control-side seek/generation switch happens after acquisition. This
    // epoch may safely finish on its immutable owner; no shared_ptr is touched.
    handoff.setGeneration(firstGeneration + 1);
    CHECK(!weakFirst.expired());
    handoff.endEpoch();
    CHECK(!weakFirst.expired()); // render exit itself does not destroy owner
    handoff.reclaim();            // control-side reclamation does
    CHECK(weakFirst.expired());

    // The second queued old-generation window becomes an empty fallback. It
    // must not skip or advance the seek cursor.
    const PcmWindow* stale = handoff.beginEpoch();
    CHECK(stale == nullptr);
    ++fallbackEpochs;
    handoff.endEpoch();
    CHECK(cursor == windowFrames); // WouldBlock fallback preserved the cursor.
    CHECK(!weakSecond.expired());
    handoff.reclaim();
    CHECK(weakSecond.expired());

    // Global analysis remains unavailable while only PCM windows are present.
    GlobalAnalysisGate globalGate(source, firstGeneration);
    CHECK(globalGate.analyzeFinal(2 * 1024 * 1024).status ==
          GlobalAnalysisStatus::AwaitFinalSource);
    appendPublished(growing, wav, written, totalBytes);
    REQUIRE(source->publish({written, totalBytes, false}));
    CHECK(globalGate.analyzeFinal(2 * 1024 * 1024).status ==
          GlobalAnalysisStatus::AwaitFinalSource);
    REQUIRE(source->publish({written, totalBytes, true}));
    const auto global = globalGate.analyzeFinal(2 * 1024 * 1024);
    REQUIRE(global.status == GlobalAnalysisStatus::Ready && global.analysis);
    CHECK(global.analysis->info.contentHash ==
          Analyzer{}.analyze(PcmBuffer::fromAudio(fullDecoded.audio)).result.info.contentHash);

    // True final EOF is distinct from the preceding temporary WouldBlock.
    cache.bind(source);
    auto finalFrame = cache.read(totalFrames - 1, 1);
    REQUIRE(finalFrame.status == WindowStatus::Ok && finalFrame.owner);
    const auto eofRead = cache.read(totalFrames, 1);
    CHECK(eofRead.status == WindowStatus::EndOfFile);
    const std::shared_ptr<const PcmWindow> lastWindow[] = {finalFrame.owner};
    CHECK(provePcmCoverage(finalFrame.owner->generation(),
        {totalFrames - 1, 2, 0, 0}, lastWindow, eofRead.status).status ==
          PcmCoverageStatus::EndOfFile);

    // Rebind after seek. New generation data starts exactly at the target;
    // compare against the ordinary full-file decoder before mock consumption.
    cache.bind(source);
    auto sought = cache.read(seekFrame, windowFrames);
    REQUIRE(sought.status == WindowStatus::Ok && sought.owner);
    CHECK(sought.owner->generation() != firstGeneration);
    std::shared_ptr<const PcmWindow> seekWindow[] = {sought.owner};
    auto seekProof = provePcmCoverage(sought.owner->generation(),
        {seekFrame, windowFrames, 0, 0}, seekWindow);
    REQUIRE(seekProof.status == PcmCoverageStatus::Covered);
    CHECK(handoff.publish(seekProof.windows.front()) == Status::StaleGeneration);
    handoff.setGeneration(sought.owner->generation());
    CHECK(handoff.publish(seekProof.windows.front()) == Status::Ok);
    seekProof.windows.clear();
    seekWindow[0].reset();
    const std::weak_ptr<const PcmWindow> weakSeek = sought.owner;
    sought = {};
    cache.bind(nullptr);
    cursor = seekFrame; // explicit seek; old stale fallback did not move it
    const PcmWindow* seekCaptured = handoff.beginEpoch();
    REQUIRE(seekCaptured != nullptr);
    CHECK(seekCaptured->startFrame() == cursor);
    CHECK(std::equal(seekCaptured->samples().begin(), seekCaptured->samples().end(),
                     fullDecoded.audio.samples.begin() + seekFrame));
    renderedStarts[renderedCount++] = seekCaptured->startFrame();
    cursor += seekCaptured->frameCount();
    handoff.endEpoch();
    CHECK(!weakSeek.expired());
    handoff.reclaim();
    CHECK(weakSeek.expired());

    CHECK(renderedCount == 2);
    CHECK(renderedStarts[0] == 0);
    CHECK(renderedStarts[1] == seekFrame);
    CHECK(fallbackEpochs == 2);
    CHECK(cursor == seekFrame + windowFrames);
    std::cout << "P6a mock stream: first_window_available_bytes=" << firstWindowEnd
              << " first_correct_pcm_after_append_publish_read_us=" << firstWindowUs
              << " confirmed_windows=2 fallback_epochs=" << fallbackEpochs
              << " rendered_starts=" << renderedStarts[0] << ',' << renderedStarts[1]
              << " samples_match_full_wav=1 global_gate_waited_until_final=1\n";

    handoff.requestStop();
    handoff.clearAfterJoin();
}
