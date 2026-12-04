#include "framework.hpp"
#include "bgmedia/mix/ITimeStretchProcessor.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>

namespace {
using namespace bgmedia::mix;

// Dependency experiment: preserve absolute frame coordinates and declared EOF;
// replace uncovered samples with zero. This is an offline probe, not a
// proposed playback policy or proof that arbitrary unavailable data is silence.
PcmTrack signal(std::uint32_t channels = 1) {
    PcmTrack t;
    t.channels = channels;
    t.sampleRate = 48000;
    t.samples.resize(96000 * channels);
    for (std::size_t i = 0; i < t.frameCount(); ++i) {
        const float value = static_cast<float>(0.25 * std::sin(i * 0.031) +
                                                0.12 * std::cos(i * 0.077));
        for (std::uint32_t c = 0; c < channels; ++c) t.samples[i * channels + c] = value;
    }
    return t;
}
PcmTrack mask(const PcmTrack& t, std::size_t begin, std::size_t end) {
    auto result = t;
    std::fill(result.samples.begin(), result.samples.begin() + begin * t.channels, 0.0f);
    std::fill(result.samples.begin() + end * t.channels, result.samples.end(), 0.0f);
    return result;
}
}

TEST_CASE(mix.dsp_window_linear_and_sinc_coverage) {
    auto full = signal();
    LinearResampleStretcher linear;
    std::array<float, 16> expected{}, covered{}, missing{};
    double p = 100.25, q = p, r = p;
    // Eight output frames at 1.5x: last position 110.75; interpolation
    // needs frames 110 and 111, so [100,112) covers the request.
    linear.render(full, p, 1.5, expected.data(), 8);
    linear.render(mask(full, 100, 112), q, 1.5, covered.data(), 8);
    linear.render(mask(full, 100, 111), r, 1.5, missing.data(), 8);
    CHECK(expected == covered);
    CHECK(expected != missing);
    CHECK(p == q && q == r);
    p = static_cast<double>(full.frameCount() - 1);
    linear.render(full, p, 1.0, expected.data(), 8);
    CHECK(std::all_of(expected.begin(), expected.end(), [](float v) { return v == 0; }));

    // 48 -> 24 kHz, output frame 500 maps to source 1000.
    // ceil(24 / (0.5 * .97)) = 50; taps [951,1051).
    const auto resampled = PcmTrack::resampled(full, 24000);
    const auto exact = PcmTrack::resampled(mask(full, 951, 1051), 24000);
    const auto narrow = PcmTrack::resampled(mask(full, 1000, 1001), 24000);
    CHECK(resampled.samples[500] == exact.samples[500]);
    CHECK(std::abs(resampled.samples[500] - narrow.samples[500]) > 1e-4f);

    // The offline conversion's cancellation checkpoint aborts before returning
    // a PcmTrack, including during the table generation/output loop.
    struct Cancel {};
    unsigned calls = 0;
    bool cancelled = false;
    try {
        (void)PcmTrack::resampled(full, 24000, [&] {
            if (++calls == 4) throw Cancel{};
        });
    } catch (const Cancel&) { cancelled = true; }
    CHECK(cancelled && calls == 4);
}

