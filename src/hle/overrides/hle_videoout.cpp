// libSceVideoOut - os 8 simbolos importados - e a janela Win32.
//
// Call sites (FASE6_callsites_video_gnm.txt):
//   sceVideoOutOpen(0xFF, 0, 0, NULL) -> handle
//   sceVideoOutAddFlipEvent(eq, handle, NULL)
//   sceVideoOutSetBufferAttribute(attr, 0x80000000, 0, 0, largura, altura, pitch)
//   sceVideoOutRegisterBuffers(handle, 0, enderecos, quantidade, attr)
//   sceVideoOutSetFlipRate(handle, 0 ou 1), sceVideoOutSetWindowModeMargins(handle, 0x21C, 0x21C)
// O jogo nao le nenhum campo do SceKernelEvent depois de sceKernelWaitEqueue("eq to wait flip"):
// so precisa que UM evento chegue para liberar o buffer que marcou como pendente.
//
// Nada e desenhado: a janela mostra o estado e o titulo traz os contadores. Os flips sao
// concluidos por uma thread de VSync, que e quem dita o ritmo do jogo.
#include "hle/overrides/hle_videoout.h"
#include "runtime/multiplayer.h"
#include "runtime/mp_net.h"
#include "runtime/perf_profiler.h"
#include "render/vulkan_backend.h"
#include "runtime/lang.h"
#include "hle/trophy_manager.h"
#include "hle/trophy_popup.h"
#include "hle/overrides/hle_toypad.h"
#include "common/toypad_process.h"
#include "common/nu_font.h"
#include "loader/elf_pie_loader.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <string>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <windows.h>
#include <bcrypt.h>
#include <dwmapi.h>
#include <objidl.h>
#include <gdiplus.h>

#include <intrin.h>

#include "common/toypad_catalog_protocol.h"
#include "hle/overrides/hle_equeue.h"
#include "hle/overrides/hle_filesystem.h"
#include "hle/overrides/hle_override.h"
#include "hle/hle_log.h"
#include "runtime/crash_handler.h"
#include "runtime/hwmon.h"

namespace hle::gnm {
void WarmupStatus(char* text, size_t size); // hle_gnm.cpp
void SetButtonIcons(const char* name); // hle_gnm.cpp
void CaptureWatchdogSnapshot(const char* reason); // hle_gnm.cpp
}
namespace hle::avplayer {
std::string GetDiagnosticsSummary(bool pt);
int ForceStopActive();
}
namespace hle {
bool TogglePadKeyboardPlayer(); // hle_pad.cpp (2.0.2: F2)
}

namespace hle::videoout {

namespace {

constexpr int kHandle = 1;
constexpr u64 kEventFlip = 0x6; // SCE_VIDEO_OUT_INTERNAL_EVENT_FLIP
constexpr int kErrorInvalidHandle = static_cast<int>(0x8029000B);
constexpr int kErrorInvalidValue = static_cast<int>(0x80290001);
constexpr int kErrorInvalidAddress = static_cast<int>(0x80290002);
constexpr int kErrorInvalidEventQueue = static_cast<int>(0x8029000C);

std::atomic<bool> g_display_srgb{false}; // formato de pixel do ultimo sceVideoOutSetBufferAttribute

struct BufferAttribute {
    u32 pixel_format;
    u32 tiling_mode;
    u32 aspect_ratio;
    u32 width;
    u32 height;
    u32 pitch_in_pixel;
    u32 option;
    u32 reserved0;
    u64 reserved1;
};
static_assert(sizeof(BufferAttribute) == 0x28);

struct VideoOutColorSettings {
    float gamma;
    u32 reserved[3];
};
static_assert(sizeof(VideoOutColorSettings) == 0x10);

struct PendingFlip {
    int buffer_index;
    int flip_mode;
    s64 flip_arg;
    u64 submit_time;
};

struct FlipListener {
    equeue::Handle queue;
    void* udata;
};

std::mutex g_mutex;
bool g_open = false;
bool g_window_enabled = false;
std::atomic<bool> g_window_started{false}; // Fase 42: aberta antes do jogo pela tela de carregamento
int g_flip_rate = 0; // 0 = 60 Hz, 1 = 30 Hz, 2 = 20 Hz
std::atomic<bool> g_force_60hz{true}; // padrao 60 FPS no PC
std::atomic<bool> g_unlocked_fps{false}; // FPS desbloqueado
std::atomic<u64> g_vsync_tick_ns{0};     // steady_clock ns of the last 60/30 Hz VSync tick
std::atomic<int> g_blank_frequency{900}; // Padrao 900 Hz
std::condition_variable g_flip_cv;
u32 g_width = 1920, g_height = 1080;
std::vector<void*> g_buffers;
std::vector<FlipListener> g_listeners;
std::deque<PendingFlip> g_pending;
FlipStatus g_status{};
std::atomic<u64> g_flip_count{0};
std::atomic<HWND> g_hwnd{nullptr};
std::atomic<HWND> g_toypad_input_window{nullptr};
std::atomic<bool> g_toypad_open_queued{false};
std::filesystem::path g_toypad_catalog_path;
int g_toypad_catalog_port = toypad_catalog::kPort;
const auto g_epoch = std::chrono::steady_clock::now();

u64 NowMicros() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - g_epoch).count();
}

// ------------------------------- janela -------------------------------------
constexpr UINT_PTR kTitleTimer = 1, kToypadOpenTimer = 2;

// Fase 60: tela cheia sem bordas (janela WS_POPUP do tamanho do monitor). O swapchain acompanha o novo
// tamanho como num redimensionamento comum. F11 alterna; --fullscreen abre assim.
std::atomic<bool> g_start_fullscreen{false};
std::atomic<u32> g_window_width{1920}, g_window_height{1080};
bool g_fullscreen = false;
std::atomic<bool> g_stats_overlay{false};
std::atomic<bool> g_perf_profiler_open{false};
std::mutex g_perf_toast_mutex;
std::string g_perf_toast_text;
std::chrono::steady_clock::time_point g_perf_toast_until{};
std::atomic<bool> g_video_menu_open{false};
std::atomic<bool> g_graphics_from_options{false};
std::atomic<u64> g_options_last_render{0};
std::filesystem::path g_launcher_ini_path;
using OptionsEvent = void (HLE_SYSV_ABI*)(void*, int, const void*, int);
OptionsEvent g_original_options_event = nullptr;
void* g_guest_options_event = nullptr;
void* g_guest_pause_events[2]{};
using NativeGetChild = u8*(HLE_SYSV_ABI*)(u8*, int);
using NativeSetText = void (HLE_SYSV_ABI*)(u8*, const char*);
using NativeGetFocus = u8*(HLE_SYSV_ABI*)(u8*);
using NativeConfirm = void (HLE_SYSV_ABI*)(u8*);
NativeGetChild g_native_get_child = nullptr;
NativeSetText g_native_set_text = nullptr;
NativeGetFocus g_native_get_focus = nullptr;
NativeConfirm g_native_confirm = nullptr;
using LegacyMenuLine = void (HLE_SYSV_ABI*)(u8*, const char*, u32);
using LegacyOptionsUpdate = void (HLE_SYSV_ABI*)(u8*);
LegacyMenuLine g_legacy_menu_line = nullptr;
LegacyOptionsUpdate g_legacy_options_update = nullptr;
u8* g_legacy_options_screen = nullptr;
int g_legacy_graphics_row = -1;
u8* g_native_graphics_entry = nullptr;
u8* g_native_options_screen = nullptr;
size_t g_native_graphics_slot = 0;
std::atomic<bool> g_native_wait_confirm_release{false};
bool OpenGraphicsFromOptions();
bool g_dof_supported = false;
std::atomic<bool> g_disable_dof{false};
std::atomic<float> g_scene_distance{1.0f};
std::atomic<float> g_props_distance_squared{1.0f};
static_assert(std::atomic<bool>::is_always_lock_free && sizeof(g_disable_dof) == 1);
static_assert(std::atomic<float>::is_always_lock_free);
bool g_scene_distance_supported = false;
bool g_props_distance_supported = false;
constexpr std::array<float, 6> kSceneDistances{1.0f, 0.85f, 0.70f, 1.25f, 1.50f, 2.0f};
constexpr std::array<float, 4> kPropDistanceSquared{1.0f, 1.25f * 1.25f, 1.50f * 1.50f, 4.0f};

bool NativeOptionsVisible() {
    const u64 last = g_options_last_render.load(std::memory_order_relaxed);
    return last && GetTickCount64() - last < 350;
}

u8* NativeOption(u8* screen, size_t offset) {
    return *reinterpret_cast<u8**>(screen + offset);
}

std::array<u8*, 3> NativeOptionWidgets(u8* entry) {
    const auto child = entry ? g_native_get_child(entry, 0) : nullptr;
    const auto label = child ? g_native_get_child(child, 0) : nullptr;
    return {entry, child, label};
}

void HLE_SYSV_ABI DrawNativeOptions(const void* data, u8* screen) {
    g_options_last_render.store(GetTickCount64(), std::memory_order_relaxed);
    auto* active_entry = screen == g_native_options_screen && g_native_graphics_slot
        ? NativeOption(screen, g_native_graphics_slot) : nullptr;
    if (g_native_confirm && (!active_entry || active_entry != g_native_graphics_entry || !active_entry[0x229])) {
        g_native_options_screen = screen;
        g_native_graphics_entry = nullptr;
        g_native_graphics_slot = 0;
        const auto volume = NativeOptionWidgets(NativeOption(screen, 0xe0));
        const auto label_type = volume[2] ? *reinterpret_cast<void**>(volume[2]) : nullptr;
        constexpr size_t hidden_options[]{0xf8, 0xe8, 0xf0, 0x130, 0x110};
        for (const auto offset : hidden_options) {
            const auto entry = NativeOption(screen, offset);
            if (!entry || entry[0x229]) continue; // reserva ocupada nessa tela: nao altera
            const auto widgets = NativeOptionWidgets(entry);
            const auto found = std::ranges::find_if(widgets, [label_type](u8* widget) {
                return widget && label_type && *reinterpret_cast<void**>(widget) == label_type;
            });
            if (found == widgets.end()) continue;
            const char* caption = lang::Pt() ? "Gr\xc3\xa1" "ficos" : "Graphics";
            const auto label = *found;
            g_native_set_text(label, caption);
            // A legenda e literal do port. O texto nativo normalmente refere a tabela de traducao.
            *reinterpret_cast<const char**>(label + 0x270) = caption;
            entry[0x229] = 1;
            g_native_graphics_entry = entry;
            g_native_graphics_slot = offset;
            log::Tagged("VIDEO-MENU", "native graphics item enabled (slot %#zx)", offset);
            break;
        }
    }
    g_original_options_event(g_guest_options_event, 0, data, 0);
}

void HLE_SYSV_ABI ConfirmNativeOptions(u8* screen) {
    const auto menu = NativeOption(screen, 0x68);
    if (screen == g_native_options_screen && g_native_graphics_entry && menu &&
        g_native_get_focus(menu) == g_native_graphics_entry && OpenGraphicsFromOptions()) return;
    g_native_confirm(screen);
}

void HLE_SYSV_ABI DrawLegacyGraphics(u8* screen, const char* back, const int* menu_alpha) {
    const auto alpha = static_cast<u32>(*menu_alpha * 255 / 256);
    g_legacy_menu_line(screen, back, alpha);
    // O menu de pausa usa esta mesma rotina para desenhar e contar suas linhas.
    // Acrescenta o item ao final para preservar os indices das opcoes originais.
    const auto row = *reinterpret_cast<const int*>(screen + 0x9c);
    if (screen != g_legacy_options_screen || g_legacy_graphics_row != row) {
        g_legacy_options_screen = screen;
        g_legacy_graphics_row = row;
        log::Tagged("VIDEO-MENU", "pause graphics item enabled (row %d)", row);
    }
    g_options_last_render.store(GetTickCount64(), std::memory_order_relaxed);
    g_legacy_menu_line(screen, lang::Pt() ? "Gr\xc3\xa1" "ficos" : "Graphics", alpha);
}

void HLE_SYSV_ABI UpdateLegacyOptions(u8* screen) {
    const auto action = *reinterpret_cast<const int*>(screen + 0x40);
    const bool confirm = *reinterpret_cast<const int*>(screen + 0x70) != 0;
    if (screen == g_legacy_options_screen && action == g_legacy_graphics_row &&
        confirm && OpenGraphicsFromOptions()) return;
    g_legacy_options_update(screen);
}

void HLE_SYSV_ABI NativePauseEvent(bool paused) {
    render::SetGameMenuPaused(paused);
    g_original_options_event(g_guest_pause_events[paused], 0, nullptr, 0);
}
std::atomic<bool> g_image_menu_open{false};
std::atomic<bool> g_achievements_overlay_open{false};
std::atomic<bool> g_logs_overlay_open{false};
std::atomic<bool> g_mp_panel_open{false}; // 4.0: sala do multiplayer (F3, ou pelo menu F1)
int g_mp_selected = 0;
int g_mp_kick_id = 0; // primeiro Enter num jogador so pede a confirmacao
std::chrono::steady_clock::time_point g_mp_kick_time;
// Fase 83: painel da rede (estilo Radmin VPN)
bool g_mp_chat_typing = false;   // escrevendo uma mensagem no chat (teclado)
bool g_mp_chat_skip_c = false;   // a tecla C que abriu o chat tambem gera um WM_CHAR 'c': nao entra no texto
std::string g_mp_chat_buf;
std::string g_mp_flash;          // aviso curto no rodape do painel (convite copiado, saindo...)
std::chrono::steady_clock::time_point g_mp_flash_time;
std::chrono::steady_clock::time_point g_mp_leave_time; // primeiro Enter em SAIR DA REDE so pede a confirmacao
bool g_mp_leave_armed = false;
int g_achievements_selected = 0;
int g_achievements_scroll = 0;
int g_achievements_filter = 0; // 0 = all, 1 = unearned, 2 = earned
int g_achievements_visible_count = 8;
hle::log::LogFilter g_logs_filter = hle::log::LogFilter::kAll;
int g_logs_selected = 0;
int g_logs_scroll = 0;
int g_logs_visible_count = 24;
bool g_logs_auto_follow = true;
std::string g_logs_banner_msg;
int g_logs_banner_timer = 0;
std::atomic<int> g_menu_selected{0};
std::atomic<int> g_save_confirm_timer{0};
std::atomic<bool> g_save_needs_xess_restart{false};
std::atomic<bool> g_save_needs_resolution_restart{false};
WINDOWPLACEMENT g_windowed_placement{sizeof(WINDOWPLACEMENT)};

static std::vector<int> GetFilteredAchievements(int filter) {
    size_t count = 0;
    const TrophyDef* defs = GetTrophyDefs(&count);
    std::vector<int> indices;
    indices.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const bool unl = hle::trophy::TrophyManager::Instance().IsUnlocked(defs[i].id);
        if (filter == 1 && unl) continue; // unearned only
        if (filter == 2 && !unl) continue; // earned only
        indices.push_back(static_cast<int>(i));
    }
    return indices;
}

struct MenuItem {
    std::string label;
    std::vector<std::string> options;
    std::atomic<int> selected{0};
};

enum MenuIdx {
    kMenuRes = 0,
    kMenuTargetRes,
    kMenuRenderScale,
    kMenuUpscaler,
    kMenuAA,
    kMenuDepthOfField,
    kMenuSceneDistance,
    kMenuPropsDistance,
    kMenuAnisotropy, // filtro anisotropico das texturas: padrao do jogo / 2x..16x
    kMenuDisplayMode,
    kMenuFps,
    kMenuFpsCounter,
    kMenuGamma,
    kMenuSharpness,
    kMenuHdr,           // HDR nativo: desligado / ligado
    kMenuHdrPeak,       // brilho maximo da tela (nits)
    kMenuHdrPaperWhite, // paper white: brilho da interface e do branco do SDR (nits)
    kMenuIcons,
    kMenuTrophySound,
    kMenuResetTrophies,
    kMenuPopupStyle,
    kMenuBlankFreq,
    kMenuMpRoom,
    kMenuMpJoin,
    kMenuCount
};

// 8K: resolucoes da janela e do alvo ate 7680x4320 (o renderer escala os alvos da tela ate 4x o 1080p do jogo). Um valor
// do launcher.ini fora da lista (ex. 3840x1600, escolhido no launcher) entra no fim dela: salvar o menu nao o troca mais
// por 1920x1080.
struct MenuRes {
    u32 w, h;
};
static std::vector<MenuRes> g_res_list = {{1280, 720},  {1600, 900},  {1920, 1080}, {2560, 1080}, {2560, 1440},
                                          {3440, 1440}, {3840, 2160}, {5120, 2880}, {6144, 3456}, {7680, 4320}};
static std::vector<MenuRes> g_target_list = {{0, 0},       {1280, 720},  {1600, 900},  {1920, 1080}, {2560, 1080}, {2560, 1440},
                                             {3440, 1440}, {3840, 2160}, {5120, 2880}, {6144, 3456}, {7680, 4320}};
constexpr int kMenuResDefault = 2; // 1920x1080

static std::wstring ResIniValue(const MenuRes& r) {
    return r.w ? std::to_wstring(r.w) + L"x" + std::to_wstring(r.h) : std::wstring(L"auto");
}

// indice de "LxA" na lista (acrescenta se faltar); -1 se o texto nao for uma resolucao
static int FindOrAddRes(std::vector<MenuRes>& list, const wchar_t* text) {
    unsigned w = 0, h = 0;
    if (std::swscanf(text, L"%ux%u", &w, &h) != 2 || w < 320 || h < 200 || w > 16384 || h > 16384) {
        return -1;
    }
    for (size_t i = 0; i < list.size(); ++i) {
        if (list[i].w == w && list[i].h == h) return static_cast<int>(i);
    }
    list.push_back({w, h});
    return static_cast<int>(list.size()) - 1;
}

// F1 / L3+R3 menu
static std::array<MenuItem, kMenuCount> g_menu_items{{
    {"WINDOW RES", {}, kMenuResDefault},              // opcoes: g_res_list (InitMenuDefaults)
    {"TARGET UPSCALE RES", {}, 0},                    // opcoes: g_target_list
    {"RENDER SCALE", {"50%", "67%", "75%", "85%", "100%", "125%", "150%", "200%"}, 4},
    {"UPSCALER", {"OFF", "FSR 1.0", "FSR 2", "FSR 3", "FSR 4", "INTEL XESS 3.0"}, 1},
    {"ANTI-ALIASING", {"OFF", "TAA X16", "FSR 3 AA", "FSR 4 AA", "XESS NATIVE AA", "SPATIAL AA"}, 0},
    {"DEPTH OF FIELD", {"GAME DEFAULT", "OFF"}, 0},
    {"VEGETATION DISTANCE", {"100%", "85%", "70%", "125%", "150%", "200%"}, 0},
    {"PROP DISTANCE", {"100%", "125%", "150%", "200%"}, 0},
    {"TEXTURE FILTERING", {"GAME DEFAULT", "2X ANISOTROPIC", "4X ANISOTROPIC", "8X ANISOTROPIC", "16X ANISOTROPIC"}, 4},
    {"DISPLAY MODE", {"FULLSCREEN", "WINDOWED"}, 0},
    {"FRAME RATE", {"30 FPS", "60 FPS", "UNLOCKED", "UNLOCKED NO VSYNC"}, 1},
    {"FPS COUNTER (F10)", {"OFF", "ON"}, 0},
    {"GAMMA", {}, 100},
    {"SHARPNESS", {}, 0},
    {"HDR", {"OFF", "ON"}, 0},
    {"HDR PEAK BRIGHTNESS", {}, 1000},
    {"HDR PAPER WHITE", {}, 200},
    {"CONTROLLER ICONS", {"AUTO", "PS4", "XBOX", "SWITCH", "KEYBOARD"}, 0},
    {"TROPHY SOUND", {"AUTO (POPUP STYLE)", "PLAYSTATION", "XBOX", "STEAM", "OFF"}, 0}, // 3.0: auto = o som do console do pop-up
    {"RESET TROPHIES", {"< PRESS ENTER >", "TROPHIES RESET!"}, 0},
    {"POPUP STYLE", {"PS5", "PS4", "PS3", "XBOX ONE", "XBOX 360", "WII U", "STEAM", "SWITCH"}, 0}, // 3.0: trophy_popup::kStyleKeys
    {"BLANK FREQUENCY", {"900 HZ", "600 HZ", "300 HZ", "120 HZ", "60 HZ"}, 0},
    {"MULTIPLAYER ROOM (F4)", {"< PRESS ENTER >"}, 0},
    {"JOIN/CONFIG ROOM (F3)", {"< PRESS ENTER >"}, 0}
}};
constexpr int kMenuGraphicsLast = kMenuHdrPaperWhite; // ultima linha da pagina Graficos (Opcoes do jogo)
std::array<std::atomic<int>, kMenuGraphicsLast + 1> g_graphics_saved{};

// HDR nativo: limites dos niveis (nits), iguais aos do renderer
constexpr int kHdrPeakMin = 400, kHdrPeakMax = 10000, kHdrWhiteMin = 80, kHdrWhiteMax = 500;

static void ApplyHdrFromMenu() {
    render::HdrSettings hdr;
    hdr.enabled = g_menu_items[kMenuHdr].selected == 1;
    hdr.peak_nits = static_cast<float>(g_menu_items[kMenuHdrPeak].selected.load());
    hdr.paper_white_nits = static_cast<float>(g_menu_items[kMenuHdrPaperWhite].selected.load());
    render::SetHdrSettings(hdr);
}
// Filtro anisotropico: indice do menu -> nivel (0 = o que o jogo pede). launcher.ini: filtro_anisotropico = 0 / 2 / 4 / 8 / 16
constexpr std::array<int, 5> kAnisotropyLevels{0, 2, 4, 8, 16};

static std::filesystem::path GetLauncherIniPath() {
    if (!g_launcher_ini_path.empty()) return g_launcher_ini_path;
    wchar_t exe[MAX_PATH];
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH)) {
        std::filesystem::path root = std::filesystem::path(exe).parent_path();
        if (root.filename() == L"build") root = root.parent_path();
        return root / L"launcher.ini";
    }
    return {};
}

static void WriteLauncherIni(const wchar_t* key, const wchar_t* val) {
    const std::filesystem::path ini = GetLauncherIniPath();
    if (!ini.empty()) {
        WritePrivateProfileStringW(L"launcher", key, val, ini.wstring().c_str());
    }
}

static std::wstring ReadLauncherIni(const wchar_t* key, const wchar_t* def = L"") {
    const std::filesystem::path ini = GetLauncherIniPath();
    if (!ini.empty() && std::filesystem::exists(ini)) {
        wchar_t buf[512] = {};
        GetPrivateProfileStringW(L"launcher", key, def, buf, 512, ini.wstring().c_str());
        return buf;
    }
    return def;
}

static std::string Narrow(const std::wstring& ws) {
    if (ws.empty()) return {};
    int size = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size, 0);
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), s.data(), size, nullptr, nullptr);
    return s;
}

// ---- Controles de imagem ao vivo (aba F5) ----
enum ImageItemIdx {
    kImgPreset = 0,
    kImgBrightness,
    kImgContrast,
    kImgSaturation,
    kImgVibrance,
    kImgGamma,
    kImgTemperature,
    kImgTint,
    kImgRed,
    kImgGreen,
    kImgBlue,
    kImgSharpness,
    kImgReset,
    kImgCount
};

enum class ImageFmt { kSigned, kPct, kGamma };

struct ImageSliderDef {
    const char* label_pt;
    const char* label_en;
    const wchar_t* ini_key;
    int min_val, max_val, def_val, step;
    ImageFmt fmt;
};

static constexpr int kImageSliderCount = 11;
static constexpr ImageSliderDef kImageSliders[kImageSliderCount] = {
    {"BRILHO",       "BRIGHTNESS",  L"img_brilho",      -50, 50,   0,   2, ImageFmt::kSigned},
    {"CONTRASTE",    "CONTRAST",    L"img_contraste",    50, 200, 100, 5, ImageFmt::kPct},
    {"SATURACAO",    "SATURATION",  L"img_saturacao",     0, 200, 100, 5, ImageFmt::kPct},
    {"VIBRACAO",     "VIBRANCE",    L"img_vibracao",   -100, 100,  0,  5, ImageFmt::kSigned},
    {"GAMA",         "GAMMA",       L"img_gama",         60, 180, 100, 5, ImageFmt::kGamma},
    {"TEMPERATURA",  "TEMPERATURE", L"img_temperatura", -50, 50,   0,  5, ImageFmt::kSigned},
    {"MATIZ",        "TINT",        L"img_matiz",       -50, 50,   0,  5, ImageFmt::kSigned},
    {"VERMELHO (R)", "RED (R)",     L"img_vermelho",     50, 150, 100, 5, ImageFmt::kPct},
    {"VERDE (G)",    "GREEN (G)",   L"img_verde",        50, 150, 100, 5, ImageFmt::kPct},
    {"AZUL (B)",     "BLUE (B)",    L"img_azul",         50, 150, 100, 5, ImageFmt::kPct},
    {"NITIDEZ",      "SHARPNESS",   L"img_nitidez",       0, 100,  0,  5, ImageFmt::kPct},
};

struct ImagePresetDef {
    const char* name_pt;
    const char* name_en;
    int vals[kImageSliderCount];
};

static constexpr int kImageSelectablePresets = 7;
static constexpr ImagePresetDef kImagePresets[kImageSelectablePresets] = {
    {"PADRAO (ORIGINAL)", "DEFAULT (ORIGINAL)", {0,  100, 100,  0, 100,   0, 0, 100, 100, 100,  0}},
    {"VIBRANTE (LEGO)",   "VIVID (LEGO)",       {0,  110, 125, 30, 105,   0, 0, 100, 100, 100, 20}},
    {"CINEMA",            "CINEMA",             {-4, 115,  95, 15,  95,   5, 0, 100, 100, 100, 10}},
    {"CLARO (CAVERNAS)",  "BRIGHT (CAVES)",     {12, 105, 105, 10, 120,   0, 0, 100, 100, 100,  0}},
    {"QUENTE (SOL)",      "WARM (SUN)",         {0,  105, 110, 15, 100,  20, 0, 105, 100,  95,  0}},
    {"FRIO (NEON)",       "COOL (NEON)",        {0,  110, 110, 10, 100, -20, 0,  95, 100, 105,  0}},
    {"PRETO E BRANCO",    "BLACK & WHITE",      {0,  115,   0,  0, 100,   0, 0, 100, 100, 100, 15}},
};

static int g_img_vals[kImageSliderCount] = {0, 100, 100, 0, 100, 0, 0, 100, 100, 100, 0};
static int g_img_preset = 0; // 0..6 preset, 7 = custom
static int g_img_selected = 0;
static bool g_img_dock_left = false;
static bool g_img_ini_dirty = false;
static int g_img_save_timer = 0;
static bool g_img_save_was_reset = false;

static void DetectImagePreset() {
    for (int p = 0; p < kImageSelectablePresets; ++p) {
        bool match = true;
        for (int i = 0; i < kImageSliderCount; ++i) {
            if (g_img_vals[i] != kImagePresets[p].vals[i]) {
                match = false;
                break;
            }
        }
        if (match) {
            g_img_preset = p;
            return;
        }
    }
    g_img_preset = kImageSelectablePresets;
}

static void SyncImageSettingsToRenderer() {
    render::ImageColorSettings s{};
    s.brightness = g_img_vals[0] * 0.004f;
    s.contrast = g_img_vals[1] * 0.01f;
    s.saturation = g_img_vals[2] * 0.01f;
    s.vibrance = g_img_vals[3] * 0.01f;
    s.gamma = g_img_vals[4] * 0.01f;
    s.temperature = g_img_vals[5] / 50.0f;
    s.tint = g_img_vals[6] / 50.0f;
    s.red = g_img_vals[7] * 0.01f;
    s.green = g_img_vals[8] * 0.01f;
    s.blue = g_img_vals[9] * 0.01f;
    s.sharpness = g_img_vals[10] * 0.01f;
    render::SetImageColorSettings(s);
}

static void SaveImageSettingsToIni(bool show_banner = true, bool was_reset = false) {
    const std::filesystem::path ini = GetLauncherIniPath();
    if (!ini.empty()) {
        const std::wstring wini = ini.wstring();
        wchar_t buf[32];
        for (int i = 0; i < kImageSliderCount; ++i) {
            std::swprintf(buf, 32, L"%d", g_img_vals[i]);
            WritePrivateProfileStringW(L"launcher", kImageSliders[i].ini_key, buf, wini.c_str());
        }
        WritePrivateProfileStringW(L"launcher", L"img_lado", g_img_dock_left ? L"left" : L"right", wini.c_str());
    }
    g_img_ini_dirty = false;
    if (show_banner) {
        g_img_save_was_reset = was_reset;
        g_img_save_timer = 90;
    }
}

static void ApplyImagePreset(int preset_idx, bool save_now = false) {
    const int p = ((preset_idx % kImageSelectablePresets) + kImageSelectablePresets) % kImageSelectablePresets;
    for (int i = 0; i < kImageSliderCount; ++i) {
        g_img_vals[i] = kImagePresets[p].vals[i];
    }
    g_img_preset = p;
    g_img_ini_dirty = true;
    SyncImageSettingsToRenderer();
    if (save_now) {
        SaveImageSettingsToIni(true, p == 0);
    }
}

static void AdjustImageRow(int row, int delta_dir) {
    if (row == kImgPreset) {
        const int base = (g_img_preset >= kImageSelectablePresets) ? 0 : g_img_preset;
        ApplyImagePreset(base + delta_dir, false);
        return;
    }
    if (row >= kImgBrightness && row <= kImgSharpness) {
        const int idx = row - kImgBrightness;
        const auto& def = kImageSliders[idx];
        const int next = std::clamp(g_img_vals[idx] + delta_dir * def.step, def.min_val, def.max_val);
        if (next != g_img_vals[idx]) {
            g_img_vals[idx] = next;
            g_img_ini_dirty = true;
            DetectImagePreset();
            SyncImageSettingsToRenderer();
        }
    }
}

static std::string FormatImageSliderValue(int slider_idx) {
    const auto& def = kImageSliders[slider_idx];
    const int val = g_img_vals[slider_idx];
    char buf[32];
    if (def.fmt == ImageFmt::kGamma) {
        std::snprintf(buf, sizeof(buf), "%.2f", val * 0.01f);
    } else if (def.fmt == ImageFmt::kPct) {
        std::snprintf(buf, sizeof(buf), "%d%%", val);
    } else if (val > 0) {
        std::snprintf(buf, sizeof(buf), "+%d", val);
    } else {
        std::snprintf(buf, sizeof(buf), "%d", val);
    }
    return std::string(buf);
}

void SetFullscreen(HWND hwnd, bool enabled) {
    if (enabled == g_fullscreen) {
        return;
    }
    if (enabled) {
        GetWindowPlacement(hwnd, &g_windowed_placement);
        int screen_w = GetSystemMetrics(SM_CXSCREEN);
        int screen_h = GetSystemMetrics(SM_CYSCREEN);
        if (screen_w <= 0 || screen_h <= 0) { screen_w = 1920; screen_h = 1080; }
        SetWindowLongPtrA(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(hwnd, HWND_TOP, 0, 0, screen_w, screen_h, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        SetWindowLongPtrA(hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPlacement(hwnd, &g_windowed_placement);
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
    g_fullscreen = enabled;
    log::Tagged("WINDOW", "%s", enabled ? "fullscreen" : "window");
    render::VulkanRenderer::Instance().RequestSwapchainRebuild();
}

} // namespace

void SetGraphicsIniRoot(const std::filesystem::path& root) {
    g_launcher_ini_path = root / L"launcher.ini";
    const auto ini = g_launcher_ini_path.wstring();
    g_disable_dof = GetPrivateProfileIntW(L"launcher", L"profundidade_campo", 1, ini.c_str()) == 0;
    const int distance = GetPrivateProfileIntW(L"launcher", L"distancia_cenario", 0, ini.c_str());
    g_scene_distance = kSceneDistances[std::clamp(distance, 0, static_cast<int>(kSceneDistances.size()) - 1)];
    const auto props = GetPrivateProfileIntW(L"launcher", L"distancia_objetos", 0, ini.c_str());
    g_props_distance_squared = kPropDistanceSquared[std::min<size_t>(props, kPropDistanceSquared.size() - 1)];
    // HDR nativo (menu Graficos): hdr=0/1, hdr_brilho_maximo e hdr_branco_papel em nits
    render::HdrSettings hdr;
    hdr.enabled = GetPrivateProfileIntW(L"launcher", L"hdr", 0, ini.c_str()) != 0;
    hdr.peak_nits = static_cast<float>(std::clamp<int>(GetPrivateProfileIntW(L"launcher", L"hdr_brilho_maximo", 1000, ini.c_str()),
                                                       kHdrPeakMin, kHdrPeakMax));
    hdr.paper_white_nits = static_cast<float>(std::clamp<int>(GetPrivateProfileIntW(L"launcher", L"hdr_branco_papel", 200, ini.c_str()),
                                                              kHdrWhiteMin, kHdrWhiteMax));
    render::SetHdrSettings(hdr);
    render::SetAnisotropy(static_cast<int>(GetPrivateProfileIntW(L"launcher", L"filtro_anisotropico", 16, ini.c_str())));
}

void InstallNativeGraphicsMenu(const loader::ElfPieLoader& elf) {
    // Assinaturas da versao PS4 testada. Nao escreve em um ELF com instrucoes diferentes.
    const auto matches = [&elf](u64 offset, const auto& bytes) {
        return offset <= elf.image_size() && bytes.size() <= elf.image_size() - offset &&
               std::memcmp(elf.base() + offset, bytes.data(), bytes.size()) == 0;
    };
    constexpr u64 options_site = 0xcbda11;
    constexpr std::array<u8, 20> options_code{
        0x48, 0x8d, 0x3d, 0x88, 0x1d, 0x47, 0x02, 0x48, 0x8d, 0x55, 0xa8, 0x31, 0xf6, 0x31, 0xc9,
        0xe8, 0xdb, 0x52, 0x80, 0xff};
    if (matches(options_site, options_code)) {
        g_original_options_event = reinterpret_cast<OptionsEvent>(elf.base() + 0x4c2d00);
        g_guest_options_event = elf.base() + 0x312f7a0;
        // lea rdi,[rbp-0x58]; mov rsi,r12; mov rax,funcao; call rax
        std::array<u8, 20> code{0x48, 0x8d, 0x7d, 0xa8, 0x4c, 0x89, 0xe6, 0x48, 0xb8};
        const auto callback = reinterpret_cast<u64>(DrawNativeOptions);
        std::memcpy(code.data() + 9, &callback, sizeof(callback));
        code[17] = 0xff;
        code[18] = 0xd0;
        code[19] = 0x90;
        std::memcpy(elf.base() + options_site, code.data(), code.size());
    }

    const auto absolute_jump = [](u8* at, u64 dest) {
        at[0] = 0x48;
        at[1] = 0xb8;
        std::memcpy(at + 2, &dest, sizeof(dest));
        at[10] = 0xff;
        at[11] = 0xe0;
    };
    constexpr u64 confirm = 0xcbb920;
    constexpr std::array<u8, 16> confirm_code{
        0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48};
    // O ultimo byte da assinatura inicia o mov seguinte e fica no eboot.
    if (g_original_options_event && matches(confirm, confirm_code)) {
        if (auto* thunk = static_cast<u8*>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))) {
            const size_t prologue = confirm_code.size() - 1;
            std::memcpy(thunk, confirm_code.data(), prologue);
            absolute_jump(thunk + prologue, elf.base_address() + confirm + prologue);
            DWORD old = 0;
            if (VirtualProtect(thunk, 4096, PAGE_EXECUTE_READ, &old)) {
                FlushInstructionCache(GetCurrentProcess(), thunk, prologue + 12);
                g_native_get_child = reinterpret_cast<NativeGetChild>(elf.base() + 0xb74cf0);
                g_native_set_text = reinterpret_cast<NativeSetText>(elf.base() + 0xb816a0);
                g_native_get_focus = reinterpret_cast<NativeGetFocus>(elf.base() + 0xb7fef0);
                g_native_confirm = reinterpret_cast<NativeConfirm>(thunk);
                absolute_jump(elf.base() + confirm, reinterpret_cast<u64>(ConfirmNativeOptions));
                std::fill(elf.base() + confirm + 12, elf.base() + confirm + prologue, 0x90);
            } else {
                VirtualFree(thunk, 0, MEM_RELEASE);
            }
        }
    }
    // O menu de pausa usa a lista do motor legado, com callbacks separados do menu inicial.
    constexpr u64 legacy_line = 0x1957580;
    constexpr u64 legacy_update = 0x1955680;
    constexpr std::array<u8, 41> legacy_line_code{
        0x69,0x00,0xff,0x00,0x00,0x00,0x89,0xc1,0xc1,0xf9,0x1f,0xc1,0xe9,0x18,0x01,0xc1,
        0xb8,0x08,0x08,0x00,0x00,0xc4,0xe2,0x78,0xf7,0xd1,0x48,0x8d,0xb5,0xd0,0xfe,0xff,
        0xff,0x4c,0x89,0xff,0xe8,0x77,0xa7,0x1f,0xff};
    constexpr std::array<u8, 13> legacy_update_code{
        0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53};
    if (matches(legacy_line, legacy_line_code) && matches(legacy_update, legacy_update_code)) {
        if (auto* thunk = static_cast<u8*>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))) {
            const auto prologue = legacy_update_code.size();
            std::memcpy(thunk, legacy_update_code.data(), prologue);
            absolute_jump(thunk + prologue, elf.base_address() + legacy_update + prologue);
            DWORD old = 0;
            if (VirtualProtect(thunk, 4096, PAGE_EXECUTE_READ, &old)) {
                FlushInstructionCache(GetCurrentProcess(), thunk, prologue + 12);
                g_legacy_options_update = reinterpret_cast<LegacyOptionsUpdate>(thunk);
                g_legacy_menu_line = reinterpret_cast<LegacyMenuLine>(elf.base() + 0xb51d20);
                absolute_jump(elf.base() + legacy_update, reinterpret_cast<u64>(UpdateLegacyOptions));
                elf.base()[legacy_update + 12] = 0x90;

                // RAX aponta para a opacidade. O restante prepara a chamada da linha original e da nova.
                std::array<u8, legacy_line_code.size()> code;
                code.fill(0x90);
                constexpr u8 args[]{0x48,0x89,0xc2,0x48,0x8d,0xb5,0xd0,0xfe,0xff,0xff,0x4c,0x89,0xff,0x48,0xb8};
                std::copy(std::begin(args), std::end(args), code.begin());
                const auto callback = reinterpret_cast<u64>(DrawLegacyGraphics);
                std::memcpy(code.data() + sizeof(args), &callback, sizeof(callback));
                code[23] = 0xff;
                code[24] = 0xd0;
                std::memcpy(elf.base() + legacy_line, code.data(), code.size());
            } else {
                VirtualFree(thunk, 0, MEM_RELEASE);
            }
        }
    }
    // Eventos nativos emitidos pelo menu de pausa. O historico temporal nao atravessa a pausa.
    constexpr std::array<u8, 18> pause_call{0x48,0x8d,0x3d,0xe1,0x8f,0x64,0x01,0x31,0xf6,0x31,0xd2,0x31,0xc9,0xe8,0xde,0xf0,0xb1,0xfe};
    constexpr std::array<u8, 18> resume_call{0x48,0x8d,0x3d,0x71,0x89,0x64,0x01,0x31,0xf6,0x31,0xd2,0x31,0xc9,0xe8,0x3e,0xea,0xb1,0xfe};
    if (g_original_options_event && matches(0x19a3c10, pause_call) && matches(0x19a42b0, resume_call)) {
        g_guest_pause_events[0] = elf.base() + 0x2fecc28;
        g_guest_pause_events[1] = elf.base() + 0x2fecbf8;
        for (int paused : {0, 1}) {
            // mov edi,paused; mov rax,funcao; call rax
            std::array<u8, 18> code{0xbf,static_cast<u8>(paused),0,0,0,0x48,0xb8};
            const auto callback = reinterpret_cast<u64>(NativePauseEvent);
            std::memcpy(code.data() + 7, &callback, sizeof(callback));
            code[15] = 0xff;
            code[16] = 0xd0;
            code[17] = 0x90;
            std::memcpy(elf.base() + (paused ? 0x19a3c10 : 0x19a42b0), code.data(), code.size());
        }
    }
    // Profundidade de campo: o bit 0x8 das flags do pos-processamento ([r12+8]) e lido em quatro pontos. O primeiro decide
    // ProcessDepthOfField; os outros tres montam o filtro principal (mainFilter_df: mistura a cena com uma imagem borrada
    // pela distancia). Limpar so o primeiro tirava o passe de DoF, mas o filtro principal continuava misturando o fundo com
    // uma imagem borrada: o cenario distante ficava desfocado com a opcao desligada. Os quatro sao instrucoes de 5 bytes.
    struct DofSite { u64 offset; std::array<u8, 5> bytes; };
    constexpr DofSite dof_sites[]{
        {0x6dede5, {0x49, 0x8b, 0x44, 0x24, 0x08}}, // mov rax,[r12+8]; test al,8 -> ProcessDepthOfField
        {0x6df1dc, {0x49, 0x8b, 0x44, 0x24, 0x08}}, // mov rax,[r12+8]; (rax >> 3) & 1 -> filtro principal com DoF
        {0x6df871, {0x49, 0x8b, 0x44, 0x24, 0x08}}, // mov rax,[r12+8]; test ax,0x5008
        {0x6dfcda, {0x49, 0x23, 0x44, 0x24, 0x08}}, // and rax,[r12+8] (rax = 0x5008); je / cmp rax,8
    };
    constexpr std::array<u8, 14> dof_context{0xa8, 0x08, 0x0f, 0x84, 0x90, 0x01, 0, 0, 0x41, 0x80, 0x7c, 0x24, 0x18, 0};
    const bool patch_dof = matches(dof_sites[0].offset + 5, dof_context) &&
                           std::ranges::all_of(dof_sites, [&matches](const DofSite& site) { return matches(site.offset, site.bytes); });

    // A vegetacao usa m_farClipDistance. Objetos interativos usam o limite ao quadrado de special_draw_distance.
    struct SceneSite { u64 offset; std::array<u8, 9> bytes; size_t size = 9; };
    constexpr SceneSite sites[]{
        {0x6719df, {0xc4, 0xc1, 0x7a, 0x59, 0x87, 0x08, 0x01, 0x00, 0x00}},
        {0x671a13, {0xc4, 0xc1, 0x7a, 0x59, 0x87, 0x08, 0x01, 0x00, 0x00}},
        {0x673f90, {0xc4, 0xc1, 0x7a, 0x59, 0x87, 0x08, 0x01, 0x00, 0x00}},
        {0x67486a, {0xc4, 0xc1, 0x7a, 0x59, 0x85, 0x08, 0x01, 0x00, 0x00}},
    };
    constexpr SceneSite props_sites[]{
        {0x7b2d07, {0xc5, 0xfa, 0x10, 0x83, 0x70, 0x01, 0, 0}, 8},
        {0x7b2d8c, {0xc5, 0xfa, 0x10, 0x83, 0x70, 0x01, 0, 0}, 8},
    };
    const auto match_site = [&matches](const SceneSite& site) {
        return matches(site.offset, std::span(site.bytes).first(site.size));
    };
    const bool patch_distance = std::ranges::all_of(sites, match_site);
    const bool patch_props = std::ranges::all_of(props_sites, match_site);
    if (patch_dof || patch_distance || patch_props) {
        constexpr size_t kThunkBytes = 48;
        const auto near_base = elf.base_address() + loader::ElfPieLoader::kReserveSize;
        u8* page = nullptr;
        for (u64 gap = 0; !page && gap < 0x400000; gap += 0x10000) {
            page = static_cast<u8*>(VirtualAlloc(reinterpret_cast<void*>(near_base + gap), 4096,
                                                MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        }
        if (page) {
            const auto write_jump = [](u8* at, const u8* dest) {
                at[0] = 0xe9;
                const auto delta = static_cast<s32>(reinterpret_cast<s64>(dest) - reinterpret_cast<s64>(at + 5));
                std::memcpy(at + 1, &delta, sizeof(delta));
            };
            const auto make_scale_thunk = [&](u8* thunk, const SceneSite& site, const std::atomic<float>* scale_factor) {
                std::memcpy(thunk, site.bytes.data(), site.size);
                // Preserva rax e as flags. XMM0 e a distancia calculada pela instrucao original.
                constexpr std::array<u8, 16> scale{0x50, 0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0,
                                                   0xc5, 0xfa, 0x59, 0x00, 0x58};
                auto* extra = thunk + site.size;
                std::memcpy(extra, scale.data(), scale.size());
                const auto factor = reinterpret_cast<u64>(scale_factor);
                std::memcpy(extra + 3, &factor, sizeof(factor));
                write_jump(extra + scale.size(), elf.base() + site.offset + site.size);
            };
            auto* props_thunks = page + std::size(sites) * kThunkBytes;
            for (size_t i = 0; patch_distance && i < std::size(sites); ++i) {
                make_scale_thunk(page + i * kThunkBytes, sites[i], &g_scene_distance);
            }
            for (size_t i = 0; patch_props && i < std::size(props_sites); ++i) {
                make_scale_thunk(props_thunks + i * kThunkBytes, props_sites[i], &g_props_distance_squared);
            }
            auto* dof_thunks = props_thunks + std::size(props_sites) * kThunkBytes;
            constexpr size_t kDofLoadBytes = 5;
            for (size_t i = 0; patch_dof && i < std::size(dof_sites); ++i) {
                // Limpa apenas no registrador o bit 0x8 (DoF). Assim a cadeia usa a propria rota sem desfoque e a camera
                // continua guardando sua configuracao original. O "test rax,rax" final refaz as flags da CPU: no quarto
                // ponto (and rax,[r12+8]) o "je" seguinte depende delas.
                auto* thunk = dof_thunks + i * kThunkBytes;
                std::memcpy(thunk, dof_sites[i].bytes.data(), kDofLoadBytes);
                constexpr std::array<u8, 24> select{0x51, 0x48, 0xb9, 0, 0, 0, 0, 0, 0, 0, 0,
                    0x80, 0x39, 0x00, 0x74, 0x04, 0x48, 0x83, 0xe0, 0xf7, 0x59, 0x48, 0x85, 0xc0};
                auto* extra = thunk + kDofLoadBytes;
                std::memcpy(extra, select.data(), select.size());
                const auto disabled = reinterpret_cast<u64>(&g_disable_dof);
                std::memcpy(extra + 3, &disabled, sizeof(disabled));
                write_jump(extra + select.size(), elf.base() + dof_sites[i].offset + kDofLoadBytes);
            }
            DWORD old = 0;
            if (VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &old)) {
                FlushInstructionCache(GetCurrentProcess(), page, 4096);
                const auto install_jump = [&](u64 offset, size_t size, const u8* thunk) {
                    auto* at = elf.base() + offset;
                    write_jump(at, thunk);
                    std::fill(at + 5, at + size, 0x90);
                };
                for (size_t i = 0; patch_distance && i < std::size(sites); ++i) {
                    install_jump(sites[i].offset, sites[i].size, page + i * kThunkBytes);
                }
                for (size_t i = 0; patch_props && i < std::size(props_sites); ++i) {
                    install_jump(props_sites[i].offset, props_sites[i].size, props_thunks + i * kThunkBytes);
                }
                for (size_t i = 0; patch_dof && i < std::size(dof_sites); ++i) {
                    install_jump(dof_sites[i].offset, kDofLoadBytes, dof_thunks + i * kThunkBytes);
                }
                g_dof_supported = patch_dof;
                g_scene_distance_supported = patch_distance;
                g_props_distance_supported = patch_props;
            } else {
                VirtualFree(page, 0, MEM_RELEASE);
            }
        }
    }
    std::printf("[GRAPHICS] native options=%d dof=%d scene distance=%d prop distance=%d\n",
                g_native_confirm != nullptr, g_dof_supported, g_scene_distance_supported, g_props_distance_supported);
}

void SetWindowResolution(u32 width, u32 height) {
    g_window_width = width;
    g_window_height = height;
    HWND hwnd = static_cast<HWND>(WindowHandle());
    if (hwnd && !g_fullscreen) {
        RECT rect{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
        int win_w = rect.right - rect.left;
        int win_h = rect.bottom - rect.top;
        int screen_w = GetSystemMetrics(SM_CXSCREEN);
        int screen_h = GetSystemMetrics(SM_CYSCREEN);
        int x = (screen_w > win_w) ? (screen_w - win_w) / 2 : 0;
        int y = (screen_h > win_h) ? (screen_h - win_h) / 2 : 0;
        SetWindowPos(hwnd, nullptr, x, y, win_w, win_h, SWP_NOZORDER | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
    render::VulkanRenderer::Instance().RequestSwapchainRebuild();
}

namespace {

static void ApplyAndSaveVideoSettings() {
    if (g_menu_selected == kMenuMpRoom) { // 4.1: "SALA DO MULTIPLAYER (F4)"
        g_video_menu_open = false;
        ToggleMpRoomMenu();
        return;
    }
    if (g_menu_selected == kMenuMpJoin) { // 4.1: "ENTRAR NA SALA (F3)"
        g_video_menu_open = false;
        hle::videoout::OpenMpRoomDialog();
        return;
    }
    HWND hwnd = static_cast<HWND>(WindowHandle());

    // Resolution: both the window and internal render targets apply live!
    auto& renderer = render::VulkanRenderer::Instance();
    const int r = g_menu_items[kMenuRes].selected;
    if (r >= 0 && r < static_cast<int>(g_res_list.size())) {
        const MenuRes res = g_res_list[r];
        WriteLauncherIni(L"resolucao", ResIniValue(res).c_str());
        if (res.w != g_window_width || res.h != g_window_height) SetWindowResolution(res.w, res.h);
        renderer.SetRenderResolution(res.w, res.h);
    }

    // Target upscale resolution (applies live!)
    const int tr = g_menu_items[kMenuTargetRes].selected;
    if (tr >= 0 && tr < static_cast<int>(g_target_list.size())) {
        const MenuRes target = g_target_list[tr];
        WriteLauncherIni(L"resolucao_alvo", ResIniValue(target).c_str());
        renderer.SetTargetUpscaleResolution(target.w, target.h);
    }

    // Upscaler + Anti-aliasing + Render Scale (all apply live!)
    static const wchar_t* const kUpStr[] = {L"off", L"fsr1", L"fsr2", L"fsr3", L"fsr4", L"xess"};
    static const wchar_t* const kAaStr[] = {L"off", L"taa", L"fsraa", L"fsraa4", L"xessaa", L"spatial"};
    const int up = g_menu_items[kMenuUpscaler].selected;
    const int aa = g_menu_items[kMenuAA].selected;

    // Ao escolher um upscaler novo com escala nativa, sugere Qualidade (67%) quando a resolucao alvo nao for maior que a base.
    static constexpr int kScales[] = {50, 67, 75, 85, 100, 125, 150, 200};
    int rs = g_menu_items[kMenuRenderScale].selected;
    const bool fixed_target = tr > 0 && tr < static_cast<int>(g_target_list.size());
    const u32 target_w = fixed_target ? g_target_list[tr].w : g_window_width.load();
    const u32 target_h = fixed_target ? g_target_list[tr].h : g_window_height.load();
    u32 render_w = 0, render_h = 0;
    renderer.GetConfiguredRenderResolution(&render_w, &render_h);
    if (up && up != g_graphics_saved[kMenuUpscaler] && rs == 4 && rs == g_graphics_saved[kMenuRenderScale] &&
        target_w <= render_w && target_h <= render_h) {
        rs = 1;
        g_menu_items[kMenuRenderScale].selected = rs;
    }
    WriteLauncherIni(L"escala", std::to_wstring(kScales[rs]).c_str());
    renderer.SetRenderScale(static_cast<u32>(kScales[rs]));
    if (up >= 0 && up < 6) {
        WriteLauncherIni(L"upscaler", kUpStr[up]);
    }
    if (aa >= 0 && aa < static_cast<int>(std::size(kAaStr))) {
        WriteLauncherIni(L"antialiasing", kAaStr[aa]);
    }
    const bool use_xess = up == 5 || aa == 4;
    const int temporal = aa == 2 ? 3 : aa == 3 ? 4 : up >= 2 && up <= 4 ? up : 0;
    renderer.SetUpscaler(up == 1 ? 1 : 0, 0.25f);
    render::SetAntiAliasing(aa == 1 ? 1 : aa == 5 ? 2 : 0);
    if (use_xess) {
        render::SetXessUpscaler(true, aa == 4);
    } else {
        render::SetXessUpscaler(false, false);
        render::SetTemporalUpscaler(temporal, aa == 2 || aa == 3);
    }

    if (g_dof_supported) {
        g_disable_dof = g_menu_items[kMenuDepthOfField].selected != 0;
        WriteLauncherIni(L"profundidade_campo", g_disable_dof ? L"0" : L"1");
    }
    if (g_scene_distance_supported) {
        const int index = g_menu_items[kMenuSceneDistance].selected;
        g_scene_distance = kSceneDistances[index];
        WriteLauncherIni(L"distancia_cenario", std::to_wstring(index).c_str());
    }
    if (g_props_distance_supported) {
        const int index = g_menu_items[kMenuPropsDistance].selected;
        g_props_distance_squared = kPropDistanceSquared[index];
        WriteLauncherIni(L"distancia_objetos", std::to_wstring(index).c_str());
    }
    {
        const int level = kAnisotropyLevels[std::clamp(g_menu_items[kMenuAnisotropy].selected.load(), 0,
                                                       static_cast<int>(kAnisotropyLevels.size()) - 1)];
        render::SetAnisotropy(level);
        WriteLauncherIni(L"filtro_anisotropico", std::to_wstring(level).c_str());
    }
    for (const auto& [menu, slider] : {std::pair{kMenuGamma, kImgGamma}, std::pair{kMenuSharpness, kImgSharpness}}) {
        const int value = g_menu_items[menu].selected;
        if (g_graphics_saved[menu] != value) {
            const int index = slider - kImgBrightness;
            g_img_vals[index] = value;
            WriteLauncherIni(kImageSliders[index].ini_key, std::to_wstring(value).c_str());
            DetectImagePreset();
            SyncImageSettingsToRenderer();
        }
    }

    // HDR nativo: ligar / desligar refaz o swapchain; os niveis valem no quadro seguinte
    WriteLauncherIni(L"hdr", g_menu_items[kMenuHdr].selected == 1 ? L"1" : L"0");
    WriteLauncherIni(L"hdr_brilho_maximo", std::to_wstring(g_menu_items[kMenuHdrPeak].selected.load()).c_str());
    WriteLauncherIni(L"hdr_branco_papel", std::to_wstring(g_menu_items[kMenuHdrPaperWhite].selected.load()).c_str());
    ApplyHdrFromMenu();

    // Display mode
    const bool want_full = g_menu_items[kMenuDisplayMode].selected == 0;
    WriteLauncherIni(L"telacheia", want_full ? L"1" : L"0");
    if (hwnd) {
        SetFullscreen(hwnd, want_full);
    }

    // Frame rate: 30 / 60 / unlocked (up to the monitor's refresh, no tearing) / unlocked without VSync. Applies right away.
    const int f = g_menu_items[kMenuFps].selected;
    static const wchar_t* const kFpsStr[] = {L"30", L"60", L"livre", L"livre_sem_vsync"};
    if (f >= 0 && f < 4) {
        WriteLauncherIni(L"fps", kFpsStr[f]);
        WriteLauncherIni(L"fps60", f == 0 ? L"0" : f == 1 ? L"1" : L"2");
        auto& renderer = render::VulkanRenderer::Instance();
        if (g_force_60hz != (f != 0) || g_unlocked_fps != (f >= 2) || renderer.NoVsync() != (f == 3)) {
            SetForce60Hz(f != 0);
            SetUnlockedFps(f >= 2);
            renderer.SetUnlockedPresent(f >= 2);
            renderer.SetNoVsync(f == 3);
            renderer.RequestSwapchainRebuild();
        }
    }

    // FPS counter
    SetStatsOverlay(g_menu_items[kMenuFpsCounter].selected == 1);

    g_save_needs_xess_restart = (up == 5 || aa == 4) && !render::XessAvailable();
    g_save_needs_resolution_restart = false;
    for (size_t i = 0; i < g_graphics_saved.size(); ++i) g_graphics_saved[i] = g_menu_items[i].selected.load();
    g_save_confirm_timer = 90;
    if (g_graphics_from_options) return;

    // Controller icons
    static const char* const kIconsAnsi[] = {"auto", "ps4", "xboxone", "wiiu", "keyboard"};
    static const wchar_t* const kIconsStr[] = {L"auto", L"ps4", L"xboxone", L"wiiu", L"keyboard"};
    const int ic = g_menu_items[kMenuIcons].selected;
    if (ic >= 0 && ic < 5) {
        WriteLauncherIni(L"icones", kIconsStr[ic]);
        gnm::SetButtonIcons(kIconsAnsi[ic]);
    }

    // Trophy sound
    if (g_menu_items.size() > static_cast<size_t>(kMenuTrophySound)) {
        static const wchar_t* const kSoundStr[] = {L"auto", L"playstation", L"xbox", L"steam", L"off"};
        static const char* const kSoundAnsi[] = {"auto", "playstation", "xbox", "steam", "off"};
        const int ts = g_menu_items[kMenuTrophySound].selected;
        if (ts >= 0 && ts < 5) {
            WriteLauncherIni(L"trophy_sound", kSoundStr[ts]);
            auto& tm = hle::trophy::TrophyManager::Instance();
            tm.SetSoundType(kSoundAnsi[ts]);
            if (g_menu_selected == kMenuTrophySound) {
                tm.PlayPreviewSound();
            }
        }
    }

    // Reset trophies
    if (g_menu_items.size() > static_cast<size_t>(kMenuResetTrophies) && g_menu_selected == kMenuResetTrophies) {
        hle::trophy::TrophyManager::Instance().ResetTrophies();
        g_menu_items[kMenuResetTrophies].selected = 1;
    }

    // Popup style
    if (g_menu_items.size() > static_cast<size_t>(kMenuPopupStyle)) {
        const int ps = g_menu_items[kMenuPopupStyle].selected;
        if (ps >= 0 && ps < hle::trophy_popup::kStyleCount) {
            const std::string key = hle::trophy_popup::kStyleKeys[ps];
            WriteLauncherIni(L"popup_style", std::wstring(key.begin(), key.end()).c_str());
            hle::trophy::TrophyManager::Instance().SetPopupStyle(key);
        }
    }

    // Blank frequency
    if (g_menu_items.size() > static_cast<size_t>(kMenuBlankFreq)) {
        static const int kBlankHz[] = {900, 600, 300, 120, 60};
        static const wchar_t* const kBlankStr[] = {L"900", L"600", L"300", L"120", L"60"};
        const int bf = g_menu_items[kMenuBlankFreq].selected;
        if (bf >= 0 && bf < 5) {
            WriteLauncherIni(L"blank_frequency", kBlankStr[bf]);
            SetBlankFrequency(kBlankHz[bf]);
        }
    }

}

static void InitMenuDefaults() {
    static bool s_init = false;
    if (s_init) return;
    s_init = true;

    if (lang::Pt()) {
        g_menu_items[kMenuRes].label = "RESOLUCAO JANELA";
        g_menu_items[kMenuTargetRes].label = "RESOLUCAO ALVO (UPSCALE)";
        g_menu_items[kMenuRenderScale].label = "ESCALA DE RENDER";
        g_menu_items[kMenuUpscaler].label = "UPSCALER";
        g_menu_items[kMenuUpscaler].options = {"DESLIGADO", "FSR 1.0", "FSR 2", "FSR 3", "FSR 4", "INTEL XESS 3.0"};
        g_menu_items[kMenuAA].label = "ANTI-ALIASING";
        g_menu_items[kMenuAA].options = {"DESLIGADO", "TAA X16", "FSR 3 AA", "FSR 4 AA", "XESS NATIVE AA", "AA ESPACIAL"};
        g_menu_items[kMenuDepthOfField].label = "PROFUNDIDADE DE CAMPO";
        g_menu_items[kMenuDepthOfField].options = {"PADRAO DO JOGO", "DESLIGADA"};
        g_menu_items[kMenuSceneDistance].label = "DISTANCIA DA VEGETACAO";
        g_menu_items[kMenuPropsDistance].label = "DISTANCIA DOS OBJETOS";
        g_menu_items[kMenuAnisotropy].label = "FILTRO DE TEXTURAS";
        g_menu_items[kMenuAnisotropy].options = {"PADRAO DO JOGO", "ANISOTROPICO 2X", "ANISOTROPICO 4X", "ANISOTROPICO 8X",
                                                 "ANISOTROPICO 16X"};
        g_menu_items[kMenuDisplayMode].label = "MODO DE TELA";
        g_menu_items[kMenuDisplayMode].options = {"TELA CHEIA", "JANELA"};
        g_menu_items[kMenuFps].label = "TAXA DE QUADROS";
        g_menu_items[kMenuFps].options = {"30 FPS", "60 FPS", "ILIMITADO", "ILIMITADO SEM VSYNC"};
        g_menu_items[kMenuFpsCounter].label = "CONTADOR FPS (F10)";
        g_menu_items[kMenuFpsCounter].options = {"DESLIGADO", "LIGADO"};
        g_menu_items[kMenuGamma].label = "GAMA";
        g_menu_items[kMenuSharpness].label = "NITIDEZ";
        g_menu_items[kMenuHdr].label = "HDR";
        g_menu_items[kMenuHdr].options = {"DESLIGADO", "LIGADO"};
        g_menu_items[kMenuHdrPeak].label = "HDR BRILHO MAXIMO";
        g_menu_items[kMenuHdrPaperWhite].label = "HDR BRANCO DO PAPEL";
        g_menu_items[kMenuIcons].label = "ICONES DE CONTROLE";
        g_menu_items[kMenuIcons].options = {"AUTO", "PS4", "XBOX", "SWITCH", "TECLADO"};
        g_menu_items[kMenuTrophySound].label = "SOM DE CONQUISTA";
        g_menu_items[kMenuTrophySound].options = {"AUTO (DO ESTILO)", "PLAYSTATION", "XBOX", "STEAM", "DESLIGADO"};
        g_menu_items[kMenuResetTrophies].label = "REINICIAR CONQUISTAS";
        g_menu_items[kMenuResetTrophies].options = {"< APERTE ENTER >", "CONQUISTAS REINICIADAS!"};
        g_menu_items[kMenuPopupStyle].label = "ESTILO DO POP-UP";
        g_menu_items[kMenuPopupStyle].options = {"PS5", "PS4", "PS3", "XBOX ONE", "XBOX 360", "WII U", "STEAM", "SWITCH"};
        g_menu_items[kMenuBlankFreq].label = "FREQUENCIA BLANK";
        g_menu_items[kMenuBlankFreq].options = {"900 HZ (FLUIDO)", "600 HZ", "300 HZ", "120 HZ", "60 HZ"};
        g_menu_items[kMenuMpRoom].label = "SALA DO MULTIPLAYER (F4)";
        g_menu_items[kMenuMpRoom].options = {"< APERTE ENTER >"};
        g_menu_items[kMenuMpJoin].label = "ENTRAR NA SALA (F3)";
        g_menu_items[kMenuMpJoin].options = {"< APERTE ENTER >"};
    }
    const auto ini = GetLauncherIniPath();
    if (!ini.empty()) {
        wchar_t buf[64]{};

        GetPrivateProfileStringW(L"launcher", L"resolucao", L"1920x1080", buf, 64, ini.wstring().c_str());
        const int res = FindOrAddRes(g_res_list, buf);
        g_menu_items[kMenuRes].selected = res >= 0 ? res : kMenuResDefault;

        GetPrivateProfileStringW(L"launcher", L"resolucao_alvo", L"auto", buf, 64, ini.wstring().c_str());
        u32 tw = 0, th = 0;
        render::VulkanRenderer::Instance().GetTargetUpscaleResolution(&tw, &th);
        const std::wstring target_wstr = (tw && th) ? ResIniValue({tw, th}) : std::wstring(buf);
        const int target = FindOrAddRes(g_target_list, target_wstr.c_str());
        g_menu_items[kMenuTargetRes].selected = target >= 0 ? target : 0;

        static const wchar_t* const kScale[] = {L"50", L"67", L"75", L"85", L"100", L"125", L"150", L"200"};
        GetPrivateProfileStringW(L"launcher", L"escala", L"100", buf, 64, ini.wstring().c_str());
        g_menu_items[kMenuRenderScale].selected = 4;
        for (int i = 0; i < 8; ++i) {
            if (!_wcsicmp(buf, kScale[i])) {
                g_menu_items[kMenuRenderScale].selected = i;
            }
        }

        static const wchar_t* const kUp[] = {L"off", L"fsr1", L"fsr2", L"fsr3", L"fsr4", L"xess"};
        GetPrivateProfileStringW(L"launcher", L"upscaler", L"fsr1", buf, 64, ini.wstring().c_str());
        g_menu_items[kMenuUpscaler].selected = 1;
        for (int i = 0; i < 6; ++i) {
            if (!_wcsicmp(buf, kUp[i])) {
                g_menu_items[kMenuUpscaler].selected = i;
            }
        }

        GetPrivateProfileStringW(L"launcher", L"icones", L"auto", buf, 64, ini.wstring().c_str());
        if (wcsstr(buf, L"ps4") || wcsstr(buf, L"ps3")) g_menu_items[kMenuIcons].selected = 1;
        else if (wcsstr(buf, L"xbox")) g_menu_items[kMenuIcons].selected = 2;
        else if (wcsstr(buf, L"wiiu") || wcsstr(buf, L"switch")) g_menu_items[kMenuIcons].selected = 3;
        else if (wcsstr(buf, L"keyboard")) g_menu_items[kMenuIcons].selected = 4;
        else g_menu_items[kMenuIcons].selected = 0;

        GetPrivateProfileStringW(L"launcher", L"trophy_sound", L"auto", buf, 64, ini.wstring().c_str());
        if (!_wcsicmp(buf, L"playstation")) g_menu_items[kMenuTrophySound].selected = 1;
        else if (!_wcsicmp(buf, L"xbox")) g_menu_items[kMenuTrophySound].selected = 2;
        else if (!_wcsicmp(buf, L"steam")) g_menu_items[kMenuTrophySound].selected = 3;
        else if (!_wcsicmp(buf, L"off") || !_wcsicmp(buf, L"desligado")) g_menu_items[kMenuTrophySound].selected = 4;
        else g_menu_items[kMenuTrophySound].selected = 0;

        GetPrivateProfileStringW(L"launcher", L"popup_style", L"ps5", buf, 64, ini.wstring().c_str());
        char style[64]{};
        WideCharToMultiByte(CP_ACP, 0, buf, -1, style, sizeof(style), nullptr, nullptr);
        g_menu_items[kMenuPopupStyle].selected = std::max(0, hle::trophy_popup::StyleIndex(style));

        int bf = GetPrivateProfileIntW(L"launcher", L"blank_frequency", 900, ini.wstring().c_str());
        if (bf == 600) g_menu_items[kMenuBlankFreq].selected = 1;
        else if (bf == 300) g_menu_items[kMenuBlankFreq].selected = 2;
        else if (bf == 120) g_menu_items[kMenuBlankFreq].selected = 3;
        else if (bf == 60) g_menu_items[kMenuBlankFreq].selected = 4;
        else g_menu_items[kMenuBlankFreq].selected = 0;
        SetBlankFrequency(bf);
    }
    for (const MenuRes& r : g_res_list) {
        g_menu_items[kMenuRes].options.push_back(std::to_string(r.w) + "X" + std::to_string(r.h));
    }
    for (const MenuRes& r : g_target_list) {
        g_menu_items[kMenuTargetRes].options.push_back(r.w ? std::to_string(r.w) + "X" + std::to_string(r.h)
                                                           : std::string(lang::Pt() ? "AUTO (JANELA)" : "AUTO (WINDOW)"));
    }
    g_menu_items[kMenuDisplayMode].selected = g_start_fullscreen.load() || g_fullscreen ? 0 : 1;
    int major = 0;
    bool native = false;
    render::GetTemporalUpscaler(&major, &native);
    bool xess_on = false, xess_native = false;
    render::GetXessUpscaler(&xess_on, &xess_native);
    g_menu_items[kMenuUpscaler].selected = xess_on && !xess_native ? 5
        : major >= 2 && major <= 4 && !native ? major : render::VulkanRenderer::Instance().SpatialUpscaler();
    const int aa = render::GetAntiAliasing();
    g_menu_items[kMenuAA].selected = xess_native ? 4 : native ? (major == 4 ? 3 : 2) : aa == 1 ? 1 : aa == 2 ? 5 : 0;
    g_menu_items[kMenuFps].selected = !g_unlocked_fps.load() ? (g_force_60hz.load() ? 1 : 0)
                                                               : (render::VulkanRenderer::Instance().NoVsync() ? 3 : 2);
    g_menu_items[kMenuFpsCounter].selected = g_stats_overlay.load() ? 1 : 0;
    g_menu_items[kMenuDepthOfField].selected = g_disable_dof.load() ? 1 : 0;
    const auto dist = std::ranges::find(kSceneDistances, g_scene_distance.load());
    g_menu_items[kMenuSceneDistance].selected = dist == kSceneDistances.end() ? 0 : static_cast<int>(dist - kSceneDistances.begin());
    const auto prop = std::ranges::find(kPropDistanceSquared, g_props_distance_squared.load());
    g_menu_items[kMenuPropsDistance].selected = prop == kPropDistanceSquared.end() ? 0 : static_cast<int>(prop - kPropDistanceSquared.begin());
    const auto aniso = std::ranges::find(kAnisotropyLevels, render::GetAnisotropy());
    g_menu_items[kMenuAnisotropy].selected = aniso == kAnisotropyLevels.end() ? 4 : static_cast<int>(aniso - kAnisotropyLevels.begin());
    g_menu_items[kMenuGamma].selected = g_img_vals[kImgGamma - kImgBrightness];
    g_menu_items[kMenuSharpness].selected = g_img_vals[kImgSharpness - kImgBrightness];
    const render::HdrSettings hdr = render::GetHdrSettings();
    g_menu_items[kMenuHdr].selected = hdr.enabled ? 1 : 0;
    g_menu_items[kMenuHdrPeak].selected = static_cast<int>(hdr.peak_nits + 0.5f);
    g_menu_items[kMenuHdrPaperWhite].selected = static_cast<int>(hdr.paper_white_nits + 0.5f);
    for (size_t i = 0; i < g_graphics_saved.size(); ++i) g_graphics_saved[i] = g_menu_items[i].selected.load();
}

} // namespace

void LoadImageSettingsFromIni() {
    static bool s_loaded = false;
    if (s_loaded) {
        return;
    }
    s_loaded = true;
    const std::filesystem::path ini = GetLauncherIniPath();
    if (!ini.empty()) {
        const std::wstring wini = ini.wstring();
        for (int i = 0; i < kImageSliderCount; ++i) {
            const auto& def = kImageSliders[i];
            const int v = GetPrivateProfileIntW(L"launcher", def.ini_key, def.def_val, wini.c_str());
            g_img_vals[i] = std::clamp(v, def.min_val, def.max_val);
        }
        wchar_t side[16]{};
        GetPrivateProfileStringW(L"launcher", L"img_lado", L"right", side, 16, wini.c_str());
        g_img_dock_left = (_wcsicmp(side, L"left") == 0);
    }
    DetectImagePreset();
    SyncImageSettingsToRenderer();
}

void FlushImageSettingsIni() {
    if (g_img_ini_dirty) {
        SaveImageSettingsToIni(false, false);
    }
}

static void CloseImageMenuInternal() {
    if (g_image_menu_open.exchange(false)) {
        FlushImageSettingsIni();
    }
}

static void SwitchVideoImageTab(bool to_image) {
    InitMenuDefaults();
    if (to_image) {
        g_video_menu_open = false;
        g_achievements_overlay_open = false;
        g_logs_overlay_open = false;
        g_mp_panel_open = false;
        g_image_menu_open = true;
        log::Tagged("IMAGE-MENU", "open (tab)");
    } else {
        CloseImageMenuInternal();
        g_achievements_overlay_open = false;
        g_logs_overlay_open = false;
        g_mp_panel_open = false;
        g_video_menu_open = true;
        log::Tagged("VIDEO-MENU", "open (tab)");
    }
}

static void PreviewCurrentTrophySound() {
    static const char* const kSoundAnsi[] = {"auto", "playstation", "xbox", "steam", "off"};
    const int sel = g_menu_items[kMenuTrophySound].selected;
    if (sel >= 0 && sel < 5) {
        auto& tm = hle::trophy::TrophyManager::Instance();
        tm.SetSoundType(kSoundAnsi[sel]);
        tm.PlayPreviewSound();
    }
}

static int VideoMenuItemCount() {
    return g_graphics_from_options.load() ? kMenuGraphicsLast + 1 : kMenuCount;
}

std::string VideoMenuValue(int index, bool pt) {
    if ((index == kMenuDepthOfField && !g_dof_supported) || (index == kMenuSceneDistance && !g_scene_distance_supported) ||
        (index == kMenuPropsDistance && !g_props_distance_supported)) {
        return pt ? "Indisponível" : "Unavailable";
    }
    const auto& item = g_menu_items[index];
    if (index == kMenuHdrPeak || index == kMenuHdrPaperWhite) {
        return "< " + std::to_string(item.selected.load()) + " NITS >";
    }
    if (index == kMenuHdr && item.selected == 1 && render::GetHdrState() == render::HdrState::kUnsupported) {
        // ligado, mas o Windows esta em SDR nesta tela (ou o driver nao oferece HDR)
        return pt ? "< LIGADO (TELA EM SDR) >" : "< ON (DISPLAY IN SDR) >";
    }
    const std::string option = (index == kMenuGamma || index == kMenuSharpness)
        ? std::to_string(item.selected.load()) + "%" : item.options[item.selected];
    return "< " + option + " >";
}

static void StepVideoMenuOption(int delta) {
    if ((g_menu_selected == kMenuDepthOfField && !g_dof_supported) ||
        (g_menu_selected == kMenuSceneDistance && !g_scene_distance_supported) ||
        (g_menu_selected == kMenuPropsDistance && !g_props_distance_supported)) return;
    if (g_menu_selected < 0 || g_menu_selected >= static_cast<int>(g_menu_items.size())) return;
    auto& item = g_menu_items[g_menu_selected];
    if (g_menu_selected == kMenuGamma || g_menu_selected == kMenuSharpness) {
        const auto& slider = kImageSliders[(g_menu_selected == kMenuGamma ? kImgGamma : kImgSharpness) - kImgBrightness];
        item.selected = std::clamp(item.selected.load() + delta * slider.step, slider.min_val, slider.max_val);
        return;
    }
    if (g_menu_selected == kMenuHdrPeak) { // passos de 50 nits ate 2000, depois de 250
        const int value = item.selected.load();
        const int step = (delta > 0 ? value >= 2000 : value > 2000) ? 250 : 50;
        item.selected = std::clamp((value + delta * step) / 50 * 50, kHdrPeakMin, kHdrPeakMax);
        return;
    }
    if (g_menu_selected == kMenuHdrPaperWhite) {
        item.selected = std::clamp((item.selected.load() + delta * 10) / 10 * 10, kHdrWhiteMin, kHdrWhiteMax);
        return;
    }
    const int count = static_cast<int>(item.options.size());
    if (count <= 0) return;
    item.selected = ((item.selected + delta) % count + count) % count;
    // O mesmo quadro so pode passar por um AA temporal.
    if (g_menu_selected == kMenuUpscaler && ((item.selected >= 2 && g_menu_items[kMenuAA].selected == 1) ||
        (item.selected > 0 && g_menu_items[kMenuAA].selected >= 2 && g_menu_items[kMenuAA].selected <= 4))) {
        g_menu_items[kMenuAA].selected = 0;
    }
    if (g_menu_selected == kMenuAA && ((item.selected >= 2 && item.selected <= 4) ||
        (item.selected == 1 && g_menu_items[kMenuUpscaler].selected >= 2))) {
        g_menu_items[kMenuUpscaler].selected = 0;
    }
    if (g_menu_selected == kMenuPopupStyle) {
        if (item.selected >= 0 && item.selected < hle::trophy_popup::kStyleCount) {
            hle::trophy::TrophyManager::Instance().SetPopupStyle(hle::trophy_popup::kStyleKeys[item.selected]);
            hle::trophy::TrophyManager::Instance().PlayPreviewSound();
        }
    } else if (g_menu_selected == kMenuTrophySound) {
        PreviewCurrentTrophySound();
    }
}

// ---- 4.1: sala do multiplayer (quem esta, trancar, expulsar) ----
namespace {

struct MpRow {
    int id = 0; // 0 = a linha "trancar sala" (so para o dono)
    std::string name;
    bool self = false;
};

bool MpIsOwner() {
    if (!runtime::multiplayer::Enabled()) return true;
    const int self = runtime::mp_net::SelfId();
    if (!self) return true;
    const int owner = runtime::mp_net::OwnerId();
    if (owner == self || owner == 0) return true;
    if (runtime::mp_net::Peers().empty()) return true; // sozinho na sala: e o dono
    return false;
}

// Fase 83: linhas do painel. id > 0: jogador na sala; id <= kMpLeftBase: jogador que saiu; o resto: opcoes.
enum MpOption {
    kMpOptLock = 0,
    kMpOptJoin = -1,
    kMpOptFollow = -2,
    kMpOptP2P = -3,
    kMpOptCreate = -4,
    kMpOptInvite = -5,
    kMpOptLeave = -6,
    kMpOptChat = -7,
    kMpOptPlayerMode = -8,
    kMpOptHostSave = -9, // 4.5.4: usar o save da campanha do dono
    kMpLeftBase = -100,
};

bool MpIsOption(int id) { return id <= 0 && id > kMpLeftBase; }
bool MpIsToggle(int id) {
    return id == kMpOptLock || id == kMpOptFollow || id == kMpOptP2P || id == kMpOptPlayerMode || id == kMpOptHostSave;
}


void MpLoadOptions() { // 4.1.1 / Fase 82 / 4.4.23: opcoes guardadas no launcher.ini
    static bool loaded = false;
    if (loaded) return;
    loaded = true;
    const std::filesystem::path ini = GetLauncherIniPath();
    if (!ini.empty()) {
        runtime::multiplayer::SetFollowOwner(GetPrivateProfileIntW(L"launcher", L"mp_seguir", 1, ini.wstring().c_str()) != 0);
        runtime::multiplayer::SetUseHostSave(GetPrivateProfileIntW(L"launcher", L"mp_save_dono", 1, ini.wstring().c_str()) != 0);
        runtime::mp_net::SetP2P(GetPrivateProfileIntW(L"launcher", L"mp_p2p", 1, ini.wstring().c_str()) != 0);
        if (!std::getenv("LD_MP_PLAYERMODE")) {
            runtime::multiplayer::SetPlayerMode(GetPrivateProfileIntW(L"launcher", L"mp_playermode", 1, ini.wstring().c_str()) != 0);
        }
    }
}

std::vector<MpRow> MpRows() {
    MpLoadOptions();
    const bool pt = lang::Pt();
    const bool online = runtime::multiplayer::Enabled() && !runtime::multiplayer::Leaving();
    std::vector<MpRow> rows;
    const int self = runtime::mp_net::SelfId();
    if (self) {
        rows.push_back({self, runtime::mp_net::SelfName(), true});
    } else {
        std::string name = runtime::mp_net::SelfName();
        if (name.empty()) name = "Player1";
        rows.push_back({1, name, true});
    }
    if (online) {
        for (const auto& p : runtime::mp_net::Peers()) {
            if (p.id != self && !p.name.empty()) rows.push_back({p.id, p.name, false});
        }
        const auto left = runtime::mp_net::LeftPlayers(); // os 4 que sairam por ultimo
        std::vector<int> order(left.size());
        for (size_t i = 0; i < left.size(); ++i) order[i] = static_cast<int>(i);
        std::sort(order.begin(), order.end(), [&](int a, int b) { return left[a].second > left[b].second; });
        for (size_t i = 0; i < order.size() && i < 4; ++i) rows.push_back({kMpLeftBase - order[i], left[order[i]].first, false});
        rows.push_back({kMpOptChat, pt ? "ESCREVER NO CHAT (C)" : "WRITE IN THE CHAT (C)", false});
    }
    rows.push_back({kMpOptP2P, pt ? "CONEXAO DIRETA (P2P)" : "DIRECT CONNECTION (P2P)", false});
    rows.push_back({kMpOptFollow, pt ? "SEGUIR O DONO (CAMPANHA JUNTO)" : "FOLLOW THE OWNER (CAMPAIGN)", false});
    rows.push_back({kMpOptHostSave, pt ? "USAR SAVE DA CAMPANHA DO DONO" : "USE THE OWNER'S CAMPAIGN SAVE", false});
    rows.push_back({kMpOptPlayerMode, pt ? "CONTROLE DE JOGADOR (PLAYERMODE)" : "PLAYER CONTROL (PLAYERMODE)", false});
    if (online && MpIsOwner()) rows.push_back({kMpOptLock, pt ? "TRANCAR A REDE" : "LOCK THE NETWORK", false});
    rows.push_back({kMpOptCreate, pt ? "CRIAR REDE NOVA" : "CREATE A NEW NETWORK", false});
    rows.push_back({kMpOptJoin, pt ? "ENTRAR EM UMA REDE (F3)" : "JOIN A NETWORK (F3)", false});
    if (online) {
        rows.push_back({kMpOptInvite, pt ? "COPIAR CONVITE (CODIGO E SENHA)" : "COPY INVITE (CODE AND PASSWORD)", false});
        rows.push_back({kMpOptLeave, pt ? "SAIR DA REDE" : "LEAVE THE NETWORK", false});
    }
    return rows;
}

void MpToggleFollow() {
    const bool next = !runtime::multiplayer::FollowOwnerEnabled();
    runtime::multiplayer::SetFollowOwner(next);
    WriteLauncherIni(L"mp_seguir", next ? L"1" : L"0");
}

void MpToggleHostSave() { // 4.5.4
    const bool next = !runtime::multiplayer::UseHostSaveEnabled();
    runtime::multiplayer::SetUseHostSave(next);
    WriteLauncherIni(L"mp_save_dono", next ? L"1" : L"0");
}

void MpTogglePlayerMode() { // 4.4.23
    const bool next = !runtime::multiplayer::PlayerModeEnabled();
    runtime::multiplayer::SetPlayerMode(next);
    WriteLauncherIni(L"mp_playermode", next ? L"1" : L"0");
}

void MpToggleP2P() { // Fase 82
    const bool next = !runtime::mp_net::P2PEnabled();
    runtime::mp_net::SetP2P(next);
    WriteLauncherIni(L"mp_p2p", next ? L"1" : L"0");
}

void MpFlash(const std::string& text) {
    g_mp_flash = text;
    g_mp_flash_time = std::chrono::steady_clock::now();
}

void MpMove(int delta) {
    const int n = static_cast<int>(MpRows().size());
    if (n > 0) g_mp_selected = (g_mp_selected + delta + n) % n;
    g_mp_kick_id = 0;
    g_mp_leave_armed = false;
}

// Convite para colar no Discord/WhatsApp: codigo, senha e servidor (so se nao for o publico).
void MpCopyInvite() {
    const bool pt = lang::Pt();
    const std::string room = runtime::mp_net::RoomCode();
    const std::string live_pass = runtime::mp_net::RoomPassword(); // a da sala em que esta (pode ter vindo da linha de comando)
    const std::wstring pass(live_pass.begin(), live_pass.end());
    const std::wstring server = ReadLauncherIni(L"mp_servidor", L"");
    std::wstring text = pt ? L"LEGO Dimensions PC - multiplayer\r\nCódigo da sala: " : L"LEGO Dimensions PC - multiplayer\r\nRoom code: ";
    text += std::wstring(room.begin(), room.end());
    text += pt ? L"\r\nSenha: " : L"\r\nPassword: ";
    text += pass.empty() ? (pt ? L"(sem senha)" : L"(none)") : pass;
    if (!server.empty() && server.find(L"lego-dimensions-mp-server.onrender.com") == std::wstring::npos) {
        text += pt ? L"\r\nServidor: " : L"\r\nServer: ";
        text += server;
    }
    text += pt ? L"\r\nNo jogo: F3 > código e senha > Entrar na Sala" : L"\r\nIn game: F3 > code and password > Join Room";
    bool ok = false;
    if (OpenClipboard(static_cast<HWND>(WindowHandle()))) {
        EmptyClipboard();
        const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
        if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
            std::memcpy(GlobalLock(mem), text.c_str(), bytes);
            GlobalUnlock(mem);
            ok = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
            if (!ok) GlobalFree(mem);
        }
        CloseClipboard();
    }
    MpFlash(ok ? (pt ? "CONVITE COPIADO: COLE NO DISCORD / WHATSAPP" : "INVITE COPIED: PASTE IT IN DISCORD / WHATSAPP")
               : (pt ? "NAO DEU PARA COPIAR (AREA DE TRANSFERENCIA OCUPADA)" : "COULD NOT COPY (CLIPBOARD BUSY)"));
}

// 4.5: chat direto (estilo Minecraft): a tecla C abre a barra de texto no jogo, sem precisar do painel F4.
bool MpStartChat() {
    if (!runtime::multiplayer::Enabled() || runtime::multiplayer::Leaving()) return false;
    g_mp_chat_typing = true;
    g_mp_chat_buf.clear();
    return true;
}

// Enter: manda o texto para a sala e fecha a barra (painel aberto ou chat direto).
void MpSubmitChat() {
    if (!g_mp_chat_buf.empty()) runtime::mp_net::SendChat(g_mp_chat_buf);
    g_mp_chat_buf.clear();
    g_mp_chat_typing = false;
}

// Esc: joga o texto fora e fecha a barra.
void MpCancelChat() {
    g_mp_chat_buf.clear();
    g_mp_chat_typing = false;
}

// Enter (ou X) na linha escolhida; `kick` = Delete (ou quadrado): expulsar o jogador escolhido (so o dono).
void MpActivate(bool kick = false) {
    const std::vector<MpRow> rows = MpRows();
    if (g_mp_selected < 0 || g_mp_selected >= static_cast<int>(rows.size())) return;
    const MpRow& row = rows[g_mp_selected];
    const bool pt = lang::Pt();
    const auto now = std::chrono::steady_clock::now();
    switch (row.id) {
    case kMpOptJoin:
        g_mp_panel_open = false;
        hle::videoout::OpenMpRoomDialog(false);
        return;
    case kMpOptCreate:
        g_mp_panel_open = false;
        hle::videoout::OpenMpRoomDialog(true);
        return;
    case kMpOptFollow:
        MpToggleFollow();
        return;
    case kMpOptPlayerMode:
        MpTogglePlayerMode();
        return;
    case kMpOptHostSave:
        MpToggleHostSave();
        return;
    case kMpOptP2P:
        MpToggleP2P();
        return;
    case kMpOptChat:
        MpStartChat();
        return;
    case kMpOptInvite:
        MpCopyInvite();
        return;
    case kMpOptLeave:
        if (g_mp_leave_armed && now - g_mp_leave_time < std::chrono::seconds(4)) {
            g_mp_leave_armed = false;
            runtime::multiplayer::Disconnect();
            log::Tagged("MP", "left the network from the panel");
            MpFlash(pt ? "SAINDO DA REDE..." : "LEAVING THE NETWORK...");
            g_mp_selected = 0;
        } else {
            g_mp_leave_armed = true;
            g_mp_leave_time = now;
        }
        return;
    case kMpOptLock:
        if (MpIsOwner()) runtime::mp_net::SetRoomLocked(!runtime::mp_net::RoomLocked());
        return;
    default:
        break;
    }
    if (row.self || row.id <= kMpLeftBase) return;
    if (!kick) { // teste de ping (como o "Ping" do Radmin)
        runtime::mp_net::PingPeer(row.id);
        MpFlash((pt ? "TESTANDO O PING COM " : "PINGING ") + row.name + "...");
        return;
    }
    if (!MpIsOwner()) {
        MpFlash(pt ? "SO O DONO DA REDE PODE EXPULSAR" : "ONLY THE NETWORK OWNER CAN KICK");
        return;
    }
    if (g_mp_kick_id == row.id && now - g_mp_kick_time < std::chrono::seconds(4)) {
        runtime::mp_net::Kick(row.id);
        log::Tagged("MP", "kicked %s from the room", row.name.c_str());
        g_mp_kick_id = 0;
        g_mp_selected = 0;
    } else {
        g_mp_kick_id = row.id; // de novo em ate 4 s confirma
        g_mp_kick_time = now;
    }
}

// Teclado do Windows (cp1252) -> o que a fonte do painel desenha: acentos viram a letra sem acento.
char MpFoldChar(unsigned char c) {
    if (c >= 32 && c < 127) return static_cast<char>(c);
    static const char kHigh[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYPsaaaaaaaceeeeiiiidnooooo/ouuuuypy";
    if (c >= 0xC0) return kHigh[c - 0xC0];
    return 0;
}

std::string MpUpper(const std::string& text) {
    std::string out;
    for (char ch : text) out += static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return out;
}

// Recusa definitiva do servidor, em texto para a tela (vazio = nenhuma)
std::string MpRefusedText() {
    const std::string code = runtime::mp_net::RefusedCode();
    const bool pt = lang::Pt();
    if (code == "senha") return pt ? "MULTIPLAYER: SENHA ERRADA (CONFIRA NO LAUNCHER)" : "MULTIPLAYER: WRONG ROOM PASSWORD (CHECK THE LAUNCHER)";
    if (code == "trancada") return pt ? "MULTIPLAYER: A SALA ESTA TRANCADA" : "MULTIPLAYER: THE ROOM IS LOCKED";
    if (code == "expulso") return pt ? "MULTIPLAYER: VOCE FOI EXPULSO DA SALA" : "MULTIPLAYER: YOU WERE KICKED FROM THE ROOM";
    if (code == "cheia") return pt ? "MULTIPLAYER: A SALA ESTA CHEIA (16)" : "MULTIPLAYER: THE ROOM IS FULL (16)";
    if (code == "versao") return pt ? "MULTIPLAYER: O SERVIDOR E DE OUTRA VERSAO" : "MULTIPLAYER: THE SERVER IS A DIFFERENT VERSION";
    return {};
}

// ---- Dialogo Win32 de configuracao / entrada de sala (F3) ----
static HWND s_mp_dialog = nullptr;
static HWND s_mp_edits[4] = {}; // servidor, sala, nome, senha
static bool s_mp_dialog_new = false; // 4.5.4: a janela aberta e "criar rede nova"
static HBRUSH s_mp_bg_brush = nullptr;
static HBRUSH s_mp_field_brush = nullptr;
static HFONT s_mp_font = nullptr;
static HFONT s_mp_bold_font = nullptr;

enum InGameMpId {
    kInGameMpSave = 1001,
    kInGameMpCancel = 1002,
    kInGameMpNewRoom = 1003,
    kInGameMpSaved = 1004, // Fase 83: redes salvas
    kInGameMpLeave = 1005, // 4.4.5: sair da rede pelo F3
    kInGameMpEdit = 1100
};
static HWND s_mp_saved = nullptr;
static HWND s_mp_status = nullptr; // 4.4.5: linha de estado (fora da rede / na rede / motivo da falha)
static bool s_mp_status_bad = false;

static std::wstring Widen(const std::string& s) { // UTF-8 -> UTF-16 (aviso/erro do multiplayer)
    if (s.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(size, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), size);
    return out;
}

// 4.4.5: o que a janela mostra em cima (antes ela nao dizia nada e o painel F4 so dizia "fora da rede")
static std::wstring MpDialogStatus(bool pt, bool* bad) {
    *bad = false;
    if (runtime::multiplayer::Leaving()) {
        *bad = true;
        return pt ? L"SAINDO DA REDE..." : L"LEAVING THE NETWORK...";
    }
    if (!runtime::multiplayer::Enabled()) {
        const std::string error = runtime::multiplayer::LastError();
        if (!error.empty()) {
            *bad = true;
            return (pt ? L"NAO CONECTOU: " : L"COULD NOT CONNECT: ") + Widen(error);
        }
        return pt ? L"FORA DA REDE - crie uma rede nova abaixo ou entre com um codigo"
                  : L"OFFLINE - create a new network below or join with a code";
    }
    const std::string room = runtime::mp_net::RoomCode();
    std::wstring text = (pt ? L"NA REDE " : L"IN NETWORK ") + Widen(room);
    if (runtime::mp_net::SelfId() && runtime::mp_net::OwnerId() == runtime::mp_net::SelfId()) text += pt ? L" - VOCE E O DONO" : L" - YOU ARE THE OWNER";
    if (runtime::mp_net::RoomLocked()) text += pt ? L" (TRANCADA)" : L" (LOCKED)";
    return text;
}

// Teclas dentro dos campos: Esc cancela, Enter entra, Tab anda (sem isso o dialogo nao responde a teclado nenhum).
static LRESULT CALLBACK InGameMpChildProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_KEYDOWN) {
        if (wp == VK_ESCAPE) {
            PostMessageW(s_mp_dialog, WM_COMMAND, MAKEWPARAM(kInGameMpCancel, BN_CLICKED), 0);
            return 0;
        }
        if (wp == VK_RETURN) {
            PostMessageW(s_mp_dialog, WM_COMMAND, MAKEWPARAM(kInGameMpSave, BN_CLICKED), 0);
            return 0;
        }
        if (wp == VK_TAB) {
            const bool back = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (HWND next = GetNextDlgTabItem(s_mp_dialog, hwnd, back)) SetFocus(next);
            return 0;
        }
    }
    const auto original = reinterpret_cast<WNDPROC>(GetPropW(hwnd, L"mp_orig_proc"));
    return CallWindowProcW(original, hwnd, msg, wp, lp);
}

static void MpCatchKeys(HWND control) {
    if (!control) return;
    const auto original = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(control, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(InGameMpChildProc)));
    SetPropW(control, L"mp_orig_proc", reinterpret_cast<HANDLE>(original));
}

// Fase 83: redes salvas (como a lista de redes do Radmin): mp_rede1..8 = "CODIGO<tab>SENHA" no launcher.ini
struct SavedNetwork {
    std::wstring code, pass;
};

static std::vector<SavedNetwork> LoadSavedNetworks() {
    std::vector<SavedNetwork> out;
    for (int i = 1; i <= 8; ++i) {
        const std::wstring v = ReadLauncherIni((L"mp_rede" + std::to_wstring(i)).c_str(), L"");
        if (v.empty()) continue;
        const size_t tab = v.find(L'\t');
        out.push_back({v.substr(0, tab), tab == std::wstring::npos ? L"" : v.substr(tab + 1)});
    }
    return out;
}

static void RememberNetwork(const std::wstring& code, const std::wstring& pass) {
    if (code.empty()) return;
    std::vector<SavedNetwork> list = LoadSavedNetworks();
    std::erase_if(list, [&](const SavedNetwork& n) { return n.code == code; });
    list.insert(list.begin(), {code, pass});
    const std::filesystem::path ini = GetLauncherIniPath();
    for (int i = 1; i <= 8; ++i) {
        const std::wstring key = L"mp_rede" + std::to_wstring(i);
        if (i <= static_cast<int>(list.size())) {
            WriteLauncherIni(key.c_str(), (list[i - 1].code + L"\t" + list[i - 1].pass).c_str());
        } else if (!ini.empty()) {
            WritePrivateProfileStringW(L"launcher", key.c_str(), nullptr, ini.wstring().c_str()); // sem chave vazia
        }
    }
}

static std::wstring CleanInGameRoom(std::wstring room) {
    std::wstring out;
    for (wchar_t c : room) {
        if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - 32);
        if ((c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9')) out += c;
    }
    if (out.size() > 12) out.resize(12);
    return out;
}

static std::wstring GetWindowTextString(HWND hwnd) {
    if (!hwnd) return {};
    int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) return {};
    std::wstring str(len + 1, 0);
    GetWindowTextW(hwnd, str.data(), len + 1);
    str.resize(len);
    return str;
}

static LRESULT CALLBACK InGameMpProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CTLCOLORSTATIC: {
        HDC dc = reinterpret_cast<HDC>(wp);
        SetBkMode(dc, TRANSPARENT);
        const HWND control = reinterpret_cast<HWND>(lp);
        if (control == s_mp_status) { // 4.4.5: estado em cor (vermelho = falhou, ciano = na rede, cinza = fora)
            SetTextColor(dc, s_mp_status_bad ? RGB(255, 120, 110)
                                             : (runtime::multiplayer::Enabled() ? RGB(120, 220, 255) : RGB(150, 158, 172)));
        } else {
            SetTextColor(dc, RGB(225, 230, 240));
        }
        return reinterpret_cast<LRESULT>(s_mp_bg_brush);
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = reinterpret_cast<HDC>(wp);
        SetBkColor(dc, RGB(34, 40, 52));
        SetTextColor(dc, RGB(245, 245, 245));
        return reinterpret_cast<LRESULT>(s_mp_field_brush);
    }
    case WM_CTLCOLORBTN: {
        return reinterpret_cast<LRESULT>(s_mp_bg_brush);
    }
    case WM_COMMAND: {
        const int id = LOWORD(wp);        if (id == kInGameMpSaved && HIWORD(wp) == CBN_SELCHANGE) { // escolheu uma rede salva
            const int sel = static_cast<int>(SendMessageW(s_mp_saved, CB_GETCURSEL, 0, 0)) - 1; // item 0 = "escolha..."
            const std::vector<SavedNetwork> list = LoadSavedNetworks();
            if (sel >= 0 && sel < static_cast<int>(list.size())) {
                SetWindowTextW(s_mp_edits[1], list[sel].code.c_str());
                SetWindowTextW(s_mp_edits[3], list[sel].pass.c_str());
            }
            return 0;
        }
        if (id == kInGameMpLeave) { // 4.4.5: sair da rede pelo proprio F3
            runtime::multiplayer::Disconnect();
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == kInGameMpNewRoom) {
            static const wchar_t kChars[] = L"ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
            std::wstring code;
            unsigned char random[8] = {};
            BCryptGenRandom(nullptr, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
            for (unsigned char r : random) code += kChars[r % 32];
            SetWindowTextW(s_mp_edits[1], code.c_str());
        } else if (id == kInGameMpSave || id == IDOK) {
            std::wstring server = GetWindowTextString(s_mp_edits[0]);
            std::erase(server, L'"');
            std::erase(server, L' ');
            if (server.empty()) server = L"wss://lego-dimensions-mp-server.onrender.com";
            std::wstring room = CleanInGameRoom(GetWindowTextString(s_mp_edits[1]));
            std::wstring name = GetWindowTextString(s_mp_edits[2]);
            std::erase(name, L'"');
            if (name.empty()) name = L"Jogador";
            std::wstring pass = GetWindowTextString(s_mp_edits[3]);
            std::erase(pass, L'"');
            std::erase(pass, L'|');

            WriteLauncherIni(L"multiplayer", L"1");
            WriteLauncherIni(L"mp_servidor", server.c_str());
            WriteLauncherIni(L"mp_sala", room.c_str());
            WriteLauncherIni(L"mp_nome", name.c_str());
            WriteLauncherIni(L"mp_senha", pass.c_str());
            RememberNetwork(room, pass);

            const std::string s_server = Narrow(server);
            const std::string s_room = Narrow(room);
            const std::string s_name = Narrow(name);
            const std::string s_pass = Narrow(pass);

            runtime::multiplayer::SetRoomCreator(s_mp_dialog_new); // 4.5.4: quem criou a sala nunca troca de save
            if (!runtime::multiplayer::Connect(s_server, s_room, s_name, s_pass)) {
                // 4.4.5: nao fecha a janela em silencio: mostra o motivo (antes o F4 so dizia "fora da rede")
                bool bad = false;
                SetWindowTextW(s_mp_status, MpDialogStatus(lang::Pt(), &bad).c_str());
                s_mp_status_bad = true;
                InvalidateRect(s_mp_status, nullptr, TRUE);
                MessageBeep(MB_ICONWARNING);
                return 0;
            }
            DestroyWindow(hwnd);

            if (!g_mp_panel_open.load()) {
                ToggleMpRoomMenu();
            }
        } else if (id == kInGameMpCancel || id == IDCANCEL) {
            DestroyWindow(hwnd);
        }
        return 0;
    }
    case WM_KEYDOWN: // 4.4.5: Esc fecha, Enter entra (antes o dialogo nao respondia a teclado)
        if (wp == VK_ESCAPE) {
            DestroyWindow(hwnd);
            return 0;
        }
        if (wp == VK_RETURN) {
            SendMessageW(hwnd, WM_COMMAND, MAKEWPARAM(kInGameMpSave, BN_CLICKED), 0);
            return 0;
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        s_mp_dialog = nullptr;
        s_mp_saved = nullptr;
        s_mp_status = nullptr;
        if (HWND game = static_cast<HWND>(WindowHandle())) {
            SetForegroundWindow(game);
            SetFocus(game);
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

void OpenMpRoomDialog(bool new_network) {
    s_mp_dialog_new = new_network;
    if (s_mp_dialog && IsWindow(s_mp_dialog)) {
        SetForegroundWindow(s_mp_dialog);
        return;
    }
    g_video_menu_open = false;
    g_achievements_overlay_open = false;
    g_logs_overlay_open = false;

    static bool s_registered = false;
    if (!s_registered) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = InGameMpProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        s_mp_bg_brush = CreateSolidBrush(RGB(20, 24, 32));
        s_mp_field_brush = CreateSolidBrush(RGB(34, 40, 52));
        wc.hbrBackground = s_mp_bg_brush;
        wc.lpszClassName = L"LegoDimensionsInGameMpDialog";
        RegisterClassExW(&wc);
        s_registered = true;
    }
    if (!s_mp_font) {
        s_mp_font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        s_mp_bold_font = CreateFontW(-16, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                    OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    }

    const int dlg_w = 520;
    const int dlg_h = 500; // 4.4.5: linha de estado + botao de sair
    HWND parent = static_cast<HWND>(WindowHandle());
    // 4.4.6: 520x500 e a AREA CLIENTE. Antes o tamanho era do quadro inteiro e a barra de titulo/bordas comia
    // ~35 px: os botoes de baixo ficavam cortados e nao dava para clicar em "Criar e Entrar".
    const DWORD dlg_style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN | WS_VISIBLE;
    const DWORD dlg_ex = WS_EX_DLGMODALFRAME | WS_EX_TOPMOST;
    RECT frame{0, 0, dlg_w, dlg_h};
    AdjustWindowRectEx(&frame, dlg_style, FALSE, dlg_ex);
    const int win_w = frame.right - frame.left, win_h = frame.bottom - frame.top;
    RECT prc{100, 100, 100 + win_w, 100 + win_h};
    if (parent) GetWindowRect(parent, &prc);
    const int x = prc.left + ((prc.right - prc.left) - win_w) / 2 - frame.left;
    const int y = prc.top + ((prc.bottom - prc.top) - win_h) / 2 - frame.top;

    const bool pt = lang::Pt();
    s_mp_dialog = CreateWindowExW(dlg_ex, L"LegoDimensionsInGameMpDialog",
                                  pt ? L"Sala do Multiplayer (F3)" : L"Multiplayer Room (F3)",
                                  dlg_style, x, y, win_w, win_h, parent, nullptr, GetModuleHandleW(nullptr), nullptr);

    BOOL dark = TRUE;
    DwmSetWindowAttribute(s_mp_dialog, 20, &dark, sizeof(dark));

    std::wstring server = ReadLauncherIni(L"mp_servidor", L"wss://lego-dimensions-mp-server.onrender.com");
    if (server.empty()) server = L"wss://lego-dimensions-mp-server.onrender.com";
    std::wstring room = ReadLauncherIni(L"mp_sala", L"");
    if (room.empty() && !runtime::mp_net::RoomCode().empty()) {
        const std::string rc = runtime::mp_net::RoomCode();
        room = std::wstring(rc.begin(), rc.end());
    }
    std::wstring name = ReadLauncherIni(L"mp_nome", L"");
    if (name.empty()) {
        const std::string sn = runtime::mp_net::SelfName();
        name = sn.empty() ? L"Jogador" : std::wstring(sn.begin(), sn.end());
    }
    std::wstring pass = ReadLauncherIni(L"mp_senha", L"");
    if (new_network) { // Fase 83: "criar rede nova" no painel: codigo novo de 8 letras, senha em branco para escolher
        static const wchar_t kChars[] = L"ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
        unsigned char random[8] = {};
        BCryptGenRandom(nullptr, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        room.clear();
        for (unsigned char r : random) room += kChars[r % 32];
        pass.clear();
    }

    HWND hTitle = CreateWindowExW(0, L"STATIC", new_network ? (pt ? L"CRIAR REDE NOVA" : L"CREATE A NEW NETWORK")
                                                            : (pt ? L"MULTIPLAYER ONLINE (F3)" : L"ONLINE MULTIPLAYER (F3)"),
                                  WS_CHILD | WS_VISIBLE, 24, 16, 470, 24, s_mp_dialog, nullptr, nullptr, nullptr);
    SendMessageW(hTitle, WM_SETFONT, reinterpret_cast<WPARAM>(s_mp_bold_font), TRUE);

    // 4.4.5: estado na hora (fora da rede / na rede / motivo da falha) - antes isso nao aparecia aqui
    if (!runtime::multiplayer::Enabled()) runtime::multiplayer::ClearLastError(); // 4.4.6: erro velho nao fica na tela
    bool status_bad = false;
    const std::wstring status_text = MpDialogStatus(pt, &status_bad);
    s_mp_status_bad = status_bad;
    s_mp_status = CreateWindowExW(0, L"STATIC", status_text.c_str(), WS_CHILD | WS_VISIBLE | SS_ENDELLIPSIS, 24, 44, 470, 20,
                                  s_mp_dialog, nullptr, nullptr, nullptr);
    SendMessageW(s_mp_status, WM_SETFONT, reinterpret_cast<WPARAM>(s_mp_bold_font), TRUE);

    HWND hHint = CreateWindowExW(0, L"STATIC",
                                 pt ? L"Quem usar o mesmo código (e servidor) joga junto, até 16 pessoas.\nCada um no seu jogo: os outros aparecem como personagens."
                                    : L"Everyone with the same code (and server) plays together, up to 16.\nEach in their own game: others show up as characters.",
                                 WS_CHILD | WS_VISIBLE, 24, 70, 470, 36, s_mp_dialog, nullptr, nullptr, nullptr);
    SendMessageW(hHint, WM_SETFONT, reinterpret_cast<WPARAM>(s_mp_font), TRUE);

    const wchar_t* labels[4] = {
        pt ? L"SERVIDOR (WEBSOCKET):" : L"SERVER (WEBSOCKET):",
        pt ? L"CÓDIGO DA SALA:" : L"ROOM CODE:",
        pt ? L"SEU NOME NO JOGO:" : L"YOUR NICKNAME:",
        pt ? L"SENHA DA SALA (OPCIONAL):" : L"ROOM PASSWORD (OPTIONAL):"
    };
    const std::wstring values[4] = {server, room, name, pass};

    // Fase 83: redes salvas (as ultimas 8 em que entrou): escolher preenche codigo e senha
    HWND lblSaved = CreateWindowExW(0, L"STATIC", pt ? L"REDES SALVAS:" : L"SAVED NETWORKS:", WS_CHILD | WS_VISIBLE, 24, 112, 470, 18,
                                    s_mp_dialog, nullptr, nullptr, nullptr);
    SendMessageW(lblSaved, WM_SETFONT, reinterpret_cast<WPARAM>(s_mp_font), TRUE);
    s_mp_saved = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
                                 24, 132, 470, 200, s_mp_dialog,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(kInGameMpSaved)), nullptr, nullptr);
    SendMessageW(s_mp_saved, WM_SETFONT, reinterpret_cast<WPARAM>(s_mp_font), TRUE);
    const std::vector<SavedNetwork> saved = LoadSavedNetworks();
    if (!saved.empty()) {
        SendMessageW(s_mp_saved, CB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(pt ? L"(escolha uma rede salva para preencher)" : L"(pick a saved network to fill in)"));
    }
    for (const SavedNetwork& n : saved) {
        const std::wstring item = n.code + (n.pass.empty() ? (pt ? L"   (sem senha)" : L"   (no password)") : (pt ? L"   (com senha)" : L"   (password)"));
        SendMessageW(s_mp_saved, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
    }
    if (saved.empty()) {
        SendMessageW(s_mp_saved, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(pt ? L"(nenhuma ainda)" : L"(none yet)"));
        EnableWindow(s_mp_saved, FALSE);
    }
    SendMessageW(s_mp_saved, CB_SETCURSEL, 0, 0);

    for (int i = 0; i < 4; ++i) {
        const int row_y = 172 + i * 56;
        HWND lbl = CreateWindowExW(0, L"STATIC", labels[i], WS_CHILD | WS_VISIBLE, 24, row_y, 470, 18,
                                   s_mp_dialog, nullptr, nullptr, nullptr);
        SendMessageW(lbl, WM_SETFONT, reinterpret_cast<WPARAM>(s_mp_font), TRUE);

        const int edit_w = (i == 1) ? 320 : 470;
        DWORD style = WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL;
        if (i == 3) style |= ES_PASSWORD;
        s_mp_edits[i] = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", values[i].c_str(), style,
                                        24, row_y + 20, edit_w, 24, s_mp_dialog,
                                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kInGameMpEdit + i)), nullptr, nullptr);
        SendMessageW(s_mp_edits[i], WM_SETFONT, reinterpret_cast<WPARAM>(s_mp_font), TRUE);
        SendMessageW(s_mp_edits[i], EM_LIMITTEXT, i == 0 ? 200 : (i == 1 ? 12 : (i == 3 ? 32 : 16)), 0);
        MpCatchKeys(s_mp_edits[i]); // 4.4.5: Esc / Enter / Tab dentro dos campos
    }
    MpCatchKeys(s_mp_saved);

    HWND btnNew = CreateWindowExW(0, L"BUTTON", pt ? L"Nova sala" : L"New room",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                  364, 172 + 1 * 56 + 20, 130, 24, s_mp_dialog,
                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(kInGameMpNewRoom)), nullptr, nullptr);
    SendMessageW(btnNew, WM_SETFONT, reinterpret_cast<WPARAM>(s_mp_font), TRUE);
    MpCatchKeys(btnNew);

    if (runtime::multiplayer::Enabled()) { // 4.4.5: sair da rede sem passar pelo painel
        HWND btnLeave = CreateWindowExW(0, L"BUTTON", pt ? L"Sair da rede" : L"Leave the network",
                                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 24, 388, 168, 28, s_mp_dialog,
                                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kInGameMpLeave)), nullptr, nullptr);
        SendMessageW(btnLeave, WM_SETFONT, reinterpret_cast<WPARAM>(s_mp_font), TRUE);
        MpCatchKeys(btnLeave);
    }

    HWND btnCancel = CreateWindowExW(0, L"BUTTON", pt ? L"Cancelar (Esc)" : L"Cancel (Esc)",
                                     WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                     24, 432, 180, 36, s_mp_dialog,
                                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(kInGameMpCancel)), nullptr, nullptr);
    SendMessageW(btnCancel, WM_SETFONT, reinterpret_cast<WPARAM>(s_mp_font), TRUE);
    MpCatchKeys(btnCancel);

    HWND btnSave = CreateWindowExW(0, L"BUTTON", new_network ? (pt ? L"Criar e Entrar" : L"Create and Join")
                                                             : (pt ? L"Entrar na Sala" : L"Join Room"),
                                   WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                   274, 432, 220, 36, s_mp_dialog,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(kInGameMpSave)), nullptr, nullptr);
    SendMessageW(btnSave, WM_SETFONT, reinterpret_cast<WPARAM>(s_mp_bold_font), TRUE);
    MpCatchKeys(btnSave);

    SetForegroundWindow(s_mp_dialog);
    SetFocus(s_mp_edits[new_network ? 3 : (room.empty() ? 1 : 0)]);
}

bool IsMpDialogOpen() {
    return s_mp_dialog != nullptr && IsWindow(s_mp_dialog);
}

void ToggleMpRoomMenu() {
    const bool next = !g_mp_panel_open.load();
    if (next) {
        g_video_menu_open = false;
        g_image_menu_open = false;
        g_achievements_overlay_open = false;
        g_logs_overlay_open = false;
        g_mp_selected = 0;
        g_mp_kick_id = 0;
        g_mp_leave_armed = false;
    }
    g_mp_chat_typing = false;
    g_mp_panel_open = next;
    log::Tagged("MP-MENU", "%s", next ? "open" : "closed");
}

bool IsMpRoomMenuOpen() {
    return g_mp_panel_open.load();
}

bool IsChatTyping() {
    return g_mp_chat_typing;
}

void HandleMpRoomMenuController(u32 pressed) {
    if (!g_mp_panel_open) return;
    static auto last_nav = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<float, std::milli>(now - last_nav).count() < 160.0f) return;
    if (pressed & 0x10) { // cima
        MpMove(-1);
        last_nav = now;
    } else if (pressed & 0x40) { // baixo
        MpMove(1);
        last_nav = now;
    } else if (pressed & (0x20 | 0x80)) { // esquerda / direita: liga / desliga as opcoes SIM/NAO
        const auto rows = MpRows();
        if (g_mp_selected >= 0 && g_mp_selected < static_cast<int>(rows.size()) && MpIsToggle(rows[g_mp_selected].id)) {
            MpActivate();
            last_nav = now;
        }
    } else if (pressed & 0x4000) { // X: acao da linha (ping, opcao)
        MpActivate();
        last_nav = now;
    } else if (pressed & 0x8000) { // quadrado: expulsar (dono)
        MpActivate(true);
        last_nav = now;
    } else if (pressed & 0x2000) { // bola: fecha
        g_mp_panel_open = false;
        last_nav = now;
    }
}

namespace {
bool OpenGraphicsFromOptions() {
    if (!NativeOptionsVisible() || g_video_menu_open.load() || g_image_menu_open.load() ||
        g_logs_overlay_open.load() || g_achievements_overlay_open.load() || g_mp_panel_open.load()) return false;
    InitMenuDefaults();
    for (size_t i = 0; i < g_graphics_saved.size(); ++i) g_menu_items[i].selected = g_graphics_saved[i].load();
    g_menu_selected = kMenuRes;
    g_save_confirm_timer = 0;
    g_graphics_from_options = true;
    g_native_wait_confirm_release = true;
    g_video_menu_open = true;
    log::Tagged("VIDEO-MENU", "open from native options");
    return true;
}
} // namespace

// Ultrawide (Hor+) na propria camera do jogo. Os parametros da camera ficam em camera+0x350 (fov, largura orto, 1 / proporcao
// em +8, perto, longe...) e o jogo monta a projecao em 0x5f7ee0 (rsi = parametros): P00 = cot(fov / 2) * (1 / proporcao).
// Antes so a copia da matriz que vai para a GPU era alargada (hle_gnm, PatchProjection): o jogo continuava descartando o que
// fica fora do campo 16:9: o culling da CPU e o vs_frustum_params dos shaders (o jogo
// tira da proporcao da camera; a copia da GPU nao o corrigia). Aqui, na entrada de 0x5f7ee0, uma camera em perspectiva com 1 / proporcao
// = 0.5625 (16:9) passa a guardar a proporcao da tela: projecao, frustum, culling e o que mais o jogo tira da proporcao da
// camera ja saem na proporcao da tela. O PatchProjection reconhece essas matrizes sem alarga-las de novo.
namespace {
// Lido pelo thunk: [0] = 1 / proporcao desejada (bits do float); [1..4] = valores ja aplicados antes (mudanca de resolucao:
// a camera que ficou com um deles volta a ser ajustada).
alignas(16) u32 g_wide_aspect[5] = {0x3f100000u, ~0u, ~0u, ~0u, ~0u};
bool g_wide_camera_installed = false;
}

void InstallWideCamera(const loader::ElfPieLoader& elf) {
    constexpr u64 kSite = 0x5f7ee0; // inicio de 0x5f7ee0 (montagem da projecao)
    constexpr std::array<u8, 13> kCode{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x48, 0x83, 0xec, 0x58};
    constexpr std::array<u8, 8> kUse{0xc5, 0xfa, 0x59, 0x4b, 0x08, 0xc4, 0xc1, 0x7a}; // 0x5f7fdd: vmulss xmm1, xmm0, [rbx+8]
    if (kSite + kCode.size() > elf.image_size() || std::memcmp(elf.base() + kSite, kCode.data(), kCode.size()) != 0 ||
        std::memcmp(elf.base() + 0x5f7fdd, kUse.data(), kUse.size()) != 0) {
        std::printf("[CAMERA] different eboot: ultrawide culling not installed\n");
        return;
    }
    // A pagina do thunk precisa ficar a menos de 2 GB do codigo do jogo (jmp rel32)
    const auto near_base = elf.base_address() + loader::ElfPieLoader::kReserveSize;
    u8* page = nullptr;
    for (u64 gap = 0x10000; !page && gap < 0x400000; gap += 0x10000) {
        page = static_cast<u8*>(VirtualAlloc(reinterpret_cast<void*>(near_base + gap), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    if (!page) {
        std::printf("[CAMERA] no memory near the eboot: ultrawide culling not installed\n");
        return;
    }
    // rax e r11 sao livres na entrada (nao sao argumentos); as flags tambem.
    std::array<u8, 70> thunk{
        0x55, 0x48, 0x89, 0xe5, 0x41, 0x57,       // push rbp; mov rbp, rsp; push r15 (as instrucoes trocadas pelo jmp)
        0x49, 0xbb, 0, 0, 0, 0, 0, 0, 0, 0,       // mov r11, &g_wide_aspect
        0x83, 0x7e, 0x04, 0x00,                   // cmp dword ptr [rsi + 4], 0      (largura orto > 0: camera ortografica)
        0x7f, 0x2b,                               // jg fim
        0x8b, 0x46, 0x08,                         // mov eax, dword ptr [rsi + 8]     (1 / proporcao)
        0x41, 0x3b, 0x43, 0x04, 0x74, 0x1c,       // cmp eax, [r11 + 4]; je ajusta
        0x41, 0x3b, 0x43, 0x08, 0x74, 0x16,       // cmp eax, [r11 + 8]; je ajusta
        0x41, 0x3b, 0x43, 0x0c, 0x74, 0x10,       // cmp eax, [r11 + 12]; je ajusta
        0x41, 0x3b, 0x43, 0x10, 0x74, 0x0a,       // cmp eax, [r11 + 16]; je ajusta
        0x2d, 0xf0, 0xff, 0x0f, 0x3f,             // sub eax, 0x3f0ffff0   (0.5625 = 0x3f100000, +-16 ulp)
        0x83, 0xf8, 0x20,                         // cmp eax, 0x20
        0x77, 0x06,                               // ja fim
        0x41, 0x8b, 0x03,                         // ajusta: mov eax, [r11]
        0x89, 0x46, 0x08,                         // mov dword ptr [rsi + 8], eax
        0xe9, 0, 0, 0, 0};                        // fim: jmp 0x5f7ee6
    const u64 table = reinterpret_cast<u64>(g_wide_aspect);
    std::memcpy(thunk.data() + 8, &table, sizeof(table));
    u8* at = elf.base() + kSite;
    const auto back = static_cast<s32>(reinterpret_cast<s64>(at + 6) - reinterpret_cast<s64>(page + thunk.size()));
    std::memcpy(thunk.data() + thunk.size() - 4, &back, sizeof(back));
    std::memcpy(page, thunk.data(), thunk.size());
    DWORD old = 0;
    if (!VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &old)) {
        VirtualFree(page, 0, MEM_RELEASE);
        return;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 4096);
    // O eboot ainda nao foi protegido (elf.Protect vem depois): o codigo esta gravavel aqui
    at[0] = 0xe9;
    const auto jump = static_cast<s32>(reinterpret_cast<s64>(page) - reinterpret_cast<s64>(at + 5));
    std::memcpy(at + 1, &jump, sizeof(jump));
    at[5] = 0x90;
    g_wide_camera_installed = true;
    UpdateWideCamera();
    std::printf("[CAMERA] ultrawide culling installed (1 / aspect %.4f)\n", std::bit_cast<float>(g_wide_aspect[0]));
}

void UpdateWideCamera() {
    if (!g_wide_camera_installed) {
        return;
    }
    float x = 1.0f, y = 1.0f;
    render::CameraAspectScale(&x, &y);
    // So Hor+ (tela mais larga que 16:9). Telas mais estreitas (Vert-) continuam so na copia da GPU: o campo vertical a
    // mais nao tira nada do frustum 16:9 que o jogo ja usa.
    const u32 wanted = std::bit_cast<u32>(0.5625f * (x < 1.0f ? x : 1.0f));
    const u32 current = g_wide_aspect[0];
    if (wanted == current) {
        return;
    }
    if (current != 0x3f100000u) { // a camera que ficou com o valor anterior volta a ser ajustada
        for (int i = 4; i > 1; --i) g_wide_aspect[i] = g_wide_aspect[i - 1];
        g_wide_aspect[1] = current;
    }
    g_wide_aspect[0] = wanted;
}

void ToggleVideoSettingsMenu() {
    InitMenuDefaults();
    g_graphics_from_options = false;
    const bool next = !g_video_menu_open.load();
    if (next) {
        CloseImageMenuInternal();
        g_achievements_overlay_open = false;
        g_logs_overlay_open = false;
        g_mp_panel_open = false;
    }
    g_video_menu_open = next;
    log::Tagged("VIDEO-MENU", "%s", g_video_menu_open ? "open" : "closed");
}

bool IsVideoSettingsMenuOpen() {
    return g_video_menu_open.load();
}

void HandleVideoMenuController(u32 pressed) {
    if (!g_video_menu_open) return;
    if (g_graphics_from_options && g_native_wait_confirm_release) {
        if (pressed & 0x4000) pressed &= ~0x4000u;
        else g_native_wait_confirm_release = false;
    }
    static auto last_nav = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<float, std::milli>(now - last_nav).count() < 160.0f) {
        return;
    }
    // kUp = 0x10, kRight = 0x20, kDown = 0x40, kLeft = 0x80
    // kL1 = 0x400 (LB), kR1 = 0x800 (RB), kCross = 0x4000, kCircle = 0x2000
    if (!g_graphics_from_options && (pressed & (0x400 | 0x800))) { // LB / RB -> Aba Imagem [F5]
        SwitchVideoImageTab(true);
        last_nav = now;
    } else if (pressed & 0x10) { // Up
        g_menu_selected = (g_menu_selected - 1 + VideoMenuItemCount()) % VideoMenuItemCount();
        last_nav = now;
    } else if (pressed & 0x40) { // Down
        g_menu_selected = (g_menu_selected + 1) % VideoMenuItemCount();
        last_nav = now;
    } else if (pressed & 0x80) { // Left
        StepVideoMenuOption(-1);
        last_nav = now;
    } else if (pressed & 0x20) { // Right
        StepVideoMenuOption(1);
        last_nav = now;
    } else if (pressed & 0x4000) { // Cross (Enter / Apply)
        ApplyAndSaveVideoSettings();
        last_nav = now;
    } else if (pressed & 0x2000) { // Circle (Back / Close)
        g_video_menu_open = false;
        last_nav = now;
    }
}

void ToggleImageSettingsMenu() {
    InitMenuDefaults();
    LoadImageSettingsFromIni();
    const bool next = !g_image_menu_open.load();
    if (next) {
        g_video_menu_open = false;
        g_achievements_overlay_open = false;
        g_logs_overlay_open = false;
        g_mp_panel_open = false;
        g_image_menu_open = true;
    } else {
        CloseImageMenuInternal();
    }
    log::Tagged("IMAGE-MENU", "%s", g_image_menu_open ? "open" : "closed");
}

bool IsImageSettingsMenuOpen() {
    return g_image_menu_open.load();
}

void HandleImageMenuController(u32 pressed) {
    if (!g_image_menu_open.load()) return;
    static auto last_nav = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const bool lr = (pressed & (0x80 | 0x20)) != 0;
    const float cooldown = (lr && g_img_selected != kImgPreset) ? 85.0f : 155.0f;
    if (std::chrono::duration<float, std::milli>(now - last_nav).count() < cooldown) {
        return;
    }
    if (pressed & (0x400 | 0x800)) { // LB / RB -> Aba Video [F1]
        SwitchVideoImageTab(false);
        last_nav = now;
    } else if (pressed & 0x10) { // Up
        g_img_selected = (g_img_selected - 1 + kImgCount) % kImgCount;
        last_nav = now;
    } else if (pressed & 0x40) { // Down
        g_img_selected = (g_img_selected + 1) % kImgCount;
        last_nav = now;
    } else if (pressed & 0x80) { // Left
        AdjustImageRow(g_img_selected, -1);
        last_nav = now;
    } else if (pressed & 0x20) { // Right
        AdjustImageRow(g_img_selected, 1);
        last_nav = now;
    } else if (pressed & 0x1000) { // Triangle/Y -> Dock Left/Right
        g_img_dock_left = !g_img_dock_left;
        g_img_ini_dirty = true;
        last_nav = now;
    } else if (pressed & 0x8000) { // Square/X -> Reset
        ApplyImagePreset(0, true);
        last_nav = now;
    } else if (pressed & 0x4000) { // Cross/A -> Apply & Save (or Reset row)
        if (g_img_selected == kImgReset) {
            ApplyImagePreset(0, true);
        } else {
            SaveImageSettingsToIni(true, false);
        }
        last_nav = now;
    } else if (pressed & (0x2000 | 0x8)) { // Circle/B or Options -> Close & Save
        CloseImageMenuInternal();
        last_nav = now;
    }
}

void ToggleAchievementsMenu() {
    const bool next = !g_achievements_overlay_open.load();
    if (next) {
        g_video_menu_open = false;
        CloseImageMenuInternal();
        g_logs_overlay_open = false;
    }
    g_achievements_overlay_open = next;
    log::Tagged("ACHIEVEMENTS-MENU", "%s", g_achievements_overlay_open ? "open" : "closed");
}

bool IsAchievementsMenuOpen() {
    return g_achievements_overlay_open.load();
}

namespace {

void SetLogsBanner(const std::string& msg) {
    g_logs_banner_msg = msg;
    g_logs_banner_timer = 210;
}

void LogsSyncBounds(int count) {
    if (count <= 0) {
        g_logs_selected = 0;
        g_logs_scroll = 0;
        return;
    }
    if (g_logs_auto_follow) {
        g_logs_selected = count - 1;
        g_logs_scroll = std::max(0, count - g_logs_visible_count);
    } else {
        g_logs_selected = std::clamp(g_logs_selected, 0, count - 1);
        if (g_logs_selected < g_logs_scroll) {
            g_logs_scroll = g_logs_selected;
        }
        if (g_logs_selected >= g_logs_scroll + g_logs_visible_count) {
            g_logs_scroll = std::max(0, g_logs_selected - g_logs_visible_count + 1);
        }
        g_logs_scroll = std::clamp(g_logs_scroll, 0, std::max(0, count - g_logs_visible_count));
    }
}

void LogsMoveSelection(int delta) {
    const auto entries = hle::log::GetCapturedLogs(g_logs_filter);
    const int count = static_cast<int>(entries.size());
    if (count <= 0) {
        g_logs_selected = 0;
        g_logs_scroll = 0;
        return;
    }
    int cur = g_logs_auto_follow ? (count - 1) : std::clamp(g_logs_selected, 0, count - 1);
    cur = std::clamp(cur + delta, 0, count - 1);
    g_logs_auto_follow = (cur == count - 1 && delta > 0);
    g_logs_selected = cur;
    LogsSyncBounds(count);
}

void LogsSelectFilter(int step) {
    const int n = static_cast<int>(hle::log::LogFilter::kCount);
    const int cur = static_cast<int>(g_logs_filter);
    g_logs_filter = static_cast<hle::log::LogFilter>((cur + step + n) % n);
    g_logs_auto_follow = true;
    const auto entries = hle::log::GetCapturedLogs(g_logs_filter);
    LogsSyncBounds(static_cast<int>(entries.size()));
}

void LogsSaveReportAction() {
    hle::log::FlushCapture();
    const auto entries = hle::log::GetCapturedLogs(g_logs_filter);
    const int count = static_cast<int>(entries.size());
    const hle::log::LogEntry* sel = nullptr;
    if (count > 0) {
        const int idx = g_logs_auto_follow ? (count - 1) : std::clamp(g_logs_selected, 0, count - 1);
        sel = &entries[idx];
    }
    const std::string saved_path = hle::log::SaveDiagnosticReport(g_logs_filter, sel, true, lang::Pt());
    SetLogsBanner(lang::Pt() ? ("RELATORIO SALVO EM " + saved_path + " E COPIADO!") : ("SAVED TO " + saved_path + " & COPIED!"));
}

void LogsSnapshotAction() {
    hle::gnm::CaptureWatchdogSnapshot("MANUAL SNAPSHOT (F9)");
    hle::log::FlushCapture();
    SetLogsBanner(lang::Pt() ? "SNAPSHOT DE THREADS, VOZES E AVPLAYER GRAVADO NO LOG!" : "THREAD, VOICE & AVPLAYER SNAPSHOT CAPTURED TO LOG!");
}

void LogsForceStopAvAction() {
    const int n = hle::avplayer::ForceStopActive();
    hle::log::FlushCapture();
    if (n > 0) {
        SetLogsBanner(lang::Pt() ? "PARADA FORCADA ENVIADA AO AVPLAYER ATIVO!" : "FORCE-STOP QUEUED FOR ACTIVE AVPLAYER!");
    } else {
        SetLogsBanner(lang::Pt() ? "NENHUM VIDEO AVPLAYER ATIVO NO MOMENTO." : "NO ACTIVE AVPLAYER INSTANCE RUNNING.");
    }
}

} // namespace

void ToggleLogsMenu() {
    const bool next = !g_logs_overlay_open.load();
    if (next) {
        g_video_menu_open = false;
        CloseImageMenuInternal();
        g_achievements_overlay_open = false;
        hle::log::FlushCapture();
        g_logs_auto_follow = true;
        const auto entries = hle::log::GetCapturedLogs(g_logs_filter);
        LogsSyncBounds(static_cast<int>(entries.size()));
    }
    g_logs_overlay_open = next;
}

bool IsLogsMenuOpen() {
    return g_logs_overlay_open.load();
}

void HandleLogsMenuController(u32 pressed) {
    if (!g_logs_overlay_open.load()) return;
    static auto last_nav = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<float, std::milli>(now - last_nav).count() < 150.0f) {
        return;
    }
    if (pressed & 0x10) { // Up
        LogsMoveSelection(-1);
        last_nav = now;
    } else if (pressed & 0x40) { // Down
        LogsMoveSelection(1);
        last_nav = now;
    } else if (pressed & 0x80) { // Left -> Page Up
        LogsMoveSelection(-g_logs_visible_count);
        last_nav = now;
    } else if (pressed & 0x20) { // Right -> Page Down
        LogsMoveSelection(g_logs_visible_count);
        last_nav = now;
    } else if (pressed & 0x400) { // LB
        LogsSelectFilter(-1);
        last_nav = now;
    } else if (pressed & 0x800) { // RB
        LogsSelectFilter(1);
        last_nav = now;
    } else if (pressed & 0x4000) { // Cross/A -> Save + Copy
        LogsSaveReportAction();
        last_nav = now;
    } else if (pressed & 0x8000) { // Square/X -> Snapshot
        LogsSnapshotAction();
        last_nav = now;
    } else if (pressed & 0x1000) { // Triangle/Y -> Pause/Resume
        const bool next = !hle::log::IsCapturePaused();
        hle::log::SetCapturePaused(next);
        SetLogsBanner(next ? (lang::Pt() ? "CAPTURA PAUSADA." : "CAPTURE PAUSED.") : (lang::Pt() ? "CAPTURA RETOMADA." : "CAPTURE RESUMED."));
        last_nav = now;
    } else if (pressed & (0x2000 | 0x8)) { // Circle/B or Options -> Close
        g_logs_overlay_open = false;
        last_nav = now;
    }
}

void HandleAchievementsMenuController(u32 pressed) {
    if (!g_achievements_overlay_open) return;
    static auto last_nav = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<float, std::milli>(now - last_nav).count() < 160.0f) {
        return;
    }

    const auto filtered = GetFilteredAchievements(g_achievements_filter);
    const int total_items = static_cast<int>(filtered.size());

    // kUp = 0x10, kRight = 0x20, kDown = 0x40, kLeft = 0x80
    // kL1 = 0x400 (LB), kR1 = 0x800 (RB)
    // kCircle = 0x2000 (B), kCross = 0x4000 (A), kSquare = 0x8000 (X), kOptions = 0x8
    if (pressed & 0x10) { // Up
        if (g_achievements_selected > 0) --g_achievements_selected;
        last_nav = now;
    } else if (pressed & 0x40) { // Down
        if (g_achievements_selected + 1 < total_items) ++g_achievements_selected;
        last_nav = now;
    } else if (pressed & 0x400) { // LB: Page Up
        g_achievements_selected = std::max(0, g_achievements_selected - g_achievements_visible_count);
        last_nav = now;
    } else if (pressed & 0x800) { // RB: Page Down
        g_achievements_selected = std::min(std::max(0, total_items - 1), g_achievements_selected + g_achievements_visible_count);
        last_nav = now;
    } else if (pressed & 0x8000) { // Square / X: Cycle Filter
        g_achievements_filter = (g_achievements_filter + 1) % 3;
        g_achievements_selected = 0;
        g_achievements_scroll = 0;
        last_nav = now;
    } else if (pressed & (0x2000 | 0x8)) { // Circle / B or Options: Close
        g_achievements_overlay_open = false;
        last_nav = now;
    }

    if (g_achievements_selected < g_achievements_scroll) {
        g_achievements_scroll = g_achievements_selected;
    }
    if (g_achievements_selected >= g_achievements_scroll + g_achievements_visible_count) {
        g_achievements_scroll = std::max(0, g_achievements_selected - g_achievements_visible_count + 1);
    }
}

namespace {

bool StartCatalogInBackground() {
    static constexpr wchar_t exe_name[] = L"LegoToypadCatalog.exe";
    if (FindWindowW(toypad_catalog::kWindowClass, nullptr) || toypad_proc::IsExeRunning(exe_name)) return true;
    const bool classic_running = toypad_proc::AnyProcessMatches([](const wchar_t* name) {
        return toypad_proc::IsToypadExeName(name) && _wcsicmp(name, exe_name) != 0;
    });
    if (classic_running) {
        log::Tagged("TOYPAD-CATALOG", "classic Toy Pad is already running");
        return false;
    }
    std::wstring command = L"\"" + g_toypad_catalog_path.wstring() + L"\" --background --port " +
                           std::to_wstring(g_toypad_catalog_port);
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(g_toypad_catalog_path.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, nullptr, &startup, &process)) {
        log::Tagged("TOYPAD-CATALOG", "could not start catalog (Windows error %lu)", GetLastError());
        return false;
    }
    log::Tagged("TOYPAD-CATALOG", "catalog started in background (PID %lu, port %d)", process.dwProcessId, g_toypad_catalog_port);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

// So considera o pedido atendido depois que o painel aparece e assume a entrada.
bool CatalogOpened(HWND game, HWND panel) {
    if (!panel || !IsWindowVisible(panel) || GetPropW(panel, toypad_catalog::kInputOwnerProperty) != game) return false;
    g_toypad_input_window.store(panel, std::memory_order_relaxed);
    return true;
}

bool SendCatalogOpen(HWND game, HWND panel) {
    if (!panel || GetForegroundWindow() != game) return false;
    g_toypad_input_window.store(panel, std::memory_order_relaxed);
    return PostMessageW(panel, toypad_catalog::kControllerOpen, reinterpret_cast<WPARAM>(game), 0);
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    static ULONGLONG catalog_open_until = 0;
    switch (msg) {
    case toypad_catalog::kControllerOpen: {
        const HWND foreground = GetForegroundWindow();
        if ((!foreground || foreground == hwnd) && !g_toypad_catalog_path.empty() && StartCatalogInBackground()) {
            const HWND panel = FindWindowW(toypad_catalog::kWindowClass, nullptr);
            if (!CatalogOpened(hwnd, panel) && !SendCatalogOpen(hwnd, panel)) {
                catalog_open_until = GetTickCount64() + 15000;
                if (SetTimer(hwnd, kToypadOpenTimer, 20, nullptr)) return 0;
            }
        }
        g_toypad_open_queued = false;
        return 0;
    }
    case toypad_catalog::kOpenRequest: {
        const HWND panel = reinterpret_cast<HWND>(wparam);
        if (panel && panel == FindWindowW(toypad_catalog::kWindowClass, nullptr)) {
            g_toypad_input_window.store(panel, std::memory_order_relaxed);
            PostMessageW(panel, toypad_catalog::kShowMessage, reinterpret_cast<WPARAM>(hwnd), 0);
        }
        return 0;
    }
    case toypad_catalog::kPanelShown:
        if (CatalogOpened(hwnd, reinterpret_cast<HWND>(wparam))) {
            log::Tagged("TOYPAD-CATALOG", "catalog opened from game");
        }
        return 0;
    case WM_TIMER: {
        if (wparam == kToypadOpenTimer) {
            const HWND panel = FindWindowW(toypad_catalog::kWindowClass, nullptr);
            const HWND foreground = GetForegroundWindow();
            if (CatalogOpened(hwnd, panel) || SendCatalogOpen(hwnd, panel) ||
                (foreground && foreground != hwnd && foreground != panel) || GetTickCount64() >= catalog_open_until) {
                KillTimer(hwnd, kToypadOpenTimer);
                g_toypad_open_queued = false;
            }
            return 0;
        }
        char title[224], warm[64];
        gnm::WarmupStatus(warm, sizeof(warm)); // Fase 36: "Compilando shaders: X / Y" enquanto aquece
        std::snprintf(title, sizeof(title),
                      lang::Pt() ? "[LEGO Dimensions PC] Frames (Flips): %" PRIu64 " | .DAT open: %" PRIu64 " | Threads: %d%s"
                                 : "[LEGO Dimensions PC] Frames (Flips): %" PRIu64 " | .DAT open: %" PRIu64 " | Threads: %d%s",
                      g_flip_count.load(), fs::DatFilesOpened(), runtime::AliveGuestThreads(), warm);
        SetWindowTextA(hwnd, title);
        // 4.4.40: a janela ficava para sempre com "Nothing rendered yet" quando o Vulkan nao subia na abertura (driver
        // ainda carregando, area de trabalho remota, GPU trocada com o jogo aberto, driver reiniciado). Agora tenta de
        // novo a cada 5 s, ate 40 vezes, e o motivo real (LastError) aparece na tela para o jogador poder reportar.
        auto& renderer = render::VulkanRenderer::Instance();
        if (!renderer.Active()) {
            static int retries = 0;
            static int ticks = 0;
            if (++ticks >= 5) {
                ticks = 0;
                if (retries < 40 && renderer.Initialize(hwnd)) {
                    log::Tagged("VULKAN", "initialized on retry %d: %s", retries + 1, renderer.Describe().c_str());
                } else if (retries < 40) {
                    ++retries;
                }
            }
            InvalidateRect(hwnd, nullptr, FALSE); // sem Vulkan: redesenha o texto por GDI
        }
        return 0;
    }
    case WM_SIZE:
        if (wparam != SIZE_MINIMIZED && render::VulkanRenderer::Instance().Active()) {
            render::VulkanRenderer::Instance().RequestSwapchainRebuild();
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        if (render::VulkanRenderer::Instance().Active()) {
            EndPaint(hwnd, &ps); // a area cliente pertence ao swapchain do Vulkan
            return 0;
        }
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect(dc, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        const std::string& why = render::VulkanRenderer::Instance().LastError();
        char text[640];
        if (why.empty()) {
            std::snprintf(text, sizeof(text),
                          "Nothing rendered yet.  Enter=OPTIONS  Space=X  Esc=O  X=square  Y=triangle  "
                          "arrows=D-pad  WASD=stick   Flips: %" PRIu64, g_flip_count.load());
        } else {
            // 4.4.40: sem Vulkan a janela e' a unica pista que o jogador tem. Diz o motivo e o que fazer.
            std::snprintf(text, sizeof(text),
                          "Nothing rendered yet - the graphics device did not start up.\n\n"
                          "Reason: %s\n\n"
                          "What to try: install/update the video card driver (NVIDIA, AMD or Intel), close other programs "
                          "that may hold the GPU, and start the game again. This window keeps trying every 5 seconds."
                          "\n\nFlips: %" PRIu64, why.c_str(), g_flip_count.load());
        }
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(200, 200, 200));
        RECT box = rc;
        InflateRect(&box, -24, -24);
        DrawTextA(dc, text, -1, &box, DT_CENTER | DT_VCENTER | DT_WORDBREAK);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CHAR: // Fase 83: texto do chat (painel da rede ou chat direto da tecla C)
        if (ToypadOwnsInput()) return 0;
        if (g_mp_chat_typing && (g_mp_panel_open.load() || runtime::multiplayer::Enabled())) {
            const char c = MpFoldChar(static_cast<unsigned char>(wparam));
            if (g_mp_chat_skip_c && (c == 'c' || c == 'C')) {
                g_mp_chat_skip_c = false;
                return 0;
            }
            g_mp_chat_skip_c = false;
            if (c && g_mp_chat_buf.size() < 100) g_mp_chat_buf += c;
            return 0;
        }
        break;
    case WM_KEYDOWN:
        if (wparam == VK_TAB && !(lparam & (1LL << 30)) && !ToypadOwnsInput() && RequestToypadCatalog()) return 0;
        if (ToypadOwnsInput()) {
            // O Toy Pad fica sobre o jogo sem tomar o foco do Windows.
            const HWND panel = g_toypad_input_window.load(std::memory_order_relaxed);
            if (panel) PostMessageW(panel, msg, wparam, lparam);
            return 0;
        }
        // 4.5: escrevendo no chat - painel F4 aberto ou a barra do chat direto (tecla C): as teclas sao do texto
        if (g_mp_chat_typing && (g_mp_panel_open.load() || runtime::multiplayer::Enabled())) {
            if (wparam == VK_RETURN) {
                MpSubmitChat();
            } else if (wparam == VK_ESCAPE) {
                MpCancelChat();
            } else if (wparam == VK_BACK && !g_mp_chat_buf.empty()) {
                g_mp_chat_buf.pop_back();
            }
            return 0;
        }
        if (g_mp_chat_typing && !g_mp_panel_open.load() && !runtime::multiplayer::Enabled()) {
            g_mp_chat_typing = false; // a rede caiu com a barra aberta: fecha (nao ha para quem mandar)
            g_mp_chat_buf.clear();
        }
        if (wparam == VK_F1 && !(lparam & (1 << 30))) { // 2.0.2: era F2 (agora o F2 e o do jogador 2, como nos jogos LEGO de PC)
            ToggleVideoSettingsMenu();
            return 0;
        }
        if (wparam == VK_F2 && !(lparam & (1 << 30)) && !g_video_menu_open.load() && !g_image_menu_open.load()) {
            TogglePadKeyboardPlayer();
            return 0;
        }
        if (wparam == VK_F3 && !(lparam & (1 << 30))) { // 4.1: entrar na sala / configurar sala do multiplayer
            OpenMpRoomDialog();
            return 0;
        }
        if (wparam == VK_F4 && !(lparam & (1 << 30))) { // 4.1: sala do multiplayer (F4)
            ToggleMpRoomMenu();
            return 0;
        }
        if (wparam == VK_F6 && !(lparam & (1 << 30)) && std::getenv("LD_MP_EVENTS")) { // pesquisa: marca no registro
            static int mark = 0;
            std::printf("[MARCA] %d t=%.2f ======================================================\n", ++mark, runtime::mp_net::Now());
            std::fflush(stdout);
            return 0;
        }
        if (wparam == VK_F5 && !(lparam & (1 << 30))) { // 4.1.1: painel de imagem (era F3, que agora e a sala)
            ToggleImageSettingsMenu();
            return 0;
        }
        if (wparam == VK_F7 && !(lparam & (1 << 30))) {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (ctrl) {
                std::string saved_path;
                const bool ok = runtime::perf_profiler::SaveReport(&saved_path);
                std::lock_guard lock(g_perf_toast_mutex);
                g_perf_toast_text = ok ? ("SAVED " + saved_path) : "SAVE FAILED";
                g_perf_toast_until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            } else if (shift) {
                runtime::perf_profiler::Reset();
                std::lock_guard lock(g_perf_toast_mutex);
                g_perf_toast_text = "STATS RESET";
                g_perf_toast_until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            } else {
                g_perf_profiler_open.store(!g_perf_profiler_open.load(std::memory_order_relaxed), std::memory_order_relaxed);
            }
            return 0;
        }
        if (wparam == VK_F8 && !(lparam & (1 << 30))) {
            ToggleAchievementsMenu();
            return 0;
        }
        // 4.5: chat direto (estilo Minecraft). Com o multiplayer ligado, C abre a barra de texto com o painel F4
        // fechado; o WM_CHAR do mesmo C e descartado (skip_c) para nao entrar no texto. Os paineis que usam C para
        // outra coisa (logs, video, imagem, conquistas) continuam com a tecla deles.
        if (wparam == 'C' && !(lparam & (1 << 30)) && !g_mp_panel_open.load() && runtime::multiplayer::Enabled() &&
            !runtime::multiplayer::Leaving() && !g_video_menu_open.load() && !g_image_menu_open.load() &&
            !g_achievements_overlay_open.load() && !g_logs_overlay_open.load() && !IsMpDialogOpen()) {
            if (MpStartChat()) g_mp_chat_skip_c = true;
            return 0;
        }
        if (g_mp_panel_open.load()) {
            const bool fresh = !(lparam & (1 << 30));
            if (wparam == VK_UP) {
                MpMove(-1);
            } else if (wparam == VK_DOWN) {
                MpMove(1);
            } else if ((wparam == VK_LEFT || wparam == VK_RIGHT) && fresh) {
                const auto rows = MpRows();
                if (g_mp_selected >= 0 && g_mp_selected < static_cast<int>(rows.size()) && MpIsToggle(rows[g_mp_selected].id)) {
                    MpActivate();
                }
            } else if (wparam == VK_RETURN && fresh) {
                MpActivate();
            } else if (wparam == VK_DELETE && fresh) { // Fase 83: expulsar (dono)
                MpActivate(true);
            } else if (wparam == 'C' && fresh) { // Fase 83: chat
                if (MpStartChat()) g_mp_chat_skip_c = g_mp_chat_typing;
            } else if (wparam == 'P' && fresh) { // Fase 83: ping no jogador escolhido
                const auto rows = MpRows();
                if (g_mp_selected >= 0 && g_mp_selected < static_cast<int>(rows.size()) && rows[g_mp_selected].id > 0) MpActivate();
            } else if (wparam == VK_F3 && fresh) {
                g_mp_panel_open = false;
                OpenMpRoomDialog();
            } else if ((wparam == VK_ESCAPE || wparam == VK_F4) && fresh) {
                g_mp_panel_open = false;
            }
            return 0;
        }
        if (wparam == VK_F9 && !(lparam & (1 << 30))) {
            ToggleLogsMenu();
            return 0;
        }
        if (g_logs_overlay_open.load()) {
            const bool fresh = !(lparam & (1 << 30));
            if (wparam == VK_UP) {
                LogsMoveSelection(-1);
            } else if (wparam == VK_DOWN) {
                LogsMoveSelection(1);
            } else if (wparam == VK_PRIOR) {
                LogsMoveSelection(-g_logs_visible_count);
            } else if (wparam == VK_NEXT) {
                LogsMoveSelection(g_logs_visible_count);
            } else if (wparam == VK_HOME && fresh) {
                g_logs_auto_follow = false;
                g_logs_selected = 0;
                g_logs_scroll = 0;
            } else if (wparam == VK_END && fresh) {
                g_logs_auto_follow = true;
                LogsSyncBounds(static_cast<int>(hle::log::GetCapturedLogs(g_logs_filter).size()));
            } else if ((wparam == VK_TAB || wparam == VK_RIGHT) && fresh) {
                LogsSelectFilter(1);
            } else if (wparam == VK_LEFT && fresh) {
                LogsSelectFilter(-1);
            } else if (wparam == 'F' && fresh) {
                g_logs_auto_follow = !g_logs_auto_follow;
                if (g_logs_auto_follow) {
                    LogsSyncBounds(static_cast<int>(hle::log::GetCapturedLogs(g_logs_filter).size()));
                }
                SetLogsBanner(g_logs_auto_follow
                    ? (lang::Pt() ? "AUTO-ROLAGEM (AO VIVO) LIGADA." : "AUTO-FOLLOW (LIVE) ON.")
                    : (lang::Pt() ? "AUTO-ROLAGEM DESLIGADA." : "AUTO-FOLLOW OFF."));
            } else if (wparam == 'P' && fresh) {
                const bool next = !hle::log::IsCapturePaused();
                hle::log::SetCapturePaused(next);
                SetLogsBanner(next ? (lang::Pt() ? "CAPTURA DE LOGS PAUSADA." : "LOG CAPTURE PAUSED.") : (lang::Pt() ? "CAPTURA DE LOGS RETOMADA." : "LOG CAPTURE RESUMED."));
            } else if (wparam == 'C' && fresh) {
                hle::log::ClearCapture();
                g_logs_selected = 0;
                g_logs_scroll = 0;
                SetLogsBanner(lang::Pt() ? "PAINEL LIMPO (ARQUIVO DE SESSAO PRESERVADO)." : "PANEL CLEARED (SESSION LOG FILE KEPT).");
            } else if (wparam == 'V' && fresh) {
                hle::log::g_verbose = !hle::log::g_verbose;
                SetLogsBanner(hle::log::g_verbose
                    ? (lang::Pt() ? "MODO VERBOSE HLE ATIVADO (MAIS DETALHES)." : "VERBOSE HLE ENABLED.")
                    : (lang::Pt() ? "MODO VERBOSE HLE DESATIVADO." : "VERBOSE HLE DISABLED."));
            } else if (wparam == 'D' && fresh) {
                LogsSnapshotAction();
            } else if (wparam == 'X' && fresh) {
                LogsForceStopAvAction();
            } else if ((wparam == 'S' || wparam == VK_RETURN) && fresh) {
                LogsSaveReportAction();
            } else if (wparam == VK_ESCAPE && fresh) {
                g_logs_overlay_open = false;
            }
            return 0;
        }
        if (g_achievements_overlay_open.load()) {
            const bool fresh = !(lparam & (1 << 30));
            const auto filtered = GetFilteredAchievements(g_achievements_filter);
            const int total_items = static_cast<int>(filtered.size());
            if (wparam == VK_UP) {
                if (g_achievements_selected > 0) --g_achievements_selected;
            } else if (wparam == VK_DOWN) {
                if (g_achievements_selected + 1 < total_items) ++g_achievements_selected;
            } else if (wparam == VK_PRIOR) {
                g_achievements_selected = std::max(0, g_achievements_selected - g_achievements_visible_count);
            } else if (wparam == VK_NEXT) {
                g_achievements_selected = std::min(std::max(0, total_items - 1), g_achievements_selected + g_achievements_visible_count);
            } else if ((wparam == 'X' || wparam == VK_TAB) && fresh) {
                g_achievements_filter = (g_achievements_filter + 1) % 3;
                g_achievements_selected = 0;
                g_achievements_scroll = 0;
            } else if (wparam == VK_ESCAPE && fresh) {
                g_achievements_overlay_open = false;
            }
            if (g_achievements_selected < g_achievements_scroll) g_achievements_scroll = g_achievements_selected;
            if (g_achievements_selected >= g_achievements_scroll + g_achievements_visible_count) g_achievements_scroll = std::max(0, g_achievements_selected - g_achievements_visible_count + 1);
            return 0;
        }
        if (g_video_menu_open.load()) {
            const bool fresh = !(lparam & (1 << 30));
            if (wparam == VK_UP) {
                g_menu_selected = (g_menu_selected - 1 + VideoMenuItemCount()) % VideoMenuItemCount();
                return 0;
            }
            if (wparam == VK_DOWN) {
                g_menu_selected = (g_menu_selected + 1) % VideoMenuItemCount();
                return 0;
            }
            if (wparam == VK_LEFT) {
                StepVideoMenuOption(-1);
                return 0;
            }
            if (wparam == VK_RIGHT) {
                StepVideoMenuOption(1);
                return 0;
            }
            if (wparam == VK_TAB && fresh && !g_graphics_from_options) {
                SwitchVideoImageTab(true);
                return 0;
            }
            if (wparam == VK_RETURN && fresh) {
                ApplyAndSaveVideoSettings();
                return 0;
            }
            if (wparam == VK_ESCAPE && fresh) {
                g_video_menu_open = false;
                return 0;
            }
            return 0;
        }
        if (g_image_menu_open.load()) {
            const bool fresh = !(lparam & (1 << 30));
            if (wparam == VK_UP) {
                g_img_selected = (g_img_selected - 1 + kImgCount) % kImgCount;
            } else if (wparam == VK_DOWN) {
                g_img_selected = (g_img_selected + 1) % kImgCount;
            } else if (wparam == VK_LEFT) {
                AdjustImageRow(g_img_selected, -1);
            } else if (wparam == VK_RIGHT) {
                AdjustImageRow(g_img_selected, 1);
            } else if (wparam == VK_TAB && fresh) {
                SwitchVideoImageTab(false);
            } else if (wparam == 'M' && fresh) {
                g_img_dock_left = !g_img_dock_left;
                g_img_ini_dirty = true;
            } else if (wparam == 'R' && fresh) {
                ApplyImagePreset(0, true);
            } else if (wparam == VK_RETURN && fresh) {
                if (g_img_selected == kImgReset) {
                    ApplyImagePreset(0, true);
                } else {
                    SaveImageSettingsToIni(true, false);
                }
            } else if ((wparam == VK_ESCAPE || wparam == VK_F5) && fresh) {
                CloseImageMenuInternal();
            }
            return 0;
        }
        if (wparam == VK_F11 && !(lparam & (1 << 30))) {
            SetFullscreen(hwnd, !g_fullscreen);
            return 0;
        }
        if (wparam == VK_F10 && !(lparam & (1 << 30))) {
            SetStatsOverlay(!g_stats_overlay);
            return 0;
        }
        return DefWindowProcA(hwnd, msg, wparam, lparam);
    case WM_MOUSEWHEEL: {
        const short delta = static_cast<short>(HIWORD(wparam));
        const int steps = delta > 0 ? -3 : (delta < 0 ? 3 : 0);
        if (steps != 0 && g_logs_overlay_open.load()) {
            LogsMoveSelection(steps);
            return 0;
        }
        if (steps != 0 && g_achievements_overlay_open.load()) {
            const auto filtered = GetFilteredAchievements(g_achievements_filter);
            const int total_items = static_cast<int>(filtered.size());
            g_achievements_selected = std::clamp(g_achievements_selected + steps, 0, std::max(0, total_items - 1));
            if (g_achievements_selected < g_achievements_scroll) g_achievements_scroll = g_achievements_selected;
            if (g_achievements_selected >= g_achievements_scroll + g_achievements_visible_count) {
                g_achievements_scroll = std::max(0, g_achievements_selected - g_achievements_visible_count + 1);
            }
            return 0;
        }
        return DefWindowProcA(hwnd, msg, wparam, lparam);
    }
    case WM_SETCURSOR:
        if (g_fullscreen && LOWORD(lparam) == HTCLIENT) {
            SetCursor(nullptr);
            return TRUE;
        }
        return DefWindowProcA(hwnd, msg, wparam, lparam);
    case WM_CLOSE:
        std::printf("\nJanela fechada pelo usuario.\n");
        FlushImageSettingsIni();
        hle::toypad::SavePortalState();
        render::VulkanRenderer::Instance().SavePipelineCache();
        hle::log::StopCapture();
        runtime::mp_net::Stop(); // 4.0: avisa o servidor que saiu (o TerminateProcess pula o atexit)
        if (!toypad_proc::IsExeRunning(L"LegoDimensionsLauncher.exe")) {
            toypad_proc::CloseAll();
        }
        TerminateProcess(GetCurrentProcess(), 0);
        return 0;
    default:
        break;
    }
    return DefWindowProcA(hwnd, msg, wparam, lparam);
}

bool g_check_modules = false; // --check-modules

void WindowThread() {
    InitMenuDefaults();
    LoadImageSettingsFromIni();
    WNDCLASSA wc{};
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "LegoDimensionsPcWindow";
    wc.hIcon = LoadIconA(wc.hInstance, MAKEINTRESOURCEA(1)); // Fase 50: icone do port (recurso 1)
    wc.hCursor = LoadCursorA(nullptr, IDC_ARROW);
    RegisterClassA(&wc);
    const u32 target_w = g_window_width.load();
    const u32 target_h = g_window_height.load();
    HWND hwnd = nullptr;
    int screen_w = GetSystemMetrics(SM_CXSCREEN);
    int screen_h = GetSystemMetrics(SM_CYSCREEN);
    if (screen_w <= 0 || screen_h <= 0) {
        screen_w = 1920;
        screen_h = 1080;
    }
    if (g_start_fullscreen.load()) {
        hwnd = CreateWindowA(wc.lpszClassName, "[LEGO Dimensions PC]", WS_POPUP | WS_VISIBLE,
                             0, 0, screen_w, screen_h, nullptr, nullptr, wc.hInstance, nullptr);
        g_fullscreen = true;
    } else {
        LONG client_w = static_cast<LONG>(target_w ? target_w : 1920), client_h = static_cast<LONG>(target_h ? target_h : 1080);
        // 1.9.1: resolucao maior que o monitor (ex. 4K numa tela 1080p): o jogo continua desenhado nela, mas a janela
        // encolhe para caber na area de trabalho, na mesma proporcao (antes passava da tela)
        RECT work{0, 0, screen_w, screen_h};
        SystemParametersInfoA(SPI_GETWORKAREA, 0, &work, 0);
        const LONG max_w = std::max<LONG>(320, work.right - work.left - 16), max_h = std::max<LONG>(240, work.bottom - work.top - 48);
        if (client_w > max_w || client_h > max_h) {
            const double fit = std::min(static_cast<double>(max_w) / client_w, static_cast<double>(max_h) / client_h);
            client_w = static_cast<LONG>(client_w * fit);
            client_h = static_cast<LONG>(client_h * fit);
        }
        RECT rect{0, 0, client_w, client_h};
        AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
        int win_w = rect.right - rect.left;
        int win_h = rect.bottom - rect.top;
        int x = (screen_w > win_w) ? (screen_w - win_w) / 2 : CW_USEDEFAULT;
        int y = (screen_h > win_h) ? (screen_h - win_h) / 2 : CW_USEDEFAULT;
        hwnd = CreateWindowA(wc.lpszClassName, "[LEGO Dimensions PC]", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                             x, y, win_w, win_h, nullptr, nullptr, wc.hInstance, nullptr);
        g_fullscreen = false;
    }
    if (!hwnd) {
        std::printf("WARNING: could not create window (error %lu)\n", GetLastError());
        return;
    }
    g_hwnd.store(hwnd);
    if (g_start_fullscreen.load()) {
        SetFullscreen(hwnd, true);
    }
    // Backend grafico: superficie do Vulkan presa a esta janela. Se falhar, a janela continua
    // como antes (preta, com o texto por GDI).
    auto& renderer = render::VulkanRenderer::Instance();
    if (renderer.Initialize(hwnd)) {
        log::Tagged("VULKAN", "initialized: %s", renderer.Describe().c_str());
        log::Tagged("VULKAN", "game shaders: %s; validation: %s",
                    renderer.GameShadersSupported() ? "device supports features required by modules (pairs in shaders_spv/pairs)"
                                                    : "device MISSING required features - base shaders only",
                    renderer.ValidationActive() ? "VK_LAYER_KHRONOS_validation enabled" : "desligada");
        // Fase 38: so com --check-modules. A conferencia segura o lock do backend enquanto le do disco
        // e cria um modulo para cada .spv solto (5 a 15 s): a thread de render e as cargas de par
        // ficavam paradas esse tempo todo na abertura.
        if (g_check_modules && !render::GameSpirvDirectory().empty() && !renderer.ValidationActive()) {
            u32 total = 0;
            const u32 accepted = renderer.CheckGameShaderModules(render::GameSpirvDirectory(), &total);
            log::Tagged("VULKAN", "game SPIR-V modules in %s: %u of %u accepted by vkCreateShaderModule",
                        render::GameSpirvDirectory().c_str(), accepted, total);
        }
    } else {
        log::Tagged("VULKAN", "NOT initialized: %s", renderer.LastError().c_str());
    }
    SetTimer(hwnd, kTitleTimer, 1000, nullptr);
    MSG msg;
    while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
}

// ------------------------------- VSync --------------------------------------
// A cada periodo conclui no maximo um flip pendente: atualiza o status e dispara o evento.
void VsyncThread() {
    auto next = std::chrono::steady_clock::now();
    for (;;) {
        if (g_unlocked_fps.load(std::memory_order_relaxed)) {
            std::unique_lock lock(g_mutex);
            g_flip_cv.wait(lock, [] { return !g_pending.empty() || !g_unlocked_fps.load(std::memory_order_relaxed); });
            if (!g_unlocked_fps.load(std::memory_order_relaxed) || g_pending.empty()) {
                continue;
            }
            const PendingFlip flip = g_pending.front();
            g_pending.pop_front();
            const u64 now_us = NowMicros();
            ++g_status.count;
            g_status.process_time = now_us;
            g_status.tsc = __rdtsc();
            g_status.submit_tsc = flip.submit_time;
            g_status.flip_arg = flip.flip_arg;
            g_status.current_buffer = flip.buffer_index;
            g_status.gc_queue_num = 0;
            g_status.flip_pending_num = static_cast<s32>(g_pending.size());
            g_flip_count.store(g_status.count);
            const s64 event_data = static_cast<s64>((now_us & 0xFFF) | ((g_status.count & 0xF) << 12) |
                                                    (static_cast<u64>(flip.flip_arg) << 16));
            const std::vector<FlipListener> listeners = g_listeners;
            lock.unlock();
            for (const FlipListener& listener : listeners) {
                equeue::Trigger(listener.queue, kEventFlip, equeue::kFilterVideoOut, event_data);
            }
            continue;
        }

        int rate = 0;
        {
            std::unique_lock lock(g_mutex);
            g_flip_cv.wait(lock, [] { return !g_pending.empty() || g_unlocked_fps.load(std::memory_order_relaxed); });
            if (g_unlocked_fps.load(std::memory_order_relaxed) || g_pending.empty()) {
                continue;
            }
            rate = g_force_60hz.load(std::memory_order_relaxed) ? 0 : g_flip_rate;
        }
        // True 60 Hz base clock (16.667 ms * (rate + 1): 60 FPS for rate=0, 30 FPS for rate=1).
        // Hybrid sleep + short spin avoids Windows timer jitter without wasting CPU when idle.
        const auto period = std::chrono::nanoseconds(16'666'667) * (rate + 1);
        const auto now = std::chrono::steady_clock::now();
        if (next + period <= now) {
            next = now;
        } else {
            next += period;
            constexpr auto kSpinMargin = std::chrono::microseconds(2000);
            if (next > now + kSpinMargin) {
                std::this_thread::sleep_until(next - kSpinMargin);
            }
            while (!g_unlocked_fps.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < next) {
                YieldProcessor();
            }
        }
        g_vsync_tick_ns.store(static_cast<u64>(next.time_since_epoch().count()), std::memory_order_release);

        std::vector<FlipListener> listeners;
        s64 event_data = 0;
        {
            std::lock_guard lock(g_mutex);
            if (g_pending.empty()) {
                continue;
            }
            const PendingFlip flip = g_pending.front();
            g_pending.pop_front();
            const u64 now = NowMicros();
            ++g_status.count;
            g_status.process_time = now;
            g_status.tsc = __rdtsc();
            g_status.submit_tsc = flip.submit_time;
            g_status.flip_arg = flip.flip_arg;
            g_status.current_buffer = flip.buffer_index;
            g_status.gc_queue_num = 0;
            g_status.flip_pending_num = static_cast<s32>(g_pending.size());
            g_flip_count.store(g_status.count);
            // SceVideoOutEventData: time:12 | count:4 | flipArg:48
            event_data = static_cast<s64>((now & 0xFFF) | ((g_status.count & 0xF) << 12) |
                                          (static_cast<u64>(flip.flip_arg) << 16));
            listeners = g_listeners;
        }
        for (const FlipListener& listener : listeners) {
            equeue::Trigger(listener.queue, kEventFlip, equeue::kFilterVideoOut, event_data);
        }
    }
}

HLE_IMPL(int, sceVideoOutOpen, int user_id, int bus_type, int index, const void* param) {
    bool start_window = false;
    {
        std::lock_guard lock(g_mutex);
        if (!g_open) {
            g_open = true;
            start_window = g_window_enabled && !g_window_started.exchange(true); // Fase 42: pode ja ter sido aberta
            std::thread(VsyncThread).detach();
        }
    }
    if (start_window) {
        std::thread(WindowThread).detach();
    }
    HLE_TRACE("user=%d bus=%d index=%d -> handle %d%s", user_id, bus_type, index, kHandle,
              start_window ? " (window created)" : "");
    return kHandle;
}
HLE_OVERRIDE(sceVideoOutOpen);

HLE_IMPL(int, sceVideoOutAddFlipEvent, equeue::Handle queue, int handle, void* udata) {
    HLE_TRACE("handle=%d udata=%p", handle, udata);
    if (handle != kHandle) {
        return kErrorInvalidHandle;
    }
    if (!equeue::Register(queue, kEventFlip, equeue::kFilterVideoOut, udata)) {
        return kErrorInvalidEventQueue;
    }
    std::lock_guard lock(g_mutex);
    g_listeners.push_back({queue, udata});
    return err::OK;
}
HLE_OVERRIDE(sceVideoOutAddFlipEvent);

// O setimo argumento (pitch) chega pela pilha.
HLE_IMPL(void, sceVideoOutSetBufferAttribute, BufferAttribute* attribute, u32 pixel_format, u32 tiling_mode,
         u32 aspect_ratio, u32 width, u32 height, u32 pitch_in_pixel) {
    HLE_TRACE("format=0x%x tiling=%u %ux%u pitch=%u", pixel_format, tiling_mode, width, height, pitch_in_pixel);
    if (!attribute) {
        return;
    }
    std::memset(attribute, 0, sizeof(*attribute));
    attribute->pixel_format = pixel_format;
    g_display_srgb = pixel_format == 0x80000000u || pixel_format == 0x80002200u;
    attribute->tiling_mode = tiling_mode;
    attribute->aspect_ratio = aspect_ratio;
    attribute->width = width;
    attribute->height = height;
    attribute->pitch_in_pixel = pitch_in_pixel;
}
HLE_OVERRIDE(sceVideoOutSetBufferAttribute);

HLE_IMPL(int, sceVideoOutRegisterBuffers, int handle, int start_index, void* const* addresses, int buffer_count,
         const BufferAttribute* attribute) {
    int result = 0; // indice do conjunto de buffers
    if (handle != kHandle) {
        result = kErrorInvalidHandle;
    } else if (!addresses || !attribute || buffer_count < 1 || buffer_count > 16 || start_index < 0) {
        result = kErrorInvalidValue;
    } else {
        std::lock_guard lock(g_mutex);
        g_width = attribute->width;
        g_height = attribute->height;
        g_buffers.resize(start_index + buffer_count);
        for (int i = 0; i < buffer_count; ++i) {
            g_buffers[start_index + i] = addresses[i];
        }
    }
    // 4.4.26: uma linha com as tres resolucoes (o jogo pede 1080p; o port desenha num alvo escalado; a janela tem o
    // tamanho dela). E o que identifica tela cortada / 2D em escala errada quando a janela e maior que 1080p.
    if (result == 0 && attribute) {
        u32 rw = 0, rh = 0;
        render::VulkanRenderer::Instance().GetConfiguredRenderResolution(&rw, &rh);
        std::printf("[RENDER] guest buffers %ux%u | configured render %ux%u | requested window %ux%u\n",
                    attribute->width, attribute->height, rw, rh, g_window_width.load(), g_window_height.load());
        std::fflush(stdout);
    }
    HLE_TRACE("handle=%d start=%d buffers=%d %ux%u first=%p -> %d", handle, start_index, buffer_count,
              attribute ? attribute->width : 0, attribute ? attribute->height : 0,
              (addresses && buffer_count > 0) ? addresses[0] : nullptr, result);
    return result;
}
HLE_OVERRIDE(sceVideoOutRegisterBuffers);

HLE_IMPL(int, sceVideoOutSetFlipRate, int handle, int rate) {
    HLE_QUIET("handle=%d rate=%d", handle, rate);
    if (handle != kHandle) {
        return kErrorInvalidHandle;
    }
    if (rate < 0 || rate > 2) {
        return kErrorInvalidValue;
    }
    std::lock_guard lock(g_mutex);
    g_flip_rate = rate;
    return err::OK;
}
HLE_OVERRIDE(sceVideoOutSetFlipRate);

HLE_IMPL(int, sceVideoOutSetWindowModeMargins, int handle, int top, int bottom) {
    HLE_QUIET("handle=%d top=%d bottom=%d", handle, top, bottom);
    return handle == kHandle ? err::OK : kErrorInvalidHandle;
}
HLE_OVERRIDE(sceVideoOutSetWindowModeMargins);

// Ajustes de gama da saida de video usados pelo jogo.
HLE_IMPL(int, sceVideoOutColorSettingsSetGamma_, void* settings, float gamma) {
    HLE_TRACE("gama=%g", static_cast<double>(gamma));
    if (!settings) {
        return kErrorInvalidAddress;
    }
    if (!std::isfinite(gamma) || gamma < 0.1f || gamma > 2.0f) {
        return kErrorInvalidValue;
    }
    static_cast<VideoOutColorSettings*>(settings)->gamma = gamma;
    return err::OK;
}
HLE_OVERRIDE(sceVideoOutColorSettingsSetGamma_);

HLE_IMPL(int, sceVideoOutAdjustColor_, int handle, const void* settings) {
    HLE_TRACE("handle=%d", handle);
    if (handle != kHandle) {
        return kErrorInvalidHandle;
    }
    if (!settings) {
        return kErrorInvalidAddress;
    }
    render::SetVideoOutGamma(static_cast<const VideoOutColorSettings*>(settings)->gamma);
    return err::OK;
}
HLE_OVERRIDE(sceVideoOutAdjustColor_);

} // namespace

void SetCheckModules(bool enabled) {
    g_check_modules = enabled;
}

void SetStartFullscreen(bool enabled) {
    g_start_fullscreen = enabled;
}

void SetWindowSize(u32 width, u32 height) {
    g_window_width = std::clamp(width, 320u, 7680u);
    g_window_height = std::clamp(height, 180u, 4320u);
}

u32 WindowWidth() {
    return g_window_width.load();
}

u32 WindowHeight() {
    return g_window_height.load();
}

void SetForce60Hz(bool enabled) {
    g_force_60hz = enabled;
}

void SetUnlockedFps(bool enabled) {
    g_unlocked_fps = enabled;
    g_flip_cv.notify_all();
}

bool IsUnlockedFps() {
    return g_unlocked_fps.load(std::memory_order_relaxed);
}

u32 TargetFpsCap() {
    if (g_unlocked_fps.load(std::memory_order_relaxed)) {
        return 0;
    }
    return g_force_60hz.load(std::memory_order_relaxed) ? 60u : 30u;
}

u64 LastVsyncTickNs() {
    if (g_unlocked_fps.load(std::memory_order_relaxed)) {
        return 0;
    }
    return g_vsync_tick_ns.load(std::memory_order_acquire);
}

void SetBlankFrequency(int hz) {
    g_blank_frequency.store(hz > 0 ? hz : 900);
}

int GetBlankFrequency() {
    return g_blank_frequency.load();
}

void InitVideoDefaults() {
    InitMenuDefaults();
}

bool RegisteredBufferSize(u64 address, u32* width, u32* height) {
    std::lock_guard lock(g_mutex);
    if (!address || std::ranges::find(g_buffers, reinterpret_cast<void*>(address)) == g_buffers.end()) return false;
    *width = g_width;
    *height = g_height;
    return true;
}

bool IsSrgbDisplayBuffer(u64 address) {
    if (!address || !g_display_srgb.load(std::memory_order_relaxed)) {
        return false;
    }
    std::lock_guard lock(g_mutex);
    for (const auto& buffer : g_buffers) {
        if (reinterpret_cast<u64>(buffer) == address) {
            return true;
        }
    }
    return false;
}

// ---------------- Fase 42: tela de carregamento ----------------
namespace {
// Fonte 5x7 (uma linha por byte, bit 4 = coluna da esquerda).
const u8* Glyph(char c) {
    static const u8 kLetters[26][7] = {
        {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}, {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E},
        {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E}, {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},
        {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}, {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E},
        {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}, {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},
        {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11}, {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
        {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}, {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},
        {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
        {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}, {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A}, {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},
        {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}};
    static const u8 kDigits[10][7] = {
        {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}, {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F},
        {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}, {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
        {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},
        {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}};
    static const u8 kSlash[7] = {0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10}, kPercent[7] = {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03},
                    kColon[7] = {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}, kDot[7] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C},
                    kDash[7] = {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}, kSpace[7] = {},
                    kDegree[7] = {0x0C, 0x12, 0x12, 0x0C, 0x00, 0x00, 0x00},
                    kLeftAngle[7] = {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02},
                    kRightAngle[7] = {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08},
                    kLeftBracket[7] = {0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E},
                    kRightBracket[7] = {0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E},
                    kLeftParen[7] = {0x04, 0x08, 0x10, 0x10, 0x10, 0x08, 0x04},
                    kRightParen[7] = {0x04, 0x02, 0x01, 0x01, 0x01, 0x02, 0x04},
                    kPlus[7] = {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00},
                    kEqual[7] = {0x00, 0x1F, 0x00, 0x00, 0x1F, 0x00, 0x00};
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    if (c >= 'A' && c <= 'Z') return kLetters[c - 'A'];
    if (c >= '0' && c <= '9') return kDigits[c - '0'];
    static const u8 kExcl[7] = {0x04, 0x04, 0x04, 0x04, 0x00, 0x04, 0x04};
    static const u8 kQuest[7] = {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04};
    static const u8 kComma[7] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x08};
    static const u8 kApos[7] = {0x04, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00};
    static const u8 kQuote[7] = {0x0A, 0x0A, 0x14, 0x00, 0x00, 0x00, 0x00};
    static const u8 kStar[7] = {0x00, 0x15, 0x0E, 0x1F, 0x0E, 0x15, 0x00};
    static const u8 kUnder[7] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F};
    static const u8 kPipe[7] = {0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04};
    static const u8 kBackslash[7] = {0x10, 0x10, 0x08, 0x04, 0x02, 0x01, 0x01};
    static const u8 kHash[7] = {0x0A, 0x1F, 0x0A, 0x0A, 0x1F, 0x0A, 0x00};
    static const u8 kAmp[7] = {0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D};
    static const u8 kSemi[7] = {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x04, 0x08};
    static const u8 kTilde[7] = {0x00, 0x00, 0x08, 0x15, 0x02, 0x00, 0x00};
    static const u8 kAt[7] = {0x0E, 0x11, 0x17, 0x15, 0x17, 0x10, 0x0E};
    static const u8 kDollar[7] = {0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04};
    static const u8 kLeftBrace[7] = {0x06, 0x08, 0x08, 0x10, 0x08, 0x08, 0x06};
    static const u8 kRightBrace[7] = {0x0C, 0x02, 0x02, 0x01, 0x02, 0x02, 0x0C};

    // Normalize accents
    unsigned char uc = static_cast<unsigned char>(c);
    if (uc == 0xC1 || uc == 0xC0 || uc == 0xC2 || uc == 0xC3 || uc == 0xE1 || uc == 0xE0 || uc == 0xE2 || uc == 0xE3) return kLetters['A' - 'A'];
    if (uc == 0xC9 || uc == 0xCA || uc == 0xE9 || uc == 0xEA) return kLetters['E' - 'A'];
    if (uc == 0xCD || uc == 0xED) return kLetters['I' - 'A'];
    if (uc == 0xD3 || uc == 0xD4 || uc == 0xD5 || uc == 0xF3 || uc == 0xF4 || uc == 0xF5) return kLetters['O' - 'A'];
    if (uc == 0xDA || uc == 0xFA) return kLetters['U' - 'A'];
    if (uc == 0xC7 || uc == 0xE7) return kLetters['C' - 'A'];

    switch (c) {
    case '/': return kSlash;
    case '\\': return kBackslash;
    case '%': return kPercent;
    case ':': return kColon;
    case ';': return kSemi;
    case '.': return kDot;
    case '-': return kDash;
    case '|': return kPipe;
    case '#': return kHash;
    case '&': return kAmp;
    case '~': return kTilde;
    case '@': return kAt;
    case '$': return kDollar;
    case '{': return kLeftBrace;
    case '}': return kRightBrace;
    case '^': return kDegree;
    case '<': return kLeftAngle;
    case '>': return kRightAngle;
    case '[': return kLeftBracket;
    case ']': return kRightBracket;
    case '(': return kLeftParen;
    case ')': return kRightParen;
    case '+': return kPlus;
    case '=': return kEqual;
    case '!': return kExcl;
    case '?': return kQuest;
    case ',': return kComma;
    case '\'': return kApos;
    case '"': return kQuote;
    case '*': return kStar;
    case '_': return kUnder;
    default: return kSpace;
    }
}

struct LoadingVertex {
    float x, y, z;
    u32 rgba; // R no byte baixo
};

// Coordenadas numa tela virtual de 1280x720 (origem no canto de cima, a esquerda).
void Quad(std::vector<LoadingVertex>& out, float x0, float y0, float x1, float y1, u32 rgba) {
    auto v = [&](float x, float y) { out.push_back({x / 640.0f - 1.0f, 1.0f - y / 360.0f, 0.0f, rgba}); };
    v(x0, y0), v(x1, y0), v(x1, y1);
    v(x0, y0), v(x1, y1), v(x0, y1);
}

float TextWidth(const std::string& text, float pixel) {
    return text.size() * 6.0f * pixel - pixel;
}

void Text(std::vector<LoadingVertex>& out, const std::string& text, float x, float y, float pixel, u32 rgba) {
    for (const char c : text) {
        const u8* rows = Glyph(c);
        for (int r = 0; r < 7; ++r) {
            for (int col = 0; col < 5; ++col) {
                if (rows[r] & (0x10 >> col)) {
                    Quad(out, x + col * pixel, y + r * pixel, x + (col + 1) * pixel, y + (r + 1) * pixel, rgba);
                }
            }
        }
        x += 6.0f * pixel;
    }
}

void DrawLoading(const std::vector<LoadingVertex>& vertices) {
    auto& renderer = render::VulkanRenderer::Instance();
    if (!vertices.empty()) {
        render::DrawCall draw;
        draw.vertex_data = vertices.data();
        draw.vertex_count = static_cast<u32>(vertices.size());
        draw.stride = sizeof(LoadingVertex);
        draw.position_offset = 0;
        draw.position_format = render::DrawCall::kFloat3;
        draw.has_color = true;
        draw.color_offset = 12;
        draw.primitive = render::DrawCall::kTriangleList;
        draw.blend = false;
        draw.uv_format = render::DrawCall::kUvNone;
        static const float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        std::memcpy(draw.mvp, kIdentity, sizeof(kIdentity));
        draw.viewport[0] = draw.viewport[1] = 0.0f;
        draw.viewport[2] = 1280.0f;
        draw.viewport[3] = 720.0f;
        draw.target_size[0] = 1280.0f;
        draw.target_size[1] = 720.0f;
        renderer.QueueDraw(draw);
    }
    renderer.DrawFrame(0);
}

// ---------------- Fase 65: contador de FPS / info (canto de cima, a esquerda) ----------------

constexpr u32 Rgba(u8 r, u8 g, u8 b, u8 a = 255) {
    return static_cast<u32>(r) | (static_cast<u32>(g) << 8) | (static_cast<u32>(b) << 16) | (static_cast<u32>(a) << 24);
}

struct TrophyThumbnail {
    static constexpr int kSize = 28; // crisp 28x28 downscaled PNG thumbnail
    u32 pixels[kSize * kSize] = {};
    bool loaded = false;
    bool tried = false;
};

static TrophyThumbnail g_trophy_thumbs[129]; // 0..127 = trophies, 128 = ICON0.PNG
static bool g_gdiplus_inited = false;
static std::mutex g_thumb_mutex;

static const TrophyThumbnail* GetTrophyThumbnail(int slot_id, const char* icon_name) {
    if (!icon_name || !*icon_name) return nullptr;
    const int idx = (slot_id < 0) ? 128 : slot_id;
    if (idx < 0 || idx >= 129) return nullptr;

    std::lock_guard lock(g_thumb_mutex);
    auto& thumb = g_trophy_thumbs[idx];
    if (thumb.loaded) return &thumb;
    if (thumb.tried) return nullptr;

    const auto root = hle::trophy::TrophyManager::Instance().GetRootPath();
    if (root.empty()) return nullptr;
    thumb.tried = true;

    if (!g_gdiplus_inited) {
        static ULONG_PTR s_token = 0;
        Gdiplus::GdiplusStartupInput input;
        Gdiplus::GdiplusStartup(&s_token, &input, nullptr);
        g_gdiplus_inited = true;
    }

    const std::filesystem::path icon_paths[] = {
        root / "assets" / "trophy" / "NPWR07423_00" / "Icons" / icon_name,
        root / "assets" / "trophy" / icon_name,
        root / "assets" / "trophy" / "Icons" / icon_name
    };

    for (const auto& p : icon_paths) {
        std::error_code ec;
        if (!std::filesystem::exists(p, ec)) continue;

        Gdiplus::Bitmap bmp(p.c_str());
        if (bmp.GetLastStatus() != Gdiplus::Ok) continue;

        Gdiplus::Bitmap small_bmp(TrophyThumbnail::kSize, TrophyThumbnail::kSize, PixelFormat32bppARGB);
        Gdiplus::Graphics g(&small_bmp);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.DrawImage(&bmp, 0, 0, TrophyThumbnail::kSize, TrophyThumbnail::kSize);

        for (int y = 0; y < TrophyThumbnail::kSize; ++y) {
            for (int x = 0; x < TrophyThumbnail::kSize; ++x) {
                Gdiplus::Color c;
                small_bmp.GetPixel(x, y, &c);
                thumb.pixels[y * TrophyThumbnail::kSize + x] = Rgba(c.GetR(), c.GetG(), c.GetB(), c.GetA());
            }
        }
        thumb.loaded = true;
        return &thumb;
    }
    return nullptr;
}

struct OverlayCanvas {
    std::vector<LoadingVertex>& out;
    float w, h; // tamanho da janela em pixels

    void Rect(float x0, float y0, float x1, float y1, u32 rgba) {
        auto v = [&](float x, float y) { out.push_back({x / (w * 0.5f) - 1.0f, 1.0f - y / (h * 0.5f), 0.0f, rgba}); };
        v(x0, y0), v(x1, y0), v(x1, y1);
        v(x0, y0), v(x1, y1), v(x0, y1);
    }
    void Circle(float cx, float cy, float r, u32 rgba) {
        const int steps = static_cast<int>(r);
        for (int dy = -steps; dy <= steps; ++dy) {
            float fdy = static_cast<float>(dy);
            float dx = std::sqrt(std::max(0.0f, r * r - fdy * fdy));
            Rect(cx - dx, cy + fdy, cx + dx, cy + fdy + 1.0f, rgba);
        }
    }
    void Pill(float x0, float y0, float x1, float y1, u32 rgba) {
        const float box_w = x1 - x0;
        const float box_h = y1 - y0;
        if (box_w <= 0.0f || box_h <= 0.0f) return;
        if (box_w >= box_h) {
            float r = box_h * 0.5f;
            Rect(x0 + r, y0, x1 - r, y1, rgba);
            const int steps = static_cast<int>(r);
            for (int dy = -steps; dy <= steps; ++dy) {
                float fdy = static_cast<float>(dy);
                float dx = std::sqrt(std::max(0.0f, r * r - fdy * fdy));
                Rect(x0 + r - dx, y0 + r + fdy, x0 + r, y0 + r + fdy + 1.0f, rgba);
                Rect(x1 - r, y0 + r + fdy, x1 - r + dx, y0 + r + fdy + 1.0f, rgba);
            }
        } else {
            float r = box_w * 0.5f;
            Rect(x0, y0 + r, x1, y1 - r, rgba);
            const int steps = static_cast<int>(r);
            for (int dx = -steps; dx <= steps; ++dx) {
                float fdx = static_cast<float>(dx);
                float dy = std::sqrt(std::max(0.0f, r * r - fdx * fdx));
                Rect(x0 + r + fdx, y0 + r - dy, x0 + r + fdx + 1.0f, y0 + r, rgba);
                Rect(x0 + r + fdx, y1 - r, x0 + r + fdx + 1.0f, y1 - r + dy, rgba);
            }
        }
    }
    void DrawThumbnail(const TrophyThumbnail* thumb, float x0, float y0, float size, float brightness = 1.0f) {
        if (!thumb || !thumb->loaded) return;
        const float px = size / static_cast<float>(TrophyThumbnail::kSize);
        for (int y = 0; y < TrophyThumbnail::kSize; ++y) {
            int x = 0;
            while (x < TrophyThumbnail::kSize) {
                u32 col = thumb->pixels[y * TrophyThumbnail::kSize + x];
                u8 a = static_cast<u8>((col >> 24) & 0xFF);
                if (a < 16) {
                    ++x;
                    continue;
                }
                int end_x = x + 1;
                while (end_x < TrophyThumbnail::kSize) {
                    if (thumb->pixels[y * TrophyThumbnail::kSize + end_x] != col) break;
                    ++end_x;
                }
                u8 r = static_cast<u8>(col & 0xFF);
                u8 g = static_cast<u8>((col >> 8) & 0xFF);
                u8 b = static_cast<u8>((col >> 16) & 0xFF);
                if (brightness < 0.99f) {
                    r = static_cast<u8>(r * brightness);
                    g = static_cast<u8>(g * brightness);
                    b = static_cast<u8>(b * brightness);
                }
                Rect(x0 + x * px, y0 + y * px, x0 + end_x * px, y0 + (y + 1) * px, Rgba(r, g, b, a));
                x = end_x;
            }
        }
    }
    // pixels acesos seguidos na mesma linha viram um retangulo so
    void Glyphs(const std::string& text, float x, float y, float pixel, u32 rgba) {
        for (const char c : text) {
            const u8* rows = Glyph(c);
            for (int r = 0; r < 7; ++r) {
                for (int col = 0; col < 5;) {
                    if (!(rows[r] & (0x10 >> col))) {
                        ++col;
                        continue;
                    }
                    int end = col;
                    while (end < 5 && (rows[r] & (0x10 >> end))) {
                        ++end;
                    }
                    Rect(x + col * pixel, y + r * pixel, x + end * pixel, y + (r + 1) * pixel, rgba);
                    col = end;
                }
            }
            x += 6.0f * pixel;
        }
    }
    // texto com sombra escura (le em cima de qualquer cena); devolve onde termina
    float Write(const std::string& text, float x, float y, float pixel, u32 rgba) {
        const float shadow = std::max(1.0f, pixel * 0.5f);
        Glyphs(text, x + shadow, y + shadow, pixel, 0xFF000000);
        Glyphs(text, x, y, pixel, rgba);
        return x + TextWidth(text, pixel);
    }
    // valor alinhado a direita em `right` + unidade menor logo depois
    void Value(const std::string& value, const char* unit, float right, float y, float pixel) {
        constexpr u32 kOrange = 0xFF008CFF, kWhite = 0xFFFFFFFF;
        Write(value, right - TextWidth(value, pixel), y, pixel, kOrange);
        if (unit && *unit) {
            Write(unit, right + pixel * 1.5f, y, pixel * 0.75f, kWhite);
        }
    }
    void DrawBitmap(const u8* rows, int num_rows, float x, float y, float pixel, u32 rgba) {
        for (int r = 0; r < num_rows; ++r) {
            for (int col = 0; col < 5;) {
                if (!(rows[r] & (0x10 >> col))) {
                    ++col;
                    continue;
                }
                int end = col;
                while (end < 5 && (rows[r] & (0x10 >> end))) {
                    ++end;
                }
                Rect(x + col * pixel, y + r * pixel, x + end * pixel, y + (r + 1) * pixel, rgba);
                col = end;
            }
        }
    }
};

constexpr u8 kTrophyCup[7] = {0x1F, 0x1F, 0x0E, 0x04, 0x04, 0x0E, 0x1F};
constexpr u8 kPadlock[5] = {0x0E, 0x0A, 0x1F, 0x1F, 0x1F};
constexpr u8 kTriangleUp[3] = {0x04, 0x0E, 0x1F};

static void RenderTrophyToast(OverlayCanvas& c, const RECT& client, float scale_ui,
                              const std::string& style, int trophy_id, char type,
                              const std::string& title, const std::string& desc,
                              float anim, bool is_preview) {
    u32 tier_col = Rgba(205, 127, 50); // Bronze
    const char* tier_en = "BRONZE";
    const char* tier_pt = "BRONZE";
    if (type == 'P') {
        tier_col = Rgba(0, 229, 255); // Platinum
        tier_en = "PLATINUM";
        tier_pt = "PLATINA";
    } else if (type == 'G') {
        tier_col = Rgba(255, 215, 0); // Gold
        tier_en = "GOLD";
        tier_pt = "OURO";
    } else if (type == 'S') {
        tier_col = Rgba(208, 212, 224); // Silver
        tier_en = "SILVER";
        tier_pt = "PRATA";
    }
    const char* tier_name = lang::Pt() ? tier_pt : tier_en;
    const TrophyDef* tdef = hle::trophy::TrophyManager::Instance().FindDef(trophy_id);
    const TrophyThumbnail* thumb = GetTrophyThumbnail(trophy_id >= 0 ? trophy_id : 16, tdef ? tdef->icon : "TROP016.PNG");

    if (style == "xbox") {
        const float box_w = 480.0f * scale_ui;
        const float box_h = 66.0f * scale_ui;
        const float cur_x = (client.right - box_w) * 0.5f;
        const float cur_y = is_preview ? (24.0f * scale_ui) : (24.0f * scale_ui - (1.0f - anim) * (box_h + 35.0f * scale_ui));

        c.Pill(cur_x, cur_y + 3.0f * scale_ui, cur_x + box_w, cur_y + box_h + 3.0f * scale_ui, Rgba(0, 0, 0, 102));
        c.Pill(cur_x, cur_y, cur_x + box_w, cur_y + box_h, Rgba(16, 124, 16));

        const float cr = (box_h - 16.0f * scale_ui) * 0.5f;
        const float cx = cur_x + 14.0f * scale_ui + cr;
        const float cy = cur_y + box_h * 0.5f;
        c.Circle(cx, cy, cr, Rgba(12, 98, 12));

        const float cup_p = scale_ui * 2.0f;
        c.DrawBitmap(kTrophyCup, 7, cx - 2.5f * cup_p, cy - 3.5f * cup_p, cup_p, Rgba(255, 255, 255));

        const float text_x = cx + cr + 14.0f * scale_ui;
        std::string hdr = lang::Pt() ? "Conquista desbloqueada" : "Achievement unlocked";
        c.Write(hdr, text_x, cur_y + 11.0f * scale_ui, 1.8f * scale_ui, Rgba(255, 255, 255));
        c.Write(title, text_x, cur_y + 35.0f * scale_ui, 1.6f * scale_ui, Rgba(216, 255, 216));

        if (is_preview) {
            const float lbl_w = 210.0f * scale_ui;
            const float lbl_x = cur_x + (box_w - lbl_w) * 0.5f;
            const float lbl_y = cur_y + box_h + 8.0f * scale_ui;
            c.Pill(lbl_x, lbl_y, lbl_x + lbl_w, lbl_y + 22.0f * scale_ui, Rgba(16, 20, 30, 238));
            std::string p_txt = lang::Pt() ? "[ PRE-VISUALIZACAO: XBOX ]" : "[ PREVIEW: XBOX ]";
            c.Write(p_txt, lbl_x + 10.0f * scale_ui, lbl_y + 5.0f * scale_ui, 1.25f * scale_ui, Rgba(80, 220, 80));
        }
    } else if (style == "xbox360") {
        const float box_w = 460.0f * scale_ui;
        const float box_h = 64.0f * scale_ui;
        const float cur_x = (client.right - box_w) * 0.5f;
        const float cur_y = is_preview ? (24.0f * scale_ui) : (24.0f * scale_ui - (1.0f - anim) * (box_h + 35.0f * scale_ui));

        c.Pill(cur_x - 1.5f * scale_ui, cur_y - 1.5f * scale_ui, cur_x + box_w + 1.5f * scale_ui, cur_y + box_h + 1.5f * scale_ui, Rgba(80, 80, 84));
        c.Pill(cur_x, cur_y, cur_x + box_w, cur_y + box_h, Rgba(28, 28, 31, 242));

        const float cr = (box_h - 16.0f * scale_ui) * 0.5f;
        const float cx = cur_x + 14.0f * scale_ui + cr;
        const float cy = cur_y + box_h * 0.5f;
        c.Circle(cx, cy, cr, Rgba(53, 53, 56));
        c.Circle(cx, cy, cr - 3.0f * scale_ui, Rgba(125, 125, 133));

        for (float dy = -cr + 1.0f; dy <= 0.0f; dy += 1.0f) {
            float dx = std::sqrt(std::max(0.0f, (cr - 1.0f) * (cr - 1.0f) - dy * dy));
            c.Rect(cx - dx, cy + dy, cx, cy + dy + 1.0f, Rgba(82, 176, 34));
        }

        const float text_x = cx + cr + 14.0f * scale_ui;
        std::string hdr = lang::Pt() ? "Conquista desbloqueada" : "Achievement unlocked";
        c.Write(hdr, text_x, cur_y + 11.0f * scale_ui, 1.8f * scale_ui, Rgba(224, 224, 224));
        c.Write(title, text_x, cur_y + 34.0f * scale_ui, 1.6f * scale_ui, Rgba(255, 255, 255));

        if (is_preview) {
            const float lbl_w = 230.0f * scale_ui;
            const float lbl_x = cur_x + (box_w - lbl_w) * 0.5f;
            const float lbl_y = cur_y + box_h + 8.0f * scale_ui;
            c.Pill(lbl_x, lbl_y, lbl_x + lbl_w, lbl_y + 22.0f * scale_ui, Rgba(16, 20, 30, 238));
            std::string p_txt = lang::Pt() ? "[ PRE-VISUALIZACAO: XBOX 360 ]" : "[ PREVIEW: XBOX 360 ]";
            c.Write(p_txt, lbl_x + 10.0f * scale_ui, lbl_y + 5.0f * scale_ui, 1.25f * scale_ui, Rgba(82, 176, 34));
        }
    } else if (style == "ps4") {
        const float box_w = 460.0f * scale_ui;
        const float box_h = 72.0f * scale_ui;
        const float cur_x = client.right - box_w - 24.0f * scale_ui;
        const float cur_y = is_preview ? (24.0f * scale_ui) : (24.0f * scale_ui - (1.0f - anim) * (box_h + 35.0f * scale_ui));

        c.Rect(cur_x - 2.0f * scale_ui, cur_y - 2.0f * scale_ui, cur_x + box_w + 2.0f * scale_ui, cur_y + box_h + 2.0f * scale_ui, Rgba(54, 56, 66));
        c.Rect(cur_x, cur_y, cur_x + box_w, cur_y + box_h, Rgba(22, 24, 30, 238));

        const float badge_sz = box_h - 16.0f * scale_ui;
        const float badge_x = cur_x + 8.0f * scale_ui;
        const float badge_y = cur_y + 8.0f * scale_ui;
        c.Rect(badge_x, badge_y, badge_x + badge_sz, badge_y + badge_sz, Rgba(36, 38, 48));

        if (thumb && thumb->loaded) {
            c.DrawThumbnail(thumb, badge_x + 2.0f * scale_ui, badge_y + 2.0f * scale_ui, badge_sz - 4.0f * scale_ui, 1.0f);
        } else {
            const float cup_p = scale_ui * 2.2f;
            c.DrawBitmap(kTrophyCup, 7, badge_x + (badge_sz - 5.0f * cup_p) * 0.5f, badge_y + (badge_sz - 7.0f * cup_p) * 0.5f, cup_p, tier_col);
        }

        const float text_x = badge_x + badge_sz + 12.0f * scale_ui;
        c.Write(title, text_x, cur_y + 14.0f * scale_ui, 2.0f * scale_ui, Rgba(255, 255, 255));
        const float mini_p = scale_ui * 1.4f;
        c.DrawBitmap(kTrophyCup, 7, text_x, cur_y + 40.0f * scale_ui, mini_p, tier_col);
        std::string sub = lang::Pt() ? "Trofeu conquistado!" : "Trophy earned!";
        c.Write(sub, text_x + 12.0f * scale_ui, cur_y + 40.0f * scale_ui, 1.4f * scale_ui, Rgba(160, 160, 178));

        if (is_preview) {
            const float lbl_w = 200.0f * scale_ui;
            const float lbl_x = cur_x + (box_w - lbl_w) * 0.5f;
            const float lbl_y = cur_y + box_h + 8.0f * scale_ui;
            c.Pill(lbl_x, lbl_y, lbl_x + lbl_w, lbl_y + 22.0f * scale_ui, Rgba(16, 20, 30, 238));
            std::string p_txt = lang::Pt() ? "[ PRE-VISUALIZACAO: PS4 ]" : "[ PREVIEW: PS4 ]";
            c.Write(p_txt, lbl_x + 10.0f * scale_ui, lbl_y + 5.0f * scale_ui, 1.25f * scale_ui, Rgba(0, 162, 255));
        }
    } else if (style == "steam") {
        const float box_w = 420.0f * scale_ui;
        const float box_h = 72.0f * scale_ui;
        const float cur_x = client.right - box_w - 24.0f * scale_ui;
        const float cur_y = is_preview ? (client.bottom - box_h - 24.0f * scale_ui) : (client.bottom - box_h - 24.0f * scale_ui + (1.0f - anim) * (box_h + 35.0f * scale_ui));

        c.Rect(cur_x - 2.0f * scale_ui, cur_y - 2.0f * scale_ui, cur_x + box_w + 2.0f * scale_ui, cur_y + box_h + 2.0f * scale_ui, Rgba(43, 71, 93));
        c.Rect(cur_x, cur_y, cur_x + box_w, cur_y + box_h, Rgba(23, 26, 33, 250));

        const float badge_sz = box_h - 16.0f * scale_ui;
        const float badge_x = cur_x + 8.0f * scale_ui;
        const float badge_y = cur_y + 8.0f * scale_ui;
        c.Rect(badge_x, badge_y, badge_x + badge_sz, badge_y + badge_sz, Rgba(14, 20, 27));

        if (thumb && thumb->loaded) {
            c.DrawThumbnail(thumb, badge_x + 2.0f * scale_ui, badge_y + 2.0f * scale_ui, badge_sz - 4.0f * scale_ui, 1.0f);
        } else {
            const float cup_p = scale_ui * 2.2f;
            c.DrawBitmap(kTrophyCup, 7, badge_x + (badge_sz - 5.0f * cup_p) * 0.5f, badge_y + (badge_sz - 7.0f * cup_p) * 0.5f, cup_p, Rgba(102, 192, 244));
        }

        const float text_x = badge_x + badge_sz + 12.0f * scale_ui;
        std::string hdr = lang::Pt() ? "Steam - Conquista Desbloqueada" : "Steam - Achievement Unlocked";
        c.Write(hdr, text_x, cur_y + 9.0f * scale_ui, 1.4f * scale_ui, Rgba(102, 192, 244));
        c.Write(title, text_x, cur_y + 26.0f * scale_ui, 1.8f * scale_ui, Rgba(255, 255, 255));
        c.Write(desc, text_x, cur_y + 48.0f * scale_ui, 1.2f * scale_ui, Rgba(143, 152, 160));

        if (is_preview) {
            const float lbl_w = 210.0f * scale_ui;
            const float lbl_x = cur_x + (box_w - lbl_w) * 0.5f;
            const float lbl_y = cur_y - 26.0f * scale_ui;
            c.Pill(lbl_x, lbl_y, lbl_x + lbl_w, lbl_y + 22.0f * scale_ui, Rgba(16, 20, 30, 238));
            std::string p_txt = lang::Pt() ? "[ PRE-VISUALIZACAO: STEAM ]" : "[ PREVIEW: STEAM ]";
            c.Write(p_txt, lbl_x + 10.0f * scale_ui, lbl_y + 5.0f * scale_ui, 1.25f * scale_ui, Rgba(102, 192, 244));
        }
    } else {
        // PS5 style (qualified tier)
        const float box_w = 500.0f * scale_ui;
        const float box_h = 78.0f * scale_ui;
        const float cur_x = (client.right - box_w) * 0.5f;
        const float cur_y = is_preview ? (24.0f * scale_ui) : (24.0f * scale_ui - (1.0f - anim) * (box_h + 35.0f * scale_ui));

        c.Pill(cur_x - 2.5f * scale_ui, cur_y - 2.5f * scale_ui, cur_x + box_w + 2.5f * scale_ui, cur_y + box_h + 2.5f * scale_ui, tier_col);
        c.Pill(cur_x, cur_y, cur_x + box_w, cur_y + box_h, Rgba(15, 18, 24, 244));

        // Left vertical accent pill strictly inside rounded cap
        c.Pill(cur_x + 15.0f * scale_ui, cur_y + 18.0f * scale_ui, cur_x + 19.0f * scale_ui, cur_y + box_h - 18.0f * scale_ui, tier_col);

        const float badge_sz = box_h - 22.0f * scale_ui;
        const float bx = cur_x + 26.0f * scale_ui;
        const float by = cur_y + 11.0f * scale_ui;
        c.Rect(bx - 1.0f, by - 1.0f, bx + badge_sz + 1.0f, by + badge_sz + 1.0f, tier_col);
        c.Rect(bx, by, bx + badge_sz, by + badge_sz, Rgba(22, 26, 36));
        if (thumb && thumb->loaded) {
            c.DrawThumbnail(thumb, bx + 2.0f * scale_ui, by + 2.0f * scale_ui, badge_sz - 4.0f * scale_ui, 1.0f);
        } else {
            const float cup_p = scale_ui * 2.2f;
            c.DrawBitmap(kTrophyCup, 7, bx + (badge_sz - 5.0f * cup_p) * 0.5f, by + (badge_sz - 7.0f * cup_p) * 0.5f, cup_p, tier_col);
        }

        const float text_x = bx + badge_sz + 14.0f * scale_ui;
        const float mini_p = scale_ui * 1.4f;
        c.DrawBitmap(kTrophyCup, 7, text_x, cur_y + 10.0f * scale_ui, mini_p, tier_col);
        std::string hdr = std::string(lang::Pt() ? "TROFEU DE " : "") + tier_name + (lang::Pt() ? " CONQUISTADO!" : " TROPHY EARNED!");
        c.Write(hdr, text_x + 12.0f * scale_ui, cur_y + 10.0f * scale_ui, 1.5f * scale_ui, tier_col);
        c.Write(title, text_x, cur_y + 29.0f * scale_ui, 2.0f * scale_ui, Rgba(255, 255, 255));
        c.Write(desc, text_x, cur_y + 53.0f * scale_ui, 1.3f * scale_ui, Rgba(170, 175, 185));

        if (is_preview) {
            const float lbl_w = 260.0f * scale_ui;
            const float lbl_x = cur_x + (box_w - lbl_w) * 0.5f;
            const float lbl_y = cur_y + box_h + 8.0f * scale_ui;
            c.Pill(lbl_x, lbl_y, lbl_x + lbl_w, lbl_y + 22.0f * scale_ui, Rgba(16, 20, 30, 238));
            std::string p_txt = lang::Pt() ? "[ PRE-VISUALIZACAO: PS5 ]" : "[ PREVIEW: PS5 ]";
            c.Write(p_txt, lbl_x + 12.0f * scale_ui, lbl_y + 5.0f * scale_ui, 1.25f * scale_ui, tier_col);
        }
    }
}

// ---- 3.0: pop-up de conquista em alta resolucao, no visual de cada console (hle/trophy_popup) ----
// A imagem do pop-up vai para uma textura fixa (atlas) e o overlay desenha os retangulos da animacao por cima de tudo.
struct PopupVertex {
    float x, y, z;
    u32 rgba;
    float u, v;
};
constexpr u32 kPopupAtlasW = 2048, kPopupAtlasH = 1024;
constexpr u64 kPopupAtlasKey = 0x7E0F'A11C'0000'0001ull;
static hle::trophy_popup::Image g_popup_image;

// Desenha a imagem do pop-up (so quando o conteudo, o estilo ou o tamanho da janela mudam) e a envia como textura.
static bool PreparePopup(float ch, const std::string& style, int trophy_id, char type, const std::string& title,
                         const std::string& desc) {
    static std::string s_key;
    static bool s_ok = false, s_uploaded = false;
    static std::vector<u32> s_atlas;
    const float scale = std::clamp(ch / 1080.0f, 0.6f, 2.2f);
    char scale_text[16];
    std::snprintf(scale_text, sizeof(scale_text), "%.3f", scale);
    const std::string key = style + '\x1f' + std::to_string(trophy_id) + type + '\x1f' + title + '\x1f' + desc + '\x1f' +
                            (lang::Pt() ? "pt" : "en") + scale_text;
    if (key == s_key) {
        return s_ok;
    }
    s_key = key;
    const hle::trophy_popup::Request request{style, trophy_id, type, title, desc, lang::Pt(), scale};
    s_ok = hle::trophy_popup::Render(request, &g_popup_image) && g_popup_image.w <= int(kPopupAtlasW) &&
           g_popup_image.h <= int(kPopupAtlasH);
    if (!s_ok) {
        log::Tagged("TROPHY", "popup image failed (%s)", style.c_str());
        return false;
    }
    s_atlas.assign(size_t(kPopupAtlasW) * kPopupAtlasH, 0);
    for (int y = 0; y < g_popup_image.h; ++y) {
        std::memcpy(&s_atlas[size_t(y) * kPopupAtlasW], &g_popup_image.rgba[size_t(y) * g_popup_image.w], size_t(g_popup_image.w) * 4);
    }
    render::TextureData texture;
    texture.format = render::TextureData::kRgba8;
    texture.width = kPopupAtlasW;
    texture.height = kPopupAtlasH;
    texture.data = s_atlas.data();
    texture.bytes = s_atlas.size() * 4;
    auto& renderer = render::VulkanRenderer::Instance();
    s_ok = s_uploaded && renderer.HasTexture(kPopupAtlasKey) ? renderer.UpdateTexture(kPopupAtlasKey, texture)
                                                              : renderer.UploadTexture(kPopupAtlasKey, texture);
    s_uploaded = s_ok;
    if (!s_ok) {
        log::Tagged("TROPHY", "popup texture upload failed");
    }
    return s_ok;
}

static void QueuePopup(float cw, float ch, float elapsed, float remaining) {
    static std::vector<hle::trophy_popup::Quad> quads;
    static std::vector<PopupVertex> vertices;
    quads.clear();
    vertices.clear();
    hle::trophy_popup::Layout(g_popup_image, cw, ch, elapsed, remaining, &quads);
    for (const auto& q : quads) {
        const u32 color = (q.tint & 0xFFFFFFu) | (static_cast<u32>(std::clamp(q.alpha, 0.0f, 1.0f) * 255.0f + 0.5f) << 24);
        const float mx = (q.x0 + q.x1) * 0.5f, my = (q.y0 + q.y1) * 0.5f, cs = std::cos(q.angle), sn = std::sin(q.angle);
        auto v = [&](float x, float y, float tu, float tv) {
            if (q.angle != 0.0f) { // rotacao em volta do centro (o logo do Xbox One rolando)
                const float dx = x - mx, dy = y - my;
                x = mx + dx * cs - dy * sn, y = my + dx * sn + dy * cs;
            }
            vertices.push_back({x / (cw * 0.5f) - 1.0f, 1.0f - y / (ch * 0.5f), 0.0f, color, tu / kPopupAtlasW, tv / kPopupAtlasH});
        };
        v(q.x0, q.y0, q.u0, q.v0), v(q.x1, q.y0, q.u1, q.v0), v(q.x1, q.y1, q.u1, q.v1);
        v(q.x0, q.y0, q.u0, q.v0), v(q.x1, q.y1, q.u1, q.v1), v(q.x0, q.y1, q.u0, q.v1);
    }
    if (vertices.empty()) {
        return;
    }
    render::DrawCall draw;
    draw.vertex_data = vertices.data();
    draw.vertex_count = static_cast<u32>(vertices.size());
    draw.stride = sizeof(PopupVertex);
    draw.position_offset = 0;
    draw.position_format = render::DrawCall::kFloat3;
    draw.has_color = true;
    draw.color_offset = 12;
    draw.primitive = render::DrawCall::kTriangleList;
    draw.blend = true;
    draw.uv_format = render::DrawCall::kUvFloat2;
    draw.uv_offset = 16;
    draw.texture_key = kPopupAtlasKey;
    static const float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    std::memcpy(draw.mvp, kIdentity, sizeof(kIdentity));
    draw.viewport[0] = draw.viewport[1] = 0.0f;
    draw.viewport[2] = draw.target_size[0] = cw;
    draw.viewport[3] = draw.target_size[1] = ch;
    render::VulkanRenderer::Instance().QueueDraw(draw);
}

static std::vector<std::string> WrapText(const std::string& text, size_t max_chars, size_t max_lines) {
    std::vector<std::string> lines;
    if (text.empty() || max_chars == 0 || max_lines == 0) return lines;
    size_t pos = 0;
    while (pos < text.size() && lines.size() < max_lines) {
        if (text.size() - pos <= max_chars) {
            lines.push_back(text.substr(pos));
            pos = text.size();
            break;
        }
        if (lines.size() + 1 == max_lines) {
            std::string tail = text.substr(pos, max_chars > 3 ? max_chars - 3 : max_chars);
            if (max_chars > 3) tail += "...";
            lines.push_back(std::move(tail));
            break;
        }
        size_t cut = text.rfind(' ', pos + max_chars);
        if (cut == std::string::npos || cut <= pos + max_chars / 2) {
            cut = pos + max_chars;
            lines.push_back(text.substr(pos, cut - pos));
            pos = cut;
        } else {
            lines.push_back(text.substr(pos, cut - pos));
            pos = cut + 1;
        }
    }
    return lines;
}

static void RenderLogsOverlay(OverlayCanvas& c, const RECT& client) {
    const float scale_ui = client.bottom >= 1400 ? 1.35f : (client.bottom >= 1000 ? 1.0f : 0.75f);
    const bool pt = lang::Pt();

    const float pad_x = client.right * 0.03f;
    const float pad_y = client.bottom * 0.035f;
    const float box_x0 = pad_x;
    const float box_x1 = client.right - pad_x;
    const float box_y0 = pad_y;
    const float box_y1 = client.bottom - pad_y;
    const float box_w = box_x1 - box_x0;

    // Backdrop & outer frame
    c.Rect(0, 0, client.right, client.bottom, Rgba(6, 9, 14, 240));
    c.Rect(box_x0 - 2.0f, box_y0 - 2.0f, box_x1 + 2.0f, box_y1 + 2.0f, Rgba(56, 130, 210, 220));
    c.Rect(box_x0, box_y0, box_x1, box_y1, Rgba(13, 16, 23, 248));

    hle::log::LogStats stats{};
    hle::log::GetCaptureStats(&stats);
    const auto entries = hle::log::GetCapturedLogs(g_logs_filter);
    const int count = static_cast<int>(entries.size());

    // Header strip
    const float hdr_y = box_y0 + 12.0f * scale_ui;
    const std::string title = pt ? "PAINEL DE LOGS E DIAGNOSTICO [F9]" : "LOGS & DIAGNOSTICS PANEL [F9]";
    c.Write(title, box_x0 + 16.0f * scale_ui, hdr_y, 2.0f * scale_ui, Rgba(92, 198, 255));

    // Live counters & status pills on header right
    char cnt_buf[180];
    std::snprintf(cnt_buf, sizeof(cnt_buf),
                  pt ? "ERROS: %llu  |  AVISOS: %llu  |  CUTSCENE/AV: %llu  |  STUBS: %llu  |  LINHAS: %llu"
                     : "ERRORS: %llu  |  WARNINGS: %llu  |  CUTSCENE/AV: %llu  |  STUBS: %llu  |  LINES: %llu",
                  static_cast<unsigned long long>(stats.error_count),
                  static_cast<unsigned long long>(stats.warning_count),
                  static_cast<unsigned long long>(stats.cutscene_count),
                  static_cast<unsigned long long>(stats.stub_count),
                  static_cast<unsigned long long>(stats.total_lines));
    const float cnt_font = 1.35f * scale_ui;
    c.Write(cnt_buf, box_x0 + 16.0f * scale_ui, hdr_y + 20.0f * scale_ui, cnt_font,
            stats.error_count > 0 ? Rgba(255, 118, 118) : Rgba(180, 190, 210));

    // Badges top right: [PAUSADO / AO VIVO] [VERBOSE]
    std::string state_badge = stats.paused ? (pt ? "[PAUSADO]" : "[PAUSED]") : (g_logs_auto_follow ? (pt ? "[AO VIVO]" : "[LIVE]") : (pt ? "[INSPECIONANDO]" : "[INSPECTING]"));
    std::string verb_badge = hle::log::g_verbose ? "[VERBOSE: ON]" : "[VERBOSE: OFF]";
    const float b_font = 1.35f * scale_ui;
    const float vw = TextWidth(verb_badge, b_font);
    const float sw = TextWidth(state_badge, b_font);
    c.Write(verb_badge, box_x1 - vw - 16.0f * scale_ui, hdr_y + 2.0f * scale_ui, b_font,
            hle::log::g_verbose ? Rgba(255, 210, 75) : Rgba(130, 140, 160));
    c.Write(state_badge, box_x1 - vw - sw - 34.0f * scale_ui, hdr_y + 2.0f * scale_ui, b_font,
            stats.paused ? Rgba(255, 175, 65) : Rgba(95, 235, 145));

    // Cutscene / AVPlayer live diagnostics bar
    const float av_y0 = hdr_y + 38.0f * scale_ui;
    const float av_h = 26.0f * scale_ui;
    c.Rect(box_x0 + 14.0f * scale_ui, av_y0, box_x1 - 14.0f * scale_ui, av_y0 + av_h, Rgba(20, 26, 38, 235));
    const std::string av_diag = hle::avplayer::GetDiagnosticsSummary(pt);
    const float av_font = 1.3f * scale_ui;
    const size_t av_max_chars = static_cast<size_t>(std::max(30.0f, (box_w - 44.0f * scale_ui) / (6.0f * av_font)));
    std::string av_shown = av_diag.size() > av_max_chars ? (av_diag.substr(0, av_max_chars - 3) + "...") : av_diag;
    const bool av_has_err = (av_diag.find("ERRO:") != std::string::npos || av_diag.find("ERR:") != std::string::npos);
    c.Write(av_shown, box_x0 + 22.0f * scale_ui, av_y0 + 8.0f * scale_ui, av_font,
            av_has_err ? Rgba(255, 110, 110) : Rgba(125, 220, 255));

    // Filter tabs row
    const float tab_y0 = av_y0 + av_h + 8.0f * scale_ui;
    const float tab_h = 24.0f * scale_ui;
    const float tab_font = 1.3f * scale_ui;
    struct TabDef {
        hle::log::LogFilter id;
        std::string label;
        u32 accent;
    };
    const TabDef tabs[] = {
        {hle::log::LogFilter::kAll,      pt ? "TODAS"       : "ALL",         Rgba(110, 185, 255)},
        {hle::log::LogFilter::kErrors,   (pt ? "ERROS ("     : "ERRORS (")    + std::to_string(stats.error_count) + ")", Rgba(255, 95, 95)},
        {hle::log::LogFilter::kWarnings, (pt ? "AVISOS ("    : "WARNINGS (")  + std::to_string(stats.warning_count) + ")", Rgba(255, 195, 70)},
        {hle::log::LogFilter::kCutscene, (pt ? "CUTSCENE/AV (" : "CUTSCENE/AV (") + std::to_string(stats.cutscene_count) + ")", Rgba(80, 225, 255)},
        {hle::log::LogFilter::kStubs,    "STUBS (" + std::to_string(stats.stub_count) + ")", Rgba(215, 170, 255)},
        {hle::log::LogFilter::kGame,     pt ? "JOGO [GAME]" : "GAME [GAME]", Rgba(130, 235, 155)},
        {hle::log::LogFilter::kMultiplayer, "MULTIPLAYER [MP]", Rgba(255, 150, 90)}, // 4.4.9
    };
    float tab_x = box_x0 + 16.0f * scale_ui;
    for (const auto& t : tabs) {
        const bool active = (t.id == g_logs_filter);
        const float tw = TextWidth(t.label, tab_font) + 18.0f * scale_ui;
        c.Pill(tab_x, tab_y0, tab_x + tw, tab_y0 + tab_h, active ? Rgba(42, 68, 108, 255) : Rgba(24, 29, 40, 220));
        if (active) {
            c.Rect(tab_x + 8.0f * scale_ui, tab_y0 + tab_h - 3.0f * scale_ui, tab_x + tw - 8.0f * scale_ui, tab_y0 + tab_h, t.accent);
        }
        c.Write(t.label, tab_x + 9.0f * scale_ui, tab_y0 + 7.0f * scale_ui, tab_font, active ? Rgba(255, 255, 255) : Rgba(155, 165, 185));
        tab_x += tw + 8.0f * scale_ui;
    }

    // 4.4.9: linha viva do multiplayer (posicao de cada amigo x posicao do fantasma aqui) - so na aba MULTIPLAYER
    float mp_bar_bottom = tab_y0 + tab_h;
    if (g_logs_filter == hle::log::LogFilter::kMultiplayer) {
        const std::string mp_line = runtime::multiplayer::DebugSummary();
        if (!mp_line.empty()) {
            const float mp_y0 = tab_y0 + tab_h + 6.0f * scale_ui;
            const float mp_h = 24.0f * scale_ui;
            const float mp_font = 1.3f * scale_ui;
            c.Rect(box_x0 + 14.0f * scale_ui, mp_y0, box_x1 - 14.0f * scale_ui, mp_y0 + mp_h, Rgba(40, 26, 16, 235));
            const size_t mp_max = static_cast<size_t>(std::max(30.0f, (box_w - 44.0f * scale_ui) / (6.0f * mp_font)));
            std::string shown = mp_line;
            if (shown.size() > mp_max) shown = shown.substr(0, mp_max > 3 ? mp_max - 3 : mp_max) + "...";
            c.Write(shown, box_x0 + 22.0f * scale_ui, mp_y0 + 7.0f * scale_ui, mp_font, Rgba(255, 190, 120));
            mp_bar_bottom = mp_y0 + mp_h;
        }
    }

    // Geometry for list vs bottom Inspector Box
    const float footer_y = box_y1 - 22.0f * scale_ui;
    const float insp_h = 114.0f * scale_ui;
    const float insp_y1 = footer_y - 8.0f * scale_ui;
    const float insp_y0 = insp_y1 - insp_h;
    const float list_y0 = mp_bar_bottom + 10.0f * scale_ui;
    const float list_y1 = insp_y0 - 8.0f * scale_ui;
    const float list_h = std::max(60.0f * scale_ui, list_y1 - list_y0);

    c.Rect(box_x0 + 14.0f * scale_ui, list_y0, box_x1 - 14.0f * scale_ui, list_y1, Rgba(10, 12, 18, 230));

    const float row_h = 20.0f * scale_ui;
    const float row_font = 1.35f * scale_ui;
    g_logs_visible_count = std::clamp(static_cast<int>(list_h / row_h), 6, 36);
    LogsSyncBounds(count);

    const float text_left = box_x0 + 22.0f * scale_ui;
    const float text_right = box_x1 - 24.0f * scale_ui;
    const size_t row_max_chars = static_cast<size_t>(std::max(30.0f, (text_right - text_left) / (6.0f * row_font)));

    for (int r = 0; r < g_logs_visible_count; ++r) {
        const int idx = g_logs_scroll + r;
        if (idx >= count) break;

        const auto& e = entries[idx];
        const bool is_sel = (idx == g_logs_selected);
        const float ry0 = list_y0 + 4.0f * scale_ui + r * row_h;
        const float ry1 = ry0 + row_h - 1.0f;

        if (is_sel) {
            c.Rect(box_x0 + 15.0f * scale_ui, ry0, box_x1 - 20.0f * scale_ui, ry1, Rgba(44, 62, 94, 240));
            c.Rect(box_x0 + 15.0f * scale_ui, ry0, box_x0 + 18.0f * scale_ui, ry1, Rgba(92, 198, 255));
        } else if (e.severity == 2) {
            c.Rect(box_x0 + 15.0f * scale_ui, ry0, box_x1 - 20.0f * scale_ui, ry1, Rgba(64, 18, 22, 130));
        } else if (e.severity == 1 && (r % 2 == 0)) {
            c.Rect(box_x0 + 15.0f * scale_ui, ry0, box_x1 - 20.0f * scale_ui, ry1, Rgba(52, 40, 14, 90));
        }

        const char* tag = e.severity == 2 ? "[ERR]" : (e.severity == 1 ? "[WRN]" : (e.is_cutscene ? "[CUT]" : "[INF]"));
        u32 col = Rgba(210, 216, 228);
        if (e.severity == 2) col = Rgba(255, 115, 115);
        else if (e.severity == 1) col = Rgba(255, 208, 90);
        else if (e.is_cutscene) col = Rgba(105, 225, 255);
        else if (e.is_game) col = Rgba(145, 232, 165);
        else if (is_sel) col = Rgba(255, 255, 255);

        char prefix[32];
        std::snprintf(prefix, sizeof(prefix), "%6.1fs %s ", e.time_s, tag);
        std::string line_str = std::string(prefix) + e.text;
        if (line_str.size() > row_max_chars) {
            line_str.resize(row_max_chars > 3 ? row_max_chars - 3 : row_max_chars);
            if (row_max_chars > 3) line_str += "...";
        }
        c.Write(line_str, text_left, ry0 + 5.0f * scale_ui, row_font, col);
    }

    if (count == 0) {
        const std::string empty_msg = pt ? "Nenhum log nesta categoria ainda." : "No log entries in this category yet.";
        c.Write(empty_msg, text_left + 12.0f * scale_ui, list_y0 + 28.0f * scale_ui, 1.6f * scale_ui, Rgba(140, 148, 168));
    }

    // Scrollbar on list right edge
    const float sb_x0 = box_x1 - 12.0f * scale_ui;
    const float sb_x1 = box_x1 - 7.0f * scale_ui;
    c.Pill(sb_x0, list_y0 + 4.0f * scale_ui, sb_x1, list_y1 - 4.0f * scale_ui, Rgba(24, 28, 38));
    if (count > g_logs_visible_count) {
        const float track_h = (list_y1 - 4.0f * scale_ui) - (list_y0 + 4.0f * scale_ui);
        const float thumb_h = std::max(24.0f * scale_ui, track_h * g_logs_visible_count / count);
        const float thumb_y0 = (list_y0 + 4.0f * scale_ui) +
                               (track_h - thumb_h) * (static_cast<float>(g_logs_scroll) / (count - g_logs_visible_count));
        c.Pill(sb_x0, thumb_y0, sb_x1, thumb_y0 + thumb_h, Rgba(92, 138, 198));
    }

    // Bottom Inspector Box: full unwrapped line + human-readable Reason / Diagnosis
    c.Rect(box_x0 + 14.0f * scale_ui, insp_y0, box_x1 - 14.0f * scale_ui, insp_y1, Rgba(18, 22, 32, 245));
    c.Rect(box_x0 + 14.0f * scale_ui, insp_y0, box_x1 - 14.0f * scale_ui, insp_y0 + 2.0f * scale_ui, Rgba(56, 130, 210));

    const float insp_font = 1.3f * scale_ui;
    const size_t insp_max_chars = static_cast<size_t>(std::max(35.0f, (box_w - 46.0f * scale_ui) / (6.0f * insp_font)));
    if (count > 0) {
        const auto& sel = entries[std::clamp(g_logs_selected, 0, count - 1)];
        const auto wrapped_raw = WrapText(sel.text, insp_max_chars, 2);
        float iy = insp_y0 + 10.0f * scale_ui;
        for (const auto& wl : wrapped_raw) {
            c.Write(wl, text_left, iy, insp_font, Rgba(240, 244, 252));
            iy += 16.0f * scale_ui;
        }
        const std::string reason = hle::log::ExplainLogEntry(sel, pt);
        const auto wrapped_reason = WrapText(reason, insp_max_chars, 2);
        float ry = insp_y0 + 50.0f * scale_ui;
        for (const auto& rl : wrapped_reason) {
            c.Write(rl, text_left, ry, insp_font, Rgba(255, 212, 92));
            ry += 16.0f * scale_ui;
        }
    } else {
        c.Write(pt ? "DICA: Use [D] para capturar threads/cutscene ou [V] para ligar Verbose HLE."
                   : "TIP: Press [D] to dump thread/cutscene snapshot or [V] for Verbose HLE.",
                text_left, insp_y0 + 16.0f * scale_ui, insp_font, Rgba(165, 175, 195));
    }

    if (g_logs_banner_timer > 0) {
        --g_logs_banner_timer;
        const float bw = TextWidth(g_logs_banner_msg, insp_font) + 20.0f * scale_ui;
        const float bx = std::max(text_left, box_x1 - 18.0f * scale_ui - bw);
        const float by = insp_y1 - 24.0f * scale_ui;
        c.Pill(bx, by, bx + bw, by + 20.0f * scale_ui, Rgba(22, 82, 44, 240));
        c.Write(g_logs_banner_msg, bx + 10.0f * scale_ui, by + 5.0f * scale_ui, insp_font, Rgba(150, 255, 175));
    }

    // Footer shortcuts
    const std::string footer = pt
        ? "[CIMA/BAIXO] ROLAR  [TAB/ESQ/DIR] FILTRO  [F] AO VIVO  [P] PAUSAR  [C] LIMPAR  [V] VERBOSE  [D] DUMP  [X] PARAR AV  [S/ENTER] SALVAR+COPIAR  [F9/ESC] FECHAR"
        : "[UP/DOWN] SCROLL  [TAB/L/R] FILTER  [F] LIVE  [P] PAUSE  [C] CLEAR  [V] VERBOSE  [D] SNAPSHOT  [X] STOP AV  [S/ENTER] SAVE+COPY  [F9/ESC] CLOSE";
    const float font_foot = 1.2f * scale_ui;
    const float foot_w = TextWidth(footer, font_foot);
    const float eff_foot = (foot_w > box_w - 24.0f * scale_ui) ? (font_foot * (box_w - 24.0f * scale_ui) / foot_w) : font_foot;
    c.Write(footer, box_x0 + (box_w - TextWidth(footer, eff_foot)) * 0.5f, footer_y, eff_foot, Rgba(130, 142, 165));
}

} // namespace

void SetStatsOverlay(bool enabled) {
    g_stats_overlay = enabled;
    if (enabled) {
        runtime::hwmon::Start();
    }
}

namespace {

constexpr u64 kGraphicsFontTexture = 0x4c444e75466f6e74;

bool DrawNativeGraphicsPage(OverlayCanvas& canvas) {
    auto& renderer = render::VulkanRenderer::Instance();
    struct FontAsset {
        nu_font::NuFont font;
        std::vector<u8> file;
        FontAsset() {
            const auto path = GetLauncherIniPath().parent_path() / L"assets" / L"launcher" / L"font.ft2";
            std::ifstream in(path, std::ios::binary);
            file.assign(std::istreambuf_iterator<char>(in), {});
            if (!nu_font::Parse(file, &font)) file.clear();
        }
    };
    static const FontAsset asset;
    if (asset.file.empty()) return false;
    const auto& font = asset.font;
    if (!renderer.HasTexture(kGraphicsFontTexture)) {
        render::TextureData texture{};
        texture.width = font.width;
        texture.height = font.height;
        texture.format = render::TextureData::kBc3;
        texture.data = asset.file.data() + font.blocks;
        texture.bytes = static_cast<u64>(font.width) * font.height;
        if (!renderer.UploadTexture(kGraphicsFontTexture, texture)) return false;
    }

    struct Vertex { float x, y, z, u, v; u32 tint; };
    static std::vector<Vertex> letters;
    letters.clear();
    const bool pt = lang::Pt();
    const float scale = std::min(canvas.w / 1920.0f, canvas.h / 1080.0f);
    const float cx = canvas.w * 0.5f, cy = canvas.h * 0.5f;
    const float left = cx - 472.0f * scale;
    const float right = cx + 472.0f * scale;
    const u32 yellow = Rgba(255, 196, 20), selected = Rgba(244, 244, 244);
    const auto text = [&](const std::string& value, float x, float y, float height, u32 color, int align) {
        const auto wide = Widen(value);
        const float ratio = height / font.line;
        const auto glyph_for = [&](wchar_t ch) -> const nu_font::NuFont::Glyph* {
            const auto it = font.chars.find(ch);
            return it == font.chars.end() ? nullptr : &font.glyphs[it->second];
        };
        const float space = height * 0.22f;
        if (align) {
            float width = 0;
            for (const auto ch : wide) {
                const auto glyph = glyph_for(ch);
                width += glyph ? (glyph->w + 1) * ratio : space;
            }
            x -= align == 1 ? width * 0.5f : width;
        }
        for (const auto ch : wide) {
            const auto glyph = glyph_for(ch);
            if (!glyph) {
                x += space;
                continue;
            }
            const float u0 = glyph->x / font.width, v0 = glyph->y / font.height;
            const float u1 = (glyph->x + glyph->w) / font.width, v1 = (glyph->y + font.line) / font.height;
            const float end_x = x + glyph->w * ratio;
            const auto vertex = [&](float px, float py, float u, float v) {
                return Vertex{2.0f * px / canvas.w - 1.0f, 1.0f - 2.0f * py / canvas.h, 0, u, v, color};
            };
            const auto tl = vertex(x, y, u0, v0), tr = vertex(end_x, y, u1, v0);
            const auto bl = vertex(x, y + height, u0, v1), br = vertex(end_x, y + height, u1, v1);
            letters.insert(letters.end(), {tl, tr, br, tl, br, bl});
            x = end_x + ratio;
        }
    };
    text(pt ? "Gráficos" : "Graphics", cx, cy - 353 * scale, 58 * scale, yellow, 1);
    const char* const upscalers[]{pt ? "Sem ampliação" : "No upscaling", "FSR 1", "FSR 2", "FSR 3", "FSR 4", "XeSS"};
    u32 render_w = 0, render_h = 0;
    renderer.GetPresentedRenderResolution(&render_w, &render_h);
    const char* const aa[]{pt ? "AA desligado" : "AA off", "TAA", "FSR 3 AA", "FSR 4 AA", "XeSS AA",
                          pt ? "AA espacial" : "Spatial AA"};
    const auto status = std::string(pt ? "Em jogo  " : "In game  ") + std::to_string(render_w) + " x " + std::to_string(render_h) + "  |  " +
                        upscalers[std::clamp(renderer.ActiveUpscaler(), 0, 5)] + "  |  " +
                        aa[std::clamp(renderer.ActiveAntiAliasing(), 0, 5)];
    text(status, cx, cy - 287 * scale, 29 * scale, selected, 1);
    const char* const labels_pt[] = {"Resolução base", "Resolução alvo", "Escala interna", "Upscaler", "Antisserrilhado",
        "Profundidade de campo", "Distância da vegetação", "Distância dos objetos", "Filtro de texturas", "Modo de tela", "Taxa de quadros",
        "Contador de FPS", "Gama", "Nitidez", "HDR", "HDR: brilho máximo", "HDR: branco do papel"};
    const char* const labels_en[] = {"Base resolution", "Target resolution", "Render scale", "Upscaler", "Anti-aliasing",
        "Depth of field", "Vegetation distance", "Prop distance", "Texture filtering", "Display mode", "Frame rate", "FPS counter", "Gamma",
        "Sharpness", "HDR", "HDR peak brightness", "HDR paper white"};
    static_assert(std::size(labels_pt) == kMenuGraphicsLast + 1 && std::size(labels_en) == kMenuGraphicsLast + 1);
    // as linhas dividem o espaco entre o status e o rodape (eram 13 linhas de 42; com o filtro de texturas e o HDR, 17)
    const float row = std::min(42.0f, 535.0f / (kMenuGraphicsLast + 1)) * scale;
    const float row_text = row * (39.0f / 42.0f);
    float y = cy - 241.0f * scale;
    for (int i = 0; i <= kMenuGraphicsLast; ++i) {
        const u32 color = i == g_menu_selected ? selected : yellow;
        const std::string value = VideoMenuValue(i, pt);
        text(pt ? labels_pt[i] : labels_en[i], left, y, row_text, color, 0);
        text(value, right, y, row_text, color, 2);
        y += row;
    }
    if (g_save_confirm_timer > 0) {
        --g_save_confirm_timer;
        const char* saved = g_save_needs_xess_restart ? (pt ? "Salvo. Reinicie para ativar o XeSS." : "Saved. Restart to activate XeSS.")
            : g_save_needs_resolution_restart ? (pt ? "Salvo. Reinicie para mudar a resolução interna."
                                                    : "Saved. Restart to change the internal resolution.")
                                              : (pt ? "Salvo." : "Saved.");
        text(saved,
             cx, cy + 313.0f * scale, 36.0f * scale, selected, 1);
    } else {
        text(pt ? "Confirmar: aplicar     Voltar: fechar" : "Confirm: apply     Back: close",
             cx, cy + 313.0f * scale, 34.0f * scale, selected, 1);
    }

    const auto submit = [&](const void* data, u32 count, u32 stride, u32 color, bool textured) {
        render::DrawCall draw;
        draw.vertex_data = data;
        draw.vertex_count = count;
        draw.stride = stride;
        draw.has_color = true;
        draw.color_offset = color;
        draw.viewport[2] = draw.target_size[0] = canvas.w;
        draw.viewport[3] = draw.target_size[1] = canvas.h;
        draw.mvp[0] = draw.mvp[5] = draw.mvp[10] = draw.mvp[15] = 1.0f;
        if (textured) {
            draw.uv_format = render::DrawCall::kUvFloat2;
            draw.uv_offset = offsetof(Vertex, u);
            draw.texture_key = kGraphicsFontTexture;
        }
        return renderer.QueueDraw(draw);
    };
    canvas.Rect(0, 0, canvas.w, canvas.h, Rgba(10, 15, 22));
    const bool background = submit(canvas.out.data(), static_cast<u32>(canvas.out.size()), sizeof(LoadingVertex),
                                   offsetof(LoadingVertex, rgba), false);
    const bool content = submit(letters.data(), static_cast<u32>(letters.size()), sizeof(Vertex), offsetof(Vertex, tint), true);
    canvas.out.clear();
    return background && content;
}
} // namespace

void QueueStatsOverlay() {
    constexpr int kFrames = 150;
    static float frame_ms[kFrames] = {};
    static int head = 0;
    static auto last = std::chrono::steady_clock::now();
    static auto window_start = last;
    static int window_frames = 0;
    static float fps = 0.0f;
    const auto now = std::chrono::steady_clock::now();
    const float ms = std::chrono::duration<float, std::milli>(now - last).count();
    last = now;
    frame_ms[head] = ms;
    head = (head + 1) % kFrames;
    ++window_frames;
    if (const double elapsed = std::chrono::duration<double>(now - window_start).count(); elapsed >= 0.5) {
        fps = static_cast<float>(window_frames / elapsed);
        window_frames = 0;
        window_start = now;
    }
    HWND hwnd = static_cast<HWND>(WindowHandle());
    RECT client{};
    if (!hwnd || !GetClientRect(hwnd, &client) || client.right < 64 || client.bottom < 64) {
        return;
    }
    const bool has_toast = hle::trophy::TrophyManager::Instance().HasActiveToast();
    hle::trophy::TrophyManager::Instance().Update(ms * 0.001f);
    if (g_logs_overlay_open.load()) {
        static int s_log_flush_div = 0;
        if (++s_log_flush_div >= 15) {
            s_log_flush_div = 0;
            hle::log::FlushCapture();
        }
    }
    const std::vector<runtime::multiplayer::NameTag> tags = runtime::multiplayer::NameTags(); // 4.0
    // 4.0: a sala do multiplayer e o aviso de recusa (senha errada, expulso...), que fica 15 s na tela
    const std::string mp_refused = runtime::multiplayer::Enabled() ? MpRefusedText() : std::string();
    static std::chrono::steady_clock::time_point s_refused_since{};
    static std::string s_refused_seen;
    static bool s_refused_shown = false; // so comeca a contar com o jogador no mundo (a recusa chega antes do 1o quadro)
    if (mp_refused != s_refused_seen) {
        s_refused_seen = mp_refused;
        s_refused_shown = false;
    }
    if (!mp_refused.empty() && !s_refused_shown && runtime::multiplayer::InWorld()) {
        s_refused_shown = true;
        s_refused_since = now;
    }
    const bool show_refused = s_refused_shown && !mp_refused.empty() && now - s_refused_since < std::chrono::seconds(15);
    // Fase 83: mensagem nova no chat com o painel fechado: aparece 8 s no canto da tela
    static unsigned s_chat_seen = 0;
    static std::chrono::steady_clock::time_point s_chat_since{};
    if (const unsigned seq = runtime::mp_net::ChatSeq(); seq != s_chat_seen) {
        s_chat_seen = seq;
        s_chat_since = now;
    }
    const bool show_chat = runtime::multiplayer::Enabled() && s_chat_seen && !g_mp_panel_open.load() &&
                           now - s_chat_since < std::chrono::seconds(8);
    // 4.4.29: ao entrar no mundo com o multiplayer ligado (o launcher manda direto para a sala), avisa uma vez que o F4
    // gerencia a sala e mostra o codigo. Fica 12 s e nao volta nesta sessao.
    static std::chrono::steady_clock::time_point s_welcome_since{};
    static bool s_welcome_done = false;
    if (!s_welcome_done && runtime::multiplayer::Enabled() && runtime::multiplayer::InWorld()) {
        s_welcome_done = true;
        s_welcome_since = now;
    }
    const bool show_welcome = s_welcome_done && now - s_welcome_since < std::chrono::seconds(12);
    if (!g_stats_overlay.load() && !g_perf_profiler_open.load() && !g_video_menu_open.load() && !g_image_menu_open.load() &&
        !g_achievements_overlay_open.load() && !g_logs_overlay_open.load() && !has_toast &&
        tags.empty() && !g_mp_panel_open.load() && !g_mp_chat_typing && !show_refused && !show_chat && !show_welcome) {
        return;
    }
    static std::vector<LoadingVertex> vertices;
    vertices.clear();
    OverlayCanvas c{vertices, static_cast<float>(client.right), static_cast<float>(client.bottom)};
    if (g_video_menu_open.load() && g_graphics_from_options.load() && DrawNativeGraphicsPage(c)) return;
    const float p = client.bottom >= 1400 ? 3.0f : 2.0f; // tamanho do pixel da fonte

    // 4.0: o nome de cada jogador do multiplayer em cima do personagem dele
    float view[16], rect[4], extent[2];
    if (!tags.empty() && render::SceneViewProjection(view, rect, extent)) {
        const float kx = client.right / extent[0], ky = client.bottom / extent[1];
        static const bool tag_debug = std::getenv("LD_MP_DEBUG") != nullptr;
        static int tag_frames = 0;
        if (tag_debug && ++tag_frames % 180 == 0) {
            std::printf("[MP] camera: %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f rect %.0f %.0f %.0f %.0f\n",
                        view[0], view[1], view[2], view[3], view[4], view[5], view[6], view[7], view[8], view[9], view[10], view[11],
                        view[12], view[13], view[14], view[15], rect[0], rect[1], rect[2], rect[3]);
        }
        for (const auto& tag : tags) {
            const float cx = tag.x * view[0] + tag.y * view[4] + tag.z * view[8] + view[12];
            const float cy = tag.x * view[1] + tag.y * view[5] + tag.z * view[9] + view[13];
            const float cw = tag.x * view[3] + tag.y * view[7] + tag.z * view[11] + view[15];
            if (cw < 0.05f) continue; // atras da camera
            const float nx = cx / cw, ny = cy / cw;
            if (nx < -1.2f || nx > 1.2f || ny < -1.2f || ny > 1.2f) continue;
            const float sx = (rect[0] + (nx * 0.5f + 0.5f) * rect[2]) * kx;
            const float sy = (rect[1] + (0.5f - ny * 0.5f) * rect[3]) * ky;
            const float tp = std::clamp(p * 4.0f / std::max(cw, 1.0f), p * 0.75f, p * 1.5f); // menor de longe
            std::string name;
            for (char ch : tag.name) name += static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
            const float w = TextWidth(name, tp);
            c.Pill(sx - w * 0.5f - 4 * tp, sy - 10 * tp, sx + w * 0.5f + 4 * tp, sy - 1 * tp, 0x99000000);
            c.Write(name, sx - w * 0.5f, sy - 8.5f * tp, tp, 0xFFFFFFFF);
        }
    }

    if (g_stats_overlay.load()) {
        const runtime::hwmon::Snapshot s = runtime::hwmon::Get();
        constexpr u32 kGreen = 0xFF00C800, kBlue = 0xFFFF9638, kPink = 0xFFAA96FF, kGray = 0xFFD0D0D0;
        const float x = 3 * p, c1 = 52 * p, c2 = 84 * p, c3 = 126 * p, c4 = 174 * p;
        float y = 3 * p;
        const float row = 10 * p;
        char v[32];
        auto num = [&](int value) {
            std::snprintf(v, sizeof(v), "%d", value);
            return std::string(v);
        };
        if (!s.gpu_name.empty()) {
            c.Write("GPU", x, y, p, kGreen);
            if (s.gpu_temp >= 0) c.Value(num(s.gpu_temp), "^C", c1, y, p);
            if (s.gpu_load >= 0) c.Value(num(s.gpu_load), "%", c2, y, p);
            if (s.gpu_clock >= 0) c.Value(num(s.gpu_clock), "MHZ", c3, y, p);
            if (s.gpu_power >= 0) {
                std::snprintf(v, sizeof(v), "%.1f", s.gpu_power);
                c.Value(v, "W", c4, y, p);
            }
            y += row;
            if (s.vrm_temp >= 0 || s.hotspot >= 0) {
                c.Write(s.vrm_temp >= 0 ? "VRM" : "HOT", x, y, p, kGreen);
                c.Value(num(s.vrm_temp >= 0 ? s.vrm_temp : s.hotspot), "^C", c1, y, p);
                y += row;
            }
            if (s.vram_mb >= 0 || s.mem_clock >= 0) {
                c.Write("MEM", x, y, p, kGreen);
                if (s.vram_mb >= 0) c.Value(num(s.vram_mb), "MB", c1, y, p);
                if (s.mem_clock >= 0) c.Value(num(s.mem_clock), "MHZ", c3, y, p);
                y += row;
            }
        }
        if (s.cpu_load >= 0) {
            c.Write("CPU", x, y, p, kBlue);
            c.Value(num(s.cpu_load), "%", c2, y, p);
            y += row;
        }
        if (s.ram_mb >= 0) {
            c.Write("RAM", x, y, p, kBlue);
            c.Value(num(s.ram_mb), "MB", c1, y, p);
            y += row;
        }
        c.Write("VULKAN", x, y, p, kPink);
        c.Value(num(static_cast<int>(fps + 0.5f)), "FPS", c1 + 10 * p, y, p);
        std::snprintf(v, sizeof(v), "%.1f", ms);
        c.Value(v, "MS", c3 - 8 * p, y, p);
        y += row;
        // grafico do tempo de cada quadro (escala 0..50 ms), como o do Afterburner
        c.Write("FRAMETIME", x, y, p * 0.75f, kPink);
        c.Write(v, c4 - TextWidth(v, p * 0.75f), y, p * 0.75f, kPink);
        const float gx0 = x, gx1 = c4 + 10 * p, gy0 = y + 7 * p, gy1 = y + 22 * p;
        c.Rect(gx0, gy1, gx1, gy1 + std::max(1.0f, p * 0.5f), 0xFF505050); // linha de base
        for (int i = 0; i < kFrames; ++i) {
            const float t = std::clamp(frame_ms[(head + i) % kFrames], 0.0f, 50.0f) / 50.0f;
            const float px = gx0 + (gx1 - gx0) * i / kFrames;
            const float py = gy1 - (gy1 - gy0) * t;
            c.Rect(px, py - p * 0.5f, px + (gx1 - gx0) / kFrames + 0.5f, py + p * 0.5f, kGray);
        }
    }
    if (g_perf_profiler_open.load(std::memory_order_relaxed)) {
        // Cache the entire profiler overlay geometry and refresh at 10 Hz (VRAM query at 2 Hz),
        // rendering flat glyphs on the opaque backdrop (no duplicate shadow pass) so F7 has near-zero overhead.
        static std::vector<LoadingVertex> s_perf_verts;
        static auto s_perf_time = std::chrono::steady_clock::time_point{};
        static auto s_vram_time = std::chrono::steady_clock::time_point{};
        static LONG s_perf_w = 0, s_perf_h = 0;
        static std::string s_perf_prev_toast;
        static u64 s_vram_used = 0, s_vram_budget = 0;
        static bool s_has_vram = false;

        std::string toast;
        {
            std::lock_guard lock(g_perf_toast_mutex);
            if (now < g_perf_toast_until && !g_perf_toast_text.empty()) {
                toast = g_perf_toast_text;
            }
        }
        const auto snap_now = std::chrono::steady_clock::now();
        const bool need_rebuild = s_perf_verts.empty() || s_perf_w != client.right || s_perf_h != client.bottom ||
                                  toast != s_perf_prev_toast ||
                                  std::chrono::duration<double, std::milli>(snap_now - s_perf_time).count() >= 100.0;
        if (need_rebuild) {
        s_perf_time = snap_now;
        s_perf_w = client.right;
        s_perf_h = client.bottom;
        s_perf_prev_toast = toast;
        s_perf_verts.clear();
        OverlayCanvas c{s_perf_verts, static_cast<float>(client.right), static_cast<float>(client.bottom)};
        auto text = [&](const std::string& t, float tx, float ty, float px, u32 col) {
            c.Glyphs(t, tx, ty, px, col);
            return tx + TextWidth(t, px);
        };
        const auto snap = runtime::perf_profiler::GetSnapshot();
        const auto& avg = snap.avg;
        const auto& worst = snap.worst;
        const float s = std::clamp(static_cast<float>(client.bottom) / 1080.0f, 0.72f, 1.55f);
        const float pw = std::min(590.0f * s, static_cast<float>(client.right) - 24.0f * s);
        const float px1 = static_cast<float>(client.right) - 12.0f * s;
        const float px0 = px1 - pw;
        const float py0 = 12.0f * s;

        const float f_hdr = 1.65f * s;
        const float f_sec = 1.25f * s;
        const float f_row = 1.25f * s;
        const float f_sm = 1.10f * s;
        const float row_h = 13.8f * s;

        // Precompute dynamic panel height so the backdrop fits snugly.
        const float panel_h = 562.0f * s;
        const float py1 = std::min(py0 + panel_h, static_cast<float>(client.bottom) - 10.0f * s);

        // Backdrop + border
        c.Rect(px0 - 1.5f * s, py0 - 1.5f * s, px1 + 1.5f * s, py1 + 1.5f * s, Rgba(56, 78, 110, 235));
        c.Rect(px0, py0, px1, py1, Rgba(11, 15, 23, 228));

        const u32 col_white = Rgba(242, 246, 255);
        const u32 col_dim = Rgba(150, 164, 188);
        const u32 col_sec = Rgba(118, 198, 255);
        const u32 col_game = Rgba(80, 165, 255);
        const u32 col_submit = Rgba(255, 192, 56);
        const u32 col_rec = Rgba(218, 118, 255);
        const u32 col_wait = Rgba(255, 102, 102);
        const u32 col_gpu = Rgba(48, 232, 214);
        const u32 col_ok = Rgba(86, 224, 126);
        const u32 col_warn = Rgba(255, 200, 64);
        const u32 col_bad = Rgba(255, 86, 86);

        const float lx = px0 + 12.0f * s;
        const float rx = px1 - 12.0f * s;
        float y = py0 + 9.0f * s;

        // Header line + toast / key hints
        text("PERF PROFILER", lx, y, f_hdr, col_white);
        const std::string hint = toast.empty() ? "[F7] HIDE  [SHF+F7] RST  [CTL+F7] SAVE" : toast;
        const u32 hint_col = toast.empty() ? col_dim : col_ok;
        text(hint, rx - TextWidth(hint, f_sm), y + 2.0f * s, f_sm, hint_col);
        y += 18.0f * s;

        // Summary + Bottleneck pill
        char buf[160];
        std::snprintf(buf, sizeof(buf), "FPS %5.1f | AVG %5.1f | P99 %5.1f (1%% %4.0f) | MAX %5.1f",
                      snap.fps, snap.avg_ms, snap.p99_ms, snap.low1_fps, snap.max_ms);
        text(buf, lx, y + 2.0f * s, f_row, col_white);

        u32 badge_bg = Rgba(34, 84, 52, 240);
        u32 badge_fg = col_ok;
        switch (snap.bottleneck) {
        case runtime::perf_profiler::Bottleneck::kGpu:
            badge_bg = Rgba(110, 48, 22, 240); badge_fg = Rgba(255, 168, 92); break;
        case runtime::perf_profiler::Bottleneck::kVsyncPresent:
        case runtime::perf_profiler::Bottleneck::kFpsCap:
            badge_bg = Rgba(22, 74, 96, 240); badge_fg = col_gpu; break;
        case runtime::perf_profiler::Bottleneck::kGnmSubmit:
            badge_bg = Rgba(98, 72, 18, 240); badge_fg = col_submit; break;
        case runtime::perf_profiler::Bottleneck::kVkRecord:
            badge_bg = Rgba(84, 34, 108, 240); badge_fg = col_rec; break;
        case runtime::perf_profiler::Bottleneck::kGameCpu:
            badge_bg = Rgba(26, 58, 106, 240); badge_fg = col_game; break;
        case runtime::perf_profiler::Bottleneck::kHitchStutter:
            badge_bg = Rgba(120, 26, 26, 245); badge_fg = col_bad; break;
        default: break;
        }
        const std::string badge = snap.bottleneck_label;
        const float bw = TextWidth(badge, f_sm) + 12.0f * s;
        c.Rect(rx - bw, y - 1.0f * s, rx, y + 13.0f * s, badge_bg);
        text(badge, rx - bw + 6.0f * s, y + 2.0f * s, f_sm, badge_fg);
        y += 18.0f * s;

        // Stacked 180-frame frametime graph + hardware GPU overlay
        const float gx0 = lx, gx1 = rx, gy0 = y, gy1 = y + 66.0f * s;
        const float g_max_ms = snap.p99_ms > 30.0 ? 66.7f : 33.3f;
        c.Rect(gx0, gy0, gx1, gy1, Rgba(18, 24, 36, 235));
        // Reference lines: 8.3ms (120 FPS), 16.7ms (60 FPS), 33.3ms (30 FPS)
        auto draw_ref = [&](float ms_val, const char* lbl, u32 col) {
            if (ms_val > g_max_ms + 0.1f) return;
            const float ry = gy1 - (gy1 - gy0) * (ms_val / g_max_ms);
            c.Rect(gx0, ry, gx1, ry + std::max(1.0f, 0.75f * s), col);
            text(lbl, gx1 - TextWidth(lbl, f_sm * 0.85f) - 3.0f * s, ry - 7.5f * s, f_sm * 0.85f, col);
        };
        draw_ref(8.33f, "8.3", Rgba(58, 92, 74, 170));
        draw_ref(16.67f, "16.7", Rgba(128, 108, 48, 190));
        if (g_max_ms > 40.0f) {
            draw_ref(33.33f, "33.3", Rgba(140, 56, 56, 190));
        }
        const float gw = gx1 - gx0;
        const float gh = gy1 - gy0;
        const u32 gn = snap.graph_count;
        const float bar_w = gw / static_cast<float>(runtime::perf_profiler::kGraphFrames);
        for (u32 i = 0; i < gn; ++i) {
            const auto& b = snap.graph[i];
            const float bx0 = gx0 + (runtime::perf_profiler::kGraphFrames - gn + i) * bar_w;
            const float bx1 = bx0 + std::max(1.0f, bar_w - 0.35f);
            float cur = gy1;
            auto stack = [&](float ms_seg, u32 col) {
                if (ms_seg <= 0.01f || cur <= gy0) return;
                const float h = (ms_seg / g_max_ms) * gh;
                const float next = std::max(gy0, cur - h);
                c.Rect(bx0, next, bx1, cur, col);
                cur = next;
            };
            stack(b.game_ms, Rgba(58, 134, 224, 210));
            stack(b.submit_ms, Rgba(235, 174, 44, 225));
            stack(b.record_ms, Rgba(190, 92, 235, 225));
            stack(b.wait_ms, Rgba(210, 74, 88, 200));
            if (b.gpu_ms > 0.05f) {
                const float gpy = std::max(gy0, gy1 - (std::min(b.gpu_ms, g_max_ms) / g_max_ms) * gh);
                c.Rect(bx0, gpy - 0.8f * s, bx1 + 0.4f, gpy + 0.8f * s, col_gpu);
            }
        }
        y = gy1 + 3.0f * s;
        // Compact legend
        float leg_x = lx;
        auto legend_item = [&](const char* name, u32 col) {
            c.Rect(leg_x, y + 1.5f * s, leg_x + 7.0f * s, y + 7.5f * s, col);
            leg_x += 9.5f * s;
            leg_x = text(name, leg_x, y, f_sm * 0.92f, col_dim) + 10.0f * s;
        };
        legend_item("GAME", col_game);
        legend_item("SUBMIT", col_submit);
        legend_item(avg.threaded ? "RT-WAIT" : "VK-REC/WAIT", avg.threaded ? col_wait : col_rec);
        legend_item("GPU LINE", col_gpu);
        y += 14.0f * s;

        // Table column positions
        const float col_bar_x0 = lx + 158.0f * s;
        const float col_bar_w = 186.0f * s;
        const float col_avg_r = rx - 118.0f * s;
        const float col_max_r = rx - 50.0f * s;
        const float col_pct_r = rx;
        const double denom = std::max(1.0, avg.total_ms);

        auto write_r = [&](const std::string& t, float right_x, float ry, float px, u32 col) {
            text(t, right_x - TextWidth(t, px), ry, px, col);
        };
        auto draw_section = [&](const char* title) {
            c.Rect(lx, y + 1.0f * s, rx, y + 2.0f * s, Rgba(44, 58, 84, 210));
            y += 4.5f * s;
            text(title, lx, y, f_sec, col_sec);
            write_r("AVG MS", col_avg_r, y, f_sm, col_dim);
            write_r("WORST", col_max_r, y, f_sm, col_dim);
            write_r("SHARE", col_pct_r, y, f_sm, col_dim);
            y += 13.0f * s;
        };
        auto draw_row = [&](const char* name, double avg_v, double worst_v, u32 bar_col, bool sub_row, double pct_base) {
            if (y + row_h > py1 - 4.0f * s) return;
            const u32 lbl_col = sub_row ? col_dim : col_white;
            text(name, lx + (sub_row ? 8.0f * s : 0.0f), y, f_row, lbl_col);
            // Bar background + fill
            const float by0 = y + 1.5f * s, by1 = y + 8.5f * s;
            c.Rect(col_bar_x0, by0, col_bar_x0 + col_bar_w, by1, Rgba(24, 31, 46, 220));
            const float frac = static_cast<float>(std::clamp(avg_v / std::max(1.0, pct_base), 0.0, 1.0));
            if (frac > 0.002f) {
                c.Rect(col_bar_x0, by0, col_bar_x0 + col_bar_w * frac, by1, bar_col);
            }
            // Worst marker tick inside bar
            const float wfrac = static_cast<float>(std::clamp(worst_v / std::max(1.0, pct_base), 0.0, 1.0));
            if (wfrac > 0.01f) {
                const float wx = col_bar_x0 + col_bar_w * wfrac;
                c.Rect(wx - 1.0f, by0 - 1.0f, wx + 1.0f, by1 + 1.0f, Rgba(255, 255, 255, 190));
            }
            char t_avg[24], t_max[24], t_pct[24];
            std::snprintf(t_avg, sizeof(t_avg), "%5.2f", avg_v);
            std::snprintf(t_max, sizeof(t_max), "%5.1f", worst_v);
            const double pct = 100.0 * avg_v / std::max(0.1, pct_base);
            std::snprintf(t_pct, sizeof(t_pct), "%4.0f%%", std::min(pct, 999.0));
            const u32 avg_col = (!sub_row && avg_v > 12.0) ? col_warn : col_white;
            const u32 max_col = worst_v > 25.0 ? col_bad : (worst_v > 12.0 ? col_warn : col_dim);
            write_r(t_avg, col_avg_r, y, f_row, avg_col);
            write_r(t_max, col_max_r, y, f_row, max_col);
            write_r(t_pct, col_pct_r, y, f_row, sub_row ? col_dim : bar_col);
            y += row_h;
        };

        // Section 1: CPU / Frame Pipeline
        draw_section(avg.threaded ? "FRAME PIPELINE (RENDER THREAD: ON)" : "FRAME PIPELINE (SINGLE THREAD)");
        const double avg_sub_other = std::max(0.0, avg.submit_ms - (avg.submit_lap[0] + avg.submit_lap[1] + avg.submit_lap[2] + avg.submit_lap[3]));
        const double wrs_sub_other = std::max(0.0, worst.submit_ms - (worst.submit_lap[0] + worst.submit_lap[1] + worst.submit_lap[2] + worst.submit_lap[3]));
        const double avg_end_tot = avg.end_ms[0] + avg.end_ms[1] + avg.end_ms[2] + avg.end_ms[3] + avg.end_ms[4];
        const double wrs_end_tot = worst.end_ms[0] + worst.end_ms[1] + worst.end_ms[2] + worst.end_ms[3] + worst.end_ms[4];

        draw_row("TOTAL FRAME", avg.total_ms, worst.total_ms, col_white, false, denom);
        draw_row("GAME CPU", avg.game_ms, worst.game_ms, col_game, false, denom);
        draw_row("GNM SUBMIT", avg.submit_ms, worst.submit_ms, col_submit, false, denom);
        draw_row("STATE + PAIR", avg.submit_lap[0] + avg.submit_lap[1], worst.submit_lap[0] + worst.submit_lap[1], Rgba(210, 154, 48), true, denom);
        draw_row("GEOMETRY", avg.submit_sub[2], worst.submit_sub[2], Rgba(210, 154, 48), true, denom);
        draw_row("CONST + PROJ", avg.submit_sub[3], worst.submit_sub[3], Rgba(210, 154, 48), true, denom);
        draw_row("TEXTURES / T#", avg.submit_sub[4], worst.submit_sub[4], Rgba(210, 154, 48), true, denom);
        draw_row("QUEUEDRAW", avg.submit_lap[3], worst.submit_lap[3], Rgba(210, 154, 48), true, denom);
        draw_row("PM4 / DMA / OTH", avg_sub_other, wrs_sub_other, Rgba(180, 130, 44), true, denom);
        draw_row("RENDER WAIT", avg.render_wait_ms, worst.render_wait_ms, col_wait, false, denom);
        draw_row("FRAME END (RT)", avg_end_tot, wrs_end_tot, col_rec, false, denom);
        draw_row("GPU FENCE/PREV", avg.end_ms[1] + avg.draw_frame[2], worst.end_ms[1] + worst.draw_frame[2], Rgba(235, 118, 96), true, denom);
        draw_row("TEX WAIT+UPLD", avg.end_ms[2] + avg.end_ms[3], worst.end_ms[2] + worst.end_ms[3], Rgba(184, 128, 224), true, denom);
        draw_row("VK RECORD", avg.draw_frame[4], worst.draw_frame[4], col_rec, true, denom);
        draw_row("VK SUBMIT", avg.draw_frame[5], worst.draw_frame[5], Rgba(184, 128, 224), true, denom);
        draw_row("ACQ + PRESENT", avg.draw_frame[3] + avg.draw_frame[6], worst.draw_frame[3] + worst.draw_frame[6], Rgba(92, 198, 232), true, denom);
        draw_row("PIPE + LOCK", avg.draw_frame[0] + avg.draw_frame[1], worst.draw_frame[0] + worst.draw_frame[1], Rgba(235, 148, 86), true, denom);

        // Section 2: GPU Hardware Timing
        y += 3.0f * s;
        draw_section("GPU HARDWARE TIMING (VK TIMESTAMPS)");
        const double gpu_base = std::max(denom, avg.gpu_ms);
        draw_row("GPU TOTAL", avg.gpu_ms, worst.gpu_ms, col_gpu, false, gpu_base);
        draw_row("TEX UPLOADS", avg.gpu_sub[0], worst.gpu_sub[0], Rgba(42, 186, 178), true, gpu_base);
        draw_row("GAME SCENE", avg.gpu_sub[1], worst.gpu_sub[1], Rgba(42, 186, 178), true, gpu_base);
        draw_row("UPSCALE / AA", avg.gpu_sub[2], worst.gpu_sub[2], Rgba(42, 186, 178), true, gpu_base);
        draw_row("PRESENT / UI", avg.gpu_sub[3], worst.gpu_sub[3], Rgba(42, 186, 178), true, gpu_base);

        // Section 3: Stutter / Hitch Causes
        y += 3.0f * s;
        c.Rect(lx, y + 1.0f * s, rx, y + 2.0f * s, Rgba(44, 58, 84, 210));
        y += 5.0f * s;
        const char* t1_lbl = avg.fps_cap == 60 ? ">18.5MS" : (avg.fps_cap == 30 ? ">36MS" : ">16.7MS");
        const char* t2_lbl = avg.fps_cap == 30 ? ">42MS" : ">25MS";
        std::snprintf(buf, sizeof(buf), "HITCHES (N=%llu): %s:%llu  %s:%llu  >50MS:%llu",
                      static_cast<unsigned long long>(snap.total_frames), t1_lbl, static_cast<unsigned long long>(snap.frames_over_16),
                      t2_lbl, static_cast<unsigned long long>(snap.frames_over_25), static_cast<unsigned long long>(snap.frames_over_50));
        text(buf, lx, y, f_sm, snap.frames_over_25 > 0 ? col_warn : col_sec);
        y += 13.0f * s;

        int order[runtime::perf_profiler::kHitchKinds];
        for (int k = 0; k < runtime::perf_profiler::kHitchKinds; ++k) order[k] = k;
        std::sort(order, order + runtime::perf_profiler::kHitchKinds,
                  [&](int a_idx, int b_idx) { return snap.hitch_peak[a_idx] > snap.hitch_peak[b_idx]; });
        std::string peaks_line = "PEAK CAUSES(MS): ";
        int shown_causes = 0;
        for (int i = 0; i < runtime::perf_profiler::kHitchKinds && shown_causes < 4; ++i) {
            const int k = order[i];
            if (snap.hitch_peak[k] < 0.2) break;
            char item[48];
            std::snprintf(item, sizeof(item), "%s:%.1f  ", runtime::perf_profiler::kHitchKindNames[k], snap.hitch_peak[k]);
            peaks_line += item;
            ++shown_causes;
        }
        if (shown_causes == 0) peaks_line += "NONE";
        text(peaks_line, lx, y, f_sm, shown_causes > 0 ? col_white : col_dim);
        y += 14.0f * s;

        // Section 4: Workload & Memory Footer
        c.Rect(lx, y + 1.0f * s, rx, y + 2.0f * s, Rgba(44, 58, 84, 210));
        y += 5.0f * s;
        std::snprintf(buf, sizeof(buf), "DRAWS:%u  PASSES:%u  PM4:%u  PEND-TEX:%u  RING:%.1fMB",
                      avg.draws, avg.passes, avg.pm4_packets, avg.pending_tex_draws, avg.ring_bytes / (1024.0 * 1024.0));
        text(buf, lx, y, f_sm, col_white);
        y += 12.5f * s;

        auto& renderer = render::VulkanRenderer::Instance();
        if (std::chrono::duration<double, std::milli>(snap_now - s_vram_time).count() >= 500.0 || !s_has_vram) {
            s_has_vram = renderer.VideoMemory(&s_vram_used, &s_vram_budget);
            s_vram_time = snap_now;
        }
        if (s_has_vram) {
            std::snprintf(buf, sizeof(buf), "VRAM:%llu/%lluMB  TEX:%u(%lluMB,EV:%llu)  PIPES:%u",
                          static_cast<unsigned long long>(s_vram_used >> 20), static_cast<unsigned long long>(s_vram_budget >> 20),
                          renderer.TexturesCreated(), static_cast<unsigned long long>(renderer.TextureBytes() >> 20),
                          static_cast<unsigned long long>(renderer.TexturesEvicted()), renderer.GamePipelines());
        } else {
            std::snprintf(buf, sizeof(buf), "TEX:%u(%lluMB,EV:%llu)  PIPES:%u",
                          renderer.TexturesCreated(), static_cast<unsigned long long>(renderer.TextureBytes() >> 20),
                          static_cast<unsigned long long>(renderer.TexturesEvicted()), renderer.GamePipelines());
        }
        text(buf, lx, y, f_sm, col_dim);
        y += 12.5f * s;

        u32 rw = 0, rh = 0;
        renderer.GetPresentedRenderResolution(&rw, &rh);
        const char* const ups_names[] = {"NONE", "FSR1", "FSR2", "FSR3", "FSR4", "XESS"};
        const char* const aa_names[] = {"OFF", "TAA", "FSR3AA", "FSR4AA", "XESSAA", "SPATIAL"};
        std::snprintf(buf, sizeof(buf), "RES:%uX%u  UPS:%s  AA:%s  WRK(MS):DET %.1f TEX %.1f PIP %.1f",
                      rw, rh, ups_names[std::clamp(renderer.ActiveUpscaler(), 0, 5)],
                      aa_names[std::clamp(renderer.ActiveAntiAliasing(), 0, 5)],
                      avg.worker_ms[0], avg.worker_ms[1], avg.worker_ms[2]);
        text(buf, lx, y, f_sm, col_dim);
        } // if (need_rebuild)
        vertices.insert(vertices.end(), s_perf_verts.begin(), s_perf_verts.end());
    }
    auto draw_tabs = [&](float bx0, float by0, float bw, float s, bool image_active) {
        const float ty0 = by0 + 10.0f * s;
        const float th = 24.0f * s;
        const float tf = 1.45f * s;
        const std::string t_vid = lang::Pt() ? "VIDEO [F1]" : "VIDEO [F1]";
        const std::string t_img = lang::Pt() ? "IMAGEM [F5]" : "IMAGE [F5]";
        const float w1 = TextWidth(t_vid, tf) + 22.0f * s;
        const float w2 = TextWidth(t_img, tf) + 22.0f * s;
        const float x1 = bx0 + 18.0f * s;
        const float x2 = x1 + w1 + 8.0f * s;
        const u32 vid_bg = !image_active ? Rgba(34, 88, 48, 245) : Rgba(28, 34, 46, 220);
        const u32 img_bg = image_active ? Rgba(24, 82, 118, 245) : Rgba(28, 34, 46, 220);
        c.Pill(x1, ty0, x1 + w1, ty0 + th, vid_bg);
        if (!image_active) {
            c.Rect(x1 + 8.0f * s, ty0 + th - 2.5f * s, x1 + w1 - 8.0f * s, ty0 + th, Rgba(0, 220, 90));
        }
        c.Write(t_vid, x1 + 11.0f * s, ty0 + 7.0f * s, tf, !image_active ? Rgba(255, 255, 255) : Rgba(155, 165, 185));

        c.Pill(x2, ty0, x2 + w2, ty0 + th, img_bg);
        if (image_active) {
            c.Rect(x2 + 8.0f * s, ty0 + th - 2.5f * s, x2 + w2 - 8.0f * s, ty0 + th, Rgba(0, 210, 255));
        }
        c.Write(t_img, x2 + 11.0f * s, ty0 + 7.0f * s, tf, image_active ? Rgba(255, 255, 255) : Rgba(155, 165, 185));

        const std::string hint = image_active ? (lang::Pt() ? "[TAB] ABA  [M] LADO" : "[TAB] TAB  [M] DOCK")
                                              : (lang::Pt() ? "[TAB / LB / RB] TROCAR ABA" : "[TAB / LB / RB] SWITCH TAB");
        const float hf = 1.25f * s;
        const float hw = TextWidth(hint, hf);
        if (x2 + w2 + 12.0f * s + hw < bx0 + bw - 16.0f * s) {
            c.Write(hint, bx0 + bw - hw - 18.0f * s, ty0 + 8.0f * s, hf, Rgba(150, 165, 190));
        }
    };

    if (g_video_menu_open.load()) {
        constexpr u32 kBg = 0xEE121216, kBorder = 0xFF00D000, kTitleYellow = 0xFF00E0FF, kHiBg = 0xAA303038;
        constexpr u32 kWhite = 0xFFFFFFFF, kGray = 0xFFA0A0A0, kCyan = 0xFFE0C040;

        float scale_ui = client.bottom >= 1400 ? 1.5f : (client.bottom >= 1000 ? 1.0f : 0.75f);
        const bool native_graphics = g_graphics_from_options.load();
        // altura pelas linhas: cabecalho (104) + linhas + rodape (~62); com o HDR sao 3 linhas a mais
        const float box_units = 104.0f + VideoMenuItemCount() * (native_graphics ? 37.0f : 29.0f) + 62.0f;
        scale_ui = std::min(scale_ui, std::min(client.right / 820.0f, client.bottom / (box_units + 30.0f)));
        float box_w = 780.0f * scale_ui;
        float box_h = box_units * scale_ui;
        float box_x0 = (client.right - box_w) / 2.0f;
        float box_y0 = (client.bottom - box_h) / 2.0f;
        float box_x1 = box_x0 + box_w;
        float box_y1 = box_y0 + box_h;

        c.Rect(box_x0 - 4.0f, box_y0 - 4.0f, box_x1 + 4.0f, box_y1 + 4.0f, kBorder);
        c.Rect(box_x0, box_y0, box_x1, box_y1, kBg);
        if (!native_graphics) draw_tabs(box_x0, box_y0, box_w, scale_ui, false);

        const std::string title = native_graphics ? (lang::Pt() ? "GRAFICOS" : "GRAPHICS")
                                                   : (lang::Pt() ? "CONFIGURACOES DE VIDEO" : "VIDEO SETTINGS");
        float font_title = 2.65f * scale_ui;
        c.Write(title, box_x0 + (box_w - TextWidth(title, font_title)) / 2.0f, box_y0 + 44.0f * scale_ui, font_title, kTitleYellow);

        u32 rw = 0, rh = 0, tw = 0, th = 0;
        render::VulkanRenderer::Instance().GetPresentedRenderResolution(&rw, &rh);
        render::VulkanRenderer::Instance().GetTargetUpscaleResolution(&tw, &th);
        const std::string tgt_txt = (tw && th) ? (std::to_string(tw) + "X" + std::to_string(th))
                                               : (std::to_string(client.right) + "X" + std::to_string(client.bottom));
        const char* const upscalers[]{lang::Pt() ? "SEM UPSCALE" : "NO UPSCALING", "FSR 1", "FSR 2", "FSR 3", "FSR 4", "XESS"};
        const int active = std::clamp(render::VulkanRenderer::Instance().ActiveUpscaler(), 0, 5);
        const std::string res_info = std::to_string(rw) + "X" + std::to_string(rh) +
                                     (lang::Pt() ? "  ->  ALVO " : "  ->  TARGET ") + tgt_txt + "  |  " + upscalers[active];
        float font_info = 1.55f * scale_ui;
        c.Write(res_info, box_x0 + (box_w - TextWidth(res_info, font_info)) / 2.0f, box_y0 + 70.0f * scale_ui, font_info, kCyan);

        c.Rect(box_x0 + 20.0f * scale_ui, box_y0 + 90.0f * scale_ui, box_x1 - 20.0f * scale_ui, box_y0 + 92.0f * scale_ui, kGray);

        float row_y = box_y0 + 104.0f * scale_ui;
        float font_item = 2.25f * scale_ui;
        for (int i = 0; i < VideoMenuItemCount(); ++i) {
            const auto& item = g_menu_items[i];
            const bool is_sel = i == g_menu_selected;
            if (is_sel) {
                c.Rect(box_x0 + 16.0f * scale_ui, row_y - 3.0f * scale_ui, box_x1 - 16.0f * scale_ui, row_y + 24.0f * scale_ui, kHiBg);
            }
            c.Write(is_sel ? ("> " + item.label) : ("  " + item.label), box_x0 + 24.0f * scale_ui, row_y, font_item, is_sel ? kTitleYellow : kWhite);

            const std::string val_str = VideoMenuValue(i, lang::Pt());
            float val_w = TextWidth(val_str, font_item);
            c.Write(val_str, box_x1 - val_w - 28.0f * scale_ui, row_y, font_item, is_sel ? kCyan : kGray);

            row_y += (native_graphics ? 37.0f : 29.0f) * scale_ui;
        }

        c.Rect(box_x0 + 20.0f * scale_ui, box_y1 - 54.0f * scale_ui, box_x1 - 20.0f * scale_ui, box_y1 - 52.0f * scale_ui, kGray);
        if (g_save_confirm_timer > 0) {
            --g_save_confirm_timer;
            const std::string saved_msg =
                g_save_needs_xess_restart
                    ? (lang::Pt() ? "SALVO! REINICIE PARA ATIVAR O XESS!" : "SAVED! RESTART TO ENABLE XESS!")
                    : g_save_needs_resolution_restart
                    ? (lang::Pt() ? "SALVO! REINICIE PARA A RESOLUCAO INTERNA" : "SAVED! RESTART FOR INTERNAL RESOLUTION")
                    : (lang::Pt() ? "CONFIGURACOES SALVAS!" : "SETTINGS SAVED!");
            c.Write(saved_msg, box_x0 + (box_w - TextWidth(saved_msg, font_item)) / 2.0f, box_y1 - 36.0f * scale_ui, font_item, kBorder);
        } else {
            const std::string footer = native_graphics
                ? (lang::Pt() ? "[SETAS] ALTERAR  [A / ENTER] APLICAR  [B / ESC] VOLTAR"
                              : "[ARROWS] CHANGE  [A / ENTER] APPLY  [B / ESC] BACK")
                : (g_menu_selected == kMenuTrophySound)
                ? (lang::Pt() ? "[ESQ/DIR] OUVIR PREVIA  [ENTER] REPETIR E SALVAR  [TAB] IMAGEM  [F1/ESC] SAIR"
                              : "[LEFT/RIGHT] PREVIEW SOUND  [ENTER] REPLAY & SAVE  [TAB] IMAGE  [F1/ESC] CLOSE")
                : (lang::Pt() ? "[CIMA/BAIXO] NAVEGAR  [ESQ/DIR] ALTERAR  [TAB] IMAGEM  [ENTER] SALVAR  [F1/ESC] SAIR"
                              : "[UP/DOWN] SELECT  [LEFT/RIGHT] CHANGE  [TAB] IMAGE  [ENTER] SAVE  [F1/ESC] CLOSE");
            float font_foot = 1.55f * scale_ui;
            const float fw = TextWidth(footer, font_foot);
            const float eff_f = (fw > box_w - 32.0f * scale_ui) ? (font_foot * (box_w - 32.0f * scale_ui) / fw) : font_foot;
            c.Write(footer, box_x0 + (box_w - TextWidth(footer, eff_f)) / 2.0f, box_y1 - 36.0f * scale_ui, eff_f, kGray);
        }
    }

    if (g_image_menu_open.load()) {
        const bool pt = lang::Pt();
        float s = client.bottom >= 1400 ? 1.45f : (client.bottom >= 1000 ? 1.0f : 0.78f);
        s = std::min(s, std::min((client.right - 36.0f) / 600.0f, client.bottom / 690.0f));
        const float box_w = 590.0f * s;
        const float box_h = 656.0f * s;
        const float box_x0 = g_img_dock_left ? (22.0f * s) : (client.right - box_w - 22.0f * s);
        const float box_y0 = (client.bottom - box_h) * 0.5f;
        const float box_x1 = box_x0 + box_w;
        const float box_y1 = box_y0 + box_h;

        const u32 col_bg = Rgba(11, 15, 23, 214);
        const u32 col_border = Rgba(0, 200, 255, 235);
        const u32 col_title = Rgba(0, 225, 255);
        const u32 col_gold = Rgba(255, 215, 64);
        const u32 col_white = Rgba(245, 248, 255);
        const u32 col_gray = Rgba(155, 166, 188);
        const u32 col_hi = Rgba(34, 48, 72, 220);

        c.Rect(box_x0 - 3.0f, box_y0 - 3.0f, box_x1 + 3.0f, box_y1 + 3.0f, col_border);
        c.Rect(box_x0, box_y0, box_x1, box_y1, col_bg);
        draw_tabs(box_x0, box_y0, box_w, s, true);

        const std::string title = pt ? "CONTROLES DE IMAGEM" : "IMAGE CONTROLS";
        const float f_title = 2.35f * s;
        c.Write(title, box_x0 + 20.0f * s, box_y0 + 44.0f * s, f_title, col_title);
        const std::string live_tag = pt ? "AO VIVO" : "LIVE";
        const float lt_w = TextWidth(live_tag, 1.35f * s) + 14.0f * s;
        c.Pill(box_x1 - lt_w - 18.0f * s, box_y0 + 43.0f * s, box_x1 - 18.0f * s, box_y0 + 61.0f * s, Rgba(20, 92, 54, 230));
        c.Write(live_tag, box_x1 - lt_w - 11.0f * s, box_y0 + 47.0f * s, 1.35f * s, Rgba(130, 255, 165));

        const std::string sub = pt ? "SATURACAO, COR, BRILHO, CONTRASTE E NITIDEZ" : "SATURATION, COLOR, BRIGHTNESS, CONTRAST & SHARPNESS";
        c.Write(sub, box_x0 + 20.0f * s, box_y0 + 68.0f * s, 1.25f * s, col_gray);
        c.Rect(box_x0 + 16.0f * s, box_y0 + 84.0f * s, box_x1 - 16.0f * s, box_y0 + 86.0f * s, Rgba(60, 76, 102));

        const float f_item = 1.85f * s;
        float row_y = box_y0 + 96.0f * s;
        for (int row = 0; row < kImgCount; ++row) {
            const bool sel = (row == g_img_selected);
            if (sel) {
                c.Rect(box_x0 + 12.0f * s, row_y - 4.0f * s, box_x1 - 12.0f * s, row_y + 24.0f * s, col_hi);
                c.Rect(box_x0 + 12.0f * s, row_y - 4.0f * s, box_x0 + 16.0f * s, row_y + 24.0f * s, col_border);
            }
            if (row == kImgPreset) {
                const std::string lbl = pt ? "PREDEFINICAO" : "PRESET";
                const std::string p_name = (g_img_preset < kImageSelectablePresets)
                    ? (pt ? kImagePresets[g_img_preset].name_pt : kImagePresets[g_img_preset].name_en)
                    : (pt ? "PERSONALIZADO" : "CUSTOM");
                c.Write(sel ? ("> " + lbl) : ("  " + lbl), box_x0 + 20.0f * s, row_y + 2.0f * s, f_item, sel ? col_gold : col_white);
                const std::string val = "< " + p_name + " >";
                c.Write(val, box_x1 - TextWidth(val, f_item) - 18.0f * s, row_y + 2.0f * s, f_item, sel ? col_title : col_gold);
            } else if (row == kImgReset) {
                const std::string btn = pt ? "[ RESTAURAR PADRAO (R) ]" : "[ RESET DEFAULTS (R) ]";
                const float bw = TextWidth(btn, f_item) + 28.0f * s;
                const float bx = box_x0 + (box_w - bw) * 0.5f;
                c.Pill(bx, row_y - 2.0f * s, bx + bw, row_y + 22.0f * s, sel ? Rgba(155, 52, 42, 240) : Rgba(48, 32, 36, 210));
                c.Write(btn, box_x0 + (box_w - TextWidth(btn, f_item)) * 0.5f, row_y + 3.0f * s, f_item, sel ? col_white : Rgba(255, 160, 150));
            } else {
                const int idx = row - kImgBrightness;
                const auto& def = kImageSliders[idx];
                const int val = g_img_vals[idx];
                const std::string lbl = pt ? def.label_pt : def.label_en;
                c.Write(sel ? ("> " + lbl) : ("  " + lbl), box_x0 + 20.0f * s, row_y + 2.0f * s, f_item, sel ? col_gold : col_white);

                const float bar_x0 = box_x0 + 205.0f * s;
                const float bar_x1 = box_x1 - 88.0f * s;
                const float bar_w = bar_x1 - bar_x0;
                const float bar_cy = row_y + 9.0f * s;
                const float bar_h = 7.0f * s;
                const float span = static_cast<float>(def.max_val - def.min_val);
                const float frac = std::clamp((val - def.min_val) / span, 0.0f, 1.0f);
                const float def_frac = std::clamp((def.def_val - def.min_val) / span, 0.0f, 1.0f);
                const float val_x = bar_x0 + bar_w * frac;
                const float def_x = bar_x0 + bar_w * def_frac;

                c.Pill(bar_x0, bar_cy - bar_h * 0.5f, bar_x1, bar_cy + bar_h * 0.5f, Rgba(34, 42, 58, 235));
                u32 fill_col = sel ? col_gold : Rgba(0, 185, 245);
                if (idx == 7) fill_col = Rgba(240, 88, 88);       // Red channel accent
                else if (idx == 8) fill_col = Rgba(80, 220, 110); // Green channel accent
                else if (idx == 9) fill_col = Rgba(85, 165, 255); // Blue channel accent

                if (def.min_val < 0) {
                    const float fx0 = std::min(def_x, val_x);
                    const float fx1 = std::max(def_x, val_x);
                    if (fx1 - fx0 > 1.0f) {
                        c.Rect(fx0, bar_cy - bar_h * 0.5f, fx1, bar_cy + bar_h * 0.5f, fill_col);
                    }
                } else if (val_x - bar_x0 > 1.0f) {
                    c.Rect(bar_x0, bar_cy - bar_h * 0.5f, val_x, bar_cy + bar_h * 0.5f, fill_col);
                }
                // Default reference tick
                c.Rect(def_x - 1.0f * s, bar_cy - bar_h * 0.85f, def_x + 1.0f * s, bar_cy + bar_h * 0.85f, Rgba(180, 192, 212, 200));
                // Slider handle
                c.Rect(val_x - 3.0f * s, bar_cy - bar_h * 0.95f, val_x + 3.0f * s, bar_cy + bar_h * 0.95f, sel ? col_white : Rgba(225, 235, 250));

                const std::string vs = FormatImageSliderValue(idx);
                const bool changed = (val != def.def_val);
                c.Write(vs, box_x1 - TextWidth(vs, f_item) - 18.0f * s, row_y + 2.0f * s, f_item,
                        sel ? col_gold : (changed ? col_title : col_gray));
            }
            row_y += 38.0f * s;
        }

        c.Rect(box_x0 + 16.0f * s, box_y1 - 54.0f * s, box_x1 - 16.0f * s, box_y1 - 52.0f * s, Rgba(60, 76, 102));
        if (g_img_save_timer > 0) {
            --g_img_save_timer;
            const std::string saved_msg = g_img_save_was_reset
                ? (pt ? "IMAGEM RESTAURADA AO PADRAO!" : "IMAGE SETTINGS RESET TO DEFAULT!")
                : (pt ? "CONFIGURACOES DE IMAGEM SALVAS!" : "IMAGE SETTINGS SAVED!");
            c.Write(saved_msg, box_x0 + (box_w - TextWidth(saved_msg, f_item)) * 0.5f, box_y1 - 36.0f * s, f_item, Rgba(95, 240, 130));
        } else {
            const std::string footer = pt
                ? "[ESQ/DIR] AJUSTAR  [TAB] VIDEO  [M] LADO  [R] RESET  [ENTER] SALVAR  [F5/ESC] SAIR"
                : "[L/R] ADJUST  [TAB] VIDEO  [M] DOCK  [R] RESET  [ENTER] SAVE  [F5/ESC] CLOSE";
            const float f_foot = 1.35f * s;
            const float fw = TextWidth(footer, f_foot);
            const float eff_f = (fw > box_w - 28.0f * s) ? (f_foot * (box_w - 28.0f * s) / fw) : f_foot;
            c.Write(footer, box_x0 + (box_w - TextWidth(footer, eff_f)) * 0.5f, box_y1 - 35.0f * s, eff_f, col_gray);
        }
    }

    if (show_refused) {
        const float tp = p * 1.2f;
        const float w = TextWidth(mp_refused, tp);
        const float x = (client.right - w) * 0.5f, y = 40.0f * p;
        c.Pill(x - 6 * tp, y - 3 * tp, x + w + 6 * tp, y + 10 * tp, 0xCC000060);
        c.Write(mp_refused, x, y, tp, 0xFFFFFFFF);
    }

    if (show_welcome) { // 4.4.29: aviso de entrada (F4 gerencia a sala e mostra o codigo)
        const float tp = p * 1.2f;
        const std::string text = lang::Pt() ? "APERTE F4 PARA GERENCIAR A SALA E VER O CODIGO"
                                            : "PRESS F4 TO MANAGE THE ROOM AND SEE YOUR CODE";
        const float w = TextWidth(text, tp);
        const float x = (client.right - w) * 0.5f, y = client.bottom - 90.0f * p / 2.0f;
        c.Pill(x - 6 * tp, y - 3 * tp, x + w + 6 * tp, y + 10 * tp, 0xC0101820);
        c.Write(text, x, y, tp, 0xFFFFFFFF);
    }

    if (show_chat) { // Fase 83: ultimas mensagens do chat, no canto de baixo a esquerda
        const std::vector<runtime::mp_net::ChatLine> chat = runtime::mp_net::Chat();
        const float tp = p * 1.1f;
        float y = client.bottom * 0.66f;
        const size_t first = chat.size() > 3 ? chat.size() - 3 : 0;
        for (size_t i = first; i < chat.size(); ++i) {
            std::string line = MpUpper(chat[i].name + ": " + chat[i].text);
            const size_t max_chars = static_cast<size_t>(client.right * 0.45f / (6.0f * tp));
            if (line.size() > max_chars) line = line.substr(0, max_chars - 3) + "...";
            const float w = TextWidth(line, tp);
            c.Pill(14 * tp, y - 3 * tp, 14 * tp + w + 12 * tp, y + 10 * tp, 0xB0000000);
            c.Write(line, 20 * tp, y, tp, chat[i].self ? Rgba(120, 220, 255) : 0xFFFFFFFF);
            y += 15.0f * tp;
        }
    }

    if (g_mp_chat_typing && !g_mp_panel_open.load()) { // 4.5: barra do chat direto, no canto de baixo a esquerda
        const bool pt = lang::Pt();
        const bool caret =
            (std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() / 450) % 2 == 0;
        const float tp = p * 1.1f;
        const float y = client.bottom - 34.0f * p;
        std::string input = "> " + MpUpper(g_mp_chat_buf) + (caret ? "_" : " ");
        const size_t max_chars = static_cast<size_t>(std::max(8.0f, client.right * 0.6f / (6.0f * tp)));
        if (input.size() > max_chars) input = input.substr(input.size() - max_chars);
        const float w = std::max(TextWidth(input, tp), 120.0f * tp);
        c.Pill(14 * tp, y - 4 * tp, 14 * tp + w + 12 * tp, y + 11 * tp, 0xB0000000);
        c.Write(input, 20 * tp, y, tp, 0xFFFFFFFF);
        c.Write(pt ? "ENTER ENVIA, ESC CANCELA" : "ENTER SENDS, ESC CANCELS", 20 * tp, y + 13 * tp, p * 0.8f, 0xFFC0C0C0);
    }

    if (g_mp_panel_open.load()) { // Fase 83: painel da rede, estilo Radmin VPN
        const bool pt = lang::Pt();
        const u32 kBg = Rgba(16, 20, 26, 238), kBorder = Rgba(0, 200, 90), kTitle = Rgba(255, 224, 0), kHiBg = Rgba(48, 56, 70, 220);
        const u32 kWhite = 0xFFFFFFFF, kGray = Rgba(150, 156, 168), kDim = Rgba(95, 100, 112), kCyan = Rgba(110, 210, 255);
        const u32 kGreen = Rgba(70, 230, 110), kYellow = Rgba(255, 200, 60), kRed = Rgba(255, 80, 80);
        const std::vector<MpRow> rows = MpRows();
        if (g_mp_selected >= static_cast<int>(rows.size())) g_mp_selected = 0;
        const bool online = runtime::multiplayer::Enabled() && !runtime::multiplayer::Leaving();
        const bool owner = online && MpIsOwner();
        const int owner_id = runtime::mp_net::OwnerId();
        const runtime::mp_net::NetInfo net = runtime::mp_net::GetNetInfo();
        const std::vector<runtime::mp_net::Peer> peers_now = runtime::mp_net::Peers();
        const std::vector<std::pair<std::string, double>> left = runtime::mp_net::LeftPlayers();
        const std::vector<runtime::mp_net::ChatLine> chat = runtime::mp_net::Chat();
        const double t_now = runtime::mp_net::Now();
        size_t members = 0, options = 0;
        for (const MpRow& r : rows) (MpIsOption(r.id) ? options : members) += 1;
        constexpr int kChatLines = 5;
        // a altura e linear na escala: se nao cabe (muitos jogadores numa tela pequena), diminui tudo na proporcao
        const float units = (64 + 62 + 30) + 31.0f * members + 16 + (30 + 22 * kChatLines + 30) + 14 + 31.0f * options + 76;
        float s = client.bottom >= 1400 ? 1.5f : (client.bottom >= 1000 ? 1.0f : 0.72f);
        s = std::min(s, (client.bottom - 16.0f) / units);
        const float ft = 3.2f * s, fi = 2.1f * s, fs = 1.8f * s, fc = 1.7f * s;
        const float row_h = 31.0f * s, opt_h = 31.0f * s;
        const float box_w = std::min(1000.0f * s, client.right - 20.0f);
        const float box_h = units * s;
        const float x0 = (client.right - box_w) / 2.0f, y0 = std::max(8.0f, (client.bottom - box_h) / 2.0f);
        const float x1 = x0 + box_w, y1 = y0 + box_h;
        const float pad = 24.0f * s;
        auto fit = [&](std::string text, float size, float width) {
            const size_t max_chars = static_cast<size_t>(std::max(4.0f, width / (6.0f * size)));
            if (text.size() > max_chars) text = text.substr(0, max_chars - 3) + "...";
            return text;
        };
        auto line = [&](float y) { c.Rect(x0 + 20.0f * s, y, x1 - 20.0f * s, y + 2.0f * s, Rgba(60, 68, 82)); };
        c.Rect(x0 - 4.0f, y0 - 4.0f, x1 + 4.0f, y1 + 4.0f, kBorder);
        c.Rect(x0, y0, x1, y1, kBg);

        // titulo + "botao de ligar" do P2P (o power do Radmin)
        const std::string title = pt ? "REDE P2P (F4)" : "P2P NETWORK (F4)";
        c.Write(title, x0 + pad, y0 + 20.0f * s, ft, kTitle);
        const std::string power = net.p2p_on ? (pt ? "P2P LIGADO" : "P2P ON") : (pt ? "P2P DESLIGADO" : "P2P OFF");
        const float pw = TextWidth(power, fi);
        c.Pill(x1 - pad - pw - 34 * s, y0 + 16 * s, x1 - pad, y0 + 46 * s, net.p2p_on ? Rgba(20, 90, 45) : Rgba(70, 70, 76));
        c.Circle(x1 - pad - pw - 18 * s, y0 + 31 * s, 6 * s, net.p2p_on ? kGreen : kDim);
        c.Write(power, x1 - pad - pw - 8 * s, y0 + 24 * s, fi, kWhite);
        float y = y0 + 64.0f * s;
        line(y - 8 * s);

        // rede, voce, internet (o "status" do Radmin)
        std::string net_line, you;
        u32 net_color = kWhite;
        if (runtime::multiplayer::Leaving()) {
            net_line = pt ? "SAINDO DA REDE..." : "LEAVING THE NETWORK...";
            net_color = kYellow;
        } else if (!online) {
            net_line = pt ? "SEM REDE: CRIE UMA REDE NOVA OU ENTRE EM UMA (ABAIXO)" : "NO NETWORK: CREATE A NEW ONE OR JOIN ONE (BELOW)";
            net_color = kCyan;
        } else {
            net_line = (pt ? "REDE " : "NETWORK ") + MpUpper(runtime::mp_net::RoomCode()) + " - " +
                       (runtime::mp_net::RoomLocked() ? (pt ? "TRANCADA" : "LOCKED") : (pt ? "ABERTA" : "OPEN")) + " - " +
                       std::to_string(net.connected ? net.peers + 1 : 0) + "/16 ONLINE";
        }
        you = (pt ? "VOCE: " : "YOU: ") + MpUpper(runtime::mp_net::SelfName().empty() ? "Player1" : runtime::mp_net::SelfName()) +
              (owner ? (pt ? " - DONO" : " - OWNER") : "");
        c.Write(fit(net_line, fs, box_w * 0.62f), x0 + pad, y, fs, net_color);
        c.Write(you, x1 - pad - TextWidth(you, fs), y, fs, kGray);
        y += 26.0f * s;
        std::string inet;
        u32 inet_color = kGray;
        switch (net.nat) {
        case runtime::mp_net::Nat::kTesting: inet = pt ? "INTERNET: TESTANDO..." : "INTERNET: TESTING..."; break;
        case runtime::mp_net::Nat::kOpen:
            inet = pt ? "INTERNET: NAT ABERTA - CONEXAO DIRETA OK" : "INTERNET: OPEN NAT - DIRECT CONNECTION OK";
            inet_color = kGreen;
            break;
        case runtime::mp_net::Nat::kSymmetric:
            inet = pt ? "INTERNET: NAT SIMETRICA - DIRETA DIFICIL (VAI PELO SERVIDOR)" : "INTERNET: SYMMETRIC NAT - DIRECT IS HARD (USES THE SERVER)";
            inet_color = kYellow;
            break;
        case runtime::mp_net::Nat::kBlocked:
            inet = pt ? "INTERNET: UDP BLOQUEADO (FIREWALL?) - SO PELO SERVIDOR" : "INTERNET: UDP BLOCKED (FIREWALL?) - SERVER ONLY";
            inet_color = kRed;
            break;
        case runtime::mp_net::Nat::kUnavailable:
            inet = pt ? "INTERNET: P2P INDISPONIVEL NESTE PC - SO PELO SERVIDOR" : "INTERNET: P2P UNAVAILABLE ON THIS PC - SERVER ONLY";
            inet_color = kRed;
            break;
        }
        if (!online) {
            inet = pt ? "INTERNET: ENTRE EM UMA REDE PARA TESTAR" : "INTERNET: JOIN A NETWORK TO TEST IT";
            inet_color = kDim;
        } else if (!mp_refused.empty()) {
            inet = mp_refused;
            inet_color = kRed;
        } else if (!net.connected) {
            inet = pt ? "CONECTANDO AO SERVIDOR (PODE LEVAR 1 MINUTO SE ELE ESTIVER DORMINDO)..." : "CONNECTING TO THE SERVER (UP TO 1 MINUTE IF IT IS ASLEEP)...";
            inet_color = kYellow;
        }
        c.Write(fit(inet, fs, box_w * 0.70f), x0 + pad, y, fs, inet_color);
        if (online && net.connected) {
            char srv[64];
            std::snprintf(srv, sizeof(srv), pt ? "SERVIDOR %d MS" : "SERVER %d MS", net.server_rtt_ms);
            c.Write(srv, x1 - pad - TextWidth(srv, fs), y, fs, kGray);
        }
        y += 36.0f * s;
        line(y - 10 * s);

        // membros: bolinha, nome, conexao, ping (as colunas do Radmin)
        const float col_conn = x0 + box_w * 0.50f, col_ping = x0 + box_w * 0.80f;
        c.Write(pt ? "JOGADOR" : "PLAYER", x0 + pad + 26 * s, y, fc, kDim);
        c.Write(pt ? "CONEXAO" : "CONNECTION", col_conn, y, fc, kDim);
        c.Write("PING", col_ping, y, fc, kDim);
        y += 22.0f * s;
        size_t index = 0;
        for (; index < rows.size() && !MpIsOption(rows[index].id); ++index) {
            const MpRow& r = rows[index];
            const bool sel = static_cast<int>(index) == g_mp_selected;
            if (sel) c.Rect(x0 + 14 * s, y - 5 * s, x1 - 14 * s, y + row_h - 9 * s, kHiBg);
            std::string name = MpUpper(r.name), conn = "-", ping = "-";
            u32 dot = kDim, conn_color = kGray, ping_color = kGray;
            if (r.id <= kMpLeftBase) {
                const size_t k = static_cast<size_t>(kMpLeftBase - r.id);
                const int mins = k < left.size() ? static_cast<int>((t_now - left[k].second) / 60.0) : 0;
                conn = pt ? (mins < 1 ? "SAIU AGORA" : "SAIU HA " + std::to_string(mins) + " MIN")
                          : (mins < 1 ? "LEFT JUST NOW" : "LEFT " + std::to_string(mins) + " MIN AGO");
            } else if (r.self) {
                dot = online && net.connected ? kCyan : kDim;
                name += pt ? " (VOCE)" : " (YOU)";
                conn = online ? (net.connected ? (pt ? "ESTE PC" : "THIS PC") : (pt ? "CONECTANDO" : "CONNECTING")) : (pt ? "FORA DA REDE" : "OFFLINE");
            } else {
                const auto peer = std::find_if(peers_now.begin(), peers_now.end(), [&](const auto& q) { return q.id == r.id; });
                const bool direct = peer != peers_now.end() && peer->direct;
                dot = direct ? kGreen : kYellow;
                conn = direct ? (pt ? "DIRETO (P2P)" : "DIRECT (P2P)") : (pt ? "VIA SERVIDOR" : "VIA SERVER");
                conn_color = direct ? kGreen : kYellow;
                const runtime::mp_net::PingResult pr = runtime::mp_net::LastPing(r.id);
                if (pr.valid) {
                    if (pr.direct_ms >= 0) {
                        ping = std::to_string(pr.direct_ms) + " MS";
                        if (pr.server_ms >= 0) ping += (pt ? " (SERV " : " (SRV ") + std::to_string(pr.server_ms) + ")";
                    } else if (pr.server_ms >= 0) {
                        ping = std::to_string(pr.server_ms) + " MS";
                    } else {
                        ping = pr.pending ? "..." : (pt ? "SEM RESPOSTA" : "NO REPLY");
                    }
                    ping_color = kWhite;
                } else if (direct && peer->direct_rtt_ms > 0) {
                    ping = std::to_string(peer->direct_rtt_ms) + " MS";
                    ping_color = kWhite;
                } else if (sel) {
                    ping = pt ? "ENTER: TESTAR" : "ENTER: TEST";
                    ping_color = kCyan;
                }
            }
            if (r.id == owner_id && online && r.id > 0) name += pt ? " - DONO" : " - OWNER";
            c.Circle(x0 + pad + 8 * s, y + 6 * s, 6 * s, dot);
            const u32 name_color = r.id <= kMpLeftBase ? kDim : (sel ? kTitle : kWhite);
            c.Write(fit(name, fi, col_conn - x0 - pad - 40 * s), x0 + pad + 26 * s, y, fi, name_color);
            c.Write(conn, col_conn, y, fi, r.id <= kMpLeftBase ? kDim : conn_color);
            if (sel && owner && !r.self && r.id > 0) { // expulsar: so o dono, com confirmacao
                const bool confirm = g_mp_kick_id == r.id && now - g_mp_kick_time < std::chrono::seconds(4);
                ping = confirm ? (pt ? "DEL DE NOVO: EXPULSA" : "DEL AGAIN: KICK") : ping;
                if (confirm) ping_color = kRed;
            }
            c.Write(fit(ping, fi, x1 - col_ping - pad), col_ping, y, fi, ping_color);
            y += row_h;
        }
        y += 6 * s;
        line(y - 6 * s);

        // chat
        y += 6 * s;
        c.Write("CHAT", x0 + pad, y, fs, kGray);
        if (!g_mp_chat_typing && online) {
            const std::string hint = pt ? "C: ESCREVER" : "C: WRITE";
            c.Write(hint, x1 - pad - TextWidth(hint, fc), y, fc, kDim);
        }
        y += 26 * s;
        const size_t first = chat.size() > kChatLines ? chat.size() - kChatLines : 0;
        for (int i = 0; i < kChatLines; ++i) {
            const size_t k = first + i;
            if (k < chat.size()) {
                const std::string msg = MpUpper(chat[k].name + ": " + chat[k].text);
                c.Write(fit(msg, fc, box_w - 2 * pad), x0 + pad, y, fc, chat[k].self ? kCyan : kWhite);
            } else if (i == 0 && chat.empty()) {
                c.Write(online ? (pt ? "NENHUMA MENSAGEM AINDA" : "NO MESSAGES YET") : (pt ? "O CHAT FUNCIONA DENTRO DE UMA REDE" : "THE CHAT WORKS INSIDE A NETWORK"),
                        x0 + pad, y, fc, kDim);
            }
            y += 22 * s;
        }
        if (g_mp_chat_typing) {
            const bool caret = (std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() / 450) % 2 == 0;
            std::string input = "> " + MpUpper(g_mp_chat_buf) + (caret ? "_" : " ");
            const size_t max_chars = static_cast<size_t>((box_w - 2 * pad) / (6.0f * fi));
            if (input.size() > max_chars) input = input.substr(input.size() - max_chars);
            c.Rect(x0 + 14 * s, y - 5 * s, x1 - 14 * s, y + 22 * s, Rgba(30, 36, 48, 230));
            c.Write(input, x0 + pad, y, fi, kTitle);
        } else {
            c.Write(pt ? "ENTER ENVIA, ESC CANCELA (TECLADO)" : "ENTER SENDS, ESC CANCELS (KEYBOARD)", x0 + pad, y, fc, kDim);
        }
        y += 30 * s;
        line(y - 6 * s);
        y += 8 * s;

        // opcoes (criar / entrar / convite / sair: as acoes de rede do Radmin)
        for (; index < rows.size(); ++index) {
            const MpRow& r = rows[index];
            const bool sel = static_cast<int>(index) == g_mp_selected;
            if (sel) c.Rect(x0 + 14 * s, y - 5 * s, x1 - 14 * s, y + opt_h - 9 * s, kHiBg);
            std::string value;
            u32 value_color = sel ? kCyan : kGray;
            if (r.id == kMpOptLock) {
                value = runtime::mp_net::RoomLocked() ? (pt ? "< SIM >" : "< ON >") : (pt ? "< NAO >" : "< OFF >");
            } else if (r.id == kMpOptFollow) {
                value = runtime::multiplayer::FollowOwnerEnabled() ? (pt ? "< SIM >" : "< ON >") : (pt ? "< NAO >" : "< OFF >");
            } else if (r.id == kMpOptPlayerMode) {
                value = runtime::multiplayer::PlayerModeEnabled() ? (pt ? "< SIM >" : "< ON >") : (pt ? "< NAO >" : "< OFF >");
            } else if (r.id == kMpOptHostSave) {
                value = runtime::multiplayer::UseHostSaveEnabled() ? (pt ? "< SIM >" : "< ON >") : (pt ? "< NAO >" : "< OFF >");
            } else if (r.id == kMpOptP2P) {
                value = net.p2p_on ? (pt ? "< SIM >" : "< ON >") : (pt ? "< NAO >" : "< OFF >");
            } else if (r.id == kMpOptLeave && g_mp_leave_armed && now - g_mp_leave_time < std::chrono::seconds(4)) {
                value = pt ? "ENTER DE NOVO PARA SAIR" : "ENTER AGAIN TO LEAVE";
                value_color = kRed;
            } else if (r.id == kMpOptChat && g_mp_chat_typing) {
                value = pt ? "ESCREVENDO..." : "TYPING...";
            } else if (sel) {
                value = "< ENTER >";
                value_color = kTitle;
            }
            c.Write((sel ? "> " : "  ") + r.name, x0 + pad, y, fi, sel ? kTitle : kWhite);
            if (!value.empty()) c.Write(value, x1 - pad - TextWidth(value, fi), y, fi, value_color);
            y += opt_h;
        }

        // aviso curto + teclas
        line(y1 - 64 * s);
        if (!g_mp_flash.empty() && now - g_mp_flash_time < std::chrono::milliseconds(3500)) {
            c.Write(fit(g_mp_flash, fs, box_w - 2 * pad), x0 + (box_w - TextWidth(fit(g_mp_flash, fs, box_w - 2 * pad), fs)) / 2.0f,
                    y1 - 52 * s, fs, kGreen);
        }
        const std::string footer = pt ? "[CIMA/BAIXO] ESCOLHER  [ENTER/X] PING OU ACAO  [C] CHAT  [DEL/QUADRADO] EXPULSAR  [F4/ESC] FECHAR"
                                      : "[UP/DOWN] SELECT  [ENTER/X] PING OR ACTION  [C] CHAT  [DEL/SQUARE] KICK  [F4/ESC] CLOSE";
        const std::string foot = fit(footer, 1.5f * s, box_w - 2 * pad);
        c.Write(foot, x0 + (box_w - TextWidth(foot, 1.5f * s)) / 2.0f, y1 - 26 * s, 1.5f * s, kDim);
    }

    // 3.0: o pop-up (de verdade ou a previa do menu, que repete a animacao) vai por cima de tudo, depois do overlay
    struct PendingPopup {
        std::string style;
        float elapsed, remaining;
    };
    std::optional<PendingPopup> popup;
    if (g_video_menu_open.load() && g_menu_selected == kMenuPopupStyle) {
        const int sel = g_menu_items[kMenuPopupStyle].selected;
        if (sel >= 0 && sel < hle::trophy_popup::kStyleCount) {
            const std::string style = hle::trophy_popup::kStyleKeys[sel];
            const char* title = lang::Pt() ? "Exemplo de Conquista" : "Sample Achievement";
            const char* desc = lang::Pt() ? "Pré-visualização do estilo selecionado" : "Selected popup style preview";
            const float show = hle::trophy_popup::Duration(style, 'G'), loop = show + 0.8f; // repete a animacao com uma pausa
            const float t = std::fmod(static_cast<float>(std::chrono::duration<double>(now.time_since_epoch()).count()), loop);
            if (PreparePopup(c.h, style, 16, 'G', title, desc)) {
                popup = PendingPopup{style, t, t < show ? show - t : -1.0f};
            } else {
                float scale_toast = client.bottom >= 1400 ? 1.4f : (client.bottom >= 1000 ? 1.0f : 0.8f);
                RenderTrophyToast(c, client, scale_toast, style, 16, 'G', title, desc, 1.0f, true);
            }
        }
    }

    if (g_achievements_overlay_open.load()) {
        const float scale_ui = client.bottom >= 1400 ? 1.4f : (client.bottom >= 1000 ? 1.0f : 0.75f);
        const float pad_x = client.right * 0.05f;
        const float pad_y = client.bottom * 0.045f;
        const float box_x0 = pad_x;
        const float box_x1 = client.right - pad_x;
        const float box_y0 = pad_y;
        const float box_y1 = client.bottom - pad_y;
        const float box_w = box_x1 - box_x0;

        // Dark full backdrop with PS5 atmospheric ambient radiance
        c.Rect(0, 0, client.right, client.bottom, Rgba(10, 12, 17, 245));
        c.Rect(client.right * 0.55f, 0, client.right, client.bottom * 0.45f, Rgba(122, 42, 24, 18));
        c.Rect(client.right * 0.70f, client.bottom * 0.45f, client.right, client.bottom, Rgba(80, 26, 16, 14));

        int unlocked = 0, total = 77, n_plat = 0, n_gold = 0, n_silv = 0, n_brz = 0;
        hle::trophy::TrophyManager::Instance().GetProgress(&unlocked, &total, &n_plat, &n_gold, &n_silv, &n_brz);
        const int pct = total > 0 ? (unlocked * 100 / total) : 0;

        // Top Header
        const float header_y = box_y0 + 10.0f * scale_ui;

        // Game Thumbnail (ICON0.PNG)
        const float thumb_sz = 48.0f * scale_ui;
        const float thumb_x = box_x0 + 14.0f * scale_ui;
        const float thumb_y = header_y;
        c.Rect(thumb_x - 1.0f, thumb_y - 1.0f, thumb_x + thumb_sz + 1.0f, thumb_y + thumb_sz + 1.0f, Rgba(42, 49, 66));
        c.Rect(thumb_x, thumb_y, thumb_x + thumb_sz, thumb_y + thumb_sz, Rgba(22, 26, 36));
        const TrophyThumbnail* game_thumb = GetTrophyThumbnail(-1, "ICON0.PNG");
        if (game_thumb && game_thumb->loaded) {
            c.DrawThumbnail(game_thumb, thumb_x + 2.0f * scale_ui, thumb_y + 2.0f * scale_ui, thumb_sz - 4.0f * scale_ui, 1.0f);
        } else {
            c.Circle(thumb_x + thumb_sz * 0.5f, thumb_y + thumb_sz * 0.5f, thumb_sz * 0.35f, Rgba(255, 215, 0, 102));
            c.Circle(thumb_x + thumb_sz * 0.5f, thumb_y + thumb_sz * 0.5f, thumb_sz * 0.22f, Rgba(0, 229, 255, 153));
        }

        // Game Title
        const float title_x = thumb_x + thumb_sz + 16.0f * scale_ui;
        c.Write("LEGO(R) DIMENSIONS(TM)", title_x, thumb_y + 14.0f * scale_ui, 2.3f * scale_ui, Rgba(255, 255, 255));

        // Header Right: "Progresso" and "Conquistados"
        const float p_x = box_x1 - 430.0f * scale_ui;
        c.Write(lang::Pt() ? "Progresso" : "Progress", p_x, header_y, 1.35f * scale_ui, Rgba(142, 149, 165));
        std::string p_str = std::to_string(pct) + "%";
        c.Write(p_str, p_x, header_y + 16.0f * scale_ui, 2.1f * scale_ui, Rgba(255, 255, 255));
        const float u_w = 48.0f * scale_ui;
        c.Rect(p_x, header_y + 36.0f * scale_ui, p_x + u_w, header_y + 38.0f * scale_ui, Rgba(46, 53, 68));
        if (pct > 0) {
            c.Rect(p_x, header_y + 36.0f * scale_ui, p_x + u_w * (pct / 100.0f), header_y + 38.0f * scale_ui, Rgba(255, 255, 255));
        }

        const float c_x = box_x1 - 320.0f * scale_ui;
        c.Write(lang::Pt() ? "Conquistados" : "Earned", c_x, header_y, 1.35f * scale_ui, Rgba(142, 149, 165));
        std::string r_str = std::to_string(unlocked) + "/" + std::to_string(total);
        float rx = c.Write(r_str, c_x, header_y + 16.0f * scale_ui, 2.0f * scale_ui, Rgba(255, 255, 255)) + 16.0f * scale_ui;

        // 4 trophy cups in header
        auto draw_header_cup = [&](u32 col, int count_val) {
            const float cp = scale_ui * 1.8f;
            c.DrawBitmap(kTrophyCup, 7, rx, header_y + 18.0f * scale_ui, cp, col);
            rx += 6.0f * cp + 4.0f * scale_ui;
            rx = c.Write(std::to_string(count_val), rx, header_y + 17.0f * scale_ui, 1.6f * scale_ui, Rgba(255, 255, 255)) + 12.0f * scale_ui;
        };
        draw_header_cup(Rgba(0, 229, 255), n_plat);   // Platinum
        draw_header_cup(Rgba(255, 215, 0), n_gold);   // Gold
        draw_header_cup(Rgba(208, 212, 224), n_silv); // Silver
        draw_header_cup(Rgba(205, 127, 50), n_brz);   // Bronze

        // Subheader row
        const float sub_y = header_y + 54.0f * scale_ui;
        const float fx = box_x0 + 14.0f * scale_ui;
        c.DrawBitmap(kTriangleUp, 3, fx, sub_y + 3.0f * scale_ui, scale_ui * 1.5f, Rgba(142, 149, 165));

        std::string filter_lbl;
        if (g_achievements_filter == 1) {
            filter_lbl = (lang::Pt() ? "Nao conquistados: " : "Unearned: ") + std::to_string(total - unlocked);
        } else if (g_achievements_filter == 2) {
            filter_lbl = (lang::Pt() ? "Conquistados: " : "Earned: ") + std::to_string(unlocked);
        } else {
            filter_lbl = (lang::Pt() ? "Todas as conquistas: " : "All trophies: ") + std::to_string(total);
        }
        c.Write(filter_lbl, fx + 16.0f * scale_ui, sub_y, 1.4f * scale_ui, Rgba(142, 149, 165));

        std::string sort_str;
        if (g_achievements_filter == 1) {
            sort_str = lang::Pt() ? "Classificar por: Nao conquistado" : "Sort by: Unearned";
        } else if (g_achievements_filter == 2) {
            sort_str = lang::Pt() ? "Classificar por: Conquistado" : "Sort by: Earned";
        } else {
            sort_str = lang::Pt() ? "Classificar por: Padrao" : "Sort by: Default";
        }
        const float sort_w = TextWidth(sort_str, 1.4f * scale_ui);
        c.Write(sort_str, box_x1 - sort_w - 14.0f * scale_ui, sub_y, 1.4f * scale_ui, Rgba(142, 149, 165));

        // Filtered items
        const auto filtered = GetFilteredAchievements(g_achievements_filter);
        const int filtered_count = static_cast<int>(filtered.size());
        size_t count = 0;
        const TrophyDef* defs = GetTrophyDefs(&count);

        const float card_y0 = sub_y + 24.0f * scale_ui;
        const float card_w = box_w - 28.0f * scale_ui;
        const float card_h = 84.0f * scale_ui;
        const float card_gap = 10.0f * scale_ui;
        const float footer_y = box_y1 - 24.0f * scale_ui;
        const float avail_cards_h = footer_y - card_y0 - 8.0f * scale_ui;
        const int kVisibleCards = std::clamp(static_cast<int>((avail_cards_h + card_gap) / (card_h + card_gap)), 5, 12);
        g_achievements_visible_count = kVisibleCards;

        // Clamp scroll if screen grew or filter changed
        if (g_achievements_scroll > std::max(0, filtered_count - kVisibleCards)) {
            g_achievements_scroll = std::max(0, filtered_count - kVisibleCards);
        }

        for (int v = 0; v < kVisibleCards; ++v) {
            const int f_idx = g_achievements_scroll + v;
            if (f_idx >= filtered_count) break;

            const int d_idx = filtered[f_idx];
            if (d_idx < 0 || d_idx >= static_cast<int>(count)) continue;

            const TrophyDef& def = defs[d_idx];
            const bool is_unlocked = hle::trophy::TrophyManager::Instance().IsUnlocked(def.id);
            const bool is_sel = (f_idx == g_achievements_selected);

            const float cx0 = box_x0 + 14.0f * scale_ui;
            const float cx1 = cx0 + card_w;
            const float cy0 = card_y0 + v * (card_h + card_gap);
            const float cy1 = cy0 + card_h;

            u32 tier_color = Rgba(205, 127, 50); // Bronze
            const char* tier_label = lang::Pt() ? "Bronze" : "Bronze";
            float rarity_pct = 28.3f;
            const char* rarity_tier = lang::Pt() ? "Raro" : "Rare";

            if (def.type == 'P') {
                tier_color = Rgba(0, 229, 255); // Platinum
                tier_label = lang::Pt() ? "Platina" : "Platinum";
                rarity_pct = 1.8f;
                rarity_tier = lang::Pt() ? "Ultra Raro" : "Ultra Rare";
            } else if (def.type == 'G') {
                tier_color = Rgba(255, 215, 0); // Gold
                tier_label = lang::Pt() ? "Ouro" : "Gold";
                rarity_pct = 6.4f;
                rarity_tier = lang::Pt() ? "Muito Raro" : "Very Rare";
            } else if (def.type == 'S') {
                tier_color = Rgba(208, 212, 224); // Silver
                tier_label = lang::Pt() ? "Prata" : "Silver";
                rarity_pct = 16.2f;
                rarity_tier = lang::Pt() ? "Raro" : "Rare";
            }

            // Card background
            if (is_sel) {
                c.Rect(cx0 - 1.5f, cy0 - 1.5f, cx1 + 1.5f, cy1 + 1.5f, Rgba(255, 255, 255));
                c.Rect(cx0, cy0, cx1, cy1, Rgba(34, 39, 52, 250));
                c.Rect(cx1 - card_w * 0.32f, cy0, cx1, cy1, Rgba(128, 56, 34, 34));
            } else {
                c.Rect(cx0, cy0, cx1, cy1, Rgba(21, 24, 32, 212));
                c.Rect(cx1 - card_w * 0.32f, cy0, cx1, cy1, Rgba(112, 45, 30, 20));
            }

            // Left Badge (Square Tile with trophy artwork)
            const float badge_sz = card_h - 18.0f * scale_ui;
            const float bx0 = cx0 + 10.0f * scale_ui;
            const float by0 = cy0 + 9.0f * scale_ui;
            c.Rect(bx0 - 1.0f, by0 - 1.0f, bx0 + badge_sz + 1.0f, by0 + badge_sz + 1.0f, is_unlocked ? tier_color : Rgba(34, 40, 54));
            c.Rect(bx0, by0, bx0 + badge_sz, by0 + badge_sz, Rgba(25, 29, 39));

            const TrophyThumbnail* thumb = GetTrophyThumbnail(def.id, def.icon);
            if (thumb && thumb->loaded) {
                if (is_unlocked) {
                    c.DrawThumbnail(thumb, bx0 + 2.0f * scale_ui, by0 + 2.0f * scale_ui, badge_sz - 4.0f * scale_ui, 1.0f);
                } else {
                    c.DrawThumbnail(thumb, bx0 + 2.0f * scale_ui, by0 + 2.0f * scale_ui, badge_sz - 4.0f * scale_ui, 0.35f);
                    // Silver padlock badge on bottom right of badge
                    const float lock_p = scale_ui * 1.5f;
                    const float lock_x = bx0 + badge_sz - 5.0f * lock_p - 4.0f * scale_ui;
                    const float lock_y = by0 + badge_sz - 5.0f * lock_p - 4.0f * scale_ui;
                    c.DrawBitmap(kPadlock, 5, lock_x, lock_y, lock_p, Rgba(213, 219, 232));
                }
            } else {
                // Fallback to cup icon
                const float cup_p = scale_ui * 2.3f;
                const float cup_x = bx0 + (badge_sz - 5.0f * cup_p) * 0.5f;
                const float cup_y = by0 + (badge_sz - 7.0f * cup_p) * 0.5f;
                if (is_unlocked) {
                    c.DrawBitmap(kTrophyCup, 7, cup_x, cup_y, cup_p, tier_color);
                } else {
                    c.DrawBitmap(kTrophyCup, 7, cup_x, cup_y, cup_p, Rgba(77, 83, 99));
                    const float lock_p = scale_ui * 1.5f;
                    const float lock_x = bx0 + badge_sz - 5.0f * lock_p - 4.0f * scale_ui;
                    const float lock_y = by0 + badge_sz - 5.0f * lock_p - 4.0f * scale_ui;
                    c.DrawBitmap(kPadlock, 5, lock_x, lock_y, lock_p, Rgba(213, 219, 232));
                }
            }

            // Middle Column
            const float col_x = bx0 + badge_sz + 18.0f * scale_ui;
            const std::string trophy_name = lang::Pt() ? def.name_pt : def.name_en;
            c.Write(trophy_name, col_x, cy0 + 12.0f * scale_ui, 2.0f * scale_ui, Rgba(255, 255, 255));

            // Tier line: mini cup + Tier name
            const float mini_p = scale_ui * 1.5f;
            c.DrawBitmap(kTrophyCup, 7, col_x, cy0 + 36.0f * scale_ui, mini_p, tier_color);
            c.Write(tier_label, col_x + 14.0f * scale_ui, cy0 + 35.0f * scale_ui, 1.45f * scale_ui, Rgba(175, 180, 195));

            // Rarity line: triangle + rarity text
            c.DrawBitmap(kTriangleUp, 3, col_x, cy0 + 58.0f * scale_ui, scale_ui * 1.3f, Rgba(142, 149, 165));
            char r_buf[128];
            std::snprintf(r_buf, sizeof(r_buf), lang::Pt() ? "%s | %.1f%% dos jogadores conquistaram" : "%s | %.1f%% of players earned this",
                          rarity_tier, rarity_pct);
            c.Write(r_buf, col_x + 12.0f * scale_ui, cy0 + 55.0f * scale_ui, 1.25f * scale_ui, Rgba(142, 149, 165));

            // Right Column: Description
            const float desc_x = cx0 + card_w * 0.53f;
            const std::string trophy_desc = lang::Pt() ? def.desc_pt : def.desc_en;
            if (trophy_desc.size() > 42) {
                size_t split_pos = trophy_desc.rfind(' ', 42);
                if (split_pos == std::string::npos) split_pos = 42;
                std::string line1 = trophy_desc.substr(0, split_pos);
                std::string line2 = trophy_desc.substr(split_pos + 1);
                c.Write(line1, desc_x, cy0 + 22.0f * scale_ui, 1.4f * scale_ui, Rgba(174, 180, 196));
                c.Write(line2, desc_x, cy0 + 44.0f * scale_ui, 1.4f * scale_ui, Rgba(174, 180, 196));
            } else {
                c.Write(trophy_desc, desc_x, cy0 + 33.0f * scale_ui, 1.45f * scale_ui, Rgba(174, 180, 196));
            }
        }

        if (filtered.empty()) {
            const std::string empty_msg = lang::Pt() ? "Nenhuma conquista encontrada nesta categoria." : "No achievements found in this category.";
            c.Write(empty_msg, box_x0 + 40.0f * scale_ui, card_y0 + 60.0f * scale_ui, 1.8f * scale_ui, Rgba(142, 149, 165));
        }

        // Minimalist Scrollbar on right edge (uses corrected vertical Pill)
        const float sb_x0 = box_x1 - 9.0f * scale_ui;
        const float sb_x1 = box_x1 - 5.0f * scale_ui;
        const float sb_y0 = card_y0;
        const float sb_y1 = card_y0 + kVisibleCards * (card_h + card_gap) - card_gap;
        c.Pill(sb_x0, sb_y0, sb_x1, sb_y1, Rgba(24, 28, 38));
        if (filtered_count > kVisibleCards) {
            const float thumb_h = std::max(28.0f * scale_ui, (sb_y1 - sb_y0) * kVisibleCards / filtered_count);
            const float thumb_y0 = sb_y0 + (sb_y1 - sb_y0 - thumb_h) * (static_cast<float>(g_achievements_scroll) / (filtered_count - kVisibleCards));
            c.Pill(sb_x0, thumb_y0, sb_x1, thumb_y0 + thumb_h, Rgba(101, 112, 136));
        }

        // Footer at bottom
        const std::string footer = lang::Pt()
            ? "[D-PAD / ANALOGICO] NAVEGAR   [LB / RB] PAGINA   [X / TAB] FILTRAR   [B / ESC / F8] FECHAR   [RB+LB+RT] FECHAR"
            : "[D-PAD / STICK] NAVIGATE   [LB / RB] PAGE   [X / TAB] FILTER   [B / ESC / F8] CLOSE   [RB+LB+RT] CLOSE";
        const float font_foot = 1.35f * scale_ui;
        c.Write(footer, box_x0 + (box_w - TextWidth(footer, font_foot)) * 0.5f, box_y1 - 18.0f * scale_ui, font_foot, Rgba(117, 125, 142));
    }

    if (g_logs_overlay_open.load()) {
        RenderLogsOverlay(c, client);
    }

    if (has_toast) {
        const auto toast = hle::trophy::TrophyManager::Instance().GetActiveToast();
        float anim = 1.0f;
        const float time_in = toast.total_duration - toast.time_remaining;
        if (time_in < 0.35f) {
            anim = time_in / 0.35f;
        } else if (toast.time_remaining < 0.35f) {
            anim = toast.time_remaining / 0.35f;
        }

        const std::string style = toast.popup_style.empty() ? "ps5" : toast.popup_style;
        if (PreparePopup(c.h, style, toast.trophy_id, toast.type, toast.title, toast.desc)) {
            popup = PendingPopup{style, time_in, toast.time_remaining};
        } else {
            const float scale_ui = client.bottom >= 1400 ? 1.4f : (client.bottom >= 1000 ? 1.0f : 0.8f);
            RenderTrophyToast(c, client, scale_ui, style, toast.trophy_id, toast.type, toast.title, toast.desc, anim, false);
        }
    }

    if (!vertices.empty()) {
        render::DrawCall draw;
        draw.vertex_data = vertices.data();
        draw.vertex_count = static_cast<u32>(vertices.size());
        draw.stride = sizeof(LoadingVertex);
        draw.position_offset = 0;
        draw.position_format = render::DrawCall::kFloat3;
        draw.has_color = true;
        draw.color_offset = 12;
        draw.primitive = render::DrawCall::kTriangleList;
        draw.blend = true;
        draw.uv_format = render::DrawCall::kUvNone;
        static const float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        std::memcpy(draw.mvp, kIdentity, sizeof(kIdentity));
        draw.viewport[0] = draw.viewport[1] = 0.0f;
        draw.viewport[2] = draw.target_size[0] = c.w;
        draw.viewport[3] = draw.target_size[1] = c.h;
        render::VulkanRenderer::Instance().QueueDraw(draw);
    }
    if (popup && popup->remaining >= 0.0f) {
        QueuePopup(c.w, c.h, popup->elapsed, popup->remaining);
    }
}

bool OpenWindowEarly(u32 timeout_ms) {
    InitMenuDefaults();
    if (!g_window_enabled) {
        return false;
    }
    if (!g_window_started.exchange(true)) {
        std::thread(WindowThread).detach();
    }
    auto& renderer = render::VulkanRenderer::Instance();
    for (u32 waited = 0; waited < timeout_ms && !renderer.Active(); waited += 20) {
        Sleep(20);
    }
    return renderer.Active();
}

// Fase 77: marca do driver para o qual todos os pipelines conhecidos ja foram criados (cache do driver quente).
std::filesystem::path DriverStampFile() {
    const std::string& dir = render::GameSpirvDirectory();
    return dir.empty() ? std::filesystem::path{} : std::filesystem::path(dir) / "pipelines_driver.txt";
}

bool RunLoadingScreen(u32 max_seconds, bool prewarm_only) {
    constexpr u32 kYellow = 0xFF00D5FF, kWhite = 0xFFFFFFFF, kGray = 0xFF808080, kDark = 0xFF303030, kGreen = 0xFF60D060;
    const auto start = std::chrono::steady_clock::now();
    std::vector<LoadingVertex> vertices;
    char line[160];
    // Fase 77: driver novo (ou primeira vez desde o Preparar desta versao) = espera todos os pipelines, uma vez.
    // LD_PREWARM_GATE=area desliga (volta ao comportamento da Fase 72 mesmo com o driver novo).
    const std::string stamp = render::VulkanRenderer::Instance().DriverStamp();
    const std::filesystem::path stamp_file = DriverStampFile();
    bool all = prewarm_only;
    if (!all && !stamp.empty() && !stamp_file.empty()) {
        const char* gate = std::getenv("LD_PREWARM_GATE");
        std::string saved;
        if (std::FILE* f = _wfopen(stamp_file.c_str(), L"rb")) {
            char buffer[2048];
            saved.assign(buffer, std::fread(buffer, 1, sizeof(buffer), f));
            std::fclose(f);
        }
        while (!saved.empty() && (saved.back() == '\n' || saved.back() == '\r')) {
            saved.pop_back();
        }
        all = saved != stamp && !(gate && !std::strcmp(gate, "area"));
        if (all) {
            std::printf("[LOADING] GPU driver or exe path changed since all pipelines were last built (%s): building all of them once\n",
                        saved.empty() ? "no record" : "record differs");
        }
    }
    gnm::SetPrewarmAll(all);
    double last_report = -1.0;
    for (;;) {
        gnm::LoadingStatus st;
        gnm::GetLoadingStatus(&st);
        u32 prio_done = 0, prio_total = 0;
        render::VulkanRenderer::Instance().PrewarmPriorityProgress(&prio_done, &prio_total);
        const bool pipelines_finished = st.pairs_finished && st.pipelines_done >= st.pipelines_total;
        const bool priority_ready = st.pairs_finished && (!prio_total || prio_done >= prio_total);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const bool fast_timeout_ready = !prewarm_only && !all && st.pack_finished && st.pairs_finished && st.aot_finished &&
                                        priority_ready && seconds >= 20.0;
        const bool done = st.pack_finished && st.pairs_finished && (pipelines_finished || fast_timeout_ready) && st.aot_finished;
        // progresso total: pacote 10%, pares ja usados 10%, pipelines 10%, pacote inteiro 70%
        const double pack = st.pack_finished ? 1.0 : st.pack_total ? static_cast<double>(st.pack_done) / st.pack_total : 0.0;
        const double pairs = st.pairs_finished ? 1.0 : st.pairs_total ? static_cast<double>(st.pairs_done) / st.pairs_total : 0.0;
        const double pipes = pipelines_finished ? 1.0 : st.pipelines_total ? static_cast<double>(st.pipelines_done) / st.pipelines_total : 0.0;
        const double aot = st.aot_finished ? 1.0 : st.aot_total ? static_cast<double>(st.aot_done) / st.aot_total : 0.0;
        const double total = std::clamp(all ? (0.1 * pack + 0.1 * pairs + 0.3 * pipes + 0.5 * aot)
                                            : (0.15 * pack + 0.10 * pairs + 0.25 * aot + 0.50 * pipes), 0.0, 1.0);

        vertices.clear();
        const std::string title = "LEGO DIMENSIONS";
        Text(vertices, title, 640.0f - TextWidth(title, 8.0f) / 2, 150.0f, 8.0f, kYellow);
        const std::string subtitle = done           ? (prewarm_only ? lang::T("PRONTO", "DONE") : lang::T("INICIANDO O JOGO", "STARTING THE GAME"))
                                     : prewarm_only ? lang::T("PREPARAR: CRIANDO TODOS OS PIPELINES", "PREPARE: BUILDING ALL PIPELINES")
                                     : all          ? lang::T("DRIVER DE VIDEO NOVO: CRIANDO TODOS OS PIPELINES", "NEW GPU DRIVER: BUILDING ALL PIPELINES")
                                                    : lang::T("PREPARANDO SHADERS E PIPELINES", "PREPARING SHADERS AND PIPELINES");
        Text(vertices, subtitle, 640.0f - TextWidth(subtitle, 3.0f) / 2, 230.0f, 3.0f, kWhite);
        std::snprintf(line, sizeof(line), lang::T("PACOTE DE SHADERS AOT: %llu / %llu MB", "AOT SHADER PACK: %llu / %llu MB"), static_cast<unsigned long long>(st.pack_done >> 20),
                      static_cast<unsigned long long>(st.pack_total >> 20));
        Text(vertices, line, 300.0f, 320.0f, 2.5f, st.pack_finished ? kGreen : kWhite);
        std::snprintf(line, sizeof(line), lang::T("SHADERS JA USADOS: %u / %u", "SHADERS ALREADY USED: %u / %u"), st.pairs_done, st.pairs_total);
        Text(vertices, line, 300.0f, 355.0f, 2.5f, st.pairs_finished ? kGreen : kWhite);
        std::snprintf(line, sizeof(line), lang::T("PIPELINES COMPILADOS: %u / %u", "COMPILED PIPELINES: %u / %u"), st.pipelines_done, st.pipelines_total);
        Text(vertices, line, 300.0f, 390.0f, 2.5f, pipelines_finished ? kGreen : kWhite);
        std::snprintf(line, sizeof(line),
                      all ? lang::T("TODOS OS SHADERS DO PACOTE: %u / %u", "ALL SHADERS IN THE PACK: %u / %u")
                          : lang::T("SHADERS AOT PARA PIPELINES: %u / %u", "AOT SHADERS FOR PIPELINES: %u / %u"),
                      st.aot_done, st.aot_total);
        Text(vertices, line, 300.0f, 425.0f, 2.5f, st.aot_finished ? kGreen : kWhite);
        // barra
        Quad(vertices, 296.0f, 476.0f, 984.0f, 504.0f, kGray);
        Quad(vertices, 300.0f, 480.0f, 980.0f, 500.0f, kDark);
        Quad(vertices, 300.0f, 480.0f, 300.0f + 680.0f * static_cast<float>(total), 500.0f, kYellow);
        std::snprintf(line, sizeof(line), "%d%%", static_cast<int>(total * 100.0 + 0.5));
        Text(vertices, line, 640.0f - TextWidth(line, 3.0f) / 2, 520.0f, 3.0f, kWhite);
        const std::string hint = lang::T("TEXTURAS SAO LIDAS DA MEMORIA DO JOGO QUANDO APARECEM", "TEXTURES ARE READ FROM GAME MEMORY WHEN THEY APPEAR");
        Text(vertices, hint, 640.0f - TextWidth(hint, 2.0f) / 2, 600.0f, 2.0f, kGray);
        DrawLoading(vertices);
        if (prewarm_only && (done || seconds - last_report >= 1.0)) { // Fase 77: progresso para o preparar.py
            last_report = seconds;
            std::printf("[PREWARM] progress aot %u/%u %d pipelines %u/%u\n", st.aot_done, st.aot_total, st.aot_finished ? 1 : 0,
                        st.pipelines_done, st.pipelines_total);
            std::fflush(stdout);
        }
        if (done || seconds > max_seconds) {
            std::printf("[LOADING] loading screen: %.1f s (pack %s, %u pairs, %u of %u pipelines%s, %u of %u pack shaders)%s\n", seconds,
                        st.pack_finished ? "read" : "INCOMPLETO", st.pairs_done, st.pipelines_done, st.pipelines_total, all ? ", all" : "",
                        st.aot_done, st.aot_total, done ? "" : " - time limit reached, starting game anyway");
            if (done && all && !stamp.empty() && !stamp_file.empty()) {
                if (std::FILE* f = _wfopen(stamp_file.c_str(), L"wb")) { // so com tudo pronto: a proxima abertura volta a Fase 72
                    std::fprintf(f, "%s\n", stamp.c_str());
                    std::fclose(f);
                }
            }
            gnm::SetPrewarmAll(false);
            return done;
        }
        Sleep(33);
    }
}

void SetWindowEnabled(bool enabled) {
    g_window_enabled = enabled;
}

u64 BufferAddress(int buffer_index) {
    std::lock_guard lock(g_mutex);
    return buffer_index >= 0 && buffer_index < static_cast<int>(g_buffers.size()) ? reinterpret_cast<u64>(g_buffers[buffer_index]) : 0;
}

// Fase 76: as mesmas conferencias do SubmitFlip, sem enfileirar (o flip vai depois, pela thread de render).
int CheckFlip(int handle, int buffer_index) {
    if (handle != kHandle) {
        return kErrorInvalidHandle;
    }
    std::lock_guard lock(g_mutex);
    return buffer_index < -1 || buffer_index >= static_cast<int>(g_buffers.size()) ? kErrorInvalidValue : err::OK;
}

int SubmitFlip(int handle, int buffer_index, int flip_mode, s64 flip_arg) {
    if (handle != kHandle) {
        return kErrorInvalidHandle;
    }
    UpdateWideCamera();
    {
        std::lock_guard lock(g_mutex);
        if (buffer_index < -1 || buffer_index >= static_cast<int>(g_buffers.size())) {
            return kErrorInvalidValue;
        }
        g_pending.push_back({buffer_index, flip_mode, flip_arg, NowMicros()});
        while (g_pending.size() > 2) {
            g_pending.pop_front();
        }
        g_status.flip_pending_num = static_cast<s32>(g_pending.size());
    }
    g_flip_cv.notify_one();
    return err::OK;
}

FlipStatus GetFlipStatus(int handle) {
    std::lock_guard lock(g_mutex);
    return g_status;
}

u64 FlipCount() {
    return g_flip_count.load();
}

void* WindowHandle() {
    return g_hwnd.load();
}

bool WindowHasFocus() {
    const HWND hwnd = g_hwnd.load();
    return hwnd && GetForegroundWindow() == hwnd;
}

bool ToypadOwnsInput() {
    HWND panel = g_toypad_input_window.load(std::memory_order_relaxed);
    if (!panel) return false;
    if (const HWND game = g_hwnd.load(); game && GetPropW(panel, toypad_catalog::kInputOwnerProperty) == game) return true;
    if (!IsWindow(panel)) g_toypad_input_window.compare_exchange_strong(panel, nullptr, std::memory_order_relaxed);
    return false;
}

void ConfigureToypadCatalog(const std::filesystem::path& root, int port) {
    wchar_t mode[16]{};
    GetPrivateProfileStringW(L"launcher", L"toypad_interface", L"", mode, std::size(mode), (root / L"launcher.ini").c_str());
    if (port > 0 && std::wcscmp(mode, L"catalogo") == 0) {
        g_toypad_catalog_path = root / L"tools" / L"LegoToypadCatalog.exe";
        g_toypad_catalog_port = port;
        StartCatalogInBackground();
    }
}

bool RequestToypadCatalog() {
    const HWND game = g_hwnd.load();
    if (!game || g_toypad_catalog_path.empty()) return false;
    const HWND foreground = GetForegroundWindow();
    if (foreground && foreground != game) return false;
    const HWND panel = FindWindowW(toypad_catalog::kWindowClass, nullptr);
    if (CatalogOpened(game, panel)) return false;
    if (g_toypad_open_queued.exchange(true)) return true;
    // Com a janela ja pronta, a abertura independe da fila de mensagens do jogo.
    if (SendCatalogOpen(game, panel)) {
        g_toypad_open_queued = false;
        return true;
    }
    if (PostMessageW(game, toypad_catalog::kControllerOpen, 0, 0)) return true;
    g_toypad_open_queued = false;
    return false;
}

} // namespace hle::videoout
