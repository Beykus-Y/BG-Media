#pragma once

#include "bgmedia/analysis/Analyzer.hpp"
#include "bgmedia/audio/experimental/PrefixWavDecoder.hpp"

#include <memory>
#include <new>
#include <optional>

namespace bgmedia::experimental {

// Worker-only proof of readiness for BG Beat AnalysisResult, not a deck,
// feature map or playback readiness signal. Never accepts a prefix result.
enum class GlobalAnalysisStatus {
    Ready, AwaitFinalSource, FullPathRequired, Cancelled, Error
};

struct GlobalAnalysisRead {
    GlobalAnalysisStatus status = GlobalAnalysisStatus::Error;
    std::uint64_t generation = 0;
    std::optional<AnalysisResult> analysis;
};

// A binding represents one source generation. Replace the gate on source
// replacement and compare generation before publishing a returned result.
// Source must obey the P1 immutable-prefix contract; calls are serialized.
// No cross-source reuse: even matching duration alone proves nothing.
class GlobalAnalysisGate {
public:
    GlobalAnalysisGate(std::shared_ptr<ByteSource> source, std::uint64_t generation)
        : source_(std::move(source)), generation_(generation) {}

    // PCM budget bounds the requested interleaved + mono payload, not
    // Analyzer internals, allocator overhead or process RSS.
    [[nodiscard]] GlobalAnalysisRead analyzeFinal(
        std::size_t pcmBudgetBytes, const Analyzer& analyzer = Analyzer{},
        std::stop_token stop = {}) const {
        auto fail = [&](GlobalAnalysisStatus status) {
            return GlobalAnalysisRead{status, generation_, std::nullopt};
        };
        if (stop.stop_requested()) return fail(GlobalAnalysisStatus::Cancelled);
        if (!source_) return fail(GlobalAnalysisStatus::Error);
        if (!source_->extent().final) return fail(GlobalAnalysisStatus::AwaitFinalSource);
        try {
            PrefixWavDecoder decoder(*source_);
            auto status = decoder.open(stop);
            if (status == ReadStatus::Unsupported) return fail(GlobalAnalysisStatus::FullPathRequired);
            if (status == ReadStatus::Cancelled) return fail(GlobalAnalysisStatus::Cancelled);
            if (status != ReadStatus::Ok || !decoder.info()) return fail(GlobalAnalysisStatus::Error);
            const auto info = *decoder.info();
            const auto bytesPerFrame = (static_cast<std::size_t>(info.channels) + 1) * sizeof(float);
            if (info.frames > pcmBudgetBytes / bytesPerFrame)
                return fail(GlobalAnalysisStatus::FullPathRequired);
            AudioData audio;
            audio.channels = info.channels;
            audio.sampleRate = info.sampleRate;
            audio.samples.resize(static_cast<std::size_t>(info.frames) * info.channels);
            const auto read = decoder.readFrames(0, audio.samples, stop);
            if (read.status == ReadStatus::Cancelled) return fail(GlobalAnalysisStatus::Cancelled);
            if (read.status != ReadStatus::Ok || read.frames != info.frames)
                return fail(GlobalAnalysisStatus::Error);
            auto pcm = PcmBuffer::fromAudio(audio);
            auto report = analyzer.analyze(pcm, {}, [&] { return stop.stop_requested(); });
            if (stop.stop_requested() || report.status == AnalysisStatus::Cancelled)
                return fail(GlobalAnalysisStatus::Cancelled);
            if (!report.ok()) return fail(GlobalAnalysisStatus::Error);
            return {GlobalAnalysisStatus::Ready, generation_, std::move(report.result)};
        } catch (const std::bad_alloc&) {
            return fail(GlobalAnalysisStatus::FullPathRequired);
        }
    }
private:
    std::shared_ptr<ByteSource> source_;
    std::uint64_t generation_;
};
}
