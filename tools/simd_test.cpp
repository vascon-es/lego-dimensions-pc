// Confere as versoes AVX-512 de src/common/simd.cpp contra as comuns (bordas, restos, leituras no fim de uma pagina) e,
// com --bench, mede as duas. Numa CPU sem AVX-512 so as comuns sao conferidas.
#include "common/simd.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>
#include <windows.h>

namespace {
int g_failures = 0;
void Check(bool ok, const char* what, u64 a = 0, u64 b = 0) {
    if (!ok && ++g_failures <= 20) std::printf("FAIL %s (%llu, %llu)\n", what, a, b);
}

// Buffer que termina exatamente numa pagina proibida: uma leitura / escrita alem do fim derruba o teste
struct Guarded {
    u8* base;
    size_t pages;
    explicit Guarded(size_t bytes) : pages((bytes + 4095) / 4096 * 4096) {
        base = static_cast<u8*>(VirtualAlloc(nullptr, pages + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        DWORD old;
        VirtualProtect(base + pages, 4096, PAGE_NOACCESS, &old);
    }
    ~Guarded() { VirtualFree(base, 0, MEM_RELEASE); }
    u8* End(size_t bytes) { return base + pages - bytes; }
};

template <class F>
double NsPerCall(F&& f) {
    double best = 1e18;
    u64 calls = 1;
    for (int round = 0; round < 12; ++round) {
        const auto start = std::chrono::steady_clock::now();
        for (u64 i = 0; i < calls; ++i) f();
        const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
        if (ns < 5e6) {
            calls *= 4;
            --round;
            continue;
        }
        best = std::min(best, ns / static_cast<double>(calls));
    }
    return best;
}

template <class F>
void Bench(const char* name, u64 bytes, F&& f) {
    simd::SetAvx512Enabled(false);
    const double common = NsPerCall(f);
    simd::SetAvx512Enabled(true);
    const double fast = NsPerCall(f);
    std::printf("%-34s common %8.2f GB/s   AVX-512 %8.2f GB/s   %5.2fx\n", name, bytes / common, bytes / fast, common / fast);
}
} // namespace

int main(int argc, char** argv) {
    std::printf("AVX-512: %s\n", simd::Avx512Supported() ? "supported" : "not supported");
    std::mt19937_64 rng(1234);
    for (const bool on : {false, true}) {
        simd::SetAvx512Enabled(on);
        Guarded data(8192);
        for (u32 count = 0; count <= 400; ++count) {
            u16* a = reinterpret_cast<u16*>(data.End(count * 2));
            u32 lo, hi, want_lo = ~0u, want_hi = 0;
            for (u32 i = 0; i < count; ++i) {
                a[i] = static_cast<u16>(rng());
                want_lo = std::min<u32>(want_lo, a[i]);
                want_hi = std::max<u32>(want_hi, a[i]);
            }
            simd::IndexRange16(a, count, &lo, &hi);
            Check(lo == want_lo && hi == want_hi, "index range 16", count, on);
            u32* b = reinterpret_cast<u32*>(data.End(count * 4));
            want_lo = ~0u, want_hi = 0;
            for (u32 i = 0; i < count; ++i) {
                b[i] = static_cast<u32>(rng());
                want_lo = std::min(want_lo, b[i]);
                want_hi = std::max(want_hi, b[i]);
            }
            simd::IndexRange32(b, count, &lo, &hi);
            Check(lo == want_lo && hi == want_hi, "index range 32", count, on);
        }
        // hash: o mesmo valor nas duas versoes (vai para o arquivo do cache de pipelines)
        for (u32 bytes = 0; bytes <= 2100; ++bytes) {
            u8* p = data.End(bytes);
            for (u32 i = 0; i < bytes; ++i) p[i] = static_cast<u8>(i * 131 + bytes);
            const u64 hash = simd::HashBuffer(p, bytes);
            simd::SetAvx512Enabled(!on);
            Check(simd::HashBuffer(p, bytes) == hash, "hash common = AVX-512", bytes, on);
            simd::SetAvx512Enabled(on);
        }
        // hash: igual para o mesmo conteudo em outro endereco; diferente com qualquer bit trocado
        for (const u32 bytes : {1u, 31u, 255u, 256u, 257u, 511u, 1000u, 4096u, 5003u}) {
            Guarded g(bytes);
            u8* p = g.End(bytes);
            for (u32 i = 0; i < bytes; ++i) p[i] = static_cast<u8>(rng());
            const u64 hash = simd::HashBuffer(p, bytes);
            std::vector<u8> copy(bytes + 3);
            std::memcpy(copy.data() + 3, p, bytes);
            Check(simd::HashBuffer(copy.data() + 3, bytes) == hash, "hash repeat", bytes, on);
            for (u32 bit = 0; bit < bytes * 8; ++bit) {
                p[bit / 8] ^= 1 << (bit & 7);
                Check(simd::HashBuffer(p, bytes) != hash, "hash bit", bytes, bit);
                p[bit / 8] ^= 1 << (bit & 7);
            }
        }
    }
    std::printf("%s\n", g_failures ? "FAILED" : "all checks passed");
    if (argc > 1 && !std::strcmp(argv[1], "--bench") && simd::Avx512Supported()) {
        std::vector<u8> src(64u << 20);
        for (auto& b : src) b = static_cast<u8>(rng());
        volatile u64 sink = 0;
        for (const u32 bytes : {1024u, 16384u, 262144u, 4194304u, 67108864u}) {
            char name[64];
            std::snprintf(name, sizeof(name), "hash, %u KB", bytes / 1024);
            Bench(name, bytes, [&] { sink = sink + simd::HashBuffer(src.data(), bytes); });
        }
        for (const u32 count : {96u, 1500u, 30000u}) {
            char name[64];
            u32 lo, hi;
            std::snprintf(name, sizeof(name), "index range, %u x 16 bits", count);
            Bench(name, count * 2, [&] { simd::IndexRange16(reinterpret_cast<u16*>(src.data()), count, &lo, &hi); sink = sink + lo + hi; });
            std::snprintf(name, sizeof(name), "index range, %u x 32 bits", count);
            Bench(name, count * 4, [&] { simd::IndexRange32(reinterpret_cast<u32*>(src.data()), count, &lo, &hi); sink = sink + lo + hi; });
        }
    }
    return g_failures ? 1 : 0;
}
