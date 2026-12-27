// dw8port: Vulkan::IndexRange::Fast16 against the plain loop (UC_FAST_INDEX_SCAN).
// clang++ -O2 -std=c++20 -I gpu/shadps4 tests/test_index_range.cpp -o index-range-test
#include <chrono>
#include <cstdio>
#include <random>
#include <vector>

#include "video_core/renderer_vulkan/vk_index_range.h"

using namespace Vulkan::IndexRange;

int main() {
    std::mt19937 rng{12345};
    unsigned long long checked = 0;
    for (int round = 0; round < 200000; ++round) {
        const std::uint32_t count = round < 2000 ? round % 70 : rng() % 5000;
        std::vector<std::uint16_t> v(count + 1);
        const int mode = rng() % 6; // value ranges and how many restart values
        for (auto& x : v) {
            const std::uint32_t r = rng();
            x = mode == 0   ? std::uint16_t(r)
                : mode == 1 ? std::uint16_t(r % 300)
                : mode == 2 ? std::uint16_t(0xFFFF - r % 3)
                : mode == 3 ? std::uint16_t((r & 3) ? 0xFFFF : r >> 8)
                : mode == 4 ? std::uint16_t(0xFFFF)
                            : std::uint16_t(30000 + r % 30000);
        }
        // Unaligned starts too.
        const std::uint16_t* p = v.data() + (round & 1);
        const std::uint32_t n = count ? count - (round & 1) * (count > 0) : 0;
        const MinMax a = Scalar16(p, n), b = Fast16(p, n);
        if (a.lo != b.lo || a.hi != b.hi) {
            std::printf("MISMATCH round %d count %u: scalar %u..%u fast %u..%u\n", round, n, a.lo,
                        a.hi, b.lo, b.hi);
            return 1;
        }
        ++checked;
    }
    std::vector<std::uint16_t> big(1 << 20);
    for (size_t i = 0; i < big.size(); ++i) {
        big[i] = std::uint16_t((i * 7919) % 60000);
    }
    for (const std::uint32_t count : {60u, 300u, 1500u, 6000u}) {
        const int reps = 40000000 / count;
        unsigned long long acc = 0;
        auto t0 = std::chrono::steady_clock::now();
        for (int r = 0; r < reps; ++r) {
            acc += Scalar16(big.data() + (r * 37) % 1000, count).hi;
        }
        auto t1 = std::chrono::steady_clock::now();
        for (int r = 0; r < reps; ++r) {
            acc += Fast16(big.data() + (r * 37) % 1000, count).hi;
        }
        auto t2 = std::chrono::steady_clock::now();
        std::printf("%5u indices: plain %7.1f ns, fast %6.1f ns (%llu)\n", count,
                    std::chrono::duration<double, std::nano>(t1 - t0).count() / reps,
                    std::chrono::duration<double, std::nano>(t2 - t1).count() / reps, acc);
    }
    std::printf("index range: %llu lists identical\n", checked);
    return 0;
}
