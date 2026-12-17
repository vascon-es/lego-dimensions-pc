#pragma once
// 4.5.4: save da campanha do dono da sala (multiplayer online). O dono exporta o slot que esta usando; o convidado
// monta uma COPIA numa pasta de sessao (assets/savedata_mp_session/<sala>) e, dali em diante, todo save do jogo vai
// para la. O assets/savedata0 do convidado so e' lido (para montar a copia) e nunca escrito.
#include <string>

namespace hle::savedata_mp {

// Dono: GAME01, V2GAME01 e sce_sys/param.bin do slot em uso (o ultimo montado; sem nenhum, o primeiro que existir).
bool ExportActiveSlot(std::string* blob, std::string* error);
// Convidado: monta a pasta de sessao com o save do dono. Fica valendo ate o jogo fechar (sair da sala nao volta para
// o savedata0 no meio da partida: o progresso do dono na memoria iria parar no save pessoal).
bool UseHostSave(const std::string& room, const std::string& blob, std::string* error);
bool SessionActive();
// Enquanto o convidado espera o save do dono, a busca de saves da tela inicial espera (no maximo 20 s).
void SetDownloadPending(bool pending);
// Conta os saves terminados (desmontagem de um save aberto para escrita): o dono reenvia quando muda.
unsigned SaveWrites();

} // namespace hle::savedata_mp
