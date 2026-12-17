#pragma once
// Lacos pesados do port (hash da geometria e do cache de pipelines, menor / maior indice) com uma versao comum
// (qualquer CPU x64) e uma AVX-512, escolhida em tempo de execucao. O executavel continua a rodar em
// CPUs sem AVX-512: so as funcoes de simd.cpp marcadas com target("avx512...") usam essas instrucoes.
#include "common/types.h"

namespace simd {

// A CPU tem AVX-512 F + BW + DQ + VL e o Windows salva os registradores ZMM?
bool Avx512Supported();
// Liga / desliga o AVX-512 (launcher.ini avx512, --avx512 / --no-avx512). Padrao: ligado se a CPU tiver.
// As duas versoes dao os mesmos resultados. (O destile de texturas e as copias para a GPU foram medidos e ficaram iguais:
// o limite deles e a memoria, entao nao tem versao AVX-512.)
void SetAvx512Enabled(bool enabled);
bool Avx512Active();

// Hash de um buffer inteiro; o mesmo valor em qualquer CPU (vai no cabecalho do cache de pipelines).
u64 HashBuffer(const u8* data, u64 bytes);
// Menor e maior indice (count = 0: min = ~0, max = 0).
void IndexRange16(const u16* indices, u32 count, u32* min_index, u32* max_index);
void IndexRange32(const u32* indices, u32 count, u32* min_index, u32* max_index);
} // namespace simd
