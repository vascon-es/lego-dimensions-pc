#include "common/simd.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <immintrin.h>
#include <intrin.h>

#if defined(__clang__) || defined(__GNUC__)
#define LD_AVX512 __attribute__((target("avx512f,avx512bw,avx512dq,avx512vl")))
#else
#define LD_AVX512 // MSVC: os intrinsecos nao precisam de marcacao
#endif

namespace simd {
namespace {

#if defined(__clang__) || defined(__GNUC__)
__attribute__((target("xsave")))
#endif
u64 EnabledRegisterState() {
    return _xgetbv(0);
}

bool DetectAvx512() {
    int r[4];
    __cpuid(r, 0);
    if (r[0] < 7) return false;
    __cpuid(r, 1);
    if (!(r[2] & (1 << 27))) return false; // OSXSAVE
    if ((EnabledRegisterState() & 0xE6) != 0xE6) return false; // XMM, YMM, mascaras e ZMM salvos pelo sistema
    __cpuidex(r, 7, 0);
    const u32 need = (1u << 16) | (1u << 17) | (1u << 30) | (1u << 31); // F, DQ, BW, VL
    return (static_cast<u32>(r[1]) & need) == need;
}

const bool g_supported = DetectAvx512();
std::atomic<bool> g_active{g_supported};

// ---- hash ----
// 32 faixas de 64 bits (linhas de 256 bytes), juntadas no fim. As duas versoes dao o MESMO valor: o resultado pode ir para
// um arquivo e ser conferido em outra CPU.
constexpr u64 kHashMul = 0x9E3779B97F4A7C15ull;
constexpr u32 kLanes = 32;
constexpr u64 kStripe = kLanes * 8;

inline u64 HashStep(u64 lane, u64 word) {
    lane = (lane ^ word) * kHashMul;
    return lane ^ (lane >> 32);
}

void StripesCommon(u64* lane, const u8* p, u64 stripes) {
    // quatro faixas por vez, ate o fim: cabem nos registradores (a CPU faz as 4 multiplicacoes em paralelo)
    for (; stripes; --stripes, p += kStripe) {
        for (u32 k = 0; k < kLanes; k += 4) {
            u64 words[4];
            std::memcpy(words, p + k * 8, 32);
            lane[k] = HashStep(lane[k], words[0]);
            lane[k + 1] = HashStep(lane[k + 1], words[1]);
            lane[k + 2] = HashStep(lane[k + 2], words[2]);
            lane[k + 3] = HashStep(lane[k + 3], words[3]);
        }
    }
}

LD_AVX512 void StripesAvx512(u64* lane, const u8* p, u64 stripes) {
    const __m512i mul = _mm512_set1_epi64(static_cast<long long>(kHashMul));
    __m512i a = _mm512_loadu_si512(lane), b = _mm512_loadu_si512(lane + 8), c = _mm512_loadu_si512(lane + 16), d = _mm512_loadu_si512(lane + 24);
    const auto step = [mul](__m512i v, const u8* at) LD_AVX512 {
        v = _mm512_mullo_epi64(_mm512_xor_si512(v, _mm512_loadu_si512(at)), mul);
        return _mm512_xor_si512(v, _mm512_srli_epi64(v, 32));
    };
    for (; stripes; --stripes, p += kStripe) {
        a = step(a, p);
        b = step(b, p + 64);
        c = step(c, p + 128);
        d = step(d, p + 192);
    }
    _mm512_storeu_si512(lane, a);
    _mm512_storeu_si512(lane + 8, b);
    _mm512_storeu_si512(lane + 16, c);
    _mm512_storeu_si512(lane + 24, d);
}

// ---- indices ----
template <class T>
void RangeCommon(const T* indices, u32 count, u32* min_index, u32* max_index) {
    u32 lo = ~0u, hi = 0;
    for (u32 i = 0; i < count; ++i) {
        hi = std::max<u32>(hi, indices[i]);
        lo = std::min<u32>(lo, indices[i]);
    }
    *min_index = lo;
    *max_index = hi;
}

LD_AVX512 void Range16Avx512(const u16* indices, u32 count, u32* min_index, u32* max_index) {
    __m512i lo = _mm512_set1_epi16(-1), hi = _mm512_setzero_si512();
    __m512i lo2 = lo, hi2 = hi;
    u32 i = 0;
    for (; count - i >= 64; i += 64) {
        const __m512i a = _mm512_loadu_si512(indices + i), b = _mm512_loadu_si512(indices + i + 32);
        lo = _mm512_min_epu16(lo, a);
        hi = _mm512_max_epu16(hi, a);
        lo2 = _mm512_min_epu16(lo2, b);
        hi2 = _mm512_max_epu16(hi2, b);
    }
    while (i < count) { // o resto por mascara: nao le alem do fim
        const u32 left = std::min(count - i, 32u);
        const __mmask32 mask = left == 32 ? ~0u : (1u << left) - 1;
        const __m512i a = _mm512_maskz_loadu_epi16(mask, indices + i);
        lo = _mm512_mask_min_epu16(lo, mask, lo, a);
        hi = _mm512_max_epu16(hi, a);
        i += left;
    }
    lo = _mm512_min_epu16(lo, lo2);
    hi = _mm512_max_epu16(hi, hi2);
    const __m512i low16 = _mm512_set1_epi32(0xFFFF);
    *min_index = std::min(_mm512_reduce_min_epu32(_mm512_and_si512(lo, low16)), _mm512_reduce_min_epu32(_mm512_srli_epi32(lo, 16)));
    *max_index = std::max(_mm512_reduce_max_epu32(_mm512_and_si512(hi, low16)), _mm512_reduce_max_epu32(_mm512_srli_epi32(hi, 16)));
}

LD_AVX512 void Range32Avx512(const u32* indices, u32 count, u32* min_index, u32* max_index) {
    __m512i lo = _mm512_set1_epi32(-1), hi = _mm512_setzero_si512();
    for (u32 i = 0; i < count;) {
        const u32 left = std::min(count - i, 16u);
        const __mmask16 mask = static_cast<__mmask16>((1u << left) - 1);
        const __m512i a = _mm512_maskz_loadu_epi32(mask, indices + i);
        lo = _mm512_mask_min_epu32(lo, mask, lo, a);
        hi = _mm512_max_epu32(hi, a);
        i += left;
    }
    *min_index = _mm512_reduce_min_epu32(lo);
    *max_index = _mm512_reduce_max_epu32(hi);
}

} // namespace

bool Avx512Supported() {
    return g_supported;
}

void SetAvx512Enabled(bool enabled) {
    g_active = enabled && g_supported;
}

bool Avx512Active() {
    return g_active;
}

u64 HashBuffer(const u8* data, u64 bytes) {
    u64 hash = 0xC2B2AE3D27D4EB4Full ^ bytes;
    const u64 stripes = bytes / kStripe;
    if (stripes) {
        u64 lane[kLanes];
        for (u32 k = 0; k < kLanes; ++k) {
            lane[k] = (k + 1) * kHashMul; // sementes diferentes
        }
        (g_active ? StripesAvx512 : StripesCommon)(lane, data, stripes);
        for (const u64 value : lane) {
            hash = HashStep(hash, value);
        }
    }
    u64 i = stripes * kStripe;
    for (; i + 8 <= bytes; i += 8) {
        u64 word;
        std::memcpy(&word, data + i, 8);
        hash = HashStep(hash, word);
    }
    for (; i < bytes; ++i) {
        hash = (hash ^ data[i]) * 0x100000001B3ull;
    }
    return hash;
}

void IndexRange16(const u16* indices, u32 count, u32* min_index, u32* max_index) {
    (g_active && count ? Range16Avx512 : RangeCommon<u16>)(indices, count, min_index, max_index);
}

void IndexRange32(const u32* indices, u32 count, u32* min_index, u32* max_index) {
    (g_active ? Range32Avx512 : RangeCommon<u32>)(indices, count, min_index, max_index);
}

} // namespace simd