TEST_CASE(mix.dsp_window_wsola_coverage_and_reset) {
    const auto full = signal();
    // Mono avoids the additional stereo reference scan, tested separately below.
    for (double ratio : {0.75, 1.0, 1.5}) {
        auto original = WsolaStretcher{}.createStream(48000);
        auto covered = WsolaStretcher{}.createStream(48000);
        auto narrow = WsolaStretcher{}.createStream(48000);
        const auto hop = static_cast<std::size_t>(original->latencyFrames());
        REQUIRE(hop == 1008); // 42 ms even window = 2016, half = 1008
        const std::size_t start = 6000;
        const auto end = start + static_cast<std::size_t>(std::ceil(hop * ratio)) + 201 + 2016;
        auto sufficient = mask(full, start, end);
        auto insufficient = mask(full, start, start + hop);
        std::vector<float> a(2 * hop), b(a.size()), c(a.size());
        double p = start, q = start, r = start;
        original->reset(p); covered->reset(q); narrow->reset(r);
        original->render(full, p, ratio, ratio, a.data(), hop);
        covered->render(sufficient, q, ratio, ratio, b.data(), hop);
        narrow->render(insufficient, r, ratio, ratio, c.data(), hop);
        CHECK(a == b);
        // First hop alone can match even with missing overlap history.
        CHECK(a == c);
        original->render(full, p, ratio, ratio, a.data(), hop);
        covered->render(sufficient, q, ratio, ratio, b.data(), hop);
        narrow->render(insufficient, r, ratio, ratio, c.data(), hop);
        CHECK(a == b);
        CHECK(a != c);
        CHECK(p == q && q == r);

        // Seek/reset discards queued/overlap state: compare with fresh stream.
        p = q = 80000;
        original->reset(p);
        auto fresh = WsolaStretcher{}.createStream(48000);
        fresh->reset(q);
        original->render(full, p, ratio, ratio, a.data(), hop);
        fresh->render(full, q, ratio, ratio, b.data(), hop);
        CHECK(a == b);
        p = q = static_cast<double>(full.frameCount() - 32);
        original->reset(p); fresh->reset(q);
        original->render(full, p, ratio, ratio, a.data(), hop);
        fresh->render(mask(full, full.frameCount() - 32, full.frameCount()), q,
                      ratio, ratio, b.data(), hop);
        CHECK(a == b);
        original->render(full, p, ratio, ratio, a.data(), hop);
        CHECK(std::all_of(a.begin(), a.end(), [](float v) { return v == 0; }));
        std::printf("WSOLA ratio %.2f: seek coverage [%zu,%zu), hop %zu\n",
                    ratio, start, end, hop);
    }
}

TEST_CASE(mix.dsp_window_wsola_stereo_reference_scan) {
    auto full = signal(2);
    for (std::size_t i = 0; i < full.frameCount(); ++i)
        full.samples[i * 2 + 1] = -full.samples[i * 2];
    // A distant seek must still know the first second's stereo polarity.
    // Preserve the complete local seek range but remove the prefix scan.
    constexpr std::size_t start = 60000;
    constexpr std::size_t end = start + 4000;
    auto localOnly = mask(full, start, end);
    auto withReference = localOnly;
    std::copy_n(full.samples.begin(), 48000 * 2, withReference.samples.begin());
    auto a = WsolaStretcher{}.createStream(48000);
    auto b = WsolaStretcher{}.createStream(48000);
    auto c = WsolaStretcher{}.createStream(48000);
    double p = start, q = start, r = start;
    a->reset(p); b->reset(q); c->reset(r);
    const auto hop = static_cast<std::size_t>(a->latencyFrames());
    std::vector<float> expected(4 * hop), covered(expected.size()), missing(expected.size());
    a->render(full, p, 1.5, 1.5, expected.data(), 2 * hop);
    b->render(withReference, q, 1.5, 1.5, covered.data(), 2 * hop);
    c->render(localOnly, r, 1.5, 1.5, missing.data(), 2 * hop);
    CHECK(expected == covered);
    CHECK(expected != missing);
    CHECK(p == q && q == r);
}

TEST_CASE(mix.dsp_window_wsola_queued_ramp) {
    auto full = signal();
    // The bound here is deliberately conservative for this finite trace;
    // the public API does not expose ringCount or the chosen search offset.
    auto sufficient = mask(full, 9000, 16000);
    auto insufficient = mask(full, 10000, 10128);
    auto a = WsolaStretcher{}.createStream(48000);
    auto b = WsolaStretcher{}.createStream(48000);
    auto c = WsolaStretcher{}.createStream(48000);
    double p = 10000, q = p, r = p;
    a->reset(p); b->reset(q); c->reset(r);
    std::array<float, 256> expected{}, covered{}, missing{};
    bool changed = false;
    for (unsigned block = 0; block < 16; ++block) {
        const double lo = 0.75 + block * 0.04;
        const double hi = lo + 0.04;
        a->render(full, p, lo, hi, expected.data(), 128);
        b->render(sufficient, q, lo, hi, covered.data(), 128);
        c->render(insufficient, r, lo, hi, missing.data(), 128);
        CHECK(expected == covered);
        changed |= expected != missing;
        CHECK(p == q && q == r);
    }
    CHECK(changed);
}
