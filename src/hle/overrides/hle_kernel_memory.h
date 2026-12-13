#pragma once
#include "common/types.h"

namespace hle::memory {

// O mapeamento do jogo (memoria direta) que contem `address`, sempre com leitura e escrita. Consulta a tabela do proprio
// port, sem chamar o Windows. false = fora dela, ou mapeamento com pedacos ja desfeitos: usar VirtualQuery.
bool FindGuestMapping(u64 address, u64* begin, u64* end);

} // namespace hle::memory
