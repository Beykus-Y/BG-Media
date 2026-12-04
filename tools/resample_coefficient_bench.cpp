#include "../src/mix/ResampleCoefficientCache.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <numeric>
#include <utility>
#include <vector>

namespace {
using namespace bgmedia::mix::detail;
using Clock = std::chrono::steady_clock;
constexpr int kSamples = 40;
constexpr int kCacheHitBatch = 100000;

#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
TableView cacheLookup(ResampleCoefficientCache& cache, std::uint32_t sourceRate,
                      std::uint32_t targetRate, std::vector<float>& storage) {
    return cache.table(sourceRate, targetRate, {}, storage);
}

double percentile(std::vector<double> values, double fraction) {
    std::sort(values.begin(), values.end());
    const auto index = static_cast<std::size_t>(
        std::ceil(fraction * static_cast<double>(values.size()))) - 1;
    return values[index];
}

void measure(std::uint32_t sourceRate, std::uint32_t targetRate) {
    const double ratio = static_cast<double>(targetRate) / sourceRate;
    const double cutoff = std::min(1.0, ratio) * 0.97;
    const std::size_t width = tableWidth(cutoff);
    const std::size_t count = static_cast<std::size_t>(kResamplePhases + 1) * width;
    auto cache = std::make_unique<ResampleCoefficientCache>();
    std::vector<float> unusedDirectStorage;
    (void)cache->table(sourceRate, targetRate, {}, unusedDirectStorage); // warm once

    std::vector<double> directMicros;
    std::vector<double> hitNanoseconds;
    directMicros.reserve(kSamples);
    hitNanoseconds.reserve(kSamples);
    std::uintptr_t addressChecksum = 0;
    double coefficientChecksum = 0.0;
    for (int sample = 0; sample < kSamples; ++sample) {
        const auto begin = Clock::now();
        std::vector<float> direct(count);
        generateTable(direct, width, cutoff, {});
        const auto end = Clock::now();
        directMicros.push_back(std::chrono::duration<double, std::micro>(end - begin).count());
        coefficientChecksum += direct[static_cast<std::size_t>(sample) % direct.size()];

        const auto hitBegin = Clock::now();
        const float* lastAddress = nullptr;
        for (int repetition = 0; repetition < kCacheHitBatch; ++repetition) {
            const auto table = cacheLookup(*cache, sourceRate, targetRate, unusedDirectStorage);
            lastAddress = table.values.data();
        }
        const auto hitEnd = Clock::now();
        addressChecksum += reinterpret_cast<std::uintptr_t>(lastAddress);
        hitNanoseconds.push_back(
            std::chrono::duration<double, std::nano>(hitEnd - hitBegin).count() /
            kCacheHitBatch);
    }

    std::printf("%u->%u: floats=%zu; direct build+alloc p50/p95=%.3f/%.3f us; "
                "warm cache lookup p50/p95=%.2f/%.2f ns; checksums=%g/%zu\n",
        sourceRate, targetRate, count,
        percentile(directMicros, 0.50), percentile(directMicros, 0.95),
        percentile(hitNanoseconds, 0.50), percentile(hitNanoseconds, 0.95),
        coefficientChecksum, static_cast<std::size_t>(addressChecksum));
}
} // namespace

int main() {
    measure(44100, 48000);
    measure(48000, 44100);
}
