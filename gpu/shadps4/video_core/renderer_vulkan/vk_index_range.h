// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port (UC_FAST_INDEX_SCAN): the lowest and highest index of a 16-bit
// index list, primitive restart (0xFFFF) left out, 8 indices at a time (SSE2, part of x86-64).
// Rasterizer::DrawVertexRange's plain loop took ~0.76 ns per index: 1.1 us for a 1,500-index
// draw, on every draw with a large vertex stream. Same result as that loop for every input
// (tests/test_index_range.cpp).
#pragma once

#include <cstdint>
#include <emmintrin.h>

namespace Vulkan::IndexRange {

struct MinMax {
    std::uint32_t lo = ~0u; ///< ~0 when the list holds no index (lo > hi)
    std::uint32_t hi = 0;
};

/// The reference: the loop of Rasterizer::DrawVertexRange.
inline MinMax Scalar16(const std::uint16_t* p, std::uint32_t count) {
    MinMax r;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (p[i] == 0xFFFF) {
            continue; // primitive restart
        }
        r.lo = r.lo < p[i] ? r.lo : p[i];
        r.hi = r.hi > p[i] ? r.hi : p[i];
    }
    return r;
}

inline MinMax Fast16(const std::uint16_t* p, std::uint32_t count) {
    std::uint32_t i = 0;
    // Unsigned 16-bit min/max without SSE4.1: min(a, b) = a - sat(a - b), max = b + sat(a - b).
    // The minimum is taken over the raw values (0xFFFF only wins when nothing else is there);
    // for the maximum the restart values count as 0.
    __m128i lo = _mm_set1_epi16(-1), hi = _mm_setzero_si128();
    const __m128i restart = _mm_set1_epi16(-1);
    for (; i + 8 <= count; i += 8) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        lo = _mm_sub_epi16(lo, _mm_subs_epu16(lo, v));
        const __m128i real = _mm_andnot_si128(_mm_cmpeq_epi16(v, restart), v);
        hi = _mm_add_epi16(hi, _mm_subs_epu16(real, hi));
    }
    alignas(16) std::uint16_t lows[8], highs[8];
    _mm_store_si128(reinterpret_cast<__m128i*>(lows), lo);
    _mm_store_si128(reinterpret_cast<__m128i*>(highs), hi);
    std::uint32_t low = 0xFFFF, high = 0;
    for (int k = 0; k < 8; ++k) {
        low = low < lows[k] ? low : lows[k];
        high = high > highs[k] ? high : highs[k];
    }
    for (; i < count; ++i) {
        if (p[i] == 0xFFFF) {
            continue;
        }
        low = low < p[i] ? low : p[i];
        high = high > p[i] ? high : p[i];
    }
    MinMax r;
    if (low != 0xFFFF) {
        r.lo = low;
    }
    r.hi = high;
    return r;
}

} // namespace Vulkan::IndexRange
