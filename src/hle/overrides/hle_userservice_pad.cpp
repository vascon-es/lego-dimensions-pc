// libSceUserService, libSceSystemService e libSceAppContent. O usuario 1 fica sempre logado; os usuarios 2 a 4
// (Fase 61, co-op local) entram quando ha um controle na vaga deles e saem quando ele e desconectado.
// O controle fica em hle_pad.cpp.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "hle/overrides/hle_filesystem.h"
#include "hle/overrides/hle_override.h"
#include "runtime/lang.h"

namespace hle {
bool PadControllerPresent(int slot); // hle_pad.cpp (Fase 61)
}

namespace {

using namespace hle;

constexpr int kUserId = 1;
constexpr int kUserIdInvalid = -1;
constexpr int kMaxUsers = 4; // Fase 61: um por controle (vagas do hle_pad_sdl)
constexpr char kUserName[] = "Player1";

constexpr int kUserServiceErrorInvalidArgument = static_cast<int>(0x80960005);
constexpr int kUserServiceErrorNoEvent = static_cast<int>(0x80960007);
constexpr int kUserServiceErrorBufferTooShort = static_cast<int>(0x8096000A);
constexpr int kSystemServiceErrorParameter = static_cast<int>(0x80A10003);
constexpr int kSystemServiceErrorNoEvent = static_cast<int>(0x80A10004);
constexpr int kAppContentErrorParameter = static_cast<int>(0x80D90002);
constexpr int kAppContentErrorNotFound = static_cast<int>(0x80D90005);
constexpr int kAppContentErrorNoEntitlement = static_cast<int>(0x80D90007); // DRM_NO_ENTITLEMENT
constexpr u32 kSystemServiceEventEntitlementUpdate = 0x10000003;

// ============================== UserService =================================
struct UserServiceEvent {
    int event_type; // 0 = login, 1 = logout
    int user_id;
};

struct LoginUserIdList {
    int user_id[4];
};

std::atomic<bool> g_login_event_pending{true};
std::atomic<u32> g_logged_users{1}; // Fase 61: bit por usuario logado (bit 0 = usuario 1, sempre)

bool UserLoggedIn(int user_id) {
    return user_id >= kUserId && user_id < kUserId + kMaxUsers && ((g_logged_users.load() >> (user_id - kUserId)) & 1);
}

HLE_IMPL(int, sceUserServiceInitialize, const void* params) {
    HLE_TRACE("%p", params);
    return err::OK;
}
HLE_OVERRIDE(sceUserServiceInitialize);

HLE_IMPL(int, sceUserServiceTerminate) {
    HLE_TRACE("");
    return err::OK;
}
HLE_OVERRIDE(sceUserServiceTerminate);

HLE_IMPL(int, sceUserServiceGetInitialUser, int* user_id) {
    HLE_TRACE("-> %d", kUserId);
    if (!user_id) {
        return kUserServiceErrorInvalidArgument;
    }
    *user_id = kUserId;
    return err::OK;
}
HLE_OVERRIDE(sceUserServiceGetInitialUser);

HLE_IMPL(int, sceUserServiceGetLoginUserIdList, LoginUserIdList* list) {
    HLE_QUIET("%p", static_cast<void*>(list));
    if (!list) {
        return kUserServiceErrorInvalidArgument;
    }
    int count = 0;
    for (int user = kUserId; user < kUserId + kMaxUsers; ++user) { // Fase 61
        if (UserLoggedIn(user)) {
            list->user_id[count++] = user;
        }
    }
    while (count < 4) {
        list->user_id[count++] = kUserIdInvalid;
    }
    return err::OK;
}
HLE_OVERRIDE(sceUserServiceGetLoginUserIdList);

std::string g_player_names[kMaxUsers]; // Fase 65: apelidos escolhidos no launcher (vazio = PlayerN)

HLE_IMPL(int, sceUserServiceGetUserName, int user_id, char* name, u64 size) {
    if (!name || user_id < kUserId || user_id >= kUserId + kMaxUsers) {
        return kUserServiceErrorInvalidArgument;
    }
    std::string text = g_player_names[user_id - kUserId];
    if (text.empty()) {
        text = kUserName;
        text.back() = static_cast<char>('0' + (user_id - kUserId + 1)); // Fase 61: Player1..Player4
    }
    HLE_TRACE("user=%d -> \"%s\"", user_id, text.c_str());
    if (size < text.size() + 1) {
        return kUserServiceErrorBufferTooShort;
    }
    std::memcpy(name, text.c_str(), text.size() + 1);
    return err::OK;
}
HLE_OVERRIDE(sceUserServiceGetUserName);

HLE_IMPL(int, sceUserServiceGetUserColor, int user_id, int* color) {
    HLE_TRACE("user=%d -> color %d", user_id, user_id - kUserId);
    if (!color || user_id < kUserId || user_id >= kUserId + kMaxUsers) {
        return kUserServiceErrorInvalidArgument;
    }
    *color = user_id - kUserId; // azul, vermelho, verde, rosa (como no PS4)
    return err::OK;
}
HLE_OVERRIDE(sceUserServiceGetUserColor);

// O login do usuario 1 logo apos o boot; depois (Fase 61), um evento por vez quando um controle aparece ou some na
// vaga dos jogadores 2 a 4 (o jogo chama isto todo quadro e abre o controle do usuario no login).
HLE_IMPL(int, sceUserServiceGetEvent, UserServiceEvent* event) {
    if (!event) {
        return kUserServiceErrorInvalidArgument;
    }
    if (g_login_event_pending.exchange(false)) {
        event->event_type = 0;
        event->user_id = kUserId;
        HLE_TRACE("-> LOGIN for user %d", kUserId);
        return err::OK;
    }
    for (int slot = 1; slot < kMaxUsers; ++slot) {
        const int user = kUserId + slot;
        const bool present = PadControllerPresent(slot);
        if (present != UserLoggedIn(user)) {
            if (present) {
                g_logged_users.fetch_or(1u << slot);
            } else {
                g_logged_users.fetch_and(~(1u << slot));
            }
            event->event_type = present ? 0 : 1; // 0 = login, 1 = logout
            event->user_id = user;
            HLE_TRACE("-> %s for user %d (controller %s)", present ? "LOGIN" : "LOGOUT", user, present ? "conectado" : "desconectado");
            return err::OK;
        }
    }
    HLE_QUIET("-> no event");
    return kUserServiceErrorNoEvent;
}
HLE_OVERRIDE(sceUserServiceGetEvent);

// ============================== SystemService ===============================
struct SystemServiceStatus {
    s32 event_num;
    bool is_system_ui_overlaid;
    bool is_in_background_execution;
    bool is_cpu_mode7_cpu_normal;
    bool is_game_live_streaming_on_air;
    bool is_out_of_vr_play_area;
    u8 reserved[125];
};

struct DisplaySafeAreaInfo {
    float ratio;
    u8 reserved[128];
};

HLE_IMPL(int, sceSystemServiceParamGetInt, int param_id, int* value) {
    if (!value) {
        return kSystemServiceErrorParameter;
    }
    switch (param_id) {
    case 1: *value = lang::Ps4SystemLanguage(); break; // Fase 60: idioma do Windows (17 = portugues do Brasil, 1 = ingles)
    case 2: *value = 1; break;    // formato de data DD/MM/AAAA
    case 3: *value = 1; break;    // relogio de 24 horas
    case 4: *value = -180; break; // fuso em minutos (UTC-3)
    case 5: *value = 0; break;    // sem horario de verao
    case 7: *value = 0; break;    // controle parental desligado
    case 1000: *value = 1; break; // confirmar com X
    default:
        HLE_TRACE("id=%d -> unknown parameter", param_id);
        return kSystemServiceErrorParameter;
    }
    HLE_TRACE("id=%d -> %d", param_id, *value);
    return err::OK;
}
HLE_OVERRIDE(sceSystemServiceParamGetInt);

HLE_IMPL(int, sceSystemServiceGetDisplaySafeAreaInfo, DisplaySafeAreaInfo* info) {
    HLE_TRACE("-> 1.0");
    if (!info) {
        return kSystemServiceErrorParameter;
    }
    std::memset(info, 0, sizeof(*info));
    info->ratio = 1.0f;
    return err::OK;
}
HLE_OVERRIDE(sceSystemServiceGetDisplaySafeAreaInfo);

HLE_IMPL(int, sceSystemServiceHideSplashScreen) {
    HLE_TRACE("");
    return err::OK;
}
HLE_OVERRIDE(sceSystemServiceHideSplashScreen);

HLE_IMPL(int, sceSystemServiceGetStatus, SystemServiceStatus* status) {
    HLE_QUIET("%p", static_cast<void*>(status));
    if (!status) {
        return kSystemServiceErrorParameter;
    }
    // So os campos documentados: o tamanho real da area reservada nao e conhecido.
    status->event_num = 0;
    status->is_system_ui_overlaid = false;
    status->is_in_background_execution = false;
    status->is_cpu_mode7_cpu_normal = true;
    status->is_game_live_streaming_on_air = false;
    status->is_out_of_vr_play_area = false;
    return err::OK;
}
HLE_OVERRIDE(sceSystemServiceGetStatus);

// Fase 46: com DLC instalado, um evento ENTITLEMENT_UPDATE depois do sceAppContentInitialize
// (o shadPS4 faz o mesmo); fora isso, fila vazia.
std::atomic<bool> g_entitlement_event_pending{false};

HLE_IMPL(int, sceSystemServiceReceiveEvent, void* event) {
    HLE_QUIET("%p", event);
    if (!event) {
        return kSystemServiceErrorParameter;
    }
    if (g_entitlement_event_pending.exchange(false)) {
        std::memset(event, 0, 4 + 8192); // tipo + uniao de 8192 bytes
        u32* words = static_cast<u32*>(event);
        words[0] = kSystemServiceEventEntitlementUpdate;
        words[1] = kUserId; // userId
        words[2] = 0;       // np_service_label
        HLE_TRACE("-> ENTITLEMENT_UPDATE (DLC installed)");
        return err::OK;
    }
    return kSystemServiceErrorNoEvent;
}
HLE_OVERRIDE(sceSystemServiceReceiveEvent);

// =============================== AppContent =================================
struct AppContentMountPoint {
    char data[16];
};

// (sceAppContentInitialize fica depois das funcoes de DLC, Fase 46)

HLE_IMPL(int, sceAppContentAppParamGetInt, int param_id, s32* value) {
    if (!value || param_id < 0 || param_id > 4) {
        return kAppContentErrorParameter;
    }
    // 0 = SKU_FLAG (3 = jogo completo); 1..4 = USER_DEFINED_PARAM_n do param.sfo, lidos como 0.
    *value = param_id == 0 ? 3 : 0;
    HLE_TRACE("id=%d -> %d", param_id, *value);
    return err::OK;
}
HLE_OVERRIDE(sceAppContentAppParamGetInt);

// ---- Fase 46: conteudo adicional (DLC) ----
// Cada pasta do diretorio de addcont com sce_sys/param.sfo de CATEGORY "ac" e um DLC; o rotulo
// (entitlement label) sao os 16 caracteres do CONTENT_ID depois do caractere 20
// ("EP1018-CUSA01176_00-OPUSBATMANSTORY1" -> "OPUSBATMANSTORY1"). Mesmo esquema do shadPS4, e a
// mesma pasta: %APPDATA%\shadPS4\addcont\CUSA01176 (os pacotes sao lidos de la, sem copia).
struct EntitlementLabel {
    char data[17];
    char padding[3];
};
struct AddcontInfo {
    EntitlementLabel label;
    u32 status; // 4 = instalado
};
static_assert(sizeof(AddcontInfo) == 24);

struct Addcont {
    std::string label;
    std::filesystem::path folder;
};
std::mutex g_addcont_mutex;
std::filesystem::path g_addcont_dir;
std::vector<Addcont> g_addcont;

// Campo de texto de um param.sfo (formato PSF: cabecalho, tabela de entradas, chaves, dados).
std::optional<std::string> ReadSfoString(const std::filesystem::path& path, const char* wanted) {
    std::ifstream in(path, std::ios::binary);
    const std::vector<char> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (b.size() < 20 || std::memcmp(b.data(), "\0PSF", 4) != 0) {
        return std::nullopt;
    }
    auto u32_at = [&](size_t at) {
        u32 v = 0;
        std::memcpy(&v, b.data() + at, 4);
        return v;
    };
    const u32 keys = u32_at(8), data = u32_at(12), count = u32_at(16);
    for (u32 i = 0; i < count && 20 + 16ull * (i + 1) <= b.size(); ++i) {
        const size_t entry = 20 + 16ull * i;
        u16 key_offset = 0, format = 0;
        std::memcpy(&key_offset, b.data() + entry, 2);
        std::memcpy(&format, b.data() + entry + 2, 2);
        const u32 length = u32_at(entry + 4), data_offset = u32_at(entry + 12);
        const size_t key_at = keys + key_offset, value_at = static_cast<size_t>(data) + data_offset;
        if (key_at >= b.size() || value_at + length > b.size()) {
            continue;
        }
        if (std::strncmp(b.data() + key_at, wanted, b.size() - key_at) == 0 && format != 0x0404) {
            std::string value(b.data() + value_at, length);
            value.erase(std::find(value.begin(), value.end(), '\0'), value.end());
            return value;
        }
    }
    return std::nullopt;
}

void ScanAddcont() {
    g_addcont.clear();
    std::error_code ec;
    if (g_addcont_dir.empty() || !std::filesystem::is_directory(g_addcont_dir, ec)) {
        log::Tagged("DLC", "DLC folder not found (%s): no DLC", fs::PathText(g_addcont_dir).c_str());
        return;
    }
    for (std::filesystem::directory_iterator it(g_addcont_dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec)) {
            continue;
        }
        const auto sfo = it->path() / "sce_sys" / "param.sfo";
        const auto category = ReadSfoString(sfo, "CATEGORY");
        const auto content_id = ReadSfoString(sfo, "CONTENT_ID");
        if (!category || category->compare(0, 2, "ac") != 0 || !content_id || content_id->size() <= 20) {
            log::Tagged("DLC", "%s: no add-on content param.sfo, ignored", fs::PathText(it->path().filename()).c_str());
            continue;
        }
        const std::string label = content_id->substr(20, 16);
        // Reject corrupt/truncated DLC dumps containing empty (< 8 byte) .HDR/.HDR2/.DAT/.DAT2 archives:
        // opening a 0-byte .HDR2 causes NuFileDeviceDat to underflow header length and crash with MEM1_out_of_memory.
        std::string corrupt_file;
        std::error_code fec;
        for (std::filesystem::directory_iterator fit(it->path(), fec), fend; !fec && fit != fend; fit.increment(fec)) {
            if (!fit->is_regular_file(fec)) {
                continue;
            }
            std::string ext = fit->path().extension().string();
            for (char& ch : ext) {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            if (ext == ".hdr" || ext == ".hdr2" || ext == ".dat" || ext == ".dat2") {
                const auto sz = fit->file_size(fec);
                if (!fec && sz < 8) {
                    corrupt_file = fs::PathText(fit->path().filename());
                    break;
                }
            }
        }
        if (!corrupt_file.empty()) {
            log::Tagged("DLC", "WARNING: skipping corrupt/empty DLC %s (%s is < 8 bytes; re-extract this DLC PKG) [%s]",
                        label.c_str(), corrupt_file.c_str(), fs::PathText(it->path()).c_str());
            continue;
        }
        g_addcont.push_back({label, it->path()});
        log::Tagged("DLC", "%s installed [%s]", label.c_str(), fs::PathText(it->path()).c_str());
    }
}

int FindAddcont(const void* label) {
    if (!label) {
        return -1;
    }
    const char* text = static_cast<const char*>(label);
    for (size_t i = 0; i < g_addcont.size(); ++i) {
        if (std::strncmp(text, g_addcont[i].label.c_str(), 16) == 0) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

HLE_IMPL(int, sceAppContentGetAddcontInfoList, u32 service_label, AddcontInfo* list, u32 list_num, u32* hit_num) {
    std::lock_guard lock(g_addcont_mutex);
    if (!list || !list_num) {
        if (!hit_num) {
            return kAppContentErrorParameter;
        }
        *hit_num = static_cast<u32>(g_addcont.size());
        HLE_TRACE("label=%u -> %u DLCs (count only)", service_label, *hit_num);
        return err::OK;
    }
    const u32 count = std::min<u32>(list_num, static_cast<u32>(g_addcont.size()));
    for (u32 i = 0; i < count; ++i) {
        std::memset(&list[i], 0, sizeof(list[i]));
        std::memcpy(list[i].label.data, g_addcont[i].label.c_str(), std::min<size_t>(16, g_addcont[i].label.size()));
        list[i].status = 4;
    }
    if (hit_num) {
        *hit_num = count;
    }
    HLE_TRACE("label=%u max=%u -> %u DLCs", service_label, list_num, count);
    return err::OK;
}
HLE_OVERRIDE(sceAppContentGetAddcontInfoList);

HLE_IMPL(int, sceAppContentGetAddcontInfo, u32 service_label, const EntitlementLabel* label, AddcontInfo* info) {
    if (!label || !info) {
        return kAppContentErrorParameter;
    }
    std::lock_guard lock(g_addcont_mutex);
    const int index = FindAddcont(label->data);
    HLE_TRACE("label=%u \"%.16s\" -> %s", service_label, label->data, index < 0 ? "NOT ENTITLED" : "instalado");
    if (index < 0) {
        return kAppContentErrorNoEntitlement;
    }
    std::memset(info, 0, sizeof(*info));
    std::memcpy(info->label.data, g_addcont[index].label.c_str(), std::min<size_t>(16, g_addcont[index].label.size()));
    info->status = 4;
    return err::OK;
}
HLE_OVERRIDE(sceAppContentGetAddcontInfo);

HLE_IMPL(int, sceAppContentGetEntitlementKey, u32 service_label, const EntitlementLabel* label, u8* key) {
    if (!label || !key) {
        return kAppContentErrorParameter;
    }
    std::lock_guard lock(g_addcont_mutex);
    const int index = FindAddcont(label->data);
    HLE_TRACE("label=%u \"%.16s\" -> %s", service_label, label->data, index < 0 ? "NOT ENTITLED" : "zeroed key");
    if (index < 0) {
        return kAppContentErrorNoEntitlement;
    }
    std::memset(key, 0, 16); // os pacotes extraidos ja estao decifrados
    return err::OK;
}
HLE_OVERRIDE(sceAppContentGetEntitlementKey);

HLE_IMPL(int, sceAppContentAddcontMount, u32 service_label, const EntitlementLabel* label, AppContentMountPoint* mount_point) {
    if (!label || !mount_point) {
        return kAppContentErrorParameter;
    }
    std::lock_guard lock(g_addcont_mutex);
    const int index = FindAddcont(label->data);
    if (index < 0) {
        HLE_TRACE("label=%u \"%.16s\" -> NOT FOUND", service_label, label->data);
        return kAppContentErrorNotFound;
    }
    std::memset(mount_point, 0, sizeof(*mount_point));
    std::snprintf(mount_point->data, sizeof(mount_point->data), "/addcont%d", index);
    fs::SetMount(mount_point->data, g_addcont[index].folder, true);
    HLE_TRACE("label=%u \"%.16s\" -> %s", service_label, label->data, mount_point->data);
    return err::OK;
}
HLE_OVERRIDE(sceAppContentAddcontMount);

HLE_IMPL(int, sceAppContentAddcontUnmount, const AppContentMountPoint* mount_point) {
    if (!mount_point) {
        return kAppContentErrorParameter;
    }
    HLE_TRACE("%.16s", mount_point->data);
    fs::RemoveMount(std::string(mount_point->data, strnlen(mount_point->data, sizeof(mount_point->data))));
    return err::OK;
}
HLE_OVERRIDE(sceAppContentAddcontUnmount);

HLE_IMPL(int, sceAppContentInitialize, const void* init_param, void* boot_param) {
    HLE_TRACE("%p, %p", init_param, boot_param);
    std::lock_guard lock(g_addcont_mutex);
    ScanAddcont(); // Fase 46
    if (!g_addcont.empty()) {
        g_entitlement_event_pending = true;
    }
    return err::OK;
}
HLE_OVERRIDE(sceAppContentInitialize);

HLE_IMPL(int, sceAppContentTemporaryDataMount2, int option, AppContentMountPoint* mount_point) {
    HLE_TRACE("option=%d -> /temp0", option);
    if (!mount_point) {
        return kAppContentErrorParameter;
    }
    std::memset(mount_point, 0, sizeof(*mount_point));
    std::strcpy(mount_point->data, "/temp0");
    return err::OK;
}
HLE_OVERRIDE(sceAppContentTemporaryDataMount2);

} // namespace

namespace hle {

// Fase 65: apelido do jogador `index` (0 = jogador 1), em UTF-8; o PS4 aceita ate 16 bytes.
void SetPlayerName(int index, const std::string& name) {
    if (index < 0 || index >= kMaxUsers) {
        return;
    }
    std::string text = name.substr(0, 16);
    while (text.size() < name.size() && !text.empty() && (static_cast<unsigned char>(name[text.size()]) & 0xC0) == 0x80) {
        text.pop_back(); // nao corta um caractere acentuado no meio
    }
    g_player_names[index] = text;
}

// Fase 46: pasta com uma subpasta por DLC (vazia = sem DLC).
void SetAddcontDirectory(const std::filesystem::path& directory) {
    std::lock_guard lock(g_addcont_mutex);
    g_addcont_dir = directory;
}

// Para o selftest: recoloca o evento de login na fila.
void ResetUserServiceEvents() {
    g_login_event_pending.store(true);
}

} // namespace hle
