// Fase 49/50: launcher do LEGO Dimensions PC.
// Pede a pasta do jogo (dump do PS4, CUSA01176) e a das DLCs, roda a preparacao na primeira vez (tools\setup\preparar.py:
// eboot + shaders AOT) e abre o port (build\lego_dimensions.exe) com as opcoes escolhidas. Nada do jogo vem com o port.
//
// Visual (1.8.7): o do launcher do port de PC de inFAMOUS Second Son, de Castlesea (github.com/Castlesea,
// GPL-2.0-or-later): uma tela so, desenhada inteira (sem controles do Windows), menu a esquerda com JOGAR numa barra
// amarela, a arte do jogo atras escurecida a esquerda, barra de selecao que desliza, abas nas Configuracoes com linhas
// "rotulo / dica / < valor >", dicas de teclas embaixo e teclado / controle em tudo. A arte e a fonte sao as do LEGO
// Dimensions do proprio jogador: sce_sys\pic1.png do dump e a fonte do jogo (\gui\font\font_nxg.ft2), copiada para
// assets\launcher\ por tools\setup\launcher_art.py. Sem elas (antes de escolher o jogo) o launcher usa Segoe UI.
#define UNICODE
#define _UNICODE
#include "ui.h"
#include "pad_hid.h"
#include "../../src/common/game_region.h"
#include "../../src/common/nu_font.h"
#include "../../src/common/toypad_process.h"
#include "../../src/common/toypad_catalog_protocol.h"
#include "../../src/common/trophy_sound_player.h"
#include "../../src/hle/trophy_defs.h"
#include "../../src/hle/trophy_trp.h" // 3.0: icones das conquistas do jogo do jogador

#include <shellapi.h>
#include <uxtheme.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windowsx.h>

#include <tlhelp32.h>
#include <xinput.h>
#include <winhttp.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uxtheme.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' "      \
                        "processorArchitecture='amd64' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace fs = std::filesystem;
using ui::S;

namespace {

// A tela tem 960 x 600 unidades (como a do inFAMOUS), em pixels vezes ui::g_scale.
constexpr int kW = 960, kH = 600, kBar = 30;
constexpr UINT WM_APP_LINE = WM_APP + 1, WM_APP_DONE = WM_APP + 2, WM_APP_FONT = WM_APP + 3;

HWND g_main;
bool g_self_test = false;
bool Prepared();
bool AotReady();
std::wstring Utf8ToWide(const std::string& text);
void Redraw();

// Fase 61: o que o processo em segundo plano esta fazendo (preparar, procurar atualizacao, atualizar; Fase 68: extrair PKGs)
enum class Task { kPrepare, kCheck, kUpdate, kPkg, kDub } g_task = Task::kPrepare;
std::wstring g_version, g_new_version, g_notes;

// Fase 61: tamanhos da janela do jogo (o jogo desenha em 1920x1080 e a imagem e escalada para a janela)
// 1.9.1: o jogo passa a ser DESENHADO nessa resolucao (antes: 1920x1080 esticado). "nativa" = a do monitor. Fora de 16:9
// o jogo fica 16:9 no meio da tela (faixas nas laterais / em cima e embaixo) ate o ultrawide de verdade.
const wchar_t* const kResolutions[] = {
    L"nativa",
    // 16:9
    L"1280x720", L"1366x768", L"1600x900", L"1920x1080", L"2560x1440", L"3200x1800", L"3840x2160", L"5120x2880", L"6144x3456",
    L"7680x4320",
    // 16:10
    L"1280x800", L"1440x900", L"1680x1050", L"1920x1200", L"2560x1600", L"2880x1800", L"3840x2400",
    // 21:9 e 32:9 (ultrawide)
    L"2560x1080", L"3440x1440", L"3840x1600", L"5120x2160", L"3840x1080", L"5120x1440", L"7680x2160",
    // 4:3
    L"1024x768", L"1600x1200"};
// 1.9.1: escala de renderizacao (% da resolucao acima): acima de 100 = supersampling, abaixo = mais FPS
const wchar_t* const kRenderScales[] = {L"50", L"67", L"75", L"85", L"100", L"125", L"150", L"200"};
// 1.9.1: taxa de quadros (antes so "60 FPS" ligado / desligado)
const wchar_t* const kFpsModes[] = {L"30", L"60", L"livre", L"livre_sem_vsync"}; // livre = ate os Hz do monitor
// 1.9.1: ampliacao quando o jogo e desenhado abaixo da area na tela (escala < 100% ou resolucao alvo maior)
// FSR 1 = espacial; FSR 2 / 3 / 4 = temporais (AMD FFX API 4.1.2); xess = Intel XeSS 3.0.2 (Vulkan).
const wchar_t* const kUpscalers[] = {L"off", L"fsr1", L"fsr2", L"fsr3", L"fsr4", L"xess"};
// 1.9.1: anti-aliasing (TAA = 16 posicoes de deslocamento por quadro + nitidez RCAS)
// Filtro anisotropico das texturas (launcher.ini filtro_anisotropico; o jogo le direto): 0 = o que o jogo pede
const wchar_t* const kAnisotropyLevels[] = {L"0", L"2", L"4", L"8", L"16"};
const wchar_t* const kAntiAliasing[] = {L"off", L"taa", L"fsraa", L"fsraa4", L"xessaa", L"spatial"}; // fsraa = FSR 3; fsraa4 = FSR 4; xessaa = XeSS Native AA
// 8K: ate 7680x4320 (o renderer escala os alvos da tela ate 4x o 1080p do jogo)
const wchar_t* const kTargetResolutions[] = {L"auto", L"1280x720", L"1600x900", L"1920x1080", L"2560x1080", L"2560x1440", L"3440x1440",
                                             L"3840x2160", L"5120x2880", L"6144x3456", L"7680x4320"};
// 1.9.1: tela que nao e 16:9: imagem inteira (camera corrigida) ou 16:9 com faixas
const wchar_t* const kAspectModes[] = {L"encher", L"16x9"};

// Resolucao do monitor principal (para "nativa").
std::wstring NativeResolution() {
    return std::to_wstring(GetSystemMetrics(SM_CXSCREEN)) + L"x" + std::to_wstring(GetSystemMetrics(SM_CYSCREEN));
}
// Idioma do jogo e do port: codigo do --lang, nome no menu (pt / en). Fora pt / en, o port fala ingles.
struct Language {
    const wchar_t *code, *pt, *en;
};
const Language kLanguages[] = {
    {L"auto", L"Autom\u00e1tico (Windows)", L"Automatic (Windows)"},
    {L"pt", L"Portugu\u00eas (Brasil)", L"Portugu\u00eas (Brasil)"},
    {L"en", L"English", L"English"},
    // 4.5.1: castelhano (codigo 3 do PS4); as vozes vem do pacote de idioma do PS3 (mods\idiomas_ps3_es_it)
    {L"es", L"Espa\u00f1ol (Castellano)", L"Espa\u00f1ol (Castellano)"},
    // Issue #42: espanhol latino-americano (codigo 20 do PS4, nativo no dump americano CUSA00935)
    {L"es-mx", L"Espa\u00f1ol (Latinoam\u00e9rica)", L"Espa\u00f1ol (Latinoam\u00e9rica)"},
    {L"fr", L"Fran\u00e7ais", L"Fran\u00e7ais"},
    {L"de", L"Deutsch", L"Deutsch"},
    {L"it", L"Italiano", L"Italiano"},
    {L"nl", L"Nederlands", L"Nederlands"},
    {L"da", L"Dansk", L"Dansk"},
};
std::wstring g_res_value = L"1920x1080", g_lang_value = L"en";
std::wstring g_fps_value = L"60", g_scale_value = L"100", g_upscaler_value = L"fsr1"; // 1.9.1
std::wstring g_anisotropy_value = L"16";
bool g_opt_avx512 = true; // launcher.ini avx512: so tem efeito (e so aparece) em CPUs com AVX-512
std::wstring g_aa_value = L"off", g_aspect_value = L"encher", g_target_res_value = L"auto"; // 1.9.1
// Fase 62: icones dos botoes (--button-icons): pelo controle ligado ou fixos numa plataforma
struct IconChoice {
    const wchar_t *code, *pt, *en;
};
const IconChoice kIconChoices[] = {
    {L"auto", L"Autom\u00e1tico", L"Automatic"}, {L"ps4", L"PS4", L"PS4"}, {L"ps3", L"PS3", L"PS3"},
    {L"360", L"Xbox 360", L"Xbox 360"},             {L"xboxone", L"Xbox One", L"Xbox One"}, {L"wiiu", L"Wii U", L"Wii U"},
    {L"keyboard", L"Teclado", L"Keyboard"}, // 2.0.2
};
std::wstring g_icons_value = L"auto";
// Fase 74: bibliotecas de pipeline do Vulkan (GPL). Automatico = o port decide pelo fabricante (NVIDIA / Intel sim, AMD nao).
const IconChoice kGplChoices[] = {
    {L"auto", L"Autom\u00e1tico", L"Automatic"}, {L"ligado", L"Ligado", L"On"}, {L"desligado", L"Desligado", L"Off"},
};
std::wstring g_gpl_value = L"auto";

const IconChoice& CurrentGpl() {
    for (const IconChoice& choice : kGplChoices) {
        if (g_gpl_value == choice.code) {
            return choice;
        }
    }
    return kGplChoices[0];
}

const IconChoice& CurrentIcons() {
    for (const IconChoice& choice : kIconChoices) {
        if (g_icons_value == choice.code) {
            return choice;
        }
    }
    return kIconChoices[0];
}
std::unique_ptr<Gdiplus::Bitmap> g_art;
HFONT g_font, g_small, g_label, g_button; // a janelinha dos apelidos (controles do Windows)
HBRUSH g_field_brush, g_bg_brush;
fs::path g_root;
bool g_dev_tree = false; // Fase 66: launcher dentro da pasta de desenvolvimento (fontes + build\): sem Atualizar nem limpeza
bool g_busy = false;
int g_pct = 0;
std::wstring g_step;
struct Status {
    std::wstring game, patch, dlcs, shaders;
    COLORREF game_c, patch_c, dlcs_c, shaders_c;
} g_status;

// As pastas e as opcoes (launcher.ini)
std::wstring g_game_dir, g_patch_dir, g_dlc_dir;
// HDR nativo: as mesmas chaves que o menu Graficos do jogo le e grava (hdr, hdr_brilho_maximo, hdr_branco_papel)
bool g_opt_hdr = false;
int g_hdr_peak = 1000, g_hdr_paper_white = 200;
bool g_opt_fps = true, g_opt_console = false, g_opt_fullscreen = false, g_opt_skip = false, g_opt_overlay = false, g_opt_toypad = false;
bool g_toypad_catalog = false;
// 4.0 (Fase 79): multiplayer online. Desligado por padrao: sem isso o jogo nao recebe nenhuma opcao --mp-*.
bool g_opt_mp = false;
// Profundidade de campo (launcher.ini profundidade_campo, mesma chave do menu de graficos do jogo): desligada tira o
// desfoque do cenario distante
bool g_opt_dof = true;
void WakeMpServer(); // 4.0 (abaixo)
std::wstring g_mp_server, g_mp_room, g_mp_name, g_mp_pass; // 4.0 (senha: so a sala que voce cria a usa)
const wchar_t kDefaultMpServer[] = L"wss://lego-dimensions-mp-server.onrender.com"; // servidor publico (Render, gratis)
std::wstring g_lang_at_start; // o idioma do launcher mudou nas Configuracoes: ele reabre ao voltar
std::wstring g_saves_value = L"savedata0"; // pasta dos saves dentro de assets (--saves-dir); savedata0 = os do jogador
std::wstring g_trophy_sound_value = L"playstation"; // som ao desbloquear conquista: playstation, xbox, steam, desligado
std::wstring g_popup_style_value = L"ps5"; // estilo da notificacao: ps5, ps4, xbox, xbox360, steam
std::wstring g_blank_frequency_value = L"900"; // frequencia de vblank: 900, 600, 300, 120, 60
std::deque<std::wstring> g_log_lines; // o que a preparacao / os mods / o jogo disseram (as ultimas linhas)

fs::path Ini() { return g_root / L"launcher.ini"; }

// Caminho digitado / colado: sem aspas nem barra no fim.
std::wstring CleanPath(std::wstring s) {
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\\' || s.back() == L'"')) {
        s.pop_back();
    }
    while (!s.empty() && s.front() == L'"') {
        s.erase(s.begin());
    }
    return s;
}

// Texto de um campo do Windows (a janelinha dos apelidos), sem aspas nem barra no fim.
std::wstring GetText(HWND h) {
    std::wstring s(GetWindowTextLengthW(h) + 1, L'\0');
    GetWindowTextW(h, s.data(), static_cast<int>(s.size()));
    s.resize(wcslen(s.c_str()));
    return CleanPath(s);
}
std::wstring ReadIni(const wchar_t* key, const wchar_t* fallback = L"") {
    wchar_t buffer[2048];
    GetPrivateProfileStringW(L"launcher", key, fallback, buffer, 2048, Ini().c_str());
    return buffer;
}

void WriteIni(const wchar_t* key, const std::wstring& value) { WritePrivateProfileStringW(L"launcher", key, value.c_str(), Ini().c_str()); }


void AppendLog(const std::wstring& text) {
    g_log_lines.push_back(ui::LogText(text));
    while (g_log_lines.size() > 200) {
        g_log_lines.pop_front();
    }
    Redraw();
}

void EnsureLegoFont();
void ResetBackdrop();

// ---- arte do jogo: PNG do proprio dump ----
void LoadArt(const fs::path& game) {
    g_art.reset();
    for (const wchar_t* name : {L"pic1.png", L"pic0.png", L"icon0.png"}) {
        std::error_code ec;
        const fs::path file = game / L"sce_sys" / name;
        if (!game.empty() && fs::is_regular_file(file, ec)) {
            auto bitmap = std::make_unique<Gdiplus::Bitmap>(file.c_str());
            if (bitmap->GetLastStatus() == Gdiplus::Ok && bitmap->GetWidth()) {
                g_art = std::move(bitmap);
                break;
            }
        }
    }
    ResetBackdrop();
    EnsureLegoFont();
    Redraw();
}

// ---- estado ----
bool Prepared() {
    std::error_code ec;
    return fs::is_regular_file(g_root / L"assets" / L"decrypted_elfs" / L"eboot.bin.elf", ec);
}

bool AotReady() {
    std::error_code ec;
    return fs::is_regular_file(g_root / L"assets" / L"shaders_aot" / L"aot_pairs.pak", ec);
}

// Fase 78: versao do pacote AOT que este port espera (PACK_VERSION do preparar.py). Quem preparou com uma versao mais
// antiga recebe um pedido para preparar de novo (o pacote ganhou os shaders do eboot e outras correcoes).
constexpr int kPackVersion = 78;

// Valor inteiro de "chave=valor" em assets/preparado.txt (0 se nao tem).
int PreparedValue(const char* key) {
    std::ifstream in(g_root / L"assets" / L"preparado.txt");
    std::string line;
    const std::string prefix = std::string(key) + "=";
    while (std::getline(in, line)) {
        if (line.rfind(prefix, 0) == 0) {
            return std::atoi(line.c_str() + prefix.size());
        }
    }
    return 0;
}

// Fase 58: atualizacao separada (formato do shadPS4), dentro da pasta do jogo ou ao lado dela.
fs::path FindPatch(const fs::path& game) {
    return game_region::FindPatch(game);
}

// Arquivos .DAT da atualizacao (PATCH*.DAT) na pasta: o dump ja traz a atualizacao junto?
bool HasPatchDats(const fs::path& dir) {
    std::error_code ec;
    for (fs::directory_iterator chunk(dir / L"data", ec), end; !ec && chunk != end; chunk.increment(ec)) {
        std::error_code ec2;
        for (fs::directory_iterator f(chunk->path(), ec2), e2; !ec2 && f != e2; f.increment(ec2)) {
            const std::wstring n = f->path().filename().wstring();
            if (n.size() > 5 && _wcsnicmp(n.c_str(), L"PATCH", 5) == 0) {
                return true;
            }
        }
    }
    return false;
}

int CountDlcs(const fs::path& dir) {
    return static_cast<int>(game_region::AddcontPacks(dir).size());
}

fs::path FindDlc(const fs::path& game) {
    if (game.empty()) {
        return {};
    }
    const std::string tid = game_region::TitleId(game);
    const std::wstring wtid(tid.begin(), tid.end());
    const std::wstring name = game.filename().wstring();
    std::vector<fs::path> candidates = {
        game / L"dlcs",
        game / L"Dlcs",
        game.parent_path() / L"dlcs" / name,
        game.parent_path() / L"Dlcs" / name,
        game.parent_path() / L"addcont" / name,
        game / L"addcont" / name,
    };
    if (!wtid.empty()) {
        candidates.push_back(game.parent_path() / L"addcont" / wtid);
        candidates.push_back(game / L"addcont" / wtid);
        candidates.push_back(game.parent_path() / L"Dlcs" / wtid);
        candidates.push_back(game.parent_path() / L"dlcs" / wtid);
    } else {
        candidates.push_back(game.parent_path() / L"Dlcs" / L"CUSA01176");
        candidates.push_back(game.parent_path() / L"Dlcs" / L"CUSA00935");
        candidates.push_back(game.parent_path() / L"dlcs" / L"CUSA01176");
        candidates.push_back(game.parent_path() / L"dlcs" / L"CUSA00935");
    }
    for (const fs::path& dir : candidates) {
        if (CountDlcs(dir) > 0) {
            return dir;
        }
    }
    wchar_t appdata[MAX_PATH];
    if (GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH)) {
        if (const fs::path matched = game_region::Addcont(game, appdata); !matched.empty() && CountDlcs(matched) > 0) {
            return matched;
        }
        const fs::path shadps4 = fs::path(appdata) / L"shadPS4" / L"addcont";
        if (CountDlcs(shadps4 / name) > 0) return shadps4 / name;
        if (wtid.empty()) {
            if (CountDlcs(shadps4 / L"CUSA01176") > 0) return shadps4 / L"CUSA01176";
            if (CountDlcs(shadps4 / L"CUSA00935") > 0) return shadps4 / L"CUSA00935";
        }
    }
    return {};
}

std::wstring BrowseFolder(const wchar_t* title, const std::wstring& start) {
    std::wstring result;
    IFileOpenDialog* dialog = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        DWORD options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        dialog->SetTitle(title);
        IShellItem* folder = nullptr;
        if (!start.empty() && SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
            dialog->SetFolder(folder);
            folder->Release();
        }
        if (SUCCEEDED(dialog->Show(g_main))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dialog->GetResult(&item))) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                    result = path;
                    CoTaskMemFree(path);
                }
                item->Release();
            }
        }
        dialog->Release();
    }
    return result;
}


bool GameFolderOk() {
    std::error_code ec;
    const fs::path game = g_game_dir;
    return !game.empty() && fs::is_regular_file(game / L"eboot.bin", ec) && fs::is_regular_file(game / L"sce_sys" / L"param.sfo", ec);
}

void UpdateStatus() {
    const fs::path game = g_game_dir, dlc = g_dlc_dir;
    std::error_code ec;
    const bool game_ok = GameFolderOk();
    g_status.game = game.empty() ? ui::T(L"Escolha a pasta do jogo", L"Choose the game folder") : game_ok ? ui::T(L"Jogo encontrado", L"Game found") : ui::T(L"Pasta sem eboot.bin", L"Folder without eboot.bin");
    g_status.game_c = game.empty() ? ui::kAmber : game_ok ? ui::kGreen : ui::kRed;
    const fs::path patch = g_patch_dir;
    const bool patch_ok = !patch.empty() && (fs::is_regular_file(patch / L"eboot.bin", ec) || fs::is_directory(patch / L"data", ec));
    const bool merged = game_ok && HasPatchDats(game); // atualizacao ja junto do jogo (como no dump mesclado)
    g_status.patch = patch_ok ? ui::T(L"Atualização separada", L"Separate update") : !patch.empty() ? ui::T(L"Atualização: pasta inválida", L"Update: invalid folder")
                     : merged  ? ui::T(L"Atualização no jogo", L"Update included in the game")
                     : game_ok ? ui::T(L"Sem atualização (1.24 necessária)", L"No update (1.24 required)")
                               : ui::T(L"Atualização", L"Update");
    g_status.patch_c = patch_ok || merged ? ui::kGreen : !patch.empty() ? ui::kRed : game_ok ? ui::kAmber : ui::kMuted;
    const int dlcs = CountDlcs(dlc);
    g_status.dlcs = dlcs ? std::to_wstring(dlcs) + (dlcs == 1 ? L" DLC" : L" DLCs") : ui::T(L"Sem DLCs", L"No DLCs");
    g_status.dlcs_c = dlcs ? ui::kBlue : ui::kMuted;
    g_status.shaders = !Prepared() ? ui::T(L"Preparar pendente", L"Prepare pending") : AotReady() ? ui::T(L"Shaders AOT prontos", L"Prepared") : ui::T(L"Sem shaders AOT", L"Preparation needed");
    g_status.shaders_c = !Prepared() ? ui::kAmber : AotReady() ? ui::kGreen : ui::kAmber;
    // dica do proximo passo (so troca a dica anterior; o texto de uma tarefa fica ate a proxima)
    const std::wstring hints[] = {ui::T(L"Escolha a pasta do jogo em Configurações > Arquivos.", L"Choose the game folder in Settings > Files."),
                                  ui::T(L"Preparar: gera os arquivos e traduz os shaders a partir do seu jogo (só na primeira vez).",
                                        L"Prepare: it builds the files and translates the shaders from your game (first time only)."),
                                  ui::T(L"Tudo pronto. Bom jogo!", L"All set. Have fun!")};
    if (!g_busy && (g_step.empty() || std::find(std::begin(hints), std::end(hints), g_step) != std::end(hints))) {
        g_step = hints[!game_ok ? 0 : !Prepared() ? 1 : 2];
    }
    Redraw();
}

// 4.4.15: "env=LD_MP_PLAYERMODE=1;LD_MP_MOVE=world" no launcher.ini vira variavel de ambiente do jogo.
void ApplyEnvFromIni() {
    std::wstring all = ReadIni(L"env", L"");
    if (ReadIni(L"mp_player", L"0") == L"1") all = L"LD_MP_PLAYERMODE=1;" + all; // atalho: mp_player=1
    if (!all.empty()) all += L';';
    size_t pos = 0;
    while (pos < all.size()) {
        const size_t end = all.find(L';', pos);
        const std::wstring one = all.substr(pos, end == std::wstring::npos ? std::wstring::npos : end - pos);
        pos = end == std::wstring::npos ? all.size() : end + 1;
        const size_t eq = one.find(L'=');
        if (eq == std::wstring::npos || eq == 0) continue;
        const std::wstring name = one.substr(0, eq), value = one.substr(eq + 1);
        SetEnvironmentVariableW(name.c_str(), value.empty() ? nullptr : value.c_str());
    }
}

void LoadGraphicsSettings();

void SaveSettings() {
    if (g_self_test) return;
    WriteIni(L"jogo", g_game_dir);
    WriteIni(L"atualizacao", g_patch_dir);
    WriteIni(L"dlcs", g_dlc_dir);
    WriteIni(L"fps60", g_fps_value == L"30" ? L"0" : g_fps_value == L"60" ? L"1" : L"2"); // (versoes antigas do launcher e o F2 antigo leem esta)
    WriteIni(L"fps", g_fps_value);                          // 1.9.1
    WriteIni(L"escala", g_scale_value);                     // 1.9.1
    WriteIni(L"upscaler", g_upscaler_value);                // 1.9.1
    WriteIni(L"antialiasing", g_aa_value);                  // 1.9.1
    WriteIni(L"hdr", g_opt_hdr ? L"1" : L"0");                 // HDR nativo
    WriteIni(L"hdr_brilho_maximo", std::to_wstring(g_hdr_peak));
    WriteIni(L"hdr_branco_papel", std::to_wstring(g_hdr_paper_white));
    WriteIni(L"filtro_anisotropico", g_anisotropy_value);
    WriteIni(L"profundidade_campo", g_opt_dof ? L"1" : L"0");
    WriteIni(L"avx512", g_opt_avx512 ? L"1" : L"0");
    WriteIni(L"resolucao_alvo", g_target_res_value);        // 2.0
    WriteIni(L"proporcao", g_aspect_value);                 // 1.9.1
    WriteIni(L"console", g_opt_console ? L"1" : L"0");
    WriteIni(L"telacheia", g_opt_fullscreen ? L"1" : L"0");
    WriteIni(L"resolucao", g_res_value);
    WriteIni(L"icones", g_icons_value);
    WriteIni(L"gpl", g_gpl_value); // Fase 74
    WriteIni(L"idioma", g_lang_value);
    WriteIni(L"pularcenas", g_opt_skip ? L"1" : L"0");
    WriteIni(L"contador", g_opt_overlay ? L"1" : L"0"); // Fase 65
    WriteIni(L"toypad_auto", g_opt_toypad ? L"1" : L"0");
    WriteIni(L"toypad_interface", g_toypad_catalog ? L"catalogo" : L"classico");
    WriteIni(L"multiplayer", g_opt_mp ? L"1" : L"0"); // 4.0
    WriteIni(L"mp_servidor", g_mp_server);
    WriteIni(L"mp_sala", g_mp_room);
    WriteIni(L"mp_nome", g_mp_name);
    WriteIni(L"mp_senha", g_mp_pass);
    WriteIni(L"saves", g_saves_value);
    WriteIni(L"trophy_sound", g_trophy_sound_value);
    WriteIni(L"popup_style", g_popup_style_value);
    WriteIni(L"blank_frequency", g_blank_frequency_value);
}

const Language& CurrentLanguage() {
    for (const Language& language : kLanguages) {
        if (g_lang_value == language.code) {
            return language;
        }
    }
    return kLanguages[0];
}

// ---- as escolhas das Configuracoes: < valor > ----
template <typename List, typename Get>
size_t IndexIn(const List& list, const std::wstring& value, Get get) {
    for (size_t i = 0; i < std::size(list); ++i) {
        if (value == get(list[i])) return i;
    }
    return 0;
}

template <typename List, typename Get>
std::wstring Step(const List& list, const std::wstring& value, int step, Get get) {
    const size_t n = std::size(list);
    return get(list[(IndexIn(list, value, get) + n + (step < 0 ? n - 1 : 1)) % n]);
}

bool LauncherPt(const std::wstring& lang) {
    return lang == L"pt" || (lang == L"auto" && PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_PORTUGUESE);
}

// Os textos do launcher sao portugues so com "pt" (ou automatico num Windows em portugues): se isso mudou nas
// Configuracoes, o launcher reabre ao sair delas.
void RestartForLanguage() {
    if (LauncherPt(g_lang_value) == ui::Pt() || g_busy || g_self_test) {
        return;
    }
    SetEnvironmentVariableW(L"LD_LANG", LauncherPt(g_lang_value) ? L"pt" : L"en");
    wchar_t exe[MAX_PATH * 4];
    GetModuleFileNameW(nullptr, exe, MAX_PATH * 4);
    std::wstring command = L"\"" + std::wstring(exe) + L"\"";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, g_root.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        DestroyWindow(g_main);
    }
}

void BrowseGame() {
    const std::wstring folder = CleanPath(BrowseFolder(ui::T(L"Pasta do jogo (dump CUSA01176)", L"Game folder (CUSA01176 / CUSA00935 dump)"), g_game_dir));
    if (folder.empty()) {
        return;
    }
    g_game_dir = folder;
    LoadArt(folder);
    if (g_patch_dir.empty()) { // Fase 58: acha a pasta da atualizacao sozinha
        g_patch_dir = FindPatch(folder).wstring();
    }
    if (g_dlc_dir.empty() || CountDlcs(g_dlc_dir) == 0) {
        g_dlc_dir = FindDlc(folder).wstring();
    }
    SaveSettings();
    UpdateStatus();
}

void BrowsePatch() {
    const std::wstring folder = CleanPath(BrowseFolder(ui::T(L"Pasta da atualização (CUSA01176-patch)", L"Update folder (CUSA01176-patch / CUSA00935-patch)"),
                                                       g_patch_dir.empty() ? g_game_dir : g_patch_dir));
    if (!folder.empty()) {
        g_patch_dir = folder;
        SaveSettings();
        UpdateStatus();
    }
}

void BrowseDlc() {
    const std::wstring folder = CleanPath(BrowseFolder(ui::T(L"Pasta das DLCs (uma subpasta por DLC)", L"DLC folder (one subfolder per DLC)"), g_dlc_dir));
    if (!folder.empty()) {
        g_dlc_dir = folder;
        SaveSettings();
        UpdateStatus();
    }
}

std::wstring Quote(const std::wstring& s) { return L"\"" + s + L"\""; }

// ---- preparacao: python tools\setup\preparar.py, saida lida por uma thread ----
// Roda um comando em segundo plano; a saida chega linha a linha em OnLine e o fim em WM_APP_DONE.
bool RunCommand(std::wstring command, Task task, const wchar_t* fail_pt, const wchar_t* fail_en) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE read_pipe = nullptr, write_pipe = nullptr;
    CreatePipe(&read_pipe, &write_pipe, &sa, 0);
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = write_pipe;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, g_root.c_str(),
                        &si, &pi)) {
        AppendLog(ui::T(fail_pt, fail_en));
        CloseHandle(read_pipe);
        CloseHandle(write_pipe);
        return false;
    }
    CloseHandle(write_pipe);
    g_busy = true;
    g_task = task;
    g_pct = 1;
    const fs::path prepare_log = task == Task::kPrepare ? g_root / L"build" / L"logs" / L"preparar.log" : fs::path{};
    std::thread([read_pipe, pi, prepare_log] {
        std::ofstream log;
        if (!prepare_log.empty()) {
            std::error_code ec;
            fs::create_directories(prepare_log.parent_path(), ec);
            log.open(prepare_log, std::ios::binary | std::ios::trunc);
        }
        std::string pending;
        char buffer[4096];
        DWORD got = 0;
        while (ReadFile(read_pipe, buffer, sizeof(buffer), &got, nullptr) && got) {
            if (log.is_open()) {
                log.write(buffer, got);
                log.flush();
            }
            pending.append(buffer, got);
            for (size_t nl; (nl = pending.find('\n')) != std::string::npos;) {
                std::string line = pending.substr(0, nl);
                pending.erase(0, nl + 1);
                while (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                const int n = MultiByteToWideChar(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), nullptr, 0);
                auto* text = new std::wstring(n, L'\0');
                MultiByteToWideChar(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), text->data(), n);
                PostMessageW(g_main, WM_APP_LINE, 0, reinterpret_cast<LPARAM>(text));
            }
        }
        if (!pending.empty()) {
            while (!pending.empty() && pending.back() == '\r') {
                pending.pop_back();
            }
            if (!pending.empty()) {
                const int n = MultiByteToWideChar(CP_UTF8, 0, pending.c_str(), static_cast<int>(pending.size()), nullptr, 0);
                auto* text = new std::wstring(n, L'\0');
                MultiByteToWideChar(CP_UTF8, 0, pending.c_str(), static_cast<int>(pending.size()), text->data(), n);
                PostMessageW(g_main, WM_APP_LINE, 0, reinterpret_cast<LPARAM>(text));
            }
        }
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        if (log.is_open()) {
            log << "\r\nExit code: " << code << "\r\n";
            log.close();
        }
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        CloseHandle(read_pipe);
        PostMessageW(g_main, WM_APP_DONE, code, 0);
    }).detach();
    return true;
}

// Roda um script de tools\setup no Python portatil (RunCommand)
bool RunPython(const wchar_t* script, const std::wstring& args, Task task) {
    fs::path python = g_root / L"tools" / L"python" / L"python.exe";
    std::error_code ec;
    std::wstring command = fs::is_regular_file(python, ec) ? Quote(python.wstring()) : L"python";
    command += L" -u " + Quote((g_root / L"tools" / L"setup" / script).wstring()) + args;
    return RunCommand(command, task, L"ERROR: could not start Python.", L"ERROR: could not start Python.");
}

void RunPrepare(bool pipelines_only) {
    SaveSettings();
    std::wstring args = L" --app0 " + Quote(g_game_dir);
    if (pipelines_only) {
        args += L" --so-pipelines"; // Fase 77
    }
    const std::wstring dlc = g_dlc_dir;
    if (!dlc.empty()) {
        args += L" --addcont " + Quote(dlc);
    }
    if (const std::wstring patch = g_patch_dir; !patch.empty()) {
        args += L" --patch " + Quote(patch); // Fase 58
    }
    if (RunPython(L"preparar.py", args, Task::kPrepare)) {
        g_step = pipelines_only ? ui::T(L"Criando os pipelines no cache do driver de v\u00eddeo...", L"Building the pipelines into the GPU driver cache...")
                                : ui::T(L"Preparando... (a tradu\u00e7\u00e3o dos shaders leva de 20 a 60 minutos, s\u00f3 na primeira vez)",
                                        L"Preparing... (translating the shaders takes 20 to 60 minutes, first time only)");
        UpdateStatus();
    }
}

// ---- Fase 61: atualizacao pelas releases do GitHub (tools\setup\atualizar.py) ----
bool GameRunning(bool include_emulator = false) {
    bool running = false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W entry{sizeof(entry)};
    for (BOOL ok = Process32FirstW(snap, &entry); ok && !running; ok = Process32NextW(snap, &entry)) {
        running = _wcsicmp(entry.szExeFile, L"lego_dimensions.exe") == 0 ||
                  (include_emulator && _wcsnicmp(entry.szExeFile, L"shadps4", 7) == 0);
    }
    CloseHandle(snap);
    return running;
}

bool g_manual_check = false;

void CheckUpdate(bool manual = false) {
    if (g_busy) {
        return;
    }
    g_manual_check = manual;
    if (g_dev_tree) { // Fase 66: a release do GitHub trocaria o build e as ferramentas da pasta de desenvolvimento
        if (manual) {
            MessageBoxW(g_main,
                        ui::T(L"Este launcher está na pasta de desenvolvimento: ele usa o build\\lego_dimensions.exe compilado aqui, com os seus shaders e "
                              L"pipelines. Atualize compilando (build.bat); o Atualizar do GitHub só vale na versão instalada.",
                              L"This launcher is in the development folder: it uses the build\\lego_dimensions.exe built here, with your shaders and pipelines. "
                              L"Update by building (build.bat); Check updates from GitHub only applies to the installed version."),
                        L"LEGO Dimensions PC", MB_ICONINFORMATION);
        }
        return;
    }
    g_new_version.clear();
    g_notes.clear();
    if (RunPython(L"atualizar.py", L" --check", Task::kCheck)) {
        if (manual) {
            g_step = ui::T(L"Procurando atualizações...", L"Looking for updates...");
            UpdateStatus();
        }
    }
}

void ApplyUpdate() {
    if (GameRunning()) {
        MessageBoxW(g_main, ui::T(L"Feche o jogo antes de atualizar.", L"Close the game before updating."), L"LEGO Dimensions PC", MB_ICONINFORMATION);
        return;
    }
    SaveSettings();
    if (RunPython(L"atualizar.py", L" --apply", Task::kUpdate)) {
        g_step = ui::T(L"Atualizando...", L"Updating...");
        UpdateStatus();
    }
}

void RestartLauncher() {
    wchar_t exe[MAX_PATH * 4];
    GetModuleFileNameW(nullptr, exe, MAX_PATH * 4);
    std::wstring command = Quote(exe);
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, g_root.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        DestroyWindow(g_main);
    }
}

// Updater backups are preserved. A suffix alone does not identify an updater-owned
// file: a recursive .novo/.antigo cleanup can otherwise remove modder backups.

std::wstring ReadVersion() {
    // Fase 66: na pasta de desenvolvimento a versao vem do tools\dist\VERSION
    std::ifstream in(g_dev_tree ? g_root / L"tools" / L"dist" / L"VERSION" : g_root / L"version.txt");
    std::string text;
    std::getline(in, text);
    while (!text.empty() && (text.back() == '\r' || text.back() == ' ')) {
        text.pop_back();
    }
    return (text.empty() ? L"?" : std::wstring(text.begin(), text.end())) + (g_dev_tree ? L" dev" : L"");
}

void OnLine(const std::wstring& line) {
    if (g_task == Task::kPkg) { // Fase 68: pastas extraidas vao para os campos
        if (line.rfind(L"JOGO ", 0) == 0) {
            g_game_dir = line.substr(5);
            LoadArt(line.substr(5));
            if (g_patch_dir.empty()) {
                g_patch_dir = FindPatch(line.substr(5)).wstring();
            }
            return;
        }
        if (line.rfind(L"ATUALIZACAO ", 0) == 0) {
            g_patch_dir = line.substr(12);
            return;
        }
        if (line.rfind(L"DLCS ", 0) == 0) {
            g_dlc_dir = line.substr(5);
            return;
        }
    }
    if (line.rfind(L"VERSAO_NOVA ", 0) == 0) { // Fase 61
        g_new_version = line.substr(12, line.find(L' ', 12) - 12);
        return;
    }
    if (line.rfind(L"NOTA ", 0) == 0) {
        g_notes += L"\u2022 " + line.substr(5) + L"\n";
        return;
    }
    if (line.rfind(L"SEM_ATUALIZACAO", 0) == 0) {
        return;
    }
    if (line.rfind(L"ATUALIZADO ", 0) == 0 || line.rfind(L"arquivos trocados", 0) == 0 || line.rfind(L"files replaced", 0) == 0) {
        AppendLog(line);
        return;
    }
    if (line.rfind(L"PROGRESSO ", 0) == 0) {
        g_pct = std::max(1, _wtoi(line.c_str() + 10));
        const size_t space = line.find(L' ', 10);
        g_step = space == std::wstring::npos ? L"" : line.substr(space + 1);
        if (!g_step.empty()) g_step[0] = towupper(g_step[0]);
        Redraw();
        return;
    }
    if (line.rfind(L"ERRO ", 0) == 0) {
        AppendLog(std::wstring(ui::T(L"ERRO: ", L"ERROR: ")) + line.substr(5));
        if (g_task == Task::kCheck && !g_manual_check) {
            return; // Keep background startup update-check errors quiet instead of popping up a modal dialog (issue #25).
        }
        g_step = std::wstring(ui::T(L"Erro: ", L"Error: ")) + line.substr(5);
        Redraw();
        MessageBoxW(g_main, line.substr(5).c_str(), L"LEGO Dimensions PC", MB_ICONERROR);
        return;
    }
    // Discard raw batch-by-batch progress lines so log does not flood with 176 batch entries
    if (line.find(L"lote ") != std::wstring::npos || line.find(L"batch ") != std::wstring::npos) {
        return;
    }
    AppendLog(line);
}

// ---- mods (Fase 64) ----
fs::path ModsDir() { return g_root / L"mods"; }

// Roda um script de tools\setup e espera; a saida fica em build\logs\<log> e as linhas de aviso vao para o log da janela.
int RunSetupScript(const wchar_t* script, const std::wstring& args, const wchar_t* log_name, DWORD timeout_ms) {
    std::error_code ec;
    fs::create_directories(g_root / L"build" / L"logs", ec);
    const fs::path log_path = g_root / L"build" / L"logs" / log_name;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE log = CreateFileW(log_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    fs::path python = g_root / L"tools" / L"python" / L"python.exe";
    std::wstring command = (fs::is_regular_file(python, ec) ? Quote(python.wstring()) : L"python") + L" -I " +
                           Quote((g_root / L"tools" / L"setup" / script).wstring()) + args + (ui::Pt() ? L" --lingua pt" : L" --lingua en");
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = log;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    DWORD code = 1;
    if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, g_root.c_str(), &si, &pi)) {
        WaitForSingleObject(pi.hProcess, timeout_ms);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (log != INVALID_HANDLE_VALUE) {
        CloseHandle(log);
    }
    std::ifstream in(log_path);
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("AVISO ", 0) == 0 || line.rfind("ERRO ", 0) == 0 || line.rfind("MOD ", 0) == 0 || line.rfind("INSTALADO ", 0) == 0) {
            const int n = MultiByteToWideChar(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), nullptr, 0);
            std::wstring text(n, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), text.data(), n);
            AppendLog(text);
        }
    }
    return static_cast<int>(code);
}

// Antes de abrir o jogo: tools\setup\mods.py prepara (ou confere que ja estao prontos) os mods da pasta mods\,
// da <jogo>-mods do shadPS4 e da <jogo>\Mods. Sem mod nenhum, o manifesto fica vazio e o jogo abre normal.
// 1.9.1: assets\shaders_aot\cameras.tsv = de onde vem a camera de cada vertex shader (ultrawide, TAA e FSR 2 / 3 / 4 precisam
// dela). O Preparar da 1.9.1 ja grava; quem preparou numa versao anterior ganha o arquivo aqui, uma vez (~2 min: so le os
// .ps4_shaders dos .DAT, nada e recompilado).
void PrepareCameras() {
    std::error_code ec;
    const fs::path script = g_root / L"tools" / L"nu2_shader_extractor" / L"nu2_shader_extractor.py";
    if (!Prepared() || g_game_dir.empty() || fs::is_regular_file(g_root / L"assets" / L"shaders_aot" / L"cameras.tsv", ec) ||
        !fs::is_regular_file(script, ec)) {
        return;
    }
    std::wstring args = L" cameras --app0 " + Quote(g_game_dir) + L" --addcont " + Quote(g_dlc_dir);
    if (const std::wstring patch = g_patch_dir; !patch.empty()) {
        args += L" --patch " + Quote(patch);
    }
    g_step = ui::T(L"Preparando a câmera (ultrawide / TAA / FSR), só desta vez: ~2 min...",
                   L"Preparing the camera (ultrawide / TAA / FSR), only this once: ~2 min...");
    Redraw();
    UpdateWindow(g_main);
    fs::create_directories(g_root / L"build" / L"logs", ec);
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE log = CreateFileW((g_root / L"build" / L"logs" / L"cameras.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    const fs::path python = g_root / L"tools" / L"python" / L"python.exe";
    std::wstring command = (fs::is_regular_file(python, ec) ? Quote(python.wstring()) : L"python") + L" -I " + Quote(script.wstring()) + args;
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = log;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, log != INVALID_HANDLE_VALUE, CREATE_NO_WINDOW, nullptr, g_root.c_str(), &si,
                       &pi)) {
        WaitForSingleObject(pi.hProcess, 900000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (log != INVALID_HANDLE_VALUE) {
        CloseHandle(log);
    }
    g_step.clear();
    UpdateStatus();
}

void PrepareMods() {
    std::wstring args = L" --root " + Quote(g_root.wstring()) + L" --app0 " + Quote(g_game_dir);
    if (const std::wstring patch = g_patch_dir; !patch.empty()) {
        args += L" --patch " + Quote(patch);
    }
    if (const std::wstring dlc = g_dlc_dir; !dlc.empty()) {
        args += L" --addcont " + Quote(dlc);
    }
    // Fase 67: pacotes de mod com nome proprio pelo Anomaly (connorh315) ou pelo carregador antigo do port
    args += ReadIni(L"anomaly", L"1") == L"1" ? L" --carregador anomaly" : L" --carregador port";
    g_step = ui::T(L"Preparando os mods...", L"Preparing the mods...");
    Redraw();
    UpdateWindow(g_main);
    RunSetupScript(L"mods.py", args, L"mods.log", 300000);
    g_step.clear();
    UpdateStatus();
}

std::vector<std::wstring> ListMods() {
    std::vector<std::wstring> mods;
    std::error_code ec;
    for (fs::directory_iterator it(ModsDir(), ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_directory(ec)) {
            mods.push_back(it->path().filename().wstring());
        }
    }
    std::sort(mods.begin(), mods.end(), [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
    return mods;
}

// mods\desligados.txt: um nome de pasta por linha (o mods.py deixa essas de fora)
std::vector<std::wstring> ReadDisabledMods() {
    std::vector<std::wstring> off;
    std::ifstream in(ModsDir() / L"desligados.txt",std::ios::binary);
    std::string raw;
    while (std::getline(in, raw)) {
        if(raw.rfind("\xEF\xBB\xBF",0)==0)raw.erase(0,3);
        std::wstring line=Utf8ToWide(raw);
        while (!line.empty() && (line.back() == L'\r' || line.back() == L' ')) {
            line.pop_back();
        }
        if (!line.empty()) {
            off.push_back(line);
        }
    }
    return off;
}

void WriteDisabledMods(const std::vector<std::wstring>& off) {
    std::error_code ec;
    fs::create_directories(ModsDir(), ec);
    std::ofstream out(ModsDir() / L"desligados.txt", std::ios::trunc);
    for (const std::wstring& name : off) {
        const int n = WideCharToMultiByte(CP_UTF8, 0, name.c_str(), static_cast<int>(name.size()), nullptr, 0, nullptr, nullptr);
        std::string text(n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, name.c_str(), static_cast<int>(name.size()), text.data(), n, nullptr, nullptr);
        out << text << "\n";
    }
}

std::wstring BrowseFile(const wchar_t* filter_name, const wchar_t* pattern, const wchar_t* title) {
    std::wstring result;
    IFileOpenDialog* dialog = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        const COMDLG_FILTERSPEC filter[] = {{filter_name, pattern}};
        dialog->SetFileTypes(1, filter);
        dialog->SetTitle(title);
        if (SUCCEEDED(dialog->Show(g_main))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dialog->GetResult(&item))) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                    result = path;
                    CoTaskMemFree(path);
                }
                item->Release();
            }
        }
        dialog->Release();
    }
    return result;
}

// .rar e .7z sao extraidos pelo tar.exe do Windows (libarchive) dentro do mods.py.
std::wstring BrowseModArchive() {
    return BrowseFile(L"Mod (.zip, .rar, .7z)", L"*.zip;*.rar;*.7z",
                      ui::T(L"Mod para instalar (.zip, .rar ou .7z)", L"Mod to install (.zip, .rar or .7z)"));
}

enum class DubState { kOff, kOn, kPending };

DubState ReadDubMarker(const fs::path& marker) {
    std::error_code ec;
    if (!fs::exists(marker, ec)) return ec ? DubState::kPending : DubState::kOff;
    std::ifstream in(marker, std::ios::binary);
    char status[9]{};
    in.getline(status, sizeof(status));
    if (std::strcmp(status, "active") == 0) return DubState::kOn;
    if (std::strcmp(status, "inactive") == 0) return DubState::kOff;
    return DubState::kPending;
}

DubState ReadDubState() {
    if (!g_game_dir.empty()) {
        const auto state = ReadDubMarker(fs::path(g_game_dir) / L"backup" / L"dublagem_ptbr" / L"dublagem_ptbr.state");
        if (state != DubState::kOff) return state;
    }
    return ReadDubMarker(g_root / L"assets" / L"dublagem_ptbr.state");
}

fs::path KnownFolder(REFKNOWNFOLDERID id);

void ToggleDub() {
    if (g_busy) return;
    if (GameRunning(true)) {
        MessageBoxW(g_main, ui::T(L"Feche o LEGO Dimensions PC e o shadPS4 antes de alterar a dublagem.",
                                 L"Close LEGO Dimensions PC and shadPS4 before changing the dub."),
                    L"LEGO Dimensions PC", MB_ICONINFORMATION);
        return;
    }
    const bool enable = ReadDubState() == DubState::kOff;
    std::wstring args = enable ? L" --enable" : L" --disable";
    if (enable) {
        if (g_game_dir.empty()) {
            MessageBoxW(g_main, ui::T(L"Escolha a pasta do jogo na aba Arquivos.", L"Choose the game folder on the Files tab."),
                        L"LEGO Dimensions PC", MB_ICONINFORMATION);
            return;
        }
        const fs::path local = KnownFolder(FOLDERID_LocalAppData);
        const fs::path cached = local / L"Dublagem PT-BR LEGO Dimensions" / L"launcher" / L"Dublagem PT-BR LEGO Dimensions.exe";
        std::error_code ec;
        if (local.empty() || !fs::is_regular_file(cached, ec)) {
            const std::wstring installer = BrowseFile(L"Dublagem PT-BR LEGO Dimensions (.exe)", L"*.exe",
                                                       ui::T(L"Selecione o instalador original da dublagem v4",
                                                             L"Select the original v4 Brazilian Portuguese dub installer"));
            if (installer.empty()) return;
            args += L" --installer " + Quote(installer);
        }
    }
    if (!g_game_dir.empty()) args += L" --app0 " + Quote(g_game_dir);
    if (!g_patch_dir.empty()) args += L" --patch " + Quote(g_patch_dir);
    if (!g_dlc_dir.empty()) args += L" --addcont " + Quote(g_dlc_dir);
    if (RunPython(L"dublagem.py", args, Task::kDub)) {
        g_step = ui::T(L"Alterando a dublagem...", L"Changing the Brazilian Portuguese dub...");
        UpdateStatus();
    }
}

// ---- Fase 68: extrair PKGs do PS4 (build\pkg_extractor.exe, a extracao do shadPS4 0.7.0) ----
std::vector<std::wstring> BrowsePkgs() {
    std::vector<std::wstring> result;
    IFileOpenDialog* dialog = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        DWORD options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM);
        const COMDLG_FILTERSPEC filter[] = {{L"PKG (PS4)", L"*.pkg"}};
        dialog->SetFileTypes(1, filter);
        dialog->SetTitle(ui::T(L"PKGs para extrair (jogo, atualização, DLCs; pode escolher vários)",
                               L"PKGs to extract (game, update, DLCs; you can pick several)"));
        if (SUCCEEDED(dialog->Show(g_main))) {
            IShellItemArray* items = nullptr;
            if (SUCCEEDED(dialog->GetResults(&items))) {
                DWORD count = 0;
                items->GetCount(&count);
                for (DWORD i = 0; i < count; i++) {
                    IShellItem* item = nullptr;
                    if (SUCCEEDED(items->GetItemAt(i, &item))) {
                        PWSTR path = nullptr;
                        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                            result.push_back(path);
                            CoTaskMemFree(path);
                        }
                        item->Release();
                    }
                }
                items->Release();
            }
        }
        dialog->Release();
    }
    return result;
}

void ExtractPkgs() {
    if (g_busy) {
        return;
    }
    std::error_code ec;
    const fs::path exe = g_root / L"build" / L"pkg_extractor.exe";
    if (!fs::is_regular_file(exe, ec)) {
        MessageBoxW(g_main, ui::T(L"Não achei o build\\pkg_extractor.exe na pasta do port.", L"build\\pkg_extractor.exe was not found in the port folder."),
                    L"LEGO Dimensions PC", MB_ICONERROR);
        return;
    }
    const std::vector<std::wstring> pkgs = BrowsePkgs();
    if (pkgs.empty()) {
        return;
    }
    // onde extrair: perto do jogo que ja esta no campo, senao na pasta dos PKGs
    const std::wstring game = g_game_dir;
    const std::wstring start = !game.empty() ? fs::path(game).parent_path().wstring() : fs::path(pkgs[0]).parent_path().wstring();
    const std::wstring destination = BrowseFolder(ui::T(L"Pasta onde extrair (o jogo fica em <pasta>\\CUSA01176)", L"Folder to extract into (uses the package title ID)"), start);
    if (destination.empty()) {
        return;
    }
    std::wstring args = L" --destino " + Quote(destination);
    // DLCs: na pasta de DLCs ja escolhida quando ela e a pasta do jogo dentro do addcont (CUSA01176), senao <pasta>\addcont\CUSA01176
    const std::wstring dlc = g_dlc_dir;
    const bool dlc_here = !dlc.empty() && _wcsnicmp(fs::path(dlc).filename().c_str(), L"CUSA", 4) == 0;
    if (dlc_here) {
        args += L" --dlcs " + Quote(dlc);
    }
    const fs::path dest(destination);
    const std::wstring text =
        std::to_wstring(pkgs.size()) + ui::T(L" PKG(s) serão extraídos:\n\n", L" PKG(s) will be extracted:\n\n") + ui::T(L"Jogo: ", L"Game: ") +
        (dest / L"<TITLE_ID>").wstring() + L"\n" + ui::T(L"Atualização: ", L"Update: ") + (dest / L"<TITLE_ID>-patch").wstring() + L"\nDLCs: " +
        (dlc_here ? dlc : (dest / L"addcont" / L"<TITLE_ID>").wstring()) + L"\n\n" +
        ui::T(L"Arquivos com o mesmo nome são substituídos. Os PKGs não são apagados. Continuar?",
              L"Files with the same name are replaced. The PKGs are not deleted. Continue?");
    if (MessageBoxW(g_main, text.c_str(), L"LEGO Dimensions PC", MB_YESNO | MB_ICONQUESTION) != IDYES) {
        return;
    }
    for (const std::wstring& pkg : pkgs) {
        args += L" " + Quote(pkg);
    }
    args += ui::Pt() ? L" --lingua pt" : L" --lingua en";
    if (RunCommand(Quote(exe.wstring()) + args, Task::kPkg, L"ERROR: could not start build\\pkg_extractor.exe.",
                   L"ERROR: could not start build\\pkg_extractor.exe.")) {
        g_step = ui::T(L"Extraindo os PKGs...", L"Extracting the PKGs...");
        UpdateStatus();
    }
}

std::wstring ModField(const fs::path& folder,const wchar_t* key,const std::wstring& fallback=L"") {
    wchar_t value[2048]{};
    GetPrivateProfileStringW(L"mod",key,fallback.c_str(),value,2048,(folder/L"mod.ini").c_str());
    return value;
}

void ModDetails(const fs::path& folder,bool enabled,bool external=false) {
    uint64_t bytes=0;size_t count=0,archives=0,definitions=0,animations=0,textures=0;bool incomplete=false;
    std::error_code ec;
    for(fs::recursive_directory_iterator it(folder,fs::directory_options::skip_permission_denied,ec),end;!ec&&it!=end;it.increment(ec)) {
        const DWORD attributes=GetFileAttributesW(it->path().c_str());
        if(attributes!=INVALID_FILE_ATTRIBUTES&&(attributes&FILE_ATTRIBUTE_REPARSE_POINT)) {it.disable_recursion_pending();incomplete=true;continue;}
        if(!it->is_regular_file(ec))continue;
        if(++count>50000){incomplete=true;break;}
        bytes+=it->file_size(ec);
        auto ext=it->path().extension().wstring();std::transform(ext.begin(),ext.end(),ext.begin(),towlower);
        archives+=ext==L".dat";definitions+=ext==L".cd";animations+=ext==L".an4";textures+=ext==L".tex"||ext==L".dds";
    }
    wchar_t size[64]{};swprintf_s(size,L"%.1f MiB",double(bytes)/(1024*1024));
    std::wstring text=ModField(folder,L"name",folder.filename().wstring());
    if(auto version=ModField(folder,L"version");!version.empty())text+=L"  v"+version;
    text+=L"\n\nStatus: "+std::wstring(enabled?L"Enabled for the next launch":L"Disabled");
    if(auto description=ModField(folder,L"description");!description.empty())text+=L"\n\n"+description;
    if(auto character=ModField(folder,L"character_id");!character.empty())text+=L"\nToypad character ID: "+character;
    text+=L"\n\nFiles: "+std::to_wstring(count)+L"  |  Size: "+size+L"\nDAT packs: "+std::to_wstring(archives)+L"  |  Definitions: "+std::to_wstring(definitions)+L"\nAnimations: "+std::to_wstring(animations)+L"  |  Textures: "+std::to_wstring(textures);
    text+=L"\n\nFolder:\n"+folder.wstring();
    if(external)text+=L"\n\nExternal game-folder mods are managed from their own folder.";
    if(ec||incomplete)text+=L"\n\nFile scan incomplete; linked files were not followed.";
    MessageBoxW(g_main,text.c_str(),L"Installed mod details",MB_OK|MB_ICONINFORMATION);
}

// Each installed mod exposes its state, metadata, files and actual source folder.
void ModsMenu(POINT at) {
    const std::vector<std::wstring> mods = ListMods();
    std::vector<std::wstring> off = ReadDisabledMods();
    const auto is_off = [&](const std::wstring& name) {
        return std::any_of(off.begin(), off.end(), [&](const std::wstring& o) { return _wcsicmp(o.c_str(), name.c_str()) == 0; });
    };
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu,MF_STRING|MF_GRAYED,0,(L"Installed mods: "+std::to_wstring(mods.size())).c_str());
    if (mods.empty()) {
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, ui::T(L"Nenhum mod instalado", L"No mods installed"));
    }
    for (size_t i = 0; i < mods.size(); ++i) {
        if(i>=512)break;
        HMENU sub=CreatePopupMenu();
        AppendMenuW(sub,MF_STRING,100+i,is_off(mods[i])?L"Enable for next launch":L"Disable for next launch");
        AppendMenuW(sub,MF_STRING,10000+i,L"Details and file counts...");
        AppendMenuW(sub,MF_STRING,20000+i,L"Open this mod folder");
        const fs::path folder=ModsDir()/mods[i];
        std::wstring label=ModField(folder,L"name",mods[i]);
        if(auto version=ModField(folder,L"version");!version.empty())label+=L"  v"+version;
        label+=is_off(mods[i])?L"  [Disabled]":L"  [Enabled]";
        // Ampersands in names must stay literal in a Windows menu.
        for(size_t p=0;(p=label.find(L'&',p))!=std::wstring::npos;p+=2)label.insert(p,1,L'&');
        AppendMenuW(menu,MF_POPUP|(is_off(mods[i])?0:MF_CHECKED),reinterpret_cast<UINT_PTR>(sub),label.c_str());
    }
    std::error_code ec;
    const fs::path game = g_game_dir;
    fs::path shad = game;
    shad += L"-mods";
    if (!game.empty() && (fs::is_directory(game / L"Mods", ec) || fs::is_directory(shad, ec))) {
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, ui::T(L"(também os da pasta do jogo: Mods / -mods)", L"(also the ones in the game folder: Mods / -mods)"));
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    // Fase 67: o carregador de mods Anomaly, de connorh315 (github.com/connorh315/anomaly), refeito dentro do port
    const bool anomaly = ReadIni(L"anomaly", L"1") == L"1";
    AppendMenuW(menu, MF_STRING | (anomaly ? MF_CHECKED : 0), 3,
                ui::T(L"Anomaly mod loader (por connorh315)", L"Anomaly mod loader (by connorh315)"));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 1, ui::T(L"Instalar mod (.zip, .rar, .7z)...", L"Install a character or mod..."));
    AppendMenuW(menu, MF_STRING, 2, ui::T(L"Abrir a pasta de mods", L"Open the mods folder"));
    AppendMenuW(menu,MF_STRING,4,L"View mod loading log");
    const int picked = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_NONOTIFY, at.x, at.y, 0, g_main, nullptr);
    DestroyMenu(menu);
    if(picked>=10000&&picked<10000+static_cast<int>(std::min<size_t>(mods.size(),512))) {
        const auto& name=mods[picked-10000];ModDetails(ModsDir()/name,!is_off(name));
    }else if(picked>=20000&&picked<20000+static_cast<int>(std::min<size_t>(mods.size(),512))) {
        ShellExecuteW(g_main,L"open",(ModsDir()/mods[picked-20000]).c_str(),nullptr,nullptr,SW_SHOWNORMAL);
    }else if (picked >= 100 && picked < 100 + static_cast<int>(mods.size())) {
        const std::wstring& name = mods[picked - 100];
        if (is_off(name)) {
            std::erase_if(off, [&](const std::wstring& o) { return _wcsicmp(o.c_str(), name.c_str()) == 0; });
            AppendLog(ui::T(L"Mod ligado: ", L"Mod on: ") + name);
        } else {
            off.push_back(name);
            AppendLog(ui::T(L"Mod desligado: ", L"Mod off: ") + name);
        }
        WriteDisabledMods(off);
    } else if (picked == 1) {
        if (const std::wstring archive = BrowseModArchive(); !archive.empty()) {
            RunSetupScript(L"mods.py", L" --instalar " + Quote(archive) + L" --mods " + Quote(ModsDir().wstring()), L"mods_instalar.log", 300000);
        }
    } else if (picked == 2) {
        fs::create_directories(ModsDir(), ec);
        ShellExecuteW(g_main, L"open", ModsDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (picked == 3) {
        WriteIni(L"anomaly", anomaly ? L"0" : L"1");
        AppendLog(anomaly ? ui::T(L"Anomaly desligado: os pacotes de mod usam o carregador do port",
                                  L"Anomaly off: mod packs use the port's own loader")
                          : ui::T(L"Anomaly ligado (connorh315): os pacotes de mod entram na frente dos do jogo",
                                  L"Anomaly on (connorh315): mod packs load ahead of the game's"));
    }else if(picked==4){
        const fs::path log=g_root/L"build"/L"logs"/L"mods.log";
        if(fs::is_regular_file(log,ec))ShellExecuteW(g_main,L"open",log.c_str(),nullptr,nullptr,SW_SHOWNORMAL);
        else MessageBoxW(g_main,L"No mod loading log yet. The launcher creates it when preparing mods for a game launch.",L"Mods",MB_OK|MB_ICONINFORMATION);
    }
}

// ---- apelidos dos jogadores (Fase 65) ----
// jogadores.txt na pasta do port: um apelido por linha (jogador 1 a 4), em UTF-8; linha vazia = PlayerN.
constexpr int kPlayers = 4;
constexpr UINT kNamesLimit = 16; // o PS4 aceita nomes de ate 16 caracteres

std::wstring Utf8ToWide(const std::string& text) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), n);
    return out;
}

std::string WideToUtf8(const std::wstring& text) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::vector<std::wstring> ReadPlayerNames() {
    std::vector<std::wstring> names(kPlayers);
    std::ifstream in(g_root / L"jogadores.txt", std::ios::binary);
    // Todo o arquivo normal cabe em poucas centenas de bytes. Arquivos indevidos nao
    // podem alocar uma linha arbitrariamente grande ao entrar nas Configuracoes.
    char bytes[4096];
    in.read(bytes, sizeof(bytes));
    std::string_view lines(bytes, static_cast<size_t>(in.gcount()));
    std::string line;
    for (int i = 0; i < kPlayers && !lines.empty(); ++i) {
        const size_t end = lines.find('\n');
        line = lines.substr(0, end);
        lines.remove_prefix(end == std::string_view::npos ? lines.size() : end + 1);
        if (i == 0 && line.rfind("\xEF\xBB\xBF", 0) == 0) {
            line.erase(0, 3); // BOM do Bloco de Notas
        }
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
            line.pop_back();
        }
        std::erase(line, '"');
        names[i] = Utf8ToWide(line).substr(0, kNamesLimit);
    }
    return names;
}

void WritePlayerNames(const std::vector<std::wstring>& names) {
    std::ofstream out(g_root / L"jogadores.txt", std::ios::binary | std::ios::trunc);
    for (const std::wstring& name : names) {
        out << WideToUtf8(name) << "\r\n";
    }
}

HWND g_names_window = nullptr;
HWND g_name_edits[kPlayers] = {};
HWND g_names_focus = nullptr;
constexpr int kNamesW = 440, kNamesH = 430;
enum NamesId { kNamesSave = 1, kNamesCancel = 2, kNamesEdit = 300 };

LRESULT CALLBACK NamesProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC target = BeginPaint(hwnd, &ps);
        RECT client;
        GetClientRect(hwnd, &client);
        {
            ui::Buffered buffer(target, client);
            HBRUSH bg = CreateSolidBrush(ui::kBg);
            FillRect(buffer.dc, &client, bg);
            DeleteObject(bg);
            Gdiplus::Graphics g(buffer.dc);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            for (HWND edit : g_name_edits) {
                ui::FieldBox(g, hwnd, edit, g_names_focus == edit);
            }
            g.Flush();
            RECT title{S(28), S(18), S(kNamesW - 28), S(46)};
            ui::Text(buffer.dc, ui::T(L"Apelidos dos jogadores", L"Player nicknames"), title, g_button, ui::kText);
            RECT hint{S(28), S(48), S(kNamesW - 28), S(92)};
            ui::Text(buffer.dc, ui::T(L"O nome que o jogo mostra no lugar de Player1, Player2... (até 16 letras; vazio = padrão)",
                                      L"The name the game shows instead of Player1, Player2... (up to 16 letters; empty = default)"),
                     hint, g_small, ui::kMuted, DT_LEFT | DT_TOP | DT_WORDBREAK);
            for (int i = 0; i < kPlayers; ++i) {
                RECT label{S(28), S(104.0f + i * 64), S(kNamesW - 28), S(122.0f + i * 64)};
                ui::Text(buffer.dc, std::wstring(ui::T(L"JOGADOR ", L"PLAYER ")) + std::to_wstring(i + 1), label, g_label, ui::kMuted);
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_DRAWITEM:
        ui::DrawButton(reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
        return TRUE;
    case WM_CTLCOLOREDIT: {
        HDC dc = reinterpret_cast<HDC>(wp);
        SetBkColor(dc, ui::kField);
        SetTextColor(dc, ui::kText);
        return reinterpret_cast<LRESULT>(g_field_brush);
    }
    case WM_COMMAND:
        if (LOWORD(wp) >= kNamesEdit && LOWORD(wp) < kNamesEdit + kPlayers && (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS)) {
            g_names_focus = HIWORD(wp) == EN_SETFOCUS ? reinterpret_cast<HWND>(lp) : nullptr;
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (LOWORD(wp) == kNamesSave) {
            std::vector<std::wstring> names;
            for (HWND edit : g_name_edits) {
                std::wstring name = GetText(edit);
                std::erase(name, L'"');
                names.push_back(name);
            }
            WritePlayerNames(names);
            std::wstring summary;
            for (int i = 0; i < kPlayers; ++i) {
                summary += (i ? L", " : L"") + (names[i].empty() ? L"Player" + std::to_wstring(i + 1) : names[i]);
            }
            AppendLog(ui::T(L"Apelidos: ", L"Nicknames: ") + summary);
            DestroyWindow(hwnd);
        } else if (LOWORD(wp) == kNamesCancel) {
            DestroyWindow(hwnd);
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        EnableWindow(g_main, TRUE);
        SetForegroundWindow(g_main);
        g_names_window = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---- 4.0: janela da sala do multiplayer ----
// O nome vai pela linha de comando: so letras sem acento, numeros, espaco, - e _.
std::wstring MpName() {
    std::wstring name = g_mp_name.empty() ? ReadPlayerNames()[0] : g_mp_name;
    std::wstring out;
    for (wchar_t c : name) {
        static const std::wstring from = L"áàâãäéèêëíìîïóòôõöúùûüçñÁÀÂÃÄÉÈÊËÍÌÎÏÓÒÔÕÖÚÙÛÜÇÑ";
        static const std::wstring to = L"aaaaaeeeeiiiiooooouuuucnAAAAAEEEEIIIIOOOOOUUUUCN";
        if (const size_t k = from.find(c); k != std::wstring::npos) c = to[k];
        if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') || c == L' ' || c == L'-' || c == L'_') out += c;
    }
    if (out.size() > 16) out.resize(16);
    return out.empty() ? std::wstring(L"Jogador") : out;
}

// 4.4.26: codigo da sala (8 de 32 simbolos = ~1 trilhao de combinacoes). Usado pelo dialogo de configuracao e pelo
// "Jogar multiplayer".
std::wstring NewRoomCode() {
    static const wchar_t kChars[] = L"ABCDEFGHJKLMNPQRSTUVWXYZ23456789"; // sem 0/O e 1/I (faceis de confundir)
    unsigned char random[8] = {};
    if (BCryptGenRandom(nullptr, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) { // nao deve falhar
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        unsigned long long x = static_cast<unsigned long long>(t.QuadPart) ^ (GetTickCount64() << 21) ^ GetCurrentProcessId();
        for (unsigned char& r : random) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            r = static_cast<unsigned char>(x);
        }
    }
    std::wstring code;
    for (unsigned char r : random) code += kChars[r % 32];
    return code;
}

std::wstring CleanRoom(std::wstring room) {
    std::wstring out;
    for (wchar_t c : room) {
        if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - 32);
        if ((c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9')) out += c;
    }
    if (out.size() > 12) out.resize(12);
    return out;
}

HWND g_mp_window = nullptr;
HWND g_mp_edits[4] = {}; // servidor, sala, nome, senha
HWND g_mp_focus = nullptr;
constexpr int kMpW = 460, kMpH = 520;
enum MpId { kMpSave = 1, kMpCancel = 2, kMpNewRoom = 3, kMpEdit = 400 };

LRESULT CALLBACK MpProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC target = BeginPaint(hwnd, &ps);
        RECT client;
        GetClientRect(hwnd, &client);
        {
            ui::Buffered buffer(target, client);
            HBRUSH bg = CreateSolidBrush(ui::kBg);
            FillRect(buffer.dc, &client, bg);
            DeleteObject(bg);
            Gdiplus::Graphics g(buffer.dc);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            for (HWND edit : g_mp_edits) {
                ui::FieldBox(g, hwnd, edit, g_mp_focus == edit);
            }
            g.Flush();
            RECT title{S(28), S(18), S(kMpW - 28), S(46)};
            ui::Text(buffer.dc, ui::T(L"Sala do multiplayer", L"Multiplayer room"), title, g_button, ui::kText);
            RECT hint{S(28), S(48), S(kMpW - 28), S(92)};
            ui::Text(buffer.dc, ui::T(L"Quem usar o mesmo código e o mesmo servidor joga junto (até 16). Cada um joga no seu jogo; os outros aparecem como personagens.",
                                      L"Everyone with the same code and server plays together (up to 16). Each one plays their own game; the others show up as characters."),
                     hint, g_small, ui::kMuted, DT_LEFT | DT_TOP | DT_WORDBREAK);
            const wchar_t* labels[4] = {ui::T(L"SERVIDOR", L"SERVER"), ui::T(L"CÓDIGO DA SALA", L"ROOM CODE"), ui::T(L"SEU NOME", L"YOUR NAME"),
                                        ui::T(L"SENHA DA SALA (OPCIONAL)", L"ROOM PASSWORD (OPTIONAL)")};
            for (int i = 0; i < 4; ++i) {
                RECT label{S(28), S(104.0f + i * 70), S(kMpW - 28), S(122.0f + i * 70)};
                ui::Text(buffer.dc, labels[i], label, g_label, ui::kMuted);
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_DRAWITEM:
        ui::DrawButton(reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
        return TRUE;
    case WM_CTLCOLOREDIT: {
        HDC dc = reinterpret_cast<HDC>(wp);
        SetBkColor(dc, ui::kField);
        SetTextColor(dc, ui::kText);
        return reinterpret_cast<LRESULT>(g_field_brush);
    }
    case WM_COMMAND:
        if (LOWORD(wp) >= kMpEdit && LOWORD(wp) < kMpEdit + 4 && (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS)) {
            g_mp_focus = HIWORD(wp) == EN_SETFOCUS ? reinterpret_cast<HWND>(lp) : nullptr;
            InvalidateRect(hwnd, nullptr, FALSE);
        } else if (LOWORD(wp) == kMpNewRoom) {
            SetWindowTextW(g_mp_edits[1], NewRoomCode().c_str());
        } else if (LOWORD(wp) == kMpSave) {
            std::wstring server = GetText(g_mp_edits[0]);
            std::erase(server, L'"');
            std::erase(server, L' ');
            g_mp_server = server.empty() ? kDefaultMpServer : server; // vazio = o servidor publico
            g_mp_room = CleanRoom(GetText(g_mp_edits[1]));
            std::wstring name = GetText(g_mp_edits[2]);
            std::erase(name, L'"');
            g_mp_name = name;
            std::wstring pass = GetText(g_mp_edits[3]);
            std::erase(pass, L'"');
            std::erase(pass, L'|');
            g_mp_pass = pass;
            SaveSettings();
            WakeMpServer();
            if (!g_mp_room.empty() && g_mp_room.size() < 6 && g_mp_pass.empty()) {
                AppendLog(ui::T(L"Multiplayer: código curto e sem senha - qualquer um pode adivinhar. Use \"Nova sala\" ou ponha uma senha.",
                                L"Multiplayer: short code and no password - anyone can guess it. Use \"New room\" or set a password."));
            }
            AppendLog(ui::T(L"Multiplayer: sala ", L"Multiplayer: room ") + (g_mp_room.empty() ? std::wstring(L"-") : g_mp_room) +
                      ui::T(L", nome ", L", name ") + MpName());
            DestroyWindow(hwnd);
        } else if (LOWORD(wp) == kMpCancel) {
            DestroyWindow(hwnd);
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        EnableWindow(g_main, TRUE);
        SetForegroundWindow(g_main);
        g_mp_window = nullptr;
        Redraw();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void OpenMpDialog() {
    if (g_mp_window) {
        SetForegroundWindow(g_mp_window);
        return;
    }
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = MpProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = g_bg_brush;
        wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
        wc.lpszClassName = L"LegoDimensionsPcMultiplayer";
        RegisterClassExW(&wc);
        registered = true;
    }
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    RECT size{0, 0, S(kMpW), S(kMpH)};
    AdjustWindowRect(&size, style, FALSE);
    RECT owner;
    GetWindowRect(g_main, &owner);
    const int w = size.right - size.left, h = size.bottom - size.top;
    g_mp_window = CreateWindowExW(WS_EX_DLGMODALFRAME, L"LegoDimensionsPcMultiplayer", ui::T(L"Multiplayer", L"Multiplayer"), style,
                                  owner.left + ((owner.right - owner.left) - w) / 2, owner.top + ((owner.bottom - owner.top) - h) / 2, w, h, g_main,
                                  nullptr, GetModuleHandleW(nullptr), nullptr);
    ui::DarkTitle(g_mp_window);
    const std::wstring values[4] = {g_mp_server, g_mp_room, g_mp_name, g_mp_pass};
    const wchar_t* cues[4] = {L"wss://seu-servidor.onrender.com", ui::T(L"ex.: K7MQ2XPA", L"e.g. K7MQ2XPA"), ui::T(L"o apelido do Jogador 1", L"Player 1 nickname"),
                              ui::T(L"vazia = sem senha (vale para quem cria a sala)", L"empty = no password (set by whoever creates the room)")};
    for (int i = 0; i < 4; ++i) {
        const int width = i == 1 ? kMpW - 76 - 150 : kMpW - 76;
        g_mp_edits[i] = ui::Edit(g_mp_window, S(38), S(132.0f + i * 70), S(width), S(24), kMpEdit + i, g_font);
        SendMessageW(g_mp_edits[i], EM_LIMITTEXT, i == 0 ? 200 : (i == 1 ? 12 : (i == 3 ? 32 : 16)), 0);
        if (i == 3) SendMessageW(g_mp_edits[i], EM_SETPASSWORDCHAR, L'\x25CF', 0); // bolinhas
        SetWindowTextW(g_mp_edits[i], values[i].c_str());
        SendMessageW(g_mp_edits[i], EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(cues[i]));
    }
    ui::Button(g_mp_window, ui::T(L"Nova sala", L"New room"), ui::Style::kSecondary, S(kMpW - 168), S(124.0f + 70), S(140), S(40), kMpNewRoom, g_button);
    ui::Button(g_mp_window, ui::T(L"Cancelar", L"Cancel"), ui::Style::kSecondary, S(kMpW - 316), S(kMpH - 62), S(130), S(44), kMpCancel, g_button);
    ui::Button(g_mp_window, ui::T(L"Salvar", L"Save"), ui::Style::kPrimary, S(kMpW - 176), S(kMpH - 62), S(148), S(44), kMpSave, g_button);
    EnableWindow(g_main, FALSE);
    ShowWindow(g_mp_window, SW_SHOW);
    SetFocus(g_mp_edits[g_mp_server.empty() ? 0 : 1]);
}

// Janelinha com os 4 apelidos; o launcher fica travado enquanto ela esta aberta.
void OpenNamesDialog() {
    if (g_names_window) {
        SetForegroundWindow(g_names_window);
        return;
    }
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = NamesProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = g_bg_brush;
        wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
        wc.lpszClassName = L"LegoDimensionsPcNames";
        RegisterClassExW(&wc);
        registered = true;
    }
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    RECT size{0, 0, S(kNamesW), S(kNamesH)};
    AdjustWindowRect(&size, style, FALSE);
    RECT owner;
    GetWindowRect(g_main, &owner);
    const int w = size.right - size.left, h = size.bottom - size.top;
    g_names_window = CreateWindowExW(WS_EX_DLGMODALFRAME, L"LegoDimensionsPcNames", ui::T(L"Apelidos", L"Nicknames"), style,
                                     owner.left + ((owner.right - owner.left) - w) / 2, owner.top + ((owner.bottom - owner.top) - h) / 2, w, h, g_main,
                                     nullptr, GetModuleHandleW(nullptr), nullptr);
    ui::DarkTitle(g_names_window);
    const std::vector<std::wstring> names = ReadPlayerNames();
    for (int i = 0; i < kPlayers; ++i) {
        g_name_edits[i] = ui::Edit(g_names_window, S(38), S(132.0f + i * 64), S(kNamesW - 76), S(24), kNamesEdit + i, g_font);
        SendMessageW(g_name_edits[i], EM_LIMITTEXT, kNamesLimit, 0);
        SetWindowTextW(g_name_edits[i], names[i].c_str());
        SendMessageW(g_name_edits[i], EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>((L"Player" + std::to_wstring(i + 1)).c_str()));
    }
    ui::Button(g_names_window, ui::T(L"Cancelar", L"Cancel"), ui::Style::kSecondary, S(kNamesW - 316), S(kNamesH - 62), S(130), S(44), kNamesCancel, g_button);
    ui::Button(g_names_window, ui::T(L"Salvar", L"Save"), ui::Style::kPrimary, S(kNamesW - 176), S(kNamesH - 62), S(148), S(44), kNamesSave, g_button);
    EnableWindow(g_main, FALSE);
    ShowWindow(g_names_window, SW_SHOW);
    SetFocus(g_name_edits[0]);
}

bool LaunchLegoToypad(bool notify_if_running = false);
bool g_saw_game_running = false;
bool g_toypad_opened_for_game = false;

// ---- jogar ----
void RunGame() {
    if (ReadDubState() == DubState::kPending) {
        MessageBoxW(g_main, ui::T(L"Restaure a dublagem em Configurações → Jogo antes de jogar.",
                                 L"Restore the dub in Settings → Game before playing."),
                    L"LEGO Dimensions PC", MB_ICONINFORMATION);
        return;
    }
    SaveSettings();
    if (!Prepared()) {
        MessageBoxW(g_main, ui::T(L"Primeiro clique em Preparar: o port precisa gerar os arquivos a partir do seu jogo.", L"First click Prepare: the port needs to build its files from your game."), L"LEGO Dimensions PC", MB_ICONINFORMATION);
        return;
    }
    if (!AotReady() && MessageBoxW(g_main,
                                   ui::T(L"Os shaders AOT ainda nao foram preparados: o jogo vai compilar os shaders na hora (mais pop-in e "
                                         L"travamentos na primeira vez). Jogar assim mesmo?",
                                         L"The AOT shaders have not been prepared yet: the game will compile shaders on the fly "
                                         L"(more pop-in and stutter the first time). Play anyway?"),
                                   L"LEGO Dimensions PC", MB_YESNO | MB_ICONQUESTION) != IDYES) {
        return;
    }
    if (AotReady() && PreparedValue("pacote") < kPackVersion && PreparedValue("aviso_pacote") < kPackVersion) {
        const int answer = MessageBoxW(
            g_main,
            ui::T(L"Esta versão melhora o que o Preparar gera: menos travadas na primeira visita a cada lugar. "
                  L"Para valer, é preciso preparar de novo (seus saves e opções não mudam).\n\n"
                  L"Sim: preparar agora.\nNão: jogar assim (não pergunta de novo; dá para preparar depois em Ferramentas).",
                  L"This version improves what Prepare builds: fewer hitches the first time you visit each place. "
                  L"It takes a new Prepare to apply (your saves and options stay).\n\n"
                  L"Yes: prepare now.\nNo: play as is (won't ask again; you can prepare later from Tools)."),
            L"LEGO Dimensions PC", MB_YESNOCANCEL | MB_ICONQUESTION);
        if (answer == IDCANCEL) {
            return;
        }
        if (answer == IDYES) {
            RunPrepare(false);
            return;
        }
        std::ofstream(g_root / L"assets" / L"preparado.txt", std::ios::app) << "aviso_pacote=" << kPackVersion << "\n";
    }
    // Comeca a preparar a interface enquanto o launcher ainda carrega o jogo.
    const bool launch_game = !GetEnvironmentVariableW(L"LD_LAUNCHER_SEM_JOGO", nullptr, 0);
    g_toypad_opened_for_game = launch_game && g_toypad_catalog && LaunchLegoToypad();
    std::error_code icons_ec;
    if (!fs::is_regular_file(g_root / L"assets" / L"buttons" / L"ps4_dxt5.hash", icons_ec) ||
        !fs::is_regular_file(g_root / L"assets" / L"buttons" / L"keyboard.rgba", icons_ec)) { // 2.0.2: teclas
        // Fase 62: folhas de icones dos botoes (feitas do dump; o Preparar ja faz, mas quem atualizou pelo launcher nao)
        fs::path python = g_root / L"tools" / L"python" / L"python.exe";
        std::wstring make = (fs::is_regular_file(python, icons_ec) ? Quote(python.wstring()) : L"python") + L" -I " +
                            Quote((g_root / L"tools" / L"setup" / L"botoes.py").wstring()) + L" --app0 " + Quote(g_game_dir);
        if (const std::wstring patch = g_patch_dir; !patch.empty()) {
            make += L" --patch " + Quote(patch);
        }
        STARTUPINFOW make_si{sizeof(make_si)};
        PROCESS_INFORMATION make_pi{};
        g_step = ui::T(L"Montando os \u00edcones dos bot\u00f5es...", L"Building the button icons...");
        Redraw();
        UpdateWindow(g_main);
        if (CreateProcessW(nullptr, make.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, g_root.c_str(), &make_si, &make_pi)) {
            WaitForSingleObject(make_pi.hProcess, 120000);
            CloseHandle(make_pi.hThread);
            CloseHandle(make_pi.hProcess);
        }
        g_step.clear();
        UpdateStatus();
    }
    if (g_opt_toypad && !g_toypad_catalog) {
        g_toypad_opened_for_game = LaunchLegoToypad();
    }
    PrepareMods(); // Fase 64
    PrepareCameras(); // 1.9.1
    std::wstring command = Quote((g_root / L"build" / L"lego_dimensions.exe").wstring()) + L" --app0 " + Quote(g_game_dir);
    const std::wstring dlc = g_dlc_dir;
    command += dlc.empty() ? L" --no-dlc" : L" --addcont " + Quote(dlc);
    if (const std::wstring patch = g_patch_dir; !patch.empty()) {
        command += L" --patch " + Quote(patch); // Fase 58
    }
    if (g_fps_value == L"livre" || g_fps_value == L"livre_sem_vsync") {
        command += L" --fps-unlocked"; // 1.9.1: sem o limite de 30 / 60 (VSync: ate os Hz do monitor)
        if (g_fps_value == L"livre_sem_vsync") {
            command += L" --no-vsync"; // sem VSync: mais FPS, mas a imagem pode rasgar (tearing)
        }
    } else if (g_fps_value == L"60") {
        command += L" --fps60";
    }
    if (g_scale_value != L"100") {
        command += L" --render-scale " + g_scale_value; // 1.9.1
    }
    command += L" --upscaler " + g_upscaler_value; // 1.9.1
    if (g_target_res_value != L"auto") {
        command += L" --target-resolution " + g_target_res_value;
    }
    command += L" --aa " + (g_aa_value == L"fsraa" ? std::wstring(L"fsraa3") : g_aa_value); // 1.9.1 (FSR AA = FSR 3: o 4 pesa ~5 ms na RX 6600)
    // HDR nativo (o jogo tambem le o launcher.ini; a linha de comando deixa a escolha explicita no log)
    command += g_opt_hdr ? L" --hdr --hdr-peak " + std::to_wstring(g_hdr_peak) + L" --hdr-paper-white " + std::to_wstring(g_hdr_paper_white)
                         : std::wstring(L" --no-hdr");
    if (g_aspect_value == L"16x9") {
        command += L" --keep-16x9"; // 1.9.1: faixas em vez de ampliar o campo de visao
    }
    if (g_opt_fullscreen) {
        command += L" --fullscreen"; // Fase 60: tela cheia sem bordas (F11 alterna dentro do jogo)
    }
    command += L" --resolution " + (g_res_value == L"nativa" ? NativeResolution() : g_res_value); // 1.9.1: resolucao do jogo
    command += L" --button-icons " + g_icons_value; // Fase 62
    if (g_gpl_value != L"auto") {
        command += g_gpl_value == L"ligado" ? L" --gpl" : L" --no-gpl"; // Fase 74
    }
    AppendLog(ui::Pt() ? (L"Iniciando em " + g_res_value + (g_opt_fullscreen ? L" (Tela Cheia)..." : L" (Janela)..."))
                       : (L"Starting at " + g_res_value + (g_opt_fullscreen ? L" (Fullscreen)..." : L" (Windowed)...")));
    if (g_lang_value != L"auto") {
        command += L" --lang " + g_lang_value; // Fase 61: idioma do jogo (e do port)
    }
    if (!g_trophy_sound_value.empty()) {
        command += L" --trophy-sound " + g_trophy_sound_value;
    }
    if (!g_popup_style_value.empty()) {
        command += L" --popup-style " + g_popup_style_value;
    }
    if (!g_blank_frequency_value.empty()) {
        command += L" --blank-frequency " + g_blank_frequency_value;
    }
    if (g_opt_skip) {
        command += L" --skip-cutscenes"; // Fase 61: qualquer cutscene pode ser pulada, mesmo sem 100%
    }
    if (g_opt_overlay) {
        command += L" --stats-overlay"; // Fase 65: contador de FPS / info
    }
    if (g_opt_mp) { // 4.0: multiplayer online (so com a caixa ligada)
        if (g_mp_server.empty() || g_mp_room.empty()) {
            AppendLog(ui::T(L"Multiplayer: falta o código da sala ou o servidor (Configurações > Jogo > Sala do multiplayer). Abrindo sem multiplayer.",
                            L"Multiplayer: room code or server missing (Settings > Game > Multiplayer room). Starting without multiplayer."));
        } else {
            command += L" --mp-server " + Quote(g_mp_server) + L" --mp-room " + Quote(g_mp_room) + L" --mp-name " + Quote(MpName());
            SetEnvironmentVariableW(L"LD_MP_PASS", g_mp_pass.empty() ? nullptr : g_mp_pass.c_str()); // o jogo herda
            WakeMpServer();
            AppendLog(ui::T(L"Multiplayer online: sala ", L"Online multiplayer: room ") + g_mp_room);
        }
    }
    const std::vector<std::wstring> names = ReadPlayerNames(); // Fase 65: apelidos (vazio = PlayerN)
    for (size_t i = 0; i < names.size(); ++i) {
        if (!names[i].empty()) {
            command += L" --player-name " + std::to_wstring(i + 1) + L" " + Quote(names[i]);
        }
    }
    if (g_saves_value != L"savedata0") {
        command += L" --saves-dir " + g_saves_value; // outra pasta de saves (ex. o save 100%); a dos seus fica intocada
    }
    command += L" --hitch-log";
    if (!launch_game) { // teste do launcher: faz tudo menos abrir o jogo
        AppendLog(L"[teste] " + command);
        return;
    }
    const bool console = g_opt_console;
    STARTUPINFOW si{sizeof(si)};
    HANDLE log = INVALID_HANDLE_VALUE;
    if (!console) { // sem console: a saida vai para build\logs\sessao_*.log (ajuda a achar problemas)
        std::error_code ec;
        fs::create_directories(g_root / L"build" / L"logs", ec);
        SYSTEMTIME t;
        GetLocalTime(&t);
        wchar_t name[64];
        swprintf(name, 64, L"sessao_%04u%02u%02u_%02u%02u%02u.log", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        log = CreateFileW((g_root / L"build" / L"logs" / name).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (log != INVALID_HANDLE_VALUE) {
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdOutput = si.hStdError = log;
            si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        }
    }
    // 4.4.15: variaveis de ambiente do jogo por launcher.ini, ex.:  env=LD_MP_PLAYERMODE=1;LD_MP_MOVE=world
    // (o processo do jogo herda o ambiente daqui). Assim nao precisa de .bat nem de variavel do Windows.
    ApplyEnvFromIni();
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, log != INVALID_HANDLE_VALUE, console ? 0 : CREATE_NO_WINDOW, nullptr, g_root.c_str(),
                       &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        g_saw_game_running = true;
        g_step = ui::T(L"Jogo aberto. Bom jogo!", L"Game started. Have fun!");
        Redraw();
        ShowWindow(g_main, SW_MINIMIZE);
    } else {
        AppendLog(ui::T(L"ERRO: nao consegui abrir build\\lego_dimensions.exe", L"ERROR: could not start build\\lego_dimensions.exe"));
        if (g_toypad_opened_for_game) {
            toypad_proc::CloseAll();
            g_toypad_opened_for_game = false;
        }
    }
    if (log != INVALID_HANDLE_VALUE) {
        CloseHandle(log);
    }
}


fs::path KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR path = nullptr;
    fs::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &path))) {
        out = path;
        CoTaskMemFree(path);
    }
    return out;
}

bool CreateShortcut(const fs::path& link, const fs::path& target, const fs::path& dir, const wchar_t* desc) {
    IShellLinkW* shell_link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shell_link)))) {
        return false;
    }
    shell_link->SetPath(target.c_str());
    shell_link->SetWorkingDirectory(dir.c_str());
    shell_link->SetDescription(desc);
    const fs::path icon = dir / L"tools" / L"launcher-portal-ring.ico";
    std::error_code ec;
    shell_link->SetIconLocation(fs::is_regular_file(icon, ec) ? icon.c_str() : target.c_str(), 0);
    IPersistFile* file = nullptr;
    bool ok = false;
    if (SUCCEEDED(shell_link->QueryInterface(IID_PPV_ARGS(&file)))) {
        ok = SUCCEEDED(file->Save(link.c_str(), TRUE));
        file->Release();
        if (ok) SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, link.c_str(), nullptr);
    }
    shell_link->Release();
    return ok;
}

void CreateDesktopShortcut() {
    wchar_t self[MAX_PATH * 4];
    GetModuleFileNameW(nullptr, self, MAX_PATH * 4);
    const fs::path launcher(self);
    const fs::path root = launcher.parent_path();
    std::error_code ec;
    const fs::path desktop = KnownFolder(FOLDERID_Desktop);
    const fs::path programs = KnownFolder(FOLDERID_Programs) / L"LEGO Dimensions PC";
    fs::create_directories(programs, ec);
    const bool ok1 = CreateShortcut(desktop / L"LEGO Dimensions PC.lnk", launcher, root, L"LEGO Dimensions PC");
    const bool ok2 = CreateShortcut(programs / L"LEGO Dimensions PC.lnk", launcher, root, L"LEGO Dimensions PC");
    if (ok1 || ok2) {
        MessageBoxW(g_main,
                    ui::T(L"Atalho criado na Área de Trabalho e no Menu Iniciar com sucesso!",
                          L"Shortcut created on Desktop and Start Menu successfully!"),
                    L"LEGO Dimensions PC", MB_ICONINFORMATION);
    } else {
        MessageBoxW(g_main,
                    ui::T(L"Não foi possível criar o atalho.",
                          L"Could not create shortcut."),
                    L"LEGO Dimensions PC", MB_ICONERROR);
    }
}

bool IsProcessRunning(const wchar_t* process_name) {
    return toypad_proc::IsExeRunning(process_name);
}

fs::path FindLegoToypadExe() {
    std::error_code ec;
    const fs::path candidates[] = {
        g_root.parent_path() / L"tools" / L"LegoToypad" / L"LegoToypad.exe",
        g_root / L"tools" / L"LegoToypad.exe",
        g_root / L"tools" / L"LegoToypad" / L"LegoToypad.exe",
        g_root / L"LegoToypad.exe",
        g_root / L"tools" / L"LegoToypad.v1.9.Web.App.Extended.exe"
    };
    for (const auto& path : candidates) {
        if (fs::is_regular_file(path, ec)) {
            return path;
        }
    }
    for (fs::directory_iterator it(g_root / L"tools", ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code status_ec;
        if (it->is_regular_file(status_ec)) {
            const std::wstring name = it->path().filename().wstring();
            if (_wcsicmp(name.c_str(), L"LegoToypadCatalog.exe") == 0) continue;
            if (name.rfind(L"LegoToypad", 0) == 0 && name.size() >= 4 && name.substr(name.size() - 4) == L".exe") {
                return it->path();
            }
        }
    }
    return {};
}

bool LaunchLegoToypad(bool notify_if_running) {
    if (g_toypad_catalog) {
        if (HWND panel = FindWindowW(toypad_catalog::kWindowClass, nullptr)) {
            if (notify_if_running) PostMessageW(panel, toypad_catalog::kShowMessage, 0, 0);
            return false;
        }
        if (toypad_proc::IsRunning()) {
            if (notify_if_running) MessageBoxW(g_main,
                ui::T(L"Feche o Toy Pad clássico antes de abrir o catálogo.", L"Close the classic Toy Pad before opening the catalog."),
                L"Toy Pad", MB_ICONINFORMATION);
            return false;
        }
        const fs::path catalog = g_root / L"tools" / L"LegoToypadCatalog.exe";
        std::wstring command = Quote(catalog.wstring());
        if (!notify_if_running) command += L" --background";
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(catalog.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, g_root.c_str(), &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            AppendLog(ui::T(L"Catálogo do Toy Pad disponível em Select ou Ctrl+L.", L"Toy Pad catalog available on Back or Ctrl+L."));
            return true;
        }
        AppendLog(ui::T(L"Não foi possível abrir o catálogo do Toy Pad.", L"Could not open the Toy Pad catalog."));
        return false;
    }
    if (toypad_proc::IsRunning()) {
        if (notify_if_running) {
            MessageBoxW(g_main, ui::T(L"O LegoToypad já está em execução.", L"LegoToypad is already running."), L"LEGO Dimensions PC", MB_ICONINFORMATION);
        }
        return false;
    }
    const fs::path exe = FindLegoToypadExe();
    if (exe.empty()) {
        if (MessageBoxW(g_main,
                        ui::T(L"O executável do LegoToypad não foi encontrado em tools\\LegoToypad.exe.\n\nDeseja abrir a página do LegoToypad v1.9 para baixar?",
                              L"LegoToypad executable not found in tools\\LegoToypad.exe.\n\nDo you want to open the LegoToypad v1.9 download page?"),
                        L"LEGO Dimensions PC", MB_YESNO | MB_ICONQUESTION) == IDYES) {
            ShellExecuteW(nullptr, L"open", L"https://github.com/harrysof/LegoToypad/releases/tag/v1.9_web_app_extended", nullptr, nullptr, SW_SHOWNORMAL);
        }
        return false;
    }
    // Define Select (Back, mascara 32) quando o jogador ainda nao configurou um atalho.
    const fs::path ini = exe.parent_path() / L"LegoToypad.ini";
    wchar_t shortcut_type[64]{};
    GetPrivateProfileStringW(L"Shortcut", L"Type", L"", shortcut_type, 64, ini.c_str());
    if (shortcut_type[0] == L'\0') {
        WritePrivateProfileStringW(L"Shortcut", L"Type", L"Controller", ini.c_str());
        WritePrivateProfileStringW(L"Shortcut", L"ControllerMask", L"32", ini.c_str());
    }

    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    std::wstring cmd = Quote(exe.wstring());
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, exe.parent_path().c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        AppendLog(ui::T(L"LegoToypad v1.9 iniciado em segundo plano.", L"LegoToypad started in background."));
        return true;
    }
    return false;
}

// 4.0: o servidor gratis do Render dorme depois de 15 min sem jogadores e leva ate ~1 min para acordar. Com o
// multiplayer ligado, o launcher acessa a pagina do servidor ao abrir (e ao ligar a caixa, salvar a sala ou abrir o
// jogo): quando o jogo chega no menu, ele ja acordou. Em segundo plano; no maximo uma vez a cada 5 min.
void WakeMpServer() {
    if (!g_opt_mp || g_mp_server.empty()) return;
    static std::atomic<ULONGLONG> last{0};
    const ULONGLONG now = GetTickCount64();
    if (last && now - last < 5 * 60 * 1000) return;
    last = now;
    std::wstring url = g_mp_server;
    if (url.rfind(L"wss://", 0) == 0) url = L"https://" + url.substr(6);
    else if (url.rfind(L"ws://", 0) == 0) url = L"http://" + url.substr(5);
    else if (url.find(L"://") == std::wstring::npos) url = L"https://" + url;
    std::thread([url] {
        URL_COMPONENTS parts{sizeof(parts)};
        wchar_t host[256] = {}, path[1024] = {};
        parts.lpszHostName = host;
        parts.dwHostNameLength = 256;
        parts.lpszUrlPath = path;
        parts.dwUrlPathLength = 1024;
        if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts)) return;
        HINTERNET session = WinHttpOpen(L"LegoDimensionsLauncher/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                        WINHTTP_NO_PROXY_BYPASS, 0);
        if (!session) session = WinHttpOpen(L"LegoDimensionsLauncher/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                            WINHTTP_NO_PROXY_BYPASS, 0);
        if (!session) return;
        WinHttpSetTimeouts(session, 15000, 15000, 15000, 90000); // acordar pode levar ~1 min
        if (HINTERNET connect = WinHttpConnect(session, host, parts.nPort, 0)) {
            const bool secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
            if (HINTERNET request = WinHttpOpenRequest(connect, L"GET", path[0] ? path : L"/", nullptr, WINHTTP_NO_REFERER,
                                                       WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0)) {
                if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
                    WinHttpReceiveResponse(request, nullptr); // so acordar: a resposta nao importa
                }
                WinHttpCloseHandle(request);
            }
            WinHttpCloseHandle(connect);
        }
        WinHttpCloseHandle(session);
    }).detach();
}

// ---- Persistencia de estado do LegoToypad (Harrysof) ----
std::atomic<bool> g_toypad_api_restored{false};
std::string g_last_saved_toypad_state;

std::string ToypadHttpGet(int port, const wchar_t* path) {
    std::string result;
    HINTERNET hSession = WinHttpOpen(L"LegoDimensionsLauncher/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return result;
    WinHttpSetTimeouts(hSession, 400, 400, 400, 400);
    HINTERNET hConnect = WinHttpConnect(hSession, L"127.0.0.1", port, 0);
    if (hConnect) {
        HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
        if (hRequest) {
            if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(hRequest, nullptr)) {
                DWORD size = 0;
                while (WinHttpQueryDataAvailable(hRequest, &size) && size > 0) {
                    std::vector<char> buf(size);
                    DWORD downloaded = 0;
                    if (WinHttpReadData(hRequest, buf.data(), size, &downloaded) && downloaded > 0) {
                        result.append(buf.data(), downloaded);
                    }
                }
            }
            WinHttpCloseHandle(hRequest);
        }
        WinHttpCloseHandle(hConnect);
    }
    WinHttpCloseHandle(hSession);
    return result;
}

bool ToypadHttpPost(int port, const wchar_t* path, const std::string& json_body) {
    bool ok = false;
    HINTERNET hSession = WinHttpOpen(L"LegoDimensionsLauncher/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;
    WinHttpSetTimeouts(hSession, 800, 800, 800, 800);
    HINTERNET hConnect = WinHttpConnect(hSession, L"127.0.0.1", port, 0);
    if (hConnect) {
        HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
        if (hRequest) {
            const wchar_t headers[] = L"Content-Type: application/json\r\n";
            if (WinHttpSendRequest(hRequest, headers, (DWORD)-1, (LPVOID)json_body.data(), (DWORD)json_body.size(), (DWORD)json_body.size(), 0) &&
                WinHttpReceiveResponse(hRequest, nullptr)) {
                ok = true;
            }
            WinHttpCloseHandle(hRequest);
        }
        WinHttpCloseHandle(hConnect);
    }
    WinHttpCloseHandle(hSession);
    return ok;
}

fs::path ToypadLastStatePath() {
    return g_root / L"assets" / L"toypad_last_state.json";
}

void SyncLegoToypadState() {
    static std::atomic<bool> in_sync{false};
    if (in_sync.exchange(true)) return;
    struct Guard {
        std::atomic<bool>& flag;
        ~Guard() { flag.store(false); }
    } guard{in_sync};

    const bool running = toypad_proc::IsRunning();
    const bool game_running = toypad_proc::IsExeRunning(L"lego_dimensions.exe");
    if (game_running) {
        g_saw_game_running = true;
    }

    // Se o jogo acabou de ser fechado, encerra o LegoToypad junto para nao ficar em segundo plano
    // e restaura a janela do launcher (o launcher NAO fecha, volta para a tela).
    if (g_saw_game_running && !game_running) {
        g_saw_game_running = false;
        LoadGraphicsSettings(); // o menu de video do jogo salva no mesmo INI
        g_toypad_opened_for_game = false;
        g_toypad_api_restored = false;
        if (toypad_proc::CloseAll() > 0) {
            AppendLog(ui::T(L"LegoToypad fechado com o jogo.", L"LegoToypad closed with the game."));
        }
        if (g_main && IsWindow(g_main)) {
            ShowWindow(g_main, SW_RESTORE);
            SetForegroundWindow(g_main);
        }
        return;
    }

    if (!running) {
        g_toypad_api_restored = false;
        return;
    }
    if (toypad_proc::IsExeRunning(L"LegoToypadCatalog.exe")) return; // o catalogo le o estado direto do jogo

    const std::string state = ToypadHttpGet(8765, L"/api/state");
    if (state.empty()) return;

    if (!g_toypad_api_restored) {
        if (game_running) {
            // Restaura o estado salvo no app do portal
            std::error_code ec;
            const fs::path p = ToypadLastStatePath();
            if (fs::is_regular_file(p, ec)) {
                std::ifstream in(p);
                std::string saved((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                size_t pos = 0;
                int count = 0;
                while ((pos = saved.find("{\"slot\":", pos)) != std::string::npos) {
                    size_t end = saved.find('}', pos);
                    if (end == std::string::npos) break;
                    std::string obj = saved.substr(pos, end - pos + 1);
                    ToypadHttpPost(8765, L"/api/load", obj);
                    pos = end + 1;
                    ++count;
                }
                if (count == 0 && saved.find("[]") != std::string::npos) {
                    ToypadHttpPost(8765, L"/api/clearall", "{}");
                }
            }
            g_toypad_api_restored = true;
        }
        return;
    }

    // Extrai figuras ocupadas de state: "index": X ... "occupied": true ... "bin": Y
    std::string new_state = "[";
    bool first = true;
    size_t pos = 0;
    while ((pos = state.find("\"index\":", pos)) != std::string::npos) {
        size_t next_idx = state.find("\"index\":", pos + 8);
        std::string pad_str = state.substr(pos, (next_idx != std::string::npos ? next_idx : state.size()) - pos);
        if (pad_str.find("\"occupied\":true") != std::string::npos) {
            int slot = std::atoi(pad_str.c_str() + 8);
            size_t bin_pos = pad_str.find("\"bin\":");
            int bin = bin_pos != std::string::npos ? std::atoi(pad_str.c_str() + bin_pos + 6) : 0;
            if (bin > 0) {
                if (!first) new_state += ",";
                first = false;
                new_state += "{\"slot\":" + std::to_string(slot) + ",\"bin\":" + std::to_string(bin) + "}";
            }
        }
        pos = next_idx != std::string::npos ? next_idx : state.size();
    }
    new_state += "]";

    if (new_state != g_last_saved_toypad_state) {
        g_last_saved_toypad_state = new_state;
        std::ofstream out(ToypadLastStatePath(), std::ios::trunc);
        if (out) {
            out << new_state << "\n";
        }
    }
}


HWND g_trophies_window = nullptr;
HWND g_trophies_list = nullptr;
HIMAGELIST g_trophies_imagelist = nullptr;
const int kTrophiesW = 860;
const int kTrophiesH = 580;
const int kTrophiesClose = 501;

int GetUnlockedTrophiesCount() {
    const fs::path paths[] = {
        g_root / L"assets" / g_saves_value / L"trophies.dat",
        g_root / L"assets" / L"savedata0" / L"trophies.dat",
        g_root / L"assets" / L"trophy" / L"trophies.dat"
    };
    for (const auto& dat_path : paths) {
        std::ifstream dat(dat_path, std::ios::binary);
        if (!dat) continue;
        char magic[4] = {};
        dat.read(magic, 4);
        if (std::memcmp(magic, "LDT1", 4) != 0) continue;
        uint32_t count = 0;
        dat.read(reinterpret_cast<char*>(&count), sizeof(count));
        uint32_t flags[4] = {};
        dat.read(reinterpret_cast<char*>(flags), sizeof(flags));
        int unlocked = 0;
        for (int i = 0; i < 78; ++i) {
            if (flags[i / 32] & (1u << (i % 32))) unlocked++;
        }
        if (unlocked > 0) return unlocked;
    }
    // Fallback: parse XML
    const auto xml_path = g_root / L"assets" / L"trophy" / L"NPWR07423_00.xml";
    std::error_code ec;
    const auto size = fs::file_size(xml_path, ec);
    if (!ec && size <= 1024 * 1024) {
        std::ifstream xml(xml_path, std::ios::binary);
        std::string contents(static_cast<size_t>(size), '\0');
        if (!xml.read(contents.data(), static_cast<std::streamsize>(contents.size()))) return 0;
        std::istringstream rows(std::move(contents));
        std::string line;
        int unlocked = 0;
        while (unlocked < 78 && std::getline(rows, line)) {
            if (line.find("<trophy id=\"") != std::string::npos && line.find("unlockstate=\"true\"") != std::string::npos) {
                unlocked++;
            }
        }
        return unlocked;
    }
    return 0;
}

LRESULT CALLBACK TrophiesProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT r;
        GetClientRect(hwnd, &r);
        FillRect(dc, &r, g_bg_brush);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_DRAWITEM:
        ui::DrawButton(reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
        return TRUE;
    case WM_NOTIFY: {
        NMHDR* nm = reinterpret_cast<NMHDR*>(lp);
        if (nm->idFrom == 1001 && nm->code == NM_CUSTOMDRAW) {
            LPNMLVCUSTOMDRAW lplvcd = reinterpret_cast<LPNMLVCUSTOMDRAW>(lp);
            switch (lplvcd->nmcd.dwDrawStage) {
            case CDDS_PREPAINT:
                return CDRF_NOTIFYITEMDRAW;
            case CDDS_ITEMPREPAINT:
                return CDRF_NOTIFYSUBITEMDRAW;
            case CDDS_ITEMPREPAINT | CDDS_SUBITEM: {
                const int item = static_cast<int>(lplvcd->nmcd.dwItemSpec);
                const int sub = lplvcd->iSubItem;
                if (sub == 1) {
                    size_t count = 0;
                    const TrophyDef* defs = GetTrophyDefs(&count);
                    if (item >= 0 && item < static_cast<int>(count)) {
                        const char t = defs[item].type;
                        if (t == 'P') lplvcd->clrText = RGB(0, 220, 255);
                        else if (t == 'G') lplvcd->clrText = RGB(255, 215, 0);
                        else if (t == 'S') lplvcd->clrText = RGB(200, 210, 225);
                        else lplvcd->clrText = RGB(205, 127, 50);
                    }
                } else if (sub == 4) {
                    wchar_t buf[64] = {};
                    LVITEMW it{};
                    it.iSubItem = 4;
                    it.pszText = buf;
                    it.cchTextMax = 64;
                    SendMessageW(g_trophies_list, LVM_GETITEMTEXTW, item, reinterpret_cast<LPARAM>(&it));
                    if (wcsstr(buf, L"DESBLOQUEADO") || wcsstr(buf, L"UNLOCKED")) {
                        lplvcd->clrText = RGB(70, 220, 90);
                    } else {
                        lplvcd->clrText = RGB(140, 140, 140);
                    }
                }
                return CDRF_DODEFAULT;
            }
            }
        }
        break;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == kTrophiesClose) {
            DestroyWindow(hwnd);
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        EnableWindow(g_main, TRUE);
        SetForegroundWindow(g_main);
        g_trophies_window = nullptr;
        if (g_trophies_imagelist) {
            ImageList_Destroy(g_trophies_imagelist);
            g_trophies_imagelist = nullptr;
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// 3.0: os icones das conquistas saem do trophy00.trp do jogo do jogador (nao vem no download)
void EnsureTrophyIcons() {
    trophy_trp::EnsureIcons(g_root / L"assets" / L"trophy" / L"NPWR07423_00" / L"Icons",
                            {fs::path(g_patch_dir), fs::path(g_game_dir)});
}

void OpenTrophiesDialog() {
    EnsureTrophyIcons();
    if (g_trophies_window) {
        SetForegroundWindow(g_trophies_window);
        return;
    }
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = TrophiesProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = g_bg_brush;
        wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
        wc.lpszClassName = L"LegoDimensionsPcTrophies";
        RegisterClassExW(&wc);
        registered = true;
    }

    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    RECT size{0, 0, S(kTrophiesW), S(kTrophiesH)};
    AdjustWindowRect(&size, style, FALSE);
    RECT owner;
    GetWindowRect(g_main, &owner);
    const int w = size.right - size.left, h = size.bottom - size.top;
    g_trophies_window = CreateWindowExW(WS_EX_DLGMODALFRAME, L"LegoDimensionsPcTrophies",
                                        ui::T(L"Conquistas do LEGO Dimensions (78)", L"LEGO Dimensions Achievements (78)"),
                                        style,
                                        owner.left + ((owner.right - owner.left) - w) / 2,
                                        owner.top + ((owner.bottom - owner.top) - h) / 2,
                                        w, h, g_main, nullptr, GetModuleHandleW(nullptr), nullptr);
    ui::DarkTitle(g_trophies_window);

    INITCOMMONCONTROLSEX icex{sizeof(icex), ICC_LISTVIEW_CLASSES};
    InitCommonControlsEx(&icex);

    g_trophies_list = CreateWindowExW(0, WC_LISTVIEWW, L"",
                                      WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_BORDER | LVS_REPORT | LVS_SINGLESEL | LVS_NOSORTHEADER,
                                      S(24), S(20), S(kTrophiesW - 48), S(kTrophiesH - 90),
                                      g_trophies_window, reinterpret_cast<HMENU>(1001), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(g_trophies_list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER);
    SetWindowTheme(g_trophies_list, L"Explorer", nullptr);
    SendMessageW(g_trophies_list, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);

    LVCOLUMNW col{};
    col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;

    col.cx = S(72);
    col.pszText = const_cast<LPWSTR>(L"#");
    SendMessageW(g_trophies_list, LVM_INSERTCOLUMNW, 0, reinterpret_cast<LPARAM>(&col));

    col.cx = S(95);
    col.pszText = const_cast<LPWSTR>(ui::T(L"Grau", L"Tier"));
    SendMessageW(g_trophies_list, LVM_INSERTCOLUMNW, 1, reinterpret_cast<LPARAM>(&col));

    col.cx = S(240);
    col.pszText = const_cast<LPWSTR>(ui::T(L"Nome", L"Name"));
    SendMessageW(g_trophies_list, LVM_INSERTCOLUMNW, 2, reinterpret_cast<LPARAM>(&col));

    col.cx = S(270);
    col.pszText = const_cast<LPWSTR>(ui::T(L"Descrição", L"Description"));
    SendMessageW(g_trophies_list, LVM_INSERTCOLUMNW, 3, reinterpret_cast<LPARAM>(&col));

    col.cx = S(115);
    col.pszText = const_cast<LPWSTR>(ui::T(L"Status", L"Status"));
    SendMessageW(g_trophies_list, LVM_INSERTCOLUMNW, 4, reinterpret_cast<LPARAM>(&col));

    uint32_t flags[4] = {};
    const fs::path dat_paths[] = {
        g_root / L"assets" / g_saves_value / L"trophies.dat",
        g_root / L"assets" / L"savedata0" / L"trophies.dat",
        g_root / L"assets" / L"trophy" / L"trophies.dat"
    };
    for (const auto& dat_path : dat_paths) {
        std::ifstream dat(dat_path, std::ios::binary);
        if (!dat) continue;
        char magic[4] = {};
        dat.read(magic, 4);
        if (std::memcmp(magic, "LDT1", 4) == 0) {
            uint32_t c = 0;
            uint32_t file_flags[4] = {};
            dat.read(reinterpret_cast<char*>(&c), 4);
            dat.read(reinterpret_cast<char*>(file_flags), 16);
            for (int i = 0; i < 4; ++i) {
                flags[i] |= file_flags[i];
            }
        }
    }
    if (flags[0] == 0 && flags[1] == 0 && flags[2] == 0 && flags[3] == 0) {
        // Fallback: parse XML
        const auto xml_path = g_root / L"assets" / L"trophy" / L"NPWR07423_00.xml";
        std::ifstream xml(xml_path);
        if (xml) {
            std::string line;
            while (std::getline(xml, line)) {
                auto pos = line.find("<trophy id=\"");
                if (pos != std::string::npos && line.find("unlockstate=\"true\"") != std::string::npos) {
                    pos += 12;
                    int id = std::atoi(line.c_str() + pos);
                    if (id >= 0 && id < 128) {
                        flags[id / 32] |= (1u << (id % 32));
                    }
                }
            }
        }
    }

    size_t count = 0;
    const TrophyDef* defs = GetTrophyDefs(&count);
    const bool is_pt = (g_lang_value == L"pt" || (g_lang_value == L"auto" && PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_PORTUGUESE));

    const int icon_px = S(36);
    if (g_trophies_imagelist) {
        ImageList_Destroy(g_trophies_imagelist);
    }
    g_trophies_imagelist = ImageList_Create(icon_px, icon_px, ILC_COLOR32, static_cast<int>(count), static_cast<int>(count));
    for (size_t i = 0; i < count; ++i) {
        const TrophyDef& d = defs[i];
        HBITMAP hBmp = nullptr;
        const std::wstring wicon = Utf8ToWide(d.icon);
        const fs::path icon_candidates[] = {
            g_root / L"assets" / L"trophy" / L"NPWR07423_00" / L"Icons" / wicon,
            g_root / L"assets" / L"trophy" / wicon,
            g_root / L"assets" / L"trophy" / L"Icons" / wicon
        };
        for (const auto& ip : icon_candidates) {
            if (fs::exists(ip)) {
                Gdiplus::Bitmap bmp(ip.c_str());
                if (bmp.GetLastStatus() == Gdiplus::Ok) {
                    Gdiplus::Bitmap thumb(icon_px, icon_px, PixelFormat32bppARGB);
                    Gdiplus::Graphics g(&thumb);
                    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
                    g.DrawImage(&bmp, 0, 0, icon_px, icon_px);
                    thumb.GetHBITMAP(Gdiplus::Color(20, 22, 30), &hBmp);
                    break;
                }
            }
        }
        if (!hBmp) {
            HDC hdc = GetDC(nullptr);
            hBmp = CreateCompatibleBitmap(hdc, icon_px, icon_px);
            ReleaseDC(nullptr, hdc);
        }
        ImageList_Add(g_trophies_imagelist, hBmp, nullptr);
        DeleteObject(hBmp);
    }
    SendMessageW(g_trophies_list, LVM_SETIMAGELIST, LVSIL_SMALL, reinterpret_cast<LPARAM>(g_trophies_imagelist));

    for (size_t i = 0; i < count; ++i) {
        const TrophyDef& d = defs[i];
        LVITEMW item{};
        item.mask = LVIF_TEXT | LVIF_IMAGE;
        item.iItem = static_cast<int>(i);
        item.iImage = static_cast<int>(i);

        std::wstring num_str = std::to_wstring(i + 1);
        item.iSubItem = 0;
        item.pszText = num_str.data();
        SendMessageW(g_trophies_list, LVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&item));

        std::wstring tier_str;
        switch (d.type) {
        case 'P': tier_str = is_pt ? L"★ Platina" : L"★ Platinum"; break;
        case 'G': tier_str = is_pt ? L"◆ Ouro" : L"◆ Gold"; break;
        case 'S': tier_str = is_pt ? L"▲ Prata" : L"▲ Silver"; break;
        default:  tier_str = is_pt ? L"● Bronze" : L"● Bronze"; break;
        }
        item.iSubItem = 1;
        item.pszText = tier_str.data();
        SendMessageW(g_trophies_list, LVM_SETITEMTEXTW, i, reinterpret_cast<LPARAM>(&item));

        std::wstring name_str = Utf8ToWide(is_pt ? d.name_pt : d.name_en);
        item.iSubItem = 2;
        item.pszText = name_str.data();
        SendMessageW(g_trophies_list, LVM_SETITEMTEXTW, i, reinterpret_cast<LPARAM>(&item));

        std::wstring desc_str = Utf8ToWide(is_pt ? d.desc_pt : d.desc_en);
        item.iSubItem = 3;
        item.pszText = desc_str.data();
        SendMessageW(g_trophies_list, LVM_SETITEMTEXTW, i, reinterpret_cast<LPARAM>(&item));

        const bool unlocked = (flags[d.id / 32] & (1u << (d.id % 32))) != 0;
        std::wstring status_str = unlocked ? (is_pt ? L"✔ DESBLOQUEADO" : L"✔ UNLOCKED") : (is_pt ? L"Bloqueado" : L"Locked");
        item.iSubItem = 4;
        item.pszText = status_str.data();
        SendMessageW(g_trophies_list, LVM_SETITEMTEXTW, i, reinterpret_cast<LPARAM>(&item));
    }

    ui::Button(g_trophies_window, ui::T(L"Fechar", L"Close"), ui::Style::kSecondary,
               S((kTrophiesW - 140) / 2), S(kTrophiesH - 58), S(140), S(40), kTrophiesClose, g_button);

    EnableWindow(g_main, FALSE);
    ShowWindow(g_trophies_window, SW_SHOW);
}

void ResetTrophiesAction() {
    if (MessageBoxW(g_main,
                    ui::T(L"Tem certeza que deseja reiniciar todas as conquistas do LEGO Dimensions PC?\n\nIsso apagará o arquivo de progresso dos troféus e permitirá conquistá-los novamente.",
                          L"Are you sure you want to reset all achievements for LEGO Dimensions PC?\n\nThis will clear the trophy progress file and allow earning them again."),
                    L"LEGO Dimensions PC", MB_YESNO | MB_ICONWARNING) == IDYES) {
        std::error_code ec;
        fs::remove(g_root / L"assets" / g_saves_value / L"trophies.dat", ec);
        fs::remove(g_root / L"assets" / L"savedata0" / L"trophies.dat", ec);
        fs::remove(g_root / L"assets" / L"trophy" / L"trophies.dat", ec);
        fs::remove(g_root / L"assets" / L"trophy" / L"NPWR07423_00.xml", ec);

        // Mark retro check as reset so it will not auto-unlock upon fresh game start
        fs::create_directories(g_root / L"assets" / L"trophy", ec);
        std::ofstream m(g_root / L"assets" / L"trophy" / L".retro_done", std::ios::trunc);
        if (m) m << "reset\n";

        MessageBoxW(g_main,
                    ui::T(L"Conquistas reiniciadas com sucesso!", L"Achievements successfully reset!"),
                    L"LEGO Dimensions PC", MB_OK | MB_ICONINFORMATION);
        Redraw();
    }
}


void OpenTransfer() {
    wchar_t self[MAX_PATH * 4];
    GetModuleFileNameW(nullptr, self, MAX_PATH * 4);
    std::error_code ec;
    fs::path exe = fs::path(self).parent_path() / L"LD_PC_Transfer.exe"; // ao lado do launcher (Fase 66: tambem no build\)
    if (!fs::is_regular_file(exe, ec)) {
        exe = g_root / L"LD_PC_Transfer.exe";
    }
    std::wstring command = Quote(exe.wstring());
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!fs::is_regular_file(exe, ec) || !CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, g_root.c_str(), &si, &pi)) {
        MessageBoxW(g_main, ui::T(L"Não achei o LD_PC_Transfer.exe na pasta do port.", L"LD_PC_Transfer.exe was not found in the port folder."), L"LEGO Dimensions PC", MB_ICONERROR);
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}


// ---- a fonte do LEGO Dimensions (NuFont .ft2 da TT; tools\setup\launcher_art.py a copia do dump) ----
// Big-endian. "TNFN" em +8; a altura da linha (float) 20 bytes antes da 1a tabela; "ROTV" + quantidade + (x, y, largura)
// em float por letra; "ROTV" + quantidade + (caractere, letra) em u16; em 4 + (u32 do inicio) uma DDS DXT5 com as letras
// brancas de contorno preto, cada uma em (x, y, largura, altura da linha) com o contorno dentro.
struct LegoFont : nu_font::NuFont {
    std::vector<uint32_t> argb;
};

enum Tint { kTintWhite, kTintYellow, kTintDim, kTintCount };
std::unique_ptr<LegoFont> g_lego;
std::unique_ptr<Gdiplus::Bitmap> g_lego_atlas[kTintCount];

void DecodeDxt5(const BYTE* src, int w, int h, uint32_t* out) {
    for (int by = 0; by < h / 4; ++by) {
        for (int bx = 0; bx < w / 4; ++bx, src += 16) {
            BYTE alpha[8] = {src[0], src[1]};
            if (alpha[0] > alpha[1]) {
                for (int i = 1; i < 7; ++i) alpha[i + 1] = BYTE(((7 - i) * alpha[0] + i * alpha[1]) / 7);
            } else {
                for (int i = 1; i < 5; ++i) alpha[i + 1] = BYTE(((5 - i) * alpha[0] + i * alpha[1]) / 5);
                alpha[6] = 0;
                alpha[7] = 255;
            }
            uint64_t abits = 0;
            for (int i = 0; i < 6; ++i) abits |= uint64_t(src[2 + i]) << (8 * i);
            const uint16_t c0 = src[8] | (src[9] << 8), c1 = src[10] | (src[11] << 8);
            const uint32_t cbits = src[12] | (src[13] << 8) | (src[14] << 16) | (uint32_t(src[15]) << 24);
            int rgb[4][3];
            for (int i = 0; i < 2; ++i) {
                const uint16_t c = i ? c1 : c0;
                rgb[i][0] = ((c >> 11) & 31) * 255 / 31;
                rgb[i][1] = ((c >> 5) & 63) * 255 / 63;
                rgb[i][2] = (c & 31) * 255 / 31;
            }
            for (int k = 0; k < 3; ++k) {
                rgb[2][k] = (2 * rgb[0][k] + rgb[1][k]) / 3;
                rgb[3][k] = (rgb[0][k] + 2 * rgb[1][k]) / 3;
            }
            for (int p = 0; p < 16; ++p) {
                const int* c = rgb[(cbits >> (2 * p)) & 3];
                const uint32_t a = alpha[(abits >> (3 * p)) & 7];
                out[(by * 4 + p / 4) * w + bx * 4 + p % 4] = (a << 24) | (uint32_t(c[0]) << 16) | (uint32_t(c[1]) << 8) | uint32_t(c[2]);
            }
        }
    }
}

// false se nao for uma NuFont que o launcher entende (o launcher segue com Segoe UI).
bool ParseLegoFont(const std::vector<BYTE>& data, LegoFont* font) {
    if (!nu_font::Parse(data, font)) return false;
    font->argb.resize(size_t(font->width) * font->height);
    DecodeDxt5(data.data() + font->blocks, font->width, font->height, font->argb.data());
    return true;
}

void LoadLegoFont() {
    g_lego.reset();
    for (auto& atlas : g_lego_atlas) atlas.reset();
    const auto path = g_root / L"assets" / L"launcher" / L"font.ft2";
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec || size > 4 * 1024 * 1024) return;
    std::ifstream in(path, std::ios::binary);
    std::vector<BYTE> data(static_cast<size_t>(size));
    if (!in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()))) return;
    auto font = std::make_unique<LegoFont>();
    if (!ParseLegoFont(data, font.get())) {
        return;
    }
    // folhas ja tingidas (branca, amarela, cinza): o contorno preto continua preto
    const COLORREF tints[kTintCount] = {RGB(255, 255, 255), ui::kAccent, RGB(150, 152, 160)};
    for (int t = 0; t < kTintCount; ++t) {
        g_lego_atlas[t] = std::make_unique<Gdiplus::Bitmap>(font->width, font->height, PixelFormat32bppARGB);
        Gdiplus::BitmapData bits;
        Gdiplus::Rect all(0, 0, font->width, font->height);
        if (g_lego_atlas[t]->LockBits(&all, Gdiplus::ImageLockModeWrite, PixelFormat32bppARGB, &bits) != Gdiplus::Ok) {
            return;
        }
        const uint32_t tr = GetRValue(tints[t]), tg = GetGValue(tints[t]), tb = GetBValue(tints[t]);
        for (int y = 0; y < font->height; ++y) {
            auto* row = reinterpret_cast<uint32_t*>(static_cast<BYTE*>(bits.Scan0) + y * bits.Stride);
            for (int x = 0; x < font->width; ++x) {
                const uint32_t p = font->argb[size_t(y) * font->width + x];
                row[x] = (p & 0xFF000000) | ((((p >> 16) & 255) * tr / 255) << 16) | ((((p >> 8) & 255) * tg / 255) << 8) | ((p & 255) * tb / 255);
            }
        }
        g_lego_atlas[t]->UnlockBits(&bits);
    }
    font->argb.clear();
    font->argb.shrink_to_fit();
    g_lego = std::move(font);
}

// Texto com a fonte do jogo; `size` = altura da linha em unidades da tela. Sem a fonte, Segoe UI em negrito.
float LegoTextWidth(Gdiplus::Graphics& g, const std::wstring& text, float size) {
    if (!g_lego) {
        Gdiplus::FontFamily family(L"Segoe UI");
        Gdiplus::Font font(&family, S(size * 0.56f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::RectF box;
        g.MeasureString(text.c_str(), -1, &font, Gdiplus::PointF(0, 0), Gdiplus::StringFormat::GenericTypographic(), &box);
        return box.Width;
    }
    const float k = S(size) / g_lego->line, overlap = g_lego->line * 0.05f;
    float w = 0;
    for (wchar_t c : text) {
        if (c <= 32) {
            w += g_lego->line * 0.28f * k;
            continue;
        }
        const auto it = g_lego->chars.find(c);
        w += it == g_lego->chars.end() ? g_lego->line * 0.3f * k : (g_lego->glyphs[it->second].w - overlap) * k;
    }
    return w;
}

void LegoText(Gdiplus::Graphics& g, const std::wstring& text, float x, float y, float size, int tint) {
    if (!g_lego || !g_lego_atlas[tint]) {
        Gdiplus::FontFamily family(L"Segoe UI");
        Gdiplus::Font font(&family, S(size * 0.56f), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        const COLORREF colors[kTintCount] = {ui::kText, ui::kAccent, ui::kMuted};
        Gdiplus::SolidBrush brush(ui::C(colors[tint]));
        g.DrawString(text.c_str(), -1, &font, Gdiplus::PointF(x, y + S(size * 0.16f)), Gdiplus::StringFormat::GenericTypographic(), &brush);
        return;
    }
    const float k = S(size) / g_lego->line, overlap = g_lego->line * 0.05f;
    for (wchar_t c : text) {
        if (c <= 32) {
            x += g_lego->line * 0.28f * k;
            continue;
        }
        const auto it = g_lego->chars.find(c);
        if (it == g_lego->chars.end()) {
            x += g_lego->line * 0.3f * k;
            continue;
        }
        const LegoFont::Glyph& glyph = g_lego->glyphs[it->second];
        g.DrawImage(g_lego_atlas[tint].get(), Gdiplus::RectF(x, y, glyph.w * k, S(size)), glyph.x, glyph.y, glyph.w, g_lego->line, Gdiplus::UnitPixel);
        x += (glyph.w - overlap) * k;
    }
}

// A fonte ainda nao foi copiada do jogo: tools\setup\launcher_art.py em segundo plano (alguns segundos, uma vez).
void EnsureLegoFont() {
    static bool running = false;
    std::error_code ec;
    if (running || g_self_test || g_lego || g_game_dir.empty() || !fs::is_regular_file(fs::path(g_game_dir) / L"eboot.bin", ec)) {
        return;
    }
    if (fs::is_regular_file(g_root / L"assets" / L"launcher" / L"font.ft2", ec)) {
        LoadLegoFont();
        return;
    }
    running = true;
    const fs::path python = g_root / L"tools" / L"python" / L"python.exe";
    std::wstring command = (fs::is_regular_file(python, ec) ? L"\"" + python.wstring() + L"\"" : std::wstring(L"python")) + L" -I \"" +
                           (g_root / L"tools" / L"setup" / L"launcher_art.py").wstring() + L"\" --app0 \"" + g_game_dir + L"\"";
    if (!g_patch_dir.empty()) {
        command += L" --patch \"" + g_patch_dir + L"\"";
    }
    std::thread([command]() mutable {
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr,
                           g_root.c_str(), &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 120000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        PostMessageW(g_main, WM_APP_FONT, 0, 0);
    }).detach();
}

// ---- a tela (desenho do launcher do port de inFAMOUS Second Son, de Castlesea; ver o comeco do arquivo) ----
enum class Screen { kMain, kSettings };
Screen g_screen = Screen::kMain;
enum SettingsTab { kTabFiles, kTabDisplay, kTabGraphics, kTabGame, kTabTrophies, kTabAdvanced, kTabCount }; // 1.9.1: + GRAFICOS
int g_tab = kTabFiles;

enum Hot {
    kHotNone, kHotClose, kHotMinimize, kHotPlay, kHotMpPlay, kHotShaders, kHotPrepare, kHotSettings, kHotMods, kHotTools, kHotQuit,
    kHotBack, kHotTabs,
    kHotTab0 = 20, kHotRow0 = 100, kHotLeft0 = 200, kHotRight0 = 300
};
struct Spot {
    Gdiplus::RectF rect;
    int id;
};
std::vector<Spot> g_spots;
int g_hover = kHotNone;     // debaixo do mouse
int g_focus = kHotPlay;     // teclado / controle
bool g_pad_used = false;    // a ultima tecla veio do controle: as dicas mostram os botoes dele
bool g_animating = false;   // a barra de selecao ainda desliza / JOGAR pulsa: o timer redesenha
Gdiplus::RectF g_bar;       // a barra de selecao (desliza ate o item escolhido)
float g_bar_alpha = 0;
bool g_bar_placed = false;
ULONGLONG g_last_paint = 0;
float g_time = 0;

void Redraw() {
    if (g_main) InvalidateRect(g_main, nullptr, FALSE);
}

// ---- as linhas das Configuracoes ----
// kind: pasta (Enter abre o seletor), escolha (< valor >), acao (Enter abre algo)
enum class RowKind { kFolder, kChoice, kAction };
struct Row {
    int tab;
    RowKind kind;
    std::wstring label, hint, value;
    std::function<void(int)> change; // passo -1 / +1 (escolhas) ou 0 (Enter / clique)
};

std::wstring OnOff(bool on) { return on ? ui::T(L"Ligado", L"On") : ui::T(L"Desligado", L"Off"); }
void OpenNamesDialog();
void OpenMpDialog(); // 4.0
void OpenMpPlayDialog(); // 4.4.26: "Jogar multiplayer" no menu
void AskShaders();       // 4.4.26: pre-compilar shaders/pipelines
std::vector<std::wstring> ReadPlayerNames();

// As pastas de saves: assets\savedata0 (a do jogador, sempre) e as outras assets\savedata* com um Slot00 dentro
// (um save 100% convertido pelo LD PC Transfer, por exemplo). As copias de teste do desenvolvimento e os backups
// que o port faz (savedata_backup_*) ficam de fora.
std::vector<std::wstring> SaveFolders() {
    std::vector<std::wstring> folders{L"savedata0"};
    std::error_code ec;
    for (fs::directory_iterator it(g_root / L"assets", fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        const std::wstring name = it->path().filename().wstring();
        std::error_code status_ec;
        if (name.rfind(L"savedata", 0) == 0 && name != L"savedata0" && name.find(L"teste") == std::wstring::npos &&
            name.find(L"bench") == std::wstring::npos && name.find(L"backup") == std::wstring::npos &&
            fs::is_directory(it->path() / L"Slot00", status_ec)) {
            folders.push_back(name);
        }
    }
    return folders;
}

std::wstring SaveFolderLabel(const std::wstring& folder) {
    if (folder.size() <= 8 || folder.rfind(L"savedata", 0) != 0 || folder == L"savedata0")
        return ui::T(L"Os seus", L"Your saves");
    std::wstring label = folder.substr(8);
    while (!label.empty() && (label.front() == L'_' || label.front() == L'-')) label.erase(label.begin());
    return label == L"100" ? std::wstring(L"Save 100%") : label;
}

struct SettingsData {
    std::vector<std::wstring> saves{L"savedata0"};
    std::wstring player_names;
    int dlcs = 0;
    int trophies = 0;
};

SettingsData g_settings_data;

void RefreshSettingsData() {
    if (g_self_test) return;
    SettingsData data;
    data.saves = SaveFolders();
    data.dlcs = CountDlcs(g_dlc_dir);
    data.trophies = GetUnlockedTrophiesCount();
    for (const auto& name : ReadPlayerNames()) {
        if (name.empty()) continue;
        if (!data.player_names.empty()) data.player_names += L", ";
        data.player_names += name;
    }
    g_settings_data = std::move(data);
}

std::vector<Row> Rows() {
    std::vector<Row> rows;
    const auto toggle = [](bool& option) {
        return [&option](int) {
            option = !option;
            SaveSettings();
        };
    };
    // Arquivos
    rows.push_back({kTabFiles, RowKind::kFolder, ui::T(L"Pasta do jogo", L"Game folder"),
                    ui::T(L"O dump do PS4 (CUSA01176 ou CUSA00935). Enter: escolher.", L"Your PS4 dump (CUSA01176 or CUSA00935). Enter: choose."),
                    g_game_dir.empty() ? ui::T(L"Escolher...", L"Choose...") : g_game_dir, [](int) { BrowseGame(); }});
    rows.push_back({kTabFiles, RowKind::kFolder, ui::T(L"Pasta da atualização", L"Update folder"),
                    ui::T(L"Só se a 1.24 estiver separada (CUSA01176-patch).", L"Only if the 1.24 update is separate (CUSA01176-patch)."),
                    g_patch_dir.empty() ? ui::T(L"Nenhuma / junto do jogo", L"None / included in the game") : g_patch_dir, [](int) { BrowsePatch(); }});
    const int dlcs = g_settings_data.dlcs;
    rows.push_back({kTabFiles, RowKind::kFolder, ui::T(L"Pasta das DLCs", L"DLC folder"),
                    dlcs ? std::to_wstring(dlcs) + ui::T(L" DLCs encontradas. Enter: escolher.", L" DLCs found. Enter: choose.")
                         : ui::T(L"Uma subpasta por DLC (formato addcont do shadPS4).", L"One subfolder per DLC (shadPS4 addcont layout)."),
                    g_dlc_dir.empty() ? ui::T(L"Nenhuma", L"None") : g_dlc_dir, [](int) { BrowseDlc(); }});
    if (const auto& folders = g_settings_data.saves; folders.size() > 1) {
        rows.push_back({kTabFiles, RowKind::kChoice, L"Saves",
                        ui::T(L"Outra pasta em assets\\ (ex. um save 100%). A dos seus saves n\u00e3o muda.",
                              L"Another folder in assets\\ (e.g. a 100% save). Your own saves stay as they are."),
                        SaveFolderLabel(g_saves_value), [folders](int step) {
                            g_saves_value = Step(folders, g_saves_value, step, [](const std::wstring& f) { return f; });
                            SaveSettings();
                        }});
    }
    // Tela
    rows.push_back({kTabDisplay, RowKind::kChoice, ui::T(L"Resolução", L"Resolution"),
                    ui::T(L"O jogo é desenhado nessa resolução (ultrawide, 16:10 e 4:3 também).",
                          L"The game is drawn at this resolution (ultrawide, 16:10 and 4:3 too)."),
                    g_res_value == L"nativa" ? ui::T(L"Nativa (", L"Native (") + NativeResolution() + L")" : g_res_value,
                    [](int step) {
                        g_res_value = Step(kResolutions, g_res_value, step, [](const wchar_t* r) { return std::wstring(r); });
                        SaveSettings();
                    }});
    rows.push_back({kTabGraphics, RowKind::kChoice, ui::T(L"Escala de renderização", L"Render scale"),
                    ui::T(L"Acima de 100%: mais nitidez (supersampling). Abaixo: mais FPS.",
                          L"Above 100%: sharper (supersampling). Below: more FPS."),
                    g_scale_value + L"%", [](int step) {
                        g_scale_value = Step(kRenderScales, g_scale_value, step, [](const wchar_t* r) { return std::wstring(r); });
                        SaveSettings();
                    }});
    rows.push_back({kTabGraphics, RowKind::kChoice, L"Upscaler",
                    ui::T(L"Com escala abaixo de 100% ou resolução alvo maior. FSR 4 (FFX 2.4 / 4.1.2) ou Intel XeSS 3.0.",
                          L"With scale below 100% or higher target resolution. FSR 4 (FFX 2.4 / 4.1.2) or Intel XeSS 3.0."),
                    g_upscaler_value == L"off"    ? ui::T(L"Desligado (bilinear)", L"Off (bilinear)")
                    : g_upscaler_value == L"fsr1" ? std::wstring(L"AMD FSR 1.0")
                    : g_upscaler_value == L"fsr2" ? std::wstring(L"AMD FSR 2")
                    : g_upscaler_value == L"fsr3" ? std::wstring(L"AMD FSR 3")
                    : g_upscaler_value == L"fsr4" ? ui::T(L"AMD FSR 4 (mais novo)", L"AMD FSR 4 (newest)")
                                                  : std::wstring(L"Intel XeSS 3.0"),
                    [](int step) {
                        g_upscaler_value = Step(kUpscalers, g_upscaler_value, step, [](const wchar_t* r) { return std::wstring(r); });
                        SaveSettings();
                    }});
    rows.push_back({kTabGraphics, RowKind::kChoice, ui::T(L"Resolução alvo (upscale)", L"Target upscale resolution"),
                    ui::T(L"Resolução final que o FSR 2-4 / XeSS entrega na tela (também alterável em L3+R3).",
                          L"Final resolution targeted by FSR 2-4 / XeSS (also adjustable in L3+R3)."),
                    g_target_res_value == L"auto" ? ui::T(L"Automática (Janela)", L"Auto (Window)") : g_target_res_value,
                    [](int step) {
                        g_target_res_value = Step(kTargetResolutions, g_target_res_value, step, [](const wchar_t* r) { return std::wstring(r); });
                        SaveSettings();
                    }});
    rows.push_back({kTabDisplay, RowKind::kChoice, ui::T(L"Proporção", L"Aspect ratio"),
                    ui::T(L"Tela que não é 16:9: imagem inteira (mais campo de visão) ou com faixas.",
                          L"Screen that isn't 16:9: full picture (wider view) or with bars."),
                    g_aspect_value == L"16x9" ? ui::T(L"16:9 com faixas", L"16:9 with bars")
                                              : ui::T(L"Encher a tela", L"Fill the screen"),
                    [](int step) {
                        g_aspect_value = Step(kAspectModes, g_aspect_value, step, [](const wchar_t* r) { return std::wstring(r); });
                        SaveSettings();
                    }});
    rows.push_back({kTabGraphics, RowKind::kChoice, ui::T(L"Profundidade de campo", L"Depth of field"),
                    ui::T(L"Desligada: o cenário distante fica tão nítido quanto o que está perto.",
                          L"Off: distant scenery stays as sharp as what is up close."),
                    OnOff(g_opt_dof), toggle(g_opt_dof)});
    rows.push_back({kTabGraphics, RowKind::kChoice, L"Anti-aliasing",
                    ui::T(L"TAA: leve. FSR 3/4 AA ou Intel XeSS AA: anti-aliasing temporal em escala nativa.",
                          L"TAA: light. FSR 3/4 AA or Intel XeSS AA: temporal anti-aliasing at native scale."),
                    g_aa_value == L"taa"      ? std::wstring(L"TAA x16")
                    : g_aa_value == L"fsraa"  ? std::wstring(L"AMD FSR 3 AA")
                    : g_aa_value == L"fsraa4" ? ui::T(L"AMD FSR 4 AA (pesado)", L"AMD FSR 4 AA (heavy)")
                    : g_aa_value == L"xessaa" ? std::wstring(L"Intel XeSS Native AA")
                    : g_aa_value == L"spatial" ? ui::T(L"AA espacial", L"Spatial AA")
                                              : ui::T(L"Desligado", L"Off"),
                    [](int step) {
                        g_aa_value = Step(kAntiAliasing, g_aa_value, step, [](const wchar_t* r) { return std::wstring(r); });
                        SaveSettings();
                    }});
    rows.push_back({kTabGraphics, RowKind::kChoice, ui::T(L"Filtro de texturas", L"Texture filtering"),
                    ui::T(L"Anisotrópico: texturas nítidas de longe e de lado (chão, paredes, cenário distante).",
                          L"Anisotropic: sharp textures at a distance and at angles (floors, walls, far scenery)."),
                    g_anisotropy_value == L"0" ? ui::T(L"Padrão do jogo", L"Game default")
                                               : ui::T(L"Anisotrópico ", L"Anisotropic ") + g_anisotropy_value + L"x",
                    [](int step) {
                        g_anisotropy_value = Step(kAnisotropyLevels, g_anisotropy_value, step, [](const wchar_t* r) { return std::wstring(r); });
                        SaveSettings();
                    }});
    // HDR nativo: precisa do HDR do Windows ligado na tela do jogo (Win+Alt+B); sem ele o jogo fica em SDR
    rows.push_back({kTabGraphics, RowKind::kChoice, L"HDR",
                    ui::T(L"Precisa do HDR do Windows (Win+Alt+B). Luzes além do SDR; interface no branco.",
                          L"Needs Windows HDR (Win+Alt+B). Lights shine past SDR; UI stays at paper white."),
                    OnOff(g_opt_hdr), toggle(g_opt_hdr)});
    if (g_opt_hdr) {
        rows.push_back({kTabGraphics, RowKind::kChoice, ui::T(L"HDR: brilho máximo", L"HDR peak brightness"),
                        ui::T(L"O pico da sua tela, em nits (ex. 1000). As luzes mais fortes chegam até aqui.",
                              L"Your display's peak, in nits (e.g. 1000). The brightest lights reach this."),
                        std::to_wstring(g_hdr_peak) + L" nits", [](int step) {
                            const int size = (step > 0 ? g_hdr_peak >= 2000 : g_hdr_peak > 2000) ? 250 : 50; // 50 ate 2000, depois 250
                            g_hdr_peak = std::clamp((g_hdr_peak + step * size) / 50 * 50, 400, 10000);
                            SaveSettings();
                        }});
        rows.push_back({kTabGraphics, RowKind::kChoice, ui::T(L"HDR: branco do papel", L"HDR paper white"),
                        ui::T(L"Brilho da interface, dos textos e do branco do SDR, em nits (200 é o comum).",
                              L"Brightness of the UI, text and SDR white, in nits (200 is typical)."),
                        std::to_wstring(g_hdr_paper_white) + L" nits", [](int step) {
                            g_hdr_paper_white = std::clamp((g_hdr_paper_white + step * 10) / 10 * 10, 80, 500);
                            SaveSettings();
                        }});
    }
    rows.push_back({kTabDisplay, RowKind::kChoice, ui::T(L"Tela cheia", L"Fullscreen"),
                    ui::T(L"Sem bordas. F11 alterna dentro do jogo.", L"Borderless. F11 switches in game."), OnOff(g_opt_fullscreen), toggle(g_opt_fullscreen)});
    rows.push_back({kTabDisplay, RowKind::kChoice, ui::T(L"Taxa de quadros", L"Frame rate"),
                    ui::T(L"30 = o do PS4. Desbloqueado: até os Hz do monitor. Sem VSync: mais FPS, imagem pode rasgar.",
                          L"30 = the PS4's. Unlocked: up to the monitor's Hz. No VSync: more FPS, may tear."),
                    g_fps_value == L"livre"             ? ui::T(L"Desbloqueado", L"Unlocked")
                    : g_fps_value == L"livre_sem_vsync" ? ui::T(L"Desbloqueado sem VSync", L"Unlocked, no VSync")
                                                        : g_fps_value + L" FPS", [](int step) {
                        g_fps_value = Step(kFpsModes, g_fps_value, step, [](const wchar_t* r) { return std::wstring(r); });
                        SaveSettings();
                    }});
    static const wchar_t* const kBlankFreqs[] = {L"900", L"600", L"300", L"120", L"60"};
    rows.push_back({kTabDisplay, RowKind::kChoice, ui::T(L"Frequência de blank (vblank)", L"Blank frequency (vblank)"),
                    ui::T(L"900 Hz: máxima fluidez e menor latência de quadros (padrão recomendado).",
                          L"900 Hz: maximum smoothness and lowest frame latency (recommended default)."),
                    g_blank_frequency_value == L"600" ? std::wstring(L"600 Hz") :
                    g_blank_frequency_value == L"300" ? std::wstring(L"300 Hz") :
                    g_blank_frequency_value == L"120" ? std::wstring(L"120 Hz") :
                    g_blank_frequency_value == L"60"  ? std::wstring(L"60 Hz") :
                    ui::T(L"900 Hz (Recomendado)", L"900 Hz (Recommended)"),
                    [](int step) {
                        g_blank_frequency_value = Step(kBlankFreqs, g_blank_frequency_value, step, [](const wchar_t* s) { return std::wstring(s); });
                        SaveSettings();
                    }});
    rows.push_back({kTabDisplay, RowKind::kChoice, ui::T(L"Bibliotecas de pipeline (GPL)", L"Pipeline libraries (GPL)"),
                    ui::T(L"Automático: ligado na NVIDIA / Intel, desligado na AMD (pode deixar a tela preta).",
                          L"Automatic: on for NVIDIA / Intel, off for AMD (may give a black screen)."),
                    ui::T(CurrentGpl().pt, CurrentGpl().en), [](int step) {
                        g_gpl_value = Step(kGplChoices, g_gpl_value, step, [](const IconChoice& c) { return std::wstring(c.code); });
                        SaveSettings();
                    }});
    // Jogo
    rows.push_back({kTabGame, RowKind::kChoice, ui::T(L"Idioma", L"Language"),
                    ui::T(L"Do jogo e do port. Fora pt / en o port fala inglês.", L"For the game and the port."),
                    ui::T(CurrentLanguage().pt, CurrentLanguage().en), [](int step) {
                        g_lang_value = Step(kLanguages, g_lang_value, step, [](const Language& l) { return std::wstring(l.code); });
                        SaveSettings();
                    }});
    const DubState dub = ReadDubState();
    const std::wstring dub_value = g_busy && g_task == Task::kDub ? ui::T(L"Alterando...", L"Working...") :
        dub == DubState::kPending ? ui::T(L"Restaurar", L"Restore") : OnOff(dub == DubState::kOn);
    rows.push_back({kTabGame, RowKind::kChoice, ui::T(L"Dublagem PT-BR", L"Brazilian Portuguese dub"),
                    ui::T(L"Instala a dublagem v4 em segundo plano. Desligar restaura as vozes originais.",
                          L"Installs the v4 dub in the background. Switching it off restores the original voices."),
                    dub_value, [](int) { ToggleDub(); }});
    rows.push_back({kTabGame, RowKind::kChoice, ui::T(L"Ícones dos botões", L"Button icons"),
                    ui::T(L"Automático: pelo controle ligado ou pelo teclado, o que você usou por último.",
                          L"Automatic: from the controller or the keyboard, whichever you used last."), ui::T(CurrentIcons().pt, CurrentIcons().en),
                    [](int step) {
                        g_icons_value = Step(kIconChoices, g_icons_value, step, [](const IconChoice& c) { return std::wstring(c.code); });
                        SaveSettings();
                    }});
    rows.push_back({kTabGame, RowKind::kChoice, ui::T(L"Pular cutscenes", L"Skip cutscenes"),
                    ui::T(L"Qualquer cutscene pode ser pulada, mesmo sem 100%.", L"Any cutscene can be skipped, even without 100%."), OnOff(g_opt_skip),
                    toggle(g_opt_skip)});
    rows.push_back({kTabGame, RowKind::kChoice, ui::T(L"Abrir o Toy Pad clássico com o jogo", L"Start classic Toy Pad with the game"),
                    ui::T(L"O catálogo inicia em segundo plano com o jogo.", L"The catalog starts with the game in the background."), OnOff(g_opt_toypad), toggle(g_opt_toypad)});
    rows.push_back({kTabGame, RowKind::kChoice, ui::T(L"Interface do Toy Pad", L"Toy Pad interface"),
                    ui::T(L"No catálogo, Select ou Ctrl+L nas partidas.", L"In catalog mode, press Back or Ctrl+L in game."),
                    g_toypad_catalog ? ui::T(L"Catálogo", L"Catalog") : ui::T(L"Clássica", L"Classic"), [](int) {
                        g_toypad_catalog = !g_toypad_catalog;
                        if (!g_toypad_catalog) {
                            if (HWND panel = FindWindowW(toypad_catalog::kWindowClass, nullptr))
                                PostMessageW(panel, WM_CLOSE, 0, 0);
                        }
                        SaveSettings();
                    }});
    rows.push_back({kTabGame, RowKind::kChoice, ui::T(L"Multiplayer online (alfa)", L"Online multiplayer (alpha)"),
                    ui::T(L"Amigos da mesma sala aparecem no seu jogo. Desligado: nada muda.",
                          L"Friends in the same room show up in your game. Off: nothing changes."),
                    OnOff(g_opt_mp), [](int) {
                        g_opt_mp = !g_opt_mp;
                        SaveSettings();
                        WakeMpServer();
                    }});
    rows.push_back({kTabGame, RowKind::kAction, ui::T(L"Sala do multiplayer", L"Multiplayer room"),
                    ui::T(L"Código da sala, seu nome e o servidor. Enter: editar.", L"Room code, your name and the server. Enter: edit."),
                    g_mp_room.empty() ? ui::T(L"Nenhuma", L"None") : g_mp_room, [](int) { OpenMpDialog(); }});
    const auto& names = g_settings_data.player_names;
    rows.push_back({kTabGame, RowKind::kAction, ui::T(L"Apelidos dos jogadores", L"Player nicknames"),
                    ui::T(L"O nome no lugar de Player1, Player2... Enter: editar.", L"The name shown instead of Player1, Player2... Enter: edit."),
                    names.empty() ? ui::T(L"Padrão", L"Default") : names, [](int) { OpenNamesDialog(); }});
    // Conquistas
    const int unlocked_cnt = g_settings_data.trophies;
    const int pct_cnt = (unlocked_cnt * 100) / 78;
    std::wstring progress_str = std::to_wstring(unlocked_cnt) + L" / 78 (" + std::to_wstring(pct_cnt) + L"%)";
    rows.push_back({kTabTrophies, RowKind::kAction, ui::T(L"Progresso geral", L"Overall progress"),
                    ui::T(L"Total de conquistas desbloqueadas no save atual. Enter: ver lista.",
                          L"Total achievements unlocked in current save. Enter: view list."),
                    progress_str, [](int) { OpenTrophiesDialog(); }});

    // 3.0: os mesmos estilos de hle/trophy_popup (kStyleKeys)
    static const wchar_t* const kPopupStyles[] = {L"ps5", L"ps4", L"ps3", L"xbox", L"xbox360", L"wiiu", L"steam", L"switch"};
    rows.push_back({kTabTrophies, RowKind::kChoice, ui::T(L"Estilo do pop-up", L"Pop-up style"),
                    ui::T(L"O aviso de conquista no visual de cada console (o menu F1 do jogo mostra uma prévia).",
                          L"The achievement alert in the look of each console (the in-game F1 menu shows a preview)."),
                    g_popup_style_value == L"ps4"     ? std::wstring(L"PlayStation 4") :
                    g_popup_style_value == L"ps3"     ? std::wstring(L"PlayStation 3") :
                    g_popup_style_value == L"xbox"    ? std::wstring(L"Xbox One") :
                    g_popup_style_value == L"xbox360" ? std::wstring(L"Xbox 360") :
                    g_popup_style_value == L"wiiu"    ? std::wstring(L"Wii U") :
                    g_popup_style_value == L"steam"   ? std::wstring(L"Steam") :
                    g_popup_style_value == L"switch"  ? std::wstring(L"Nintendo Switch") :
                    std::wstring(L"PlayStation 5"),
                    [](int step) {
                        g_popup_style_value = Step(kPopupStyles, g_popup_style_value, step, [](const wchar_t* s) { return std::wstring(s); });
                        SaveSettings();
                    }});

    static const wchar_t* const kTrophySounds[] = {L"auto", L"playstation", L"xbox", L"steam", L"desligado"};
    rows.push_back({kTabTrophies, RowKind::kChoice, ui::T(L"Som de conquista", L"Trophy sound"),
                    ui::T(L"Automático: o som do console do pop-up (toca prévia ao trocar).",
                          L"Automatic: popup console sound (plays preview on change)."),
                    g_trophy_sound_value == L"playstation" ? std::wstring(L"PlayStation") :
                    g_trophy_sound_value == L"xbox" ? std::wstring(L"Xbox") :
                    g_trophy_sound_value == L"steam" ? std::wstring(L"Steam") :
                    (g_trophy_sound_value == L"desligado" || g_trophy_sound_value == L"off") ? ui::T(L"Desligado", L"Off") :
                    ui::T(L"Automático", L"Automatic"),
                    [](int step) {
                        if (g_trophy_sound_value == L"off") g_trophy_sound_value = L"desligado";
                        g_trophy_sound_value = Step(kTrophySounds, g_trophy_sound_value, step, [](const wchar_t* s) { return std::wstring(s); });
                        SaveSettings();
                        if (!g_self_test) {
                            std::wstring sound_to_play = g_trophy_sound_value;
                            if (sound_to_play == L"auto") {
                                sound_to_play = (g_popup_style_value.rfind(L"xbox", 0) == 0) ? L"xbox" :
                                                (g_popup_style_value == L"steam") ? L"steam" : L"playstation";
                            }
                            trophy_sound::PlayW(sound_to_play, g_root);
                        }
                    }});

    rows.push_back({kTabTrophies, RowKind::kAction, ui::T(L"Lista de conquistas", L"Achievement list"),
                    ui::T(L"Visualiza todas as 78 conquistas, graus e requisitos. Enter: abrir.",
                          L"View all 78 achievements, tiers and requirements. Enter: open."),
                    ui::T(L"Ver lista (78)...", L"View list (78)..."),
                    [](int) { OpenTrophiesDialog(); }});

    rows.push_back({kTabTrophies, RowKind::kAction, ui::T(L"Reiniciar conquistas", L"Reset achievements"),
                    ui::T(L"Limpa todas as conquistas para recomeçar do zero. Enter: reiniciar.",
                          L"Reset all achievements back to locked. Enter: reset."),
                    ui::T(L"Reiniciar...", L"Reset..."),
                    [](int) { ResetTrophiesAction(); }});
    // Avancado
    rows.push_back({kTabAdvanced, RowKind::kChoice, ui::T(L"Contador de desempenho (F10)", L"Performance overlay (F10)"),
                    ui::T(L"FPS, tempo de quadro, CPU / GPU e memória no jogo.", L"FPS, frame time, CPU / GPU and memory in game."), OnOff(g_opt_overlay),
                    toggle(g_opt_overlay)});
    if (IsProcessorFeaturePresent(41)) { // PF_AVX512F_INSTRUCTIONS_AVAILABLE
        rows.push_back({kTabAdvanced, RowKind::kChoice, ui::T(L"Otimizações AVX-512", L"AVX-512 optimizations"),
                        ui::T(L"Usa as instruções AVX-512 da sua CPU ao carregar áreas e abrir o jogo.",
                              L"Uses your CPU's AVX-512 instructions when loading areas and starting the game."),
                        OnOff(g_opt_avx512), toggle(g_opt_avx512)});
    }
    rows.push_back({kTabAdvanced, RowKind::kChoice, ui::T(L"Mostrar o console", L"Show console"),
                    ui::T(L"Desligado: o log vai para build\\logs\\sessao_*.log.", L"Off: the log goes to build\\logs\\sessao_*.log."), OnOff(g_opt_console),
                    toggle(g_opt_console)});
    return rows;
}

const wchar_t* TabName(int tab) {
    switch (tab) {
    case kTabFiles: return ui::T(L"ARQUIVOS", L"FILES");
    case kTabDisplay: return ui::T(L"TELA", L"DISPLAY");
    case kTabGraphics: return ui::T(L"GRÁFICOS", L"GRAPHICS");
    case kTabGame: return ui::T(L"JOGO", L"GAME");
    case kTabTrophies: return ui::T(L"CONQUISTAS", L"ACHIEVEMENTS");
    default: return ui::T(L"AVANÇADO", L"ADVANCED");
    }
}

bool NeedsPrepare() { return !Prepared() || !AotReady(); }
bool Enabled(int id) {
    if (g_busy) return id == kHotQuit || id == kHotClose || id == kHotMinimize;
    if (id == kHotPlay) return GameFolderOk();
    if (id == kHotMpPlay) return GameFolderOk() && Prepared();
    if (id == kHotShaders) return GameFolderOk() && Prepared();
    if (id == kHotPrepare) return GameFolderOk();
    return true;
}

// Os itens que o foco percorre, de cima para baixo, na tela atual.
std::vector<int> FocusOrder() {
    std::vector<int> order;
    if (g_screen == Screen::kMain) {
        order.push_back(kHotPlay);
        order.push_back(kHotMpPlay);
        order.push_back(kHotShaders);
        if (NeedsPrepare()) order.push_back(kHotPrepare);
        order.insert(order.end(), {kHotSettings, kHotMods, kHotTools, kHotQuit});
    } else {
        order.push_back(kHotTabs);
        const std::vector<Row> rows = Rows();
        for (size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].tab == g_tab) order.push_back(kHotRow0 + int(i));
        }
        order.push_back(kHotBack);
    }
    return order;
}

void FixFocus() {
    const auto order = FocusOrder();
    if (std::find(order.begin(), order.end(), g_focus) == order.end()) g_focus = order.front();
}

float Approach(float cur, float target, float dt, float speed) { return target + (cur - target) * std::exp(-speed * dt); }

// ---- o fundo: a arte do jogo (sce_sys\pic1.png) a direita, escurecida para a esquerda; refeito so quando muda ----
std::unique_ptr<Gdiplus::Bitmap> g_backdrop;
void ResetBackdrop() { g_backdrop.reset(); }

void BuildBackdrop(int width, int height) {
    g_backdrop = std::make_unique<Gdiplus::Bitmap>(width, height, PixelFormat32bppPARGB);
    Gdiplus::Graphics g(g_backdrop.get());
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.Clear(Gdiplus::Color(255, 7, 9, 18));
    const float bar = float(S(kBar));
    if (g_art) {
        const float iw = float(g_art->GetWidth()), ih = float(g_art->GetHeight());
        const float area = height - bar, k = std::max(width / iw, area / ih);
        g.DrawImage(g_art.get(), Gdiplus::RectF(width - iw * k, bar + (area - ih * k) / 2, iw * k, ih * k));
    }
    Gdiplus::LinearGradientBrush shade(Gdiplus::PointF(0, 0), Gdiplus::PointF(width * 0.62f, 0), Gdiplus::Color(250, 6, 8, 16),
                                       Gdiplus::Color(0, 6, 8, 16));
    const Gdiplus::REAL positions[] = {0.0f, 0.45f, 1.0f};
    const Gdiplus::Color colors[] = {Gdiplus::Color(245, 6, 8, 16), Gdiplus::Color(205, 6, 8, 16), Gdiplus::Color(0, 6, 8, 16)};
    shade.SetInterpolationColors(colors, positions, 3);
    shade.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
    g.FillRectangle(&shade, Gdiplus::RectF(0, bar, width * 0.62f + 1, float(height)));
    Gdiplus::LinearGradientBrush floor(Gdiplus::PointF(0, height * 0.70f), Gdiplus::PointF(0, float(height)), Gdiplus::Color(0, 0, 0, 0),
                                       Gdiplus::Color(200, 0, 0, 0));
    floor.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
    g.FillRectangle(&floor, Gdiplus::RectF(0, height * 0.70f, float(width), height * 0.30f + 1));
    Gdiplus::SolidBrush title(Gdiplus::Color(235, 5, 6, 12));
    g.FillRectangle(&title, Gdiplus::RectF(0, 0, float(width), bar));
}

// Texto comum (Segoe UI) numa caixa; reticencias no fim se nao couber.
void PlainText(Gdiplus::Graphics& g, const std::wstring& text, Gdiplus::RectF box, float size, COLORREF color, bool bold = false,
               Gdiplus::StringAlignment align = Gdiplus::StringAlignmentNear, bool wrap = false, BYTE alpha = 255, bool path = false) {
    Gdiplus::FontFamily family(L"Segoe UI");
    Gdiplus::Font font(&family, S(size), bold ? Gdiplus::FontStyleBold : Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::StringFormat format;
    format.SetAlignment(align);
    format.SetTrimming(path ? Gdiplus::StringTrimmingEllipsisPath : Gdiplus::StringTrimmingEllipsisCharacter); // caminho: corta no meio
    if (!wrap) format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    Gdiplus::SolidBrush brush(ui::C(color, alpha));
    g.DrawString(text.c_str(), -1, &font, box, &format, &brush);
}

Gdiplus::RectF U(float x, float y, float w, float h) { return Gdiplus::RectF(float(S(x)), float(S(y)), float(S(w)), float(S(h))); }

bool BarItem(int id) {
    return id == kHotMpPlay || id == kHotShaders || id == kHotPrepare || id == kHotSettings || id == kHotMods || id == kHotTools ||
           id == kHotQuit || id == kHotBack || id == kHotTabs ||
           (id >= kHotRow0 && id < kHotLeft0);
}

void Paint(Gdiplus::Graphics& g, int width, int height) {
    const ULONGLONG now = GetTickCount64();
    const float dt = g_last_paint ? std::clamp((now - g_last_paint) / 1000.0f, 0.0f, 0.05f) : 0.0f;
    g_last_paint = now;
    g_time += dt;
    g_animating = false;
    auto ease = [&](float& v, float target, float speed) {
        v = Approach(v, target, dt, speed);
        if (std::fabs(v - target) > 0.002f * ui::g_scale) g_animating = true;
        else v = target;
    };
    if (!g_backdrop || int(g_backdrop->GetWidth()) != width || int(g_backdrop->GetHeight()) != height) {
        BuildBackdrop(width, height);
    }
    g.DrawImage(g_backdrop.get(), 0, 0, width, height);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    FixFocus();
    const std::vector<Spot> previous = g_spots;
    g_spots.clear();

    // barra de titulo: nome, minimizar e fechar
    PlainText(g, L"LEGO DIMENSIONS PC", U(14, 7, 400, 18), 11.5f, ui::kMuted);
    for (int id : {kHotMinimize, kHotClose}) {
        const Gdiplus::RectF box = U(id == kHotClose ? kW - 46 : kW - 92, 0, 46, kBar);
        if (g_hover == id) {
            Gdiplus::SolidBrush hl(id == kHotClose ? Gdiplus::Color(255, 196, 43, 28) : Gdiplus::Color(40, 255, 255, 255));
            g.FillRectangle(&hl, box);
        }
        Gdiplus::Pen pen(ui::C(ui::kText), float(S(1.2f)));
        const float cx = box.X + box.Width / 2, cy = box.Y + box.Height / 2, r = float(S(5));
        if (id == kHotClose) {
            g.DrawLine(&pen, cx - r, cy - r, cx + r, cy + r);
            g.DrawLine(&pen, cx - r, cy + r, cx + r, cy - r);
        } else {
            g.DrawLine(&pen, cx - r, cy, cx + r, cy);
        }
        g_spots.push_back({box, id});
    }

    // a barra de selecao, atras dos itens (no lugar do quadro anterior)
    {
        const int target = g_hover != kHotNone && BarItem(g_hover) ? g_hover : g_focus;
        const Spot* spot = nullptr;
        for (const auto& s : previous) {
            if (s.id == target && BarItem(target)) spot = &s;
        }
        if (spot) {
            if (!g_bar_placed || g_bar_alpha < 0.01f) {
                g_bar = spot->rect;
                g_bar_placed = true;
            }
            ease(g_bar.X, spot->rect.X, 18.0f);
            ease(g_bar.Y, spot->rect.Y, 18.0f);
            ease(g_bar.Width, spot->rect.Width, 18.0f);
            ease(g_bar.Height, spot->rect.Height, 18.0f);
        }
        const float before = g_bar_alpha;
        g_bar_alpha = Approach(g_bar_alpha, spot ? 1.0f : 0.0f, dt, 14.0f);
        if (std::fabs(g_bar_alpha - before) > 0.002f) g_animating = true;
        if (g_bar_alpha > 0.01f) {
            Gdiplus::SolidBrush hl(Gdiplus::Color(BYTE(40 * g_bar_alpha), 255, 255, 255));
            g.FillRectangle(&hl, g_bar);
            Gdiplus::SolidBrush mark(ui::C(ui::kAccent, BYTE(255 * g_bar_alpha)));
            g.FillRectangle(&mark, Gdiplus::RectF(g_bar.X, g_bar.Y, float(S(4)), g_bar.Height));
        }
    }

    const float left = 78;
    const bool settings = g_screen == Screen::kSettings;
    // titulo com a fonte do jogo: LEGO pequeno, DIMENSIONS grande e amarelo (menor nas Configuracoes)
    float y = kBar + (settings ? 22.0f : 44.0f);
    LegoText(g, L"LEGO", float(S(left)), float(S(y)), settings ? 22.0f : 34.0f, kTintWhite);
    y += settings ? 18.0f : 28.0f;
    LegoText(g, L"DIMENSIONS", float(S(left - 3)), float(S(y)), settings ? 40.0f : 66.0f, kTintYellow);
    y += settings ? 44.0f : 70.0f;
    PlainText(g, std::wstring(ui::T(L"PORT PARA PC  ·  ", L"PC PORT  ·  ")) + g_version + ui::T(L" (ALFA)", L" (ALPHA)"), U(left + 2, y, 400, 20), 12.5f, ui::kMuted);

    const auto menu_item = [&](const std::wstring& text, int id, float at) {
        const bool lit = (g_focus == id || g_hover == id) && Enabled(id);
        LegoText(g, text, float(S(left + 18 + (lit ? 4 : 0))), float(S(at + 3)), 30.0f, !Enabled(id) ? kTintDim : lit ? kTintYellow : kTintWhite);
        g_spots.push_back({U(left, at, 300, 40), id});
    };

    if (!settings) {
        // JOGAR: barra amarela com o triangulo; brilha devagar quando escolhido
        const float play_y = kBar + 170; // 4.4.33: subiu um pouco para a lista inteira caber (SAIR estava cortado)
        const bool lit = (g_focus == kHotPlay || g_hover == kHotPlay) && Enabled(kHotPlay);
        Gdiplus::RectF play = U(left, play_y, 270, 54);
        if (lit) {
            const float pulse = 0.55f + 0.45f * std::sin(g_time * 3.2f);
            for (int i = 3; i >= 1; --i) {
                Gdiplus::SolidBrush glow(Gdiplus::Color(BYTE(24 * pulse * (4 - i)), 255, 205, 60));
                const float e = float(S(4.0f * i));
                g.FillRectangle(&glow, Gdiplus::RectF(play.X - e, play.Y - e, play.Width + 2 * e, play.Height + 2 * e));
            }
            if (GetForegroundWindow() == g_main) g_animating = true;
        }
        Gdiplus::SolidBrush play_brush(Enabled(kHotPlay) ? ui::C(lit ? RGB(255, 216, 70) : ui::kAccent) : Gdiplus::Color(255, 90, 80, 40));
        g.FillRectangle(&play_brush, play);
        const float ty = play.Y + play.Height / 2;
        Gdiplus::SolidBrush dark(Gdiplus::Color(255, 20, 16, 4));
        Gdiplus::PointF tri[3] = {Gdiplus::PointF(play.X + S(24), ty - S(10)), Gdiplus::PointF(play.X + S(24), ty + S(10)),
                                  Gdiplus::PointF(play.X + S(42), ty)};
        g.FillPolygon(&dark, tri, 3);
        LegoText(g, ui::T(L"JOGAR", L"PLAY"), play.X + S(60), ty - S(17), 34.0f, kTintWhite);
        g_spots.push_back({play, kHotPlay});
        // 4.4.27: "MULTIPLAYER" logo abaixo do JOGAR, no mesmo estilo dos itens de baixo (sem fundo, texto branco e
        // amarelo so quando escolhido) e com um respiro maior depois da barra do JOGAR.
        // 4.4.33: espacamento de 44 (antes 48) para a lista caber na janela mesmo quando a linha PREPARAR aparece
        constexpr float kItemGap = 44.0f;
        float at = play_y + 74;
        menu_item(L"MULTIPLAYER", kHotMpPlay, at);
        at += kItemGap;
        menu_item(ui::T(L"PRÉ-COMPILAR SHADERS", L"PRECOMPILE SHADERS"), kHotShaders, at);
        at += kItemGap;
        if (NeedsPrepare()) {
            menu_item(ui::T(L"PREPARAR", L"PREPARE"), kHotPrepare, at);
            at += kItemGap;
        }
        menu_item(ui::T(L"CONFIGURAÇÕES", L"SETTINGS"), kHotSettings, at);
        menu_item(L"MODS", kHotMods, at + kItemGap);
        menu_item(ui::T(L"FERRAMENTAS", L"TOOLS"), kHotTools, at + 2 * kItemGap);
        menu_item(ui::T(L"SAIR", L"QUIT"), kHotQuit, at + 3 * kItemGap);

        // painel a direita: situacao, o passo atual, progresso e as ultimas linhas do log
        const Gdiplus::RectF panel = U(560, kBar + 60, 372, 410);
        Gdiplus::SolidBrush panel_bg(Gdiplus::Color(215, 8, 10, 18));
        g.FillRectangle(&panel_bg, panel);
        Gdiplus::Pen panel_pen(ui::C(ui::kAccent, 200), float(S(1)));
        g.DrawRectangle(&panel_pen, panel);
        LegoText(g, ui::T(L"SITUAÇÃO", L"STATUS"), panel.X + S(16), panel.Y + S(10), 22.0f, kTintYellow);
        float sy = kBar + 60 + 44;
        for (const auto& [text, color] : std::vector<std::pair<std::wstring, COLORREF>>{
                 {g_status.game, g_status.game_c}, {g_status.patch, g_status.patch_c}, {g_status.dlcs, g_status.dlcs_c}, {g_status.shaders, g_status.shaders_c}}) {
            Gdiplus::SolidBrush dot(ui::C(color));
            g.FillEllipse(&dot, U(576, sy + 6, 9, 9));
            PlainText(g, text, U(594, sy, 326, 22), 13.5f, ui::kText);
            sy += 26;
        }
        PlainText(g, g_step, U(576, sy + 8, 340, 58), 13.0f, ui::kMuted, false, Gdiplus::StringAlignmentNear, true);
        sy += 70;
        if (g_busy) {
            ui::Progress(g, RECT{S(576), S(sy), S(870), S(sy + 7)}, g_pct);
            PlainText(g, std::to_wstring(g_pct) + L"%", U(876, sy - 7, 44, 20), 12.0f, ui::kMuted, false, Gdiplus::StringAlignmentFar);
            sy += 22;
        }
        Gdiplus::Pen line(Gdiplus::Color(60, 255, 255, 255), float(S(1)));
        g.DrawLine(&line, float(S(576)), float(S(sy)), float(S(916)), float(S(sy)));
        sy += 8;
        const int room = int((kBar + 60 + 410 - 10 - sy) / 17);
        const size_t first = g_log_lines.size() > size_t(std::max(room, 0)) ? g_log_lines.size() - room : 0;
        for (size_t i = first; i < g_log_lines.size(); ++i, sy += 17) {
            PlainText(g, g_log_lines[i], U(576, sy, 340, 17), 11.0f, ui::kMuted);
        }
    } else {
        // abas
        float tx = left;
        const float ty = kBar + 128;
        static float underline_x = 0, underline_w = 0;
        // 4.4.33: a faixa das abas entra na lista ANTES das abas: o teste de clique percorre de tras para frente, e
        // antes a faixa (que cobre tudo e troca para a proxima aba) vencia qualquer clique numa aba especifica.
        float strip_end = left;
        for (int t = 0; t < kTabCount; ++t) {
            strip_end += LegoTextWidth(g, TabName(t), 22.0f) / ui::g_scale + 34;
        }
        g_spots.push_back({U(left - 10, ty - 6, strip_end - left - 34 + 10, 34), kHotTabs});
        for (int t = 0; t < kTabCount; ++t) {
            const float w = LegoTextWidth(g, TabName(t), 22.0f) / ui::g_scale;
            const bool hot = g_hover == kHotTab0 + t;
            LegoText(g, TabName(t), float(S(tx)), float(S(ty)), 22.0f, t == g_tab ? kTintYellow : hot ? kTintWhite : kTintDim);
            if (t == g_tab) {
                if (underline_w == 0) {
                    underline_x = tx;
                    underline_w = w;
                }
                ease(underline_x, tx, 16.0f);
                ease(underline_w, w, 16.0f);
            }
            g_spots.push_back({U(tx - 6, ty - 4, w + 12, 30), kHotTab0 + t});
            tx += w + 34;
        }
        // (a faixa das abas agora entra antes delas - ver o inicio deste bloco)
        Gdiplus::SolidBrush underline(ui::C(ui::kAccent));
        g.FillRectangle(&underline, U(underline_x, ty + 27, underline_w, 2.5f));
        PlainText(g, g_pad_used ? L"LB / RB" : ui::T(L"← / →", L"← / →"), U(tx, ty + 4, 120, 20), 12.0f, ui::kMuted);
        // linhas num painel escuro (a arte fica atras): rotulo e dica a esquerda, < valor > a direita
        const Gdiplus::RectF panel = U(60, kBar + 160, 846, 316);
        Gdiplus::SolidBrush panel_bg(Gdiplus::Color(225, 8, 10, 18));
        g.FillRectangle(&panel_bg, panel);
        Gdiplus::Pen panel_pen(ui::C(ui::kAccent, 200), float(S(1)));
        g.DrawRectangle(&panel_pen, panel);
        std::vector<size_t> tab_rows;
        const std::vector<Row> rows = Rows();
        for (size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].tab == g_tab) tab_rows.push_back(i);
        }
        const float row_spacing = tab_rows.size() > 5 ? (280.0f / float(tab_rows.size())) : 58.0f;
        const bool compact = row_spacing < 40.0f;
        float ry = kBar + 176;
        for (size_t idx : tab_rows) {
            const Row& row = rows[idx];
            const int id = kHotRow0 + int(idx);
            const bool lit = g_focus == id || g_hover == id || g_hover == kHotLeft0 + int(idx) || g_hover == kHotRight0 + int(idx);
            LegoText(g, row.label, float(S(left + 8 + (lit ? 4 : 0))), float(S(ry + 2)), compact ? 21.0f : 24.0f, kTintWhite);
            PlainText(g, row.hint, U(left + 10, ry + (compact ? 22 : 28), 470, compact ? 13 : 18), 11.5f, ui::kMuted);
            g_spots.push_back({U(left - 10, ry - 4, 812, std::min(54.0f, row_spacing)), id});
            if (row.kind == RowKind::kChoice) {
                const float vw = LegoTextWidth(g, row.value, 22.0f) / ui::g_scale;
                LegoText(g, row.value, float(S(727 - vw / 2)), float(S(ry + 9)), 22.0f, kTintYellow);
                for (int side = 0; side < 2; ++side) {
                    const Gdiplus::RectF arrow = U(side ? 830 : 594, ry + 4, 30, std::min(34.0f, row_spacing - 8));
                    const bool hot = g_hover == (side ? kHotRight0 : kHotLeft0) + int(idx);
                    Gdiplus::SolidBrush brush(ui::C(hot || lit ? ui::kAccent : ui::kMuted));
                    const float cx = arrow.X + arrow.Width / 2, cy = arrow.Y + arrow.Height / 2, r = float(S(6));
                    Gdiplus::PointF tri[3] = {Gdiplus::PointF(cx + (side ? -r / 2 : r / 2), cy - r), Gdiplus::PointF(cx + (side ? -r / 2 : r / 2), cy + r),
                                              Gdiplus::PointF(cx + (side ? r : -r), cy)};
                    g.FillPolygon(&brush, tri, 3);
                    g_spots.push_back({arrow, (side ? kHotRight0 : kHotLeft0) + int(idx)});
                }
            } else {
                PlainText(g, row.value, U(560, ry + 13, 300, 22), 13.0f, ui::kAccent, true, Gdiplus::StringAlignmentFar, false, 255,
                          row.kind == RowKind::kFolder);
            }
            ry += row_spacing;
        }
        menu_item(ui::T(L"VOLTAR", L"BACK"), kHotBack, kH - 92);
    }

    // dicas das teclas, embaixo a direita
    const std::wstring hints = g_pad_used ? ui::T(L"A  Escolher      B  Voltar      Start  Jogar", L"A  Select      B  Back      Start  Play")
                                          : ui::T(L"Enter  Escolher      Esc  Voltar      ← →  Valor", L"Enter  Select      Esc  Back      ← →  Value");
    PlainText(g, hints, U(kW - 520, kH - 28, 500, 20), 12.0f, ui::kMuted, false, Gdiplus::StringAlignmentFar);
}

int HitTest(int x, int y) {
    for (auto it = g_spots.rbegin(); it != g_spots.rend(); ++it) {
        if (it->rect.Contains(float(x), float(y))) return it->id;
    }
    return kHotNone;
}

// Menu do Windows logo abaixo de um item da tela; devolve o escolhido ou 0.
POINT BelowSpot(int id) {
    POINT at{S(78), S(300)};
    for (const auto& s : g_spots) {
        if (s.id == id) at = POINT{LONG(s.rect.X + S(18)), LONG(s.rect.GetBottom())};
    }
    ClientToScreen(g_main, &at);
    return at;
}

enum ToolId { kToolToypad = 1, kToolShortcut, kToolPrepare, kToolPipelines, kToolPkg, kToolTransfer, kToolUpdate };
void ModsMenu(POINT at);
void ExtractPkgs();
void OpenTransfer();
void CheckUpdate();
void RunPrepare(bool pipelines_only = false);
void RunGame();
void CreateDesktopShortcut();
bool LaunchLegoToypad(bool notify_if_running);

void AskPrepare() {
    if (!Prepared() || MessageBoxW(g_main, ui::T(L"Ja esta preparado. Preparar de novo (refaz os shaders AOT)?", L"Already prepared. Prepare again (rebuilds the AOT shaders)?"),
                                   L"LEGO Dimensions PC", MB_YESNO | MB_ICONQUESTION) == IDYES) {
        RunPrepare();
    }
}

// Fase 77: so os pipelines no cache do driver de video (depois de atualizar o driver, ou para refazer as previstas)

// ---- 4.4.26: "Jogar multiplayer" (menu principal) ------------------------------------------------
// Abre um quadro com o apelido e o codigo da sala: "Criar sala" gera o codigo e ja abre o jogo, "Entrar" usa o
// codigo digitado. O servidor e a senha continuam vindo das Configuracoes (Sala do multiplayer).
HWND g_mp_play_window = nullptr;
HWND g_mp_play_room = nullptr, g_mp_play_name = nullptr;
constexpr int kMpPlayW = 470, kMpPlayH = 380;
enum MpPlayId { kMpPlayJoin = 11, kMpPlayCreate = 12, kMpPlayCancel = 13, kMpPlayRoomEdit = 600, kMpPlayNameEdit = 601 };

void StartMultiplayer(bool create_room) {
    std::wstring code = CleanRoom(g_mp_play_room ? GetText(g_mp_play_room) : std::wstring());
    if (create_room || code.empty()) {
        code = NewRoomCode();
    }
    const std::wstring typed = g_mp_play_name ? GetText(g_mp_play_name) : std::wstring();
    g_mp_room = code;
    g_mp_name = typed;
    g_opt_mp = true;
    if (g_mp_server.empty()) {
        g_mp_server = L"wss://lego-dimensions-mp-server.onrender.com";
    }
    SaveSettings();
    if (g_mp_play_window) {
        DestroyWindow(g_mp_play_window);
    }
    AllowSetForegroundWindow(ASFW_ANY); // o servidor do multiplayer pode estar dormindo: avisa antes de abrir o jogo
    WakeMpServer();
    AppendLog(ui::Pt() ? (L"Multiplayer online: sala " + code) : (L"Online multiplayer: room ") + code);
    RunGame();
}

LRESULT CALLBACK MpPlayProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC target = BeginPaint(hwnd, &ps);
        RECT client;
        GetClientRect(hwnd, &client);
        {
            ui::Buffered buffer(target, client);
            HBRUSH bg = CreateSolidBrush(ui::kBg);
            FillRect(buffer.dc, &client, bg);
            DeleteObject(bg);
            Gdiplus::Graphics g(buffer.dc);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            for (HWND edit : {g_mp_play_name, g_mp_play_room}) {
                if (edit) ui::FieldBox(g, hwnd, edit, GetFocus() == edit);
            }
            g.Flush();
            PlainText(g, ui::T(L"MULTIPLAYER", L"MULTIPLAYER"), U(38, 16, kMpPlayW - 76, 34), 22.0f, ui::kAccent);
            PlainText(g, ui::T(L"Um cria a sala e passa o código; o outro entra com o mesmo código.",
                               L"One creates the room and shares the code; the other joins with the same code."),
                      U(38, 50, kMpPlayW - 76, 40), 12.5f, ui::kMuted, false, Gdiplus::StringAlignmentNear, true);
            PlainText(g, ui::T(L"APELIDO", L"NICKNAME"), U(38, 96, kMpPlayW - 76, 20), 12.0f, ui::kMuted);
            PlainText(g, ui::T(L"CODIGO DA SALA", L"ROOM CODE"), U(38, 166, kMpPlayW - 76, 20), 12.0f, ui::kMuted);
            PlainText(g, ui::T(L"deixe vazio para criar uma sala nova", L"leave empty to create a new room"),
                      U(38, 236, kMpPlayW - 76, 20), 11.5f, ui::kMuted);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = reinterpret_cast<HDC>(wp);
        SetBkColor(dc, ui::kBg);
        SetTextColor(dc, ui::kText);
        return reinterpret_cast<LRESULT>(g_bg_brush);
    }
    case WM_COMMAND:
        if (HIWORD(wp) == BN_CLICKED) {
            switch (LOWORD(wp)) {
            case kMpPlayCreate: StartMultiplayer(true); return 0;
            case kMpPlayJoin: StartMultiplayer(false); return 0;
            case kMpPlayCancel: DestroyWindow(hwnd); return 0;
            default: break;
            }
        } else if (HIWORD(wp) == EN_CHANGE) {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_DRAWITEM: // 4.4.28: os botoes sao desenhados por nos (BS_OWNERDRAW); sem isto ficavam brancos
        ui::DrawButton(reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
        return TRUE;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        EnableWindow(g_main, TRUE);
        SetForegroundWindow(g_main);
        g_mp_play_window = nullptr;
        g_mp_play_room = g_mp_play_name = nullptr;
        Redraw();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void OpenMpPlayDialog() {
    if (g_mp_play_window) {
        SetForegroundWindow(g_mp_play_window);
        return;
    }
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = MpPlayProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = g_bg_brush;
        wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
        wc.lpszClassName = L"LegoDimensionsPcMpPlay";
        RegisterClassExW(&wc);
        registered = true;
    }
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    RECT size{0, 0, S(kMpPlayW), S(kMpPlayH)};
    AdjustWindowRect(&size, style, FALSE);
    RECT owner;
    GetWindowRect(g_main, &owner);
    const int w = size.right - size.left, h = size.bottom - size.top;
    g_mp_play_window = CreateWindowExW(WS_EX_DLGMODALFRAME, L"LegoDimensionsPcMpPlay", ui::T(L"Jogar multiplayer", L"Play multiplayer"),
                                       style, owner.left + ((owner.right - owner.left) - w) / 2,
                                       owner.top + ((owner.bottom - owner.top) - h) / 2, w, h, g_main, nullptr,
                                       GetModuleHandleW(nullptr), nullptr);
    ui::DarkTitle(g_mp_play_window);
    g_mp_play_name = ui::Edit(g_mp_play_window, S(38), S(118), S(kMpPlayW - 76), S(26), kMpPlayNameEdit, g_font);
    SendMessageW(g_mp_play_name, EM_LIMITTEXT, 16, 0);
    SetWindowTextW(g_mp_play_name, g_mp_name.empty() ? MpName().c_str() : g_mp_name.c_str());
    g_mp_play_room = ui::Edit(g_mp_play_window, S(38), S(188), S(kMpPlayW - 76), S(26), kMpPlayRoomEdit, g_font);
    SendMessageW(g_mp_play_room, EM_LIMITTEXT, 12, 0);
    SetWindowTextW(g_mp_play_room, g_mp_room.c_str());
    ui::Button(g_mp_play_window, ui::T(L"Entrar na sala", L"Join room"), ui::Style::kPrimary, S(38), S(kMpPlayH - 96), S(180),
               S(44), kMpPlayJoin, g_button);
    ui::Button(g_mp_play_window, ui::T(L"Criar sala", L"Create room"), ui::Style::kPrimary, S(kMpPlayW - 218), S(kMpPlayH - 96),
               S(180), S(44), kMpPlayCreate, g_button);
    ui::Button(g_mp_play_window, ui::T(L"Cancelar", L"Cancel"), ui::Style::kSecondary, S(kMpPlayW / 2 - 60), S(kMpPlayH - 40),
               S(120), S(28), kMpPlayCancel, g_button);
    EnableWindow(g_main, FALSE);
    ShowWindow(g_mp_play_window, SW_SHOW);
    SetFocus(g_mp_play_room);
}

// 4.4.26: pre-compilar tudo pela linha de comando do launcher (preparar.py --so-pipelines -> jogo --prewarm-only).
void AskShaders() {
    if (GameRunning()) {
        MessageBoxW(g_main, ui::T(L"Feche o jogo antes.", L"Close the game first."), L"LEGO Dimensions PC",
                    MB_OK | MB_ICONINFORMATION);
        return;
    }
    if (MessageBoxW(g_main,
                    ui::T(L"Criar agora todos os pipelines conhecidos no cache do driver de video?\n\n"
                          L"Isso deixa o jogo sem engasgos de shader nas primeiras visitas a cada lugar. Leva alguns minutos e "
                          L"o launcher mostra o progresso aqui.",
                          L"Build every known pipeline into the GPU driver cache now?\n\n"
                          L"That removes the shader hitches on the first visit to each place. It takes a few minutes and the "
                          L"launcher shows the progress here."),
                    L"LEGO Dimensions PC", MB_YESNO | MB_ICONQUESTION) == IDYES) {
        RunPrepare(true);
    }
}

void AskPipelines() {
    if (GameRunning()) {
        MessageBoxW(g_main, ui::T(L"Feche o jogo antes.", L"Close the game first."), L"LEGO Dimensions PC", MB_OK | MB_ICONINFORMATION);
        return;
    }
    if (MessageBoxW(g_main,
                    ui::T(L"Criar de novo no cache do driver de vídeo todos os pipelines já conhecidos?\n\n"
                          L"Use depois de atualizar o driver de vídeo. Leva cerca de 1 minuto e evita engasgos na primeira vez em cada lugar. "
                          L"(O jogo também faz isso sozinho na primeira abertura com um driver novo.)",
                          L"Build every known pipeline into the GPU driver cache again?\n\n"
                          L"Use it after updating the GPU driver. Takes about 1 minute and avoids hitches the first time in each place. "
                          L"(The game also does this by itself the first time it starts with a new driver.)"),
                    L"LEGO Dimensions PC", MB_YESNO | MB_ICONQUESTION) == IDYES) {
        RunPrepare(true);
    }
}

void ToolsMenu(POINT at) {
    HMENU menu = CreatePopupMenu();
    for (const auto& [id, pt, en] : std::vector<std::tuple<int, const wchar_t*, const wchar_t*>>{
             {kToolToypad, L"Abrir o LegoToypad", L"Open Toypad"},
             {kToolShortcut, L"Criar atalho na Área de Trabalho", L"Create desktop shortcut"},
             {kToolPrepare, L"Preparar o jogo", L"Prepare game"},
             {kToolPipelines, L"Recriar os pipelines (depois de atualizar o driver)", L"Rebuild pipelines (after a GPU driver update)"},
             {kToolPkg, L"Extrair PKG...", L"Extract PKG..."},
             {kToolTransfer, L"Transferir um save...", L"Transfer a save..."},
             {kToolUpdate, L"Procurar atualizações", L"Check for updates"}}) {
        const bool off = (id == kToolPrepare && !GameFolderOk()) || (id == kToolPipelines && (!GameFolderOk() || !Prepared()));
        AppendMenuW(menu, MF_STRING | (off ? MF_GRAYED : 0), id, ui::T(pt, en));
    }
    const int picked = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_NONOTIFY, at.x, at.y, 0, g_main, nullptr);
    DestroyMenu(menu);
    switch (picked) {
    case kToolToypad: LaunchLegoToypad(true); break;
    case kToolShortcut: CreateDesktopShortcut(); break;
    case kToolPrepare: AskPrepare(); break;
    case kToolPipelines: AskPipelines(); break;
    case kToolPkg: ExtractPkgs(); break;
    case kToolTransfer: OpenTransfer(); break;
    case kToolUpdate: CheckUpdate(true); break;
    }
}

void SwitchTab(int step) {
    g_tab = (g_tab + kTabCount + step) % kTabCount;
    Redraw();
}

void LeaveSettings() {
    SaveSettings();
    g_screen = Screen::kMain;
    g_focus = kHotSettings;
    UpdateStatus();
    RestartForLanguage();
}

void Activate(int id) {
    if (!Enabled(id)) {
        if (id == kHotPlay && !g_busy) { // sem o jogo: vai direto escolher a pasta
            RefreshSettingsData();
            g_screen = Screen::kSettings;
            g_tab = kTabFiles;
            g_focus = kHotRow0;
            Redraw();
        }
        return;
    }
    if (id >= kHotTab0 && id < int(kHotTab0) + int(kTabCount)) {
        g_tab = id - kHotTab0;
        g_focus = kHotTabs;
        Redraw();
        return;
    }
    if (id >= kHotRow0 && id < kHotRight0 + 100) {
        const int index = (id - kHotRow0) % 100;
        const std::vector<Row> rows = Rows();
        if (index < int(rows.size())) {
            rows[index].change(id >= kHotRight0 ? 1 : id >= kHotLeft0 ? -1 : 0);
            if (rows[index].tab == kTabFiles || rows[index].kind == RowKind::kAction) RefreshSettingsData();
            g_focus = kHotRow0 + index;
        }
        Redraw();
        return;
    }
    switch (id) {
    case kHotClose: case kHotQuit: PostMessageW(g_main, WM_CLOSE, 0, 0); break;
    case kHotMinimize: ShowWindow(g_main, SW_MINIMIZE); break;
    case kHotPlay: RunGame(); break;
    case kHotMpPlay: OpenMpPlayDialog(); break;
    case kHotShaders: AskShaders(); break;
    case kHotPrepare: AskPrepare(); break;
    case kHotSettings:
        RefreshSettingsData();
        g_screen = Screen::kSettings;
        g_focus = kHotTabs;
        g_lang_at_start = g_lang_value;
        break;
    case kHotMods: ModsMenu(BelowSpot(kHotMods)); break;
    case kHotTools: ToolsMenu(BelowSpot(kHotTools)); break;
    case kHotBack: LeaveSettings(); break;
    case kHotTabs: SwitchTab(1); break;
    }
    Redraw();
}

// Esquerda / direita: o valor da linha escolhida, ou a aba.
void Cycle(int step) {
    if (g_screen != Screen::kSettings) return;
    if (g_focus == kHotTabs) {
        SwitchTab(step);
    } else if (g_focus >= kHotRow0 && g_focus < kHotLeft0) {
        const int index = g_focus - kHotRow0;
        const std::vector<Row> rows = Rows();
        if (index < int(rows.size()) && rows[index].kind == RowKind::kChoice) {
            rows[index].change(step);
            if (rows[index].tab == kTabFiles) RefreshSettingsData();
        }
    }
    Redraw();
}

void Navigate(int step) {
    const auto order = FocusOrder();
    auto it = std::find(order.begin(), order.end(), g_focus);
    int i = it == order.end() ? 0 : int(it - order.begin());
    i = (i + int(order.size()) + step) % int(order.size());
    g_focus = order[i];
    g_hover = kHotNone;
    Redraw();
}

void Back() {
    if (g_screen == Screen::kSettings) LeaveSettings();
    Redraw();
}

constexpr UINT_PTR kPadTimer = 3;
constexpr UINT_PTR kUpdateCheckTimer = 4;
constexpr UINT_PTR kToypadSyncTimer = 5;
enum PadDir { kPadNone = -1, kPadUp, kPadDown, kPadLeft, kPadRight };
WORD g_pad_buttons = 0;
int g_pad_dir = kPadNone;
ULONGLONG g_pad_repeat_at = 0;
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
XInputGetStateFn g_xinput_get_state = nullptr;

std::atomic<XINPUT_GAMEPAD> g_sony_pad{};

void LoadXInput() {
    for (const wchar_t* dll : {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"}) {
        if (HMODULE module = LoadLibraryW(dll)) {
            g_xinput_get_state = reinterpret_cast<XInputGetStateFn>(GetProcAddress(module, "XInputGetState"));
            if (g_xinput_get_state) {
                break;
            }
        }
    }
    std::thread(pad_hid::Read, &g_sony_pad, nullptr).detach();
}

void PadKey(WORD vk) {
    INPUT input[2]{};
    input[0].type = input[1].type = INPUT_KEYBOARD;
    input[0].ki.wVk = input[1].ki.wVk = vk;
    input[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, input, sizeof(INPUT));
}


void LoadGraphicsSettings() {
    g_opt_fps = ReadIni(L"fps60", L"1") == L"1";
    g_fps_value = ReadIni(L"fps", g_opt_fps ? L"60" : L"30"); // 1.9.1 (sem a chave nova: a do 60 FPS antigo)
    if (std::find(std::begin(kFpsModes), std::end(kFpsModes), g_fps_value) == std::end(kFpsModes)) {
        g_fps_value = L"60";
    }
    g_upscaler_value = ReadIni(L"upscaler", L"fsr1");
    if (std::find(std::begin(kUpscalers), std::end(kUpscalers), g_upscaler_value) == std::end(kUpscalers)) {
        g_upscaler_value = L"fsr1";
    }
    g_target_res_value = ReadIni(L"resolucao_alvo", L"auto");
    if (std::find(std::begin(kTargetResolutions), std::end(kTargetResolutions), g_target_res_value) == std::end(kTargetResolutions)) {
        g_target_res_value = L"auto";
    }
    g_opt_avx512 = ReadIni(L"avx512", L"1") != L"0";
    g_anisotropy_value = ReadIni(L"filtro_anisotropico", L"16");
    if (std::find(std::begin(kAnisotropyLevels), std::end(kAnisotropyLevels), g_anisotropy_value) == std::end(kAnisotropyLevels)) {
        g_anisotropy_value = L"16";
    }
    g_aa_value = ReadIni(L"antialiasing", L"off");
    g_opt_dof = ReadIni(L"profundidade_campo", L"1") != L"0";
    if (std::find(std::begin(kAntiAliasing), std::end(kAntiAliasing), g_aa_value) == std::end(kAntiAliasing)) {
        g_aa_value = L"off";
    }
    g_scale_value = ReadIni(L"escala", L"100");
    if (std::find(std::begin(kRenderScales), std::end(kRenderScales), g_scale_value) == std::end(kRenderScales)) {
        g_scale_value = L"100";
    }
    g_opt_fullscreen = ReadIni(L"telacheia", L"0") == L"1";
    g_opt_overlay = ReadIni(L"contador", L"0") == L"1"; // Fase 65
    g_opt_hdr = ReadIni(L"hdr", L"0") == L"1"; // HDR nativo (limites iguais aos do jogo)
    g_hdr_peak = std::clamp(_wtoi(ReadIni(L"hdr_brilho_maximo", L"1000").c_str()), 400, 10000);
    g_hdr_paper_white = std::clamp(_wtoi(ReadIni(L"hdr_branco_papel", L"200").c_str()), 80, 500);
    g_res_value = ReadIni(L"resolucao", L"1920x1080");
    if (std::find(std::begin(kResolutions), std::end(kResolutions), g_res_value) == std::end(kResolutions)) {
        g_res_value = L"1920x1080";
    }
}

void LoadSettings() {
    LoadGraphicsSettings();
    std::wstring game = ReadIni(L"jogo");
    std::wstring dlc = ReadIni(L"dlcs", L"\x01");
    if (dlc == L"\x01") { // primeira vez: a pasta de DLCs do shadPS4, se existir
        dlc.clear();
        wchar_t appdata[MAX_PATH];
        if (GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH)) {
            dlc = game_region::Addcont(game, appdata).wstring();
        }
    }
    g_game_dir = CleanPath(game);
    std::wstring patch = ReadIni(L"atualizacao");
    if (patch.empty()) {
        patch = FindPatch(game).wstring(); // Fase 58
    }
    g_patch_dir = CleanPath(patch);
    if (dlc.empty() || CountDlcs(dlc) == 0) {
        const fs::path auto_dlc = FindDlc(game);
        if (!auto_dlc.empty()) {
            dlc = auto_dlc.wstring();
        }
    }
    g_dlc_dir = CleanPath(dlc);
    g_aspect_value = ReadIni(L"proporcao", L"encher");
    if (std::find(std::begin(kAspectModes), std::end(kAspectModes), g_aspect_value) == std::end(kAspectModes)) {
        g_aspect_value = L"encher";
    }
    g_opt_console = ReadIni(L"console", L"0") == L"1";
    g_opt_skip = ReadIni(L"pularcenas", L"0") == L"1";
    g_opt_toypad = ReadIni(L"toypad_auto", L"0") == L"1";
    g_toypad_catalog = ReadIni(L"toypad_interface", L"classico") == L"catalogo";
    g_opt_mp = ReadIni(L"multiplayer", L"0") == L"1"; // 4.0
    g_mp_server = ReadIni(L"mp_servidor", kDefaultMpServer);
    if (g_mp_server.empty()) g_mp_server = kDefaultMpServer;
    g_mp_room = ReadIni(L"mp_sala", L"");
    g_mp_name = ReadIni(L"mp_nome", L"");
    g_mp_pass = ReadIni(L"mp_senha", L"");
    g_saves_value = ReadIni(L"saves", L"savedata0");
    g_trophy_sound_value = ReadIni(L"trophy_sound", L"auto");
    if (ReadIni(L"som_v3", L"").empty()) { // 3.0: o "playstation" gravado antes era so o padrao; passa a seguir o estilo
        if (g_trophy_sound_value == L"playstation") g_trophy_sound_value = L"auto";
        WriteIni(L"som_v3", L"1");
        WriteIni(L"trophy_sound", g_trophy_sound_value);
    }
    g_popup_style_value = ReadIni(L"popup_style", L"ps5");
    g_blank_frequency_value = ReadIni(L"blank_frequency", L"900");
    if (const auto folders = SaveFolders(); std::find(folders.begin(), folders.end(), g_saves_value) == folders.end()) {
        g_saves_value = L"savedata0";
    }
    g_icons_value = ReadIni(L"icones", L"auto"); // Fase 62
    g_icons_value = CurrentIcons().code;
    g_gpl_value = ReadIni(L"gpl", L"auto"); // Fase 74
    g_gpl_value = CurrentGpl().code;
    g_lang_value = ReadIni(L"idioma", L"en");
    g_lang_value = CurrentLanguage().code;
    LoadArt(game);
    AppendLog(ui::T(L"Bem-vindo! Escolha as pastas em Configura\u00e7\u00f5es, Prepare na primeira vez e depois JOGAR.",
                    L"Welcome! Choose the folders in Settings, Prepare the first time and then PLAY."));
    UpdateStatus();
}

void PollPad() {
    const auto sony = g_sony_pad.load(std::memory_order_relaxed);
    WORD buttons = sony.wButtons;
    SHORT lx = sony.sThumbLX, ly = sony.sThumbLY;
    for (DWORD user = 0; g_xinput_get_state && user < 4; ++user) {
        XINPUT_STATE state{};
        if (g_xinput_get_state(user, &state) == ERROR_SUCCESS) {
            buttons |= state.Gamepad.wButtons;
            if (std::abs(lx) < 8000 && std::abs(ly) < 8000) {
                lx = state.Gamepad.sThumbLX;
                ly = state.Gamepad.sThumbLY;
            }
        }
    }
    DWORD pid = 0;
    HWND front = GetForegroundWindow();
    GetWindowThreadProcessId(front, &pid);
    const WORD pressed = buttons & ~g_pad_buttons;
    g_pad_buttons = buttons;
    int dir = kPadNone;
    constexpr SHORT kStick = 16000;
    if ((buttons & XINPUT_GAMEPAD_DPAD_UP) || ly > kStick) dir = kPadUp;
    else if ((buttons & XINPUT_GAMEPAD_DPAD_DOWN) || ly < -kStick) dir = kPadDown;
    else if ((buttons & XINPUT_GAMEPAD_DPAD_LEFT) || lx < -kStick) dir = kPadLeft;
    else if ((buttons & XINPUT_GAMEPAD_DPAD_RIGHT) || lx > kStick) dir = kPadRight;
    const ULONGLONG now = GetTickCount64();
    bool step = false;
    if (dir != g_pad_dir) {
        g_pad_dir = dir;
        step = dir != kPadNone;
        g_pad_repeat_at = now + 400;
    } else if (dir != kPadNone && now >= g_pad_repeat_at) {
        step = true;
        g_pad_repeat_at = now + 130;
    }
    if (pid != GetCurrentProcessId() || (!step && !pressed)) {
        return; // o launcher nao esta na frente (o jogo esta): o controle e dele
    }
    GUITHREADINFO gui{sizeof(gui)};
    GetGUIThreadInfo(GetCurrentThreadId(), &gui);
    if ((gui.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE)) || front != g_main) { // menu ou caixa de mensagem
        static const WORD kDirKeys[] = {VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT};
        if (step) PadKey(kDirKeys[dir]);
        if (pressed & XINPUT_GAMEPAD_A) PadKey(VK_RETURN);
        if (pressed & XINPUT_GAMEPAD_B) PadKey(VK_ESCAPE);
        return;
    }
    if (!g_pad_used) {
        g_pad_used = true;
        Redraw();
    }
    if (step) {
        if (dir == kPadUp || dir == kPadDown) Navigate(dir == kPadUp ? -1 : 1);
        else Cycle(dir == kPadLeft ? -1 : 1);
    }
    if (pressed & XINPUT_GAMEPAD_A) Activate(g_focus);
    if (pressed & XINPUT_GAMEPAD_B) Back();
    if ((pressed & XINPUT_GAMEPAD_START) && g_screen == Screen::kMain) Activate(kHotPlay);
    if (g_screen == Screen::kSettings && (pressed & (XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER))) {
        SwitchTab(pressed & XINPUT_GAMEPAD_LEFT_SHOULDER ? -1 : 1);
    }
}

// Hidden, asset-free layout regression. Never loads/saves user settings, starts tools or a game, displays a window,
// or touches the installed game folder.
int SelfTest(const fs::path& report) {
    std::vector<std::string> failures;
    auto check=[&](bool ok,const std::string& message){if(!ok)failures.push_back(message);};
    check(ui::LogText(L"INSTALADO Example")==L"INSTALLED Example","mod protocol display translation");
    check(ui::LogText(L"C:\\Mods\\ERRO folder")==L"C:\\Mods\\ERRO folder","path changed by log translation");
    check(Utf8ToWide("Example \xC3\xA9")==L"Example \u00e9","UTF-8 disabled-mod name round trip");
    check(SaveFolderLabel(L"") == SaveFolderLabel(L"savedata0") &&
          SaveFolderLabel(L"?") == SaveFolderLabel(L"savedata0"), "invalid save label fallback");
    // a fonte do jogo: uma NuFont pequena montada aqui (2 letras, folha DXT5 de 8x4 com um bloco branco e um vazio)
    {
        std::vector<BYTE> blob(0x40, 0);
        auto be32 = [&](uint32_t v) { for (int s = 24; s >= 0; s -= 8) blob.push_back(BYTE(v >> s)); };
        auto bef = [&](float f) { uint32_t v; std::memcpy(&v, &f, 4); be32(v); };
        std::memcpy(blob.data() + 8, "TNFN", 4);
        blob.resize(0x36);
        blob.insert(blob.end(), {'R', 'O', 'T', 'V'});
        be32(2);
        bef(0); bef(0); bef(4);
        bef(4); bef(0); bef(3);
        blob.insert(blob.end(), {'R', 'O', 'T', 'V'});
        be32(2);
        blob.insert(blob.end(), {0, 'A', 0, 0, 0, 'B', 0, 1});
        const uint32_t line_bits = 0x41000000; // 8.0f
        for (int i = 0; i < 4; ++i) blob[0x36 - 0x14 + i] = BYTE(line_bits >> (24 - 8 * i));
        const size_t dds = blob.size();
        for (int i = 0; i < 4; ++i) blob[i] = BYTE((dds - 4) >> (24 - 8 * i));
        std::vector<BYTE> header(128, 0);
        std::memcpy(header.data(), "DDS ", 4);
        header[12] = 8;  // altura
        header[16] = 8;  // largura
        std::memcpy(header.data() + 84, "DXT5", 4);
        blob.insert(blob.end(), header.begin(), header.end());
        const BYTE white[16] = {255, 255, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0};
        const BYTE clear[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        blob.insert(blob.end(), std::begin(white), std::end(white));
        blob.insert(blob.end(), std::begin(clear), std::end(clear));
        blob.insert(blob.end(), std::begin(white), std::end(white));
        blob.insert(blob.end(), std::begin(clear), std::end(clear));
        LegoFont font;
        const bool parsed = ParseLegoFont(blob, &font);
        check(parsed, "game font parse");
        if (parsed) {
            check(font.glyphs.size() == 2 && font.chars.count(L'B') && font.chars[L'B'] == 1 && font.glyphs[1].x == 4 && font.glyphs[1].w == 3,
                  "game font glyph table");
            check(font.line == 8.0f && font.width == 8 && font.height == 8, "game font sheet size");
            check(font.argb[0] == 0xFFFFFFFF && (font.argb[4] >> 24) == 0, "game font DXT5 decode");
        }
        blob[9] = 'X';
        check(!ParseLegoFont(blob, &font), "game font accepts a foreign file");
    }
    // cada tela: tudo dentro da janela, itens escolhiveis sem sobreposicao, e o foco passa por todos
    const int width = S(kW), height = S(kH);
    Gdiplus::Bitmap canvas(width, height, PixelFormat32bppPARGB);
    auto layout = [&](Screen screen, int tab, bool busy, const char* name) {
        g_screen = screen;
        g_tab = tab;
        g_busy = busy;
        g_focus = FocusOrder().front();
        {
            Gdiplus::Graphics g(&canvas);
            Paint(g, width, height);
        }
        const Gdiplus::RectF client(0, 0, float(width), float(height));
        for (const auto& s : g_spots) {
            check(client.Contains(s.rect.X, s.rect.Y) && s.rect.GetRight() <= width + 0.5f && s.rect.GetBottom() <= height + 0.5f,
                  std::string("spot outside window: ") + name + " " + std::to_string(s.id));
        }
        // 4.4.33: clicar numa aba tem de abrir AQUELA aba (antes a faixa das abas vencia o clique e ia para a proxima)
        if (screen == Screen::kSettings) {
            for (int t = 0; t < int(kTabCount); ++t) {
                const auto it = std::find_if(g_spots.begin(), g_spots.end(),
                                             [&](const Spot& s) { return s.id == kHotTab0 + t; });
                if (it == g_spots.end()) {
                    check(false, std::string("tab not drawn: ") + name + " " + std::to_string(t));
                    continue;
                }
                const int hit = HitTest(int(it->rect.X + it->rect.Width / 2), int(it->rect.Y + it->rect.Height / 2));
                check(hit == kHotTab0 + t, std::string("clicking a tab jumps to the wrong one: ") + name + " " +
                                              std::to_string(t) + " hit " + std::to_string(hit - kHotTab0));
            }
        }
        const auto order = FocusOrder();
        for (int id : order) {
            const auto it = std::find_if(g_spots.begin(), g_spots.end(), [&](const Spot& s) { return s.id == id; });
            check(it != g_spots.end(), std::string("focus item not drawn: ") + name + " " + std::to_string(id));
            if (it == g_spots.end() || id == kHotTabs) continue;
            for (int other : order) {
                if (other == id || other == kHotTabs) continue;
                const auto jt = std::find_if(g_spots.begin(), g_spots.end(), [&](const Spot& s) { return s.id == other; });
                Gdiplus::RectF overlap;
                if (jt != g_spots.end() && Gdiplus::RectF::Intersect(overlap, it->rect, jt->rect) && overlap.Width > 1 && overlap.Height > 1) {
                    check(false, std::string("overlapping items: ") + name + " " + std::to_string(id) + " " + std::to_string(other));
                }
            }
        }
        std::vector<int> seen{g_focus};
        for (size_t i = 1; i < order.size(); ++i) {
            Navigate(1);
            seen.push_back(g_focus);
        }
        std::sort(seen.begin(), seen.end());
        check(std::unique(seen.begin(), seen.end()) - seen.begin() == std::ptrdiff_t(order.size()), std::string("focus does not visit every item: ") + name);
    };
    layout(Screen::kMain, 0, false, "main");
    layout(Screen::kMain, 0, true, "main busy");
    for (int tab = 0; tab < kTabCount; ++tab) layout(Screen::kSettings, tab, false, ("settings " + std::to_string(tab)).c_str());
    g_busy = true;
    check(!Enabled(kHotPlay) && !Enabled(kHotSettings) && !Enabled(kHotMods) && !Enabled(kHotTools) && Enabled(kHotQuit), "busy items enabled");
    g_busy = false;
    std::ofstream out(report,std::ios::trunc);
    if(!out)return 2;
    out<<"{\"passed\":"<<(failures.empty()?"true":"false")<<",\"pages\":"<<(2+kTabCount)<<",\"scale\":"<<ui::g_scale<<",\"failures\":[";
    for(size_t i=0;i<failures.size();++i)out<<(i?",":"")<<'"'<<failures[i]<<'"';
    out<<"]}\n";out.close();
    return failures.empty()?0:1;
}

// --screenshot <pasta>: desenha cada tela num PNG, sem mostrar a janela (para conferir o visual e para o README).
int Screenshots(const fs::path& dir) {
    LoadSettings();
    LoadLegoFont();
    UINT count = 0, size = 0;
    Gdiplus::GetImageEncodersSize(&count, &size);
    std::vector<BYTE> buffer(size);
    auto* codecs = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buffer.data());
    Gdiplus::GetImageEncoders(count, size, codecs);
    const CLSID* png = nullptr;
    for (UINT i = 0; i < count; ++i) {
        if (std::wstring(codecs[i].MimeType) == L"image/png") png = &codecs[i].Clsid;
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    const int width = S(kW), height = S(kH);
    Gdiplus::Bitmap canvas(width, height, PixelFormat32bppARGB);
    int saved = 0;
    for (int page = -1; page < kTabCount; ++page) {
        g_screen = page < 0 ? Screen::kMain : Screen::kSettings;
        g_tab = std::max(page, 0);
        g_focus = page < 0 ? kHotPlay : kHotRow0;
        FixFocus();
        g_bar_placed = false;
        for (int pass = 0; pass < 2; ++pass) { // a 2a passada ja tem a barra de selecao no lugar
            g_bar_alpha = 1;
            Gdiplus::Graphics g(&canvas);
            Paint(g, width, height);
            g_last_paint = 0;
        }
        const fs::path file = dir / (page < 0 ? std::wstring(L"main.png") : L"settings_" + std::to_wstring(page) + L".png");
        saved += png && canvas.Save(file.c_str(), png, nullptr) == Gdiplus::Ok;
    }
    return saved == 1 + kTabCount ? 0 : 1;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT client;
        GetClientRect(hwnd, &client);
        static std::unique_ptr<Gdiplus::Bitmap> back;
        if (!back || int(back->GetWidth()) != client.right || int(back->GetHeight()) != client.bottom) {
            back = std::make_unique<Gdiplus::Bitmap>(std::max<LONG>(client.right, 1), std::max<LONG>(client.bottom, 1), PixelFormat32bppPARGB);
        }
        {
            Gdiplus::Graphics g(back.get());
            Paint(g, client.right, client.bottom);
        }
        Gdiplus::Graphics screen(dc);
        screen.SetCompositingMode(Gdiplus::CompositingModeSourceCopy);
        screen.DrawImage(back.get(), 0, 0);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_NCHITTEST: {
        POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(hwnd, &p);
        const int hit = HitTest(p.x, p.y);
        if (p.y < S(kBar) && hit != kHotClose && hit != kHotMinimize) return HTCAPTION; // arrastar pela barra de titulo
        return HTCLIENT;
    }
    case WM_MOUSEMOVE: {
        const int hit = HitTest(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        if (hit != g_hover) {
            g_hover = hit;
            Redraw();
        }
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        SetCursor(LoadCursorW(nullptr, hit != kHotNone && hit != kHotTabs ? IDC_HAND : IDC_ARROW));
        return 0;
    }
    case WM_MOUSELEAVE:
        g_hover = kHotNone;
        Redraw();
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) return TRUE; // o WM_MOUSEMOVE escolhe a seta / a mao
        break;
    case WM_LBUTTONDOWN: {
        const int hit = HitTest(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        g_pad_used = false;
        if (hit != kHotNone && hit != kHotClose && hit != kHotMinimize && !(hit >= kHotLeft0 && hit < kHotRight0 + 100)) {
            const auto order = FocusOrder();
            if (std::find(order.begin(), order.end(), hit) != order.end()) g_focus = hit;
        }
        if (hit != kHotNone) Activate(hit);
        return 0;
    }
    case WM_KEYDOWN:
        g_pad_used = false;
        switch (wp) {
        case VK_UP: Navigate(-1); break;
        case VK_DOWN: Navigate(1); break;
        case VK_TAB: Navigate(GetKeyState(VK_SHIFT) < 0 ? -1 : 1); break;
        case VK_LEFT: Cycle(-1); break;
        case VK_RIGHT: Cycle(1); break;
        case VK_PRIOR: if (g_screen == Screen::kSettings) SwitchTab(-1); break;
        case VK_NEXT: if (g_screen == Screen::kSettings) SwitchTab(1); break;
        case VK_RETURN: case VK_SPACE: Activate(g_focus); break;
        case VK_ESCAPE: case VK_BACK: Back(); break;
        }
        return 0;
    case WM_ACTIVATE:
        Redraw();
        break;
    case WM_APP_LINE: {
        std::wstring* line = reinterpret_cast<std::wstring*>(lp);
        OnLine(*line);
        delete line;
        return 0;
    }
    case WM_APP_FONT:
        LoadLegoFont();
        Redraw();
        return 0;
    case WM_APP_DONE:
        g_busy = false;
        if (g_task == Task::kDub) {
            g_pct = 0;
            g_step.clear();
            UpdateStatus();
            return 0;
        }
        if (g_task == Task::kCheck) { // Fase 61
            g_pct = 0;
            g_step.clear();
            UpdateStatus();
            if (wp == 2) {
                if (g_manual_check) {
                    MessageBoxW(hwnd, (ui::T(L"Você já tem a versão mais nova (", L"You already have the latest version (") + g_version + L").").c_str(),
                                L"LEGO Dimensions PC", MB_ICONINFORMATION);
                }
            } else if (wp == 0 && !g_new_version.empty()) {
                std::wstring text = ui::T(L"Uma nova versão está disponível!\n\nVersão atual: ", L"A new version is available!\n\nCurrent version: ") +
                                    g_version + ui::T(L"\nNova versão: ", L"\nNew version: ") + g_new_version + L"\n\n" +
                                    (g_notes.empty() ? L"" : (g_notes + L"\n")) +
                                    ui::T(L"Deseja atualizar agora?\n\nSeus saves, arquivos preparados e configurações serão mantidos intactos. O launcher será reiniciado ao concluir.",
                                          L"Do you want to update now?\n\nYour saves, prepared files, and settings will remain intact. The launcher will restart when complete.");
                if (MessageBoxW(hwnd, text.c_str(), L"LEGO Dimensions PC", MB_YESNO | MB_ICONQUESTION) == IDYES) {
                    ApplyUpdate();
                }
            }
            return 0;
        }
        if (g_task == Task::kUpdate) {
            UpdateStatus();
            if (wp == 0) {
                MessageBoxW(hwnd, ui::T(L"Atualizado! O launcher vai reabrir.", L"Updated! The launcher will reopen."), L"LEGO Dimensions PC", MB_ICONINFORMATION);
                RestartLauncher();
            } else {
                AppendLog(ui::T(L"A atualiza\u00e7\u00e3o falhou (veja acima). Nada do que j\u00e1 estava funcionando foi apagado.",
                                L"The update failed (see above). Nothing that was already working was removed."));
            }
            return 0;
        }
        if (g_task == Task::kPkg) { // Fase 68
            SaveSettings();
            g_pct = wp == 0 ? 100 : 0;
            g_step.clear();
            UpdateStatus();
            if (wp == 0) {
                AppendLog(ui::T(L"PKGs extraídos.", L"PKGs extracted."));
                MessageBoxW(hwnd, (std::wstring(ui::T(L"Extração concluída! As pastas já estão nas Configurações do launcher.",
                                                      L"Extraction finished! The folders are already in the launcher Settings.")) +
                                   (Prepared() ? L"" : ui::T(L"\n\nAgora escolha Preparar.", L"\n\nNow choose Prepare.")))
                                      .c_str(),
                            L"LEGO Dimensions PC", MB_ICONINFORMATION);
            } else {
                AppendLog(ui::T(L"A extração dos PKGs terminou com erro (veja acima).", L"The PKG extraction failed (see above)."));
            }
            return 0;
        }
        if (wp == 0) {
            g_pct = 100;
            g_step = ui::T(L"Pronto! Escolha JOGAR.", L"Done! Choose PLAY.");
            AppendLog(ui::T(L"Preparacao concluida.", L"Preparation finished."));
        } else {
            AppendLog(ui::T(L"A preparacao terminou com erro. Detalhes em build\\logs\\preparar.log.",
                            L"Preparation failed. Details are in build\\logs\\preparar.log."));
        }
        UpdateStatus();
        return 0;
    case WM_TIMER:
        if (wp == kPadTimer) {
            if (g_animating && !IsIconic(hwnd)) Redraw();
            PollPad();
            return 0;
        }
        if (wp == kUpdateCheckTimer) {
            KillTimer(hwnd, kUpdateCheckTimer);
            if (!g_busy) {
                CheckUpdate(false);
            }
            return 0;
        }
        if (wp == kToypadSyncTimer) {
            SyncLegoToypadState();
            return 0;
        }
        break;
    case WM_CLOSE:
        if (g_busy && MessageBoxW(hwnd, ui::T(L"A preparacao ainda esta rodando. Fechar mesmo assim?", L"The preparation is still running. Close anyway?"), L"LEGO Dimensions PC", MB_YESNO) != IDYES) {
            return 0;
        }
        SaveSettings();
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---- 4.4.4: o Python portatil (tools\python) as vezes chega incompleto -------------------------------------------
// Antivirus apagando python.exe / python311.dll, zip interrompido, update parcial: nesses casos o launcher caia no
// "python" do PATH, e em quem tem um venv sem pyvenv.cfg aparecia "No pyvenv.cfg file". A conferencia e a reposicao
// acontecem sozinhas no comeco, sem janela e sem aviso: o usuario nao precisa saber que elas existem.
std::atomic<bool> g_pyfix_running{false};

void PythonLog(const std::wstring& text) { // so um arquivo em build\logs: nada na tela
    std::error_code ec;
    fs::create_directories(g_root / L"build" / L"logs", ec);
    std::ofstream out(g_root / L"build" / L"logs" / L"python.log", std::ios::app);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char stamp[64];
    std::snprintf(stamp, sizeof(stamp), "[%04d-%02d-%02d %02d:%02d:%02d] ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    out << stamp << std::string(text.begin(), text.end()) << "\n";
}

// O interpretador abre escondido e importa o que a preparacao usa? (0 = sim)
bool PythonRuns(const fs::path& python) {
    std::wstring command = Quote(python.wstring()) + L" -I -c \"import sys,os,json,zlib,hashlib,ctypes,shutil,struct,subprocess\"";
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, g_root.c_str(), &si, &pi)) return false;
    const DWORD wait = WaitForSingleObject(pi.hProcess, 25000);
    DWORD code = 1;
    if (wait == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 1);
    else GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return wait == WAIT_OBJECT_0 && code == 0;
}

// python.exe + dlls + Lib/DLLs essenciais (e, se pedido, o interpretador abrindo)
bool PythonComplete(bool run_interpreter) {
    std::error_code ec;
    const fs::path dir = g_root / L"tools" / L"python";
    const fs::path exe = dir / L"python.exe";
    if (!fs::is_regular_file(exe, ec) || fs::file_size(exe, ec) < 60000) return false;
    for (const wchar_t* name : {L"pythonw.exe", L"python3.dll", L"vcruntime140.dll", L"vcruntime140_1.dll"}) {
        const fs::path file = dir / name;
        if (!fs::is_regular_file(file, ec) || fs::file_size(file, ec) < 9000) return false;
    }
    bool core = false; // python311.dll (ou o numero da versao que vier)
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::wstring name = it->path().filename().wstring();
        if (name.size() > 12 && name.compare(0, 7, L"python3") == 0 && name.compare(name.size() - 4, 4, L".dll") == 0) {
            std::error_code size_ec;
            if (fs::file_size(it->path(), size_ec) > 1000000) core = true;
        }
    }
    if (!core) return false;
    for (const wchar_t* rel : {L"Lib\\os.py", L"Lib\\json\\__init__.py", L"Lib\\encodings\\__init__.py", L"Lib\\ctypes\\__init__.py",
                               L"Lib\\shutil.py", L"Lib\\struct.py", L"DLLs\\_socket.pyd", L"DLLs\\_ctypes.pyd", L"DLLs\\unicodedata.pyd",
                               L"DLLs\\_ssl.pyd"}) {
        if (!fs::is_regular_file(dir / rel, ec)) return false;
    }
    return !run_interpreter || PythonRuns(exe);
}

bool HttpGetToStream(const std::wstring& url, std::ostream* out, std::string* text) {
    URL_COMPONENTS parts{sizeof(parts)};
    wchar_t host[256]{};
    wchar_t path[2048]{};
    parts.lpszHostName = host;
    parts.dwHostNameLength = 255;
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = 2047;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts)) return false;
    HINTERNET session = WinHttpOpen(L"LegoDimensionsLauncher/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        session = WinHttpOpen(L"LegoDimensionsLauncher/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                             WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (!session) return false;
    WinHttpSetTimeouts(session, 20000, 20000, 20000, 180000);
    bool ok = false;
    if (HINTERNET connect = WinHttpConnect(session, host, parts.nPort, 0)) {
        if (HINTERNET request = WinHttpOpenRequest(connect, L"GET", path[0] ? path : L"/", nullptr, WINHTTP_NO_REFERER,
                                                   WINHTTP_DEFAULT_ACCEPT_TYPES, parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)) {
            if (WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(request, nullptr)) {
                DWORD status_code = 0, status_size = sizeof(status_code);
                if (WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &status_size, WINHTTP_NO_HEADER_INDEX) &&
                    status_code >= 200 && status_code < 300) {
                    std::vector<char> buffer(1 << 16);
                    DWORD available = 0;
                    ok = true;
                    while (WinHttpQueryDataAvailable(request, &available) && available > 0) {
                        DWORD read = 0;
                        if (!WinHttpReadData(request, buffer.data(), static_cast<DWORD>(buffer.size()), &read) || !read) break;
                        if (out) out->write(buffer.data(), read);
                        if (text) text->append(buffer.data(), read);
                    }
                    if (out && !out->good()) ok = false;
                }
            }
            WinHttpCloseHandle(request);
        }
        WinHttpCloseHandle(connect);
    }
    WinHttpCloseHandle(session);
    return ok;
}

std::wstring PortableZipUrl(const std::string& json) { // "browser_download_url" do zip portatil
    const std::string key = "\"browser_download_url\":\"";
    for (size_t at = json.find(key); at != std::string::npos; at = json.find(key, at + 1)) {
        const size_t begin = at + key.size(), end = json.find('"', begin);
        if (end == std::string::npos) break;
        std::string url = json.substr(begin, end - begin);
        std::string low = url;
        for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (low.find(".zip") == std::string::npos) continue;
        if (low.find("portable") == std::string::npos && low.find("portatil") == std::string::npos) continue;
        return std::wstring(url.begin(), url.end());
    }
    return {};
}

int RunTar(const std::wstring& args) { // o mesmo tar.exe do Windows que o instalador usa
    wchar_t system[MAX_PATH];
    GetSystemDirectoryW(system, MAX_PATH);
    std::wstring command = L"\"" + (fs::path(system) / L"tar.exe").wstring() + L"\" " + args;
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, g_root.c_str(), &si, &pi)) return -1;
    WaitForSingleObject(pi.hProcess, 300000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

// Baixa o zip portatil da ultima release e repoe so tools\python (nada do jogo, nada das configuracoes do usuario).
void RepairPythonSilently() {
    PythonLog(L"tools\\python incompleto: repondo pela ultima release");
    std::string repo = "vascon-es/lego-dimensions-pc";
    if (const char* custom = std::getenv("LD_REPO"); custom && *custom) repo = custom;
    std::string json;
    const std::wstring api = L"https://api.github.com/repos/" + std::wstring(repo.begin(), repo.end()) + L"/releases/latest";
    if (!HttpGetToStream(api, nullptr, &json)) {
        PythonLog(L"nao consegui falar com o GitHub");
        return;
    }
    const std::wstring url = PortableZipUrl(json);
    if (url.empty()) {
        PythonLog(L"a ultima release nao tem o zip portatil");
        return;
    }
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    const fs::path zip = fs::path(temp) / L"ldpc_python_fix.zip";
    bool downloaded = false;
    {
        std::ofstream out(zip, std::ios::binary | std::ios::trunc);
        downloaded = out && HttpGetToStream(url, &out, nullptr);
        std::error_code size_ec;
        downloaded = downloaded && fs::is_regular_file(zip, size_ec) && fs::file_size(zip, size_ec) > 50000000;
    }
    if (!downloaded) {
        PythonLog(L"download do zip portatil falhou");
        DeleteFileW(zip.c_str());
        return;
    }
    PythonLog(L"zip baixado: extraindo tools\\python");
    // o zip do pacote tem uma pasta na raiz ("LEGO Dimensions PC\"): tenta com e sem ela
    if (RunTar(L"-xf " + Quote(zip.wstring()) + L" -C " + Quote(g_root.wstring()) + L" --strip-components 1 \"*/tools/python*\"") != 0 ||
        !PythonComplete(false)) {
        RunTar(L"-xf " + Quote(zip.wstring()) + L" -C " + Quote(g_root.wstring()) + L" \"tools/python*\"");
    }
    DeleteFileW(zip.c_str());
    PythonLog(PythonComplete(false) ? L"tools\\python reposto" : L"tools\\python continua incompleto (rodar Atualizar)");
}

// Chamado uma vez no comeco, numa thread: ninguem ve nada. LD_NO_PYFIX desliga (teste).
void EnsurePythonSilently() {
    if (g_dev_tree || std::getenv("LD_NO_PYFIX")) return;
    if (g_pyfix_running.exchange(true)) return;
    if (!PythonComplete(true)) {
        // uma tentativa por dia: se a pasta for somente leitura (ou o download falhar), nao baixa 190 MB a cada abertura
        const fs::path marker = g_root / L"build" / L"python.repair";
        std::error_code ec;
        const auto last = fs::last_write_time(marker, ec);
        if (!ec && fs::file_time_type::clock::now() - last < std::chrono::hours(24)) {
            g_pyfix_running = false;
            return;
        }
        fs::create_directories(marker.parent_path(), ec);
        std::ofstream(marker, std::ios::trunc) << "reparo do tools\\python\n";
        RepairPythonSilently();
    }
    g_pyfix_running = false;
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    int argc=0;LPWSTR* argv=CommandLineToArgvW(GetCommandLineW(),&argc);
    fs::path test_report;
    if(argv&&argc==3&&std::wstring(argv[1])==L"--self-test") {g_self_test=true;test_report=argv[2];}
    fs::path screenshots;
    if(argv&&argc==3&&std::wstring(argv[1])==L"--screenshot") screenshots=argv[2];
    if(argv)LocalFree(argv);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ui::InitProcess();
    wchar_t exe[MAX_PATH * 4];
    GetModuleFileNameW(nullptr, exe, MAX_PATH * 4);
    g_root = fs::path(exe).parent_path();
    {
        // Fase 66: o launcher tambem pode ficar dentro do build\ (ao lado do lego_dimensions.exe): a raiz e a pasta de cima
        std::error_code ec;
        if (fs::is_regular_file(g_root / L"lego_dimensions.exe", ec) && fs::is_directory(g_root.parent_path() / L"assets", ec)) {
            g_root = g_root.parent_path();
        }
        g_dev_tree = fs::is_regular_file(g_root / L"CMakeLists.txt", ec) && fs::is_directory(g_root / L"src", ec);
    }
    // Fase 61: idioma escolhido no launcher (launcher.ini); "auto" segue LD_LANG / Windows
    if (const std::wstring choice = g_self_test?L"en":ReadIni(L"idioma", L"en"); choice != L"auto" && !choice.empty()) {
        SetEnvironmentVariableW(L"LD_LANG", choice == L"pt" ? L"pt" : L"en");
    }
    SetEnvironmentVariableW(L"LD_LANG", ui::Pt() ? L"pt" : L"en"); // Fase 60
    SetEnvironmentVariableW(L"PYTHONIOENCODING", L"utf-8"); // Fase 60: o log da preparacao chega em UTF-8 (nomes de DLC)
    const DWORD style = WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    const RECT place = ui::FitWindow(kW, kH, style); // Fase 61: cabe em telas pequenas
    g_font = ui::Font(15);
    g_small = ui::Font(13);
    g_label = ui::Font(11.5f, FW_SEMIBOLD);
    g_button = ui::Font(15, FW_SEMIBOLD);
    g_field_brush = CreateSolidBrush(ui::kField);
    g_bg_brush = CreateSolidBrush(ui::kBg);
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = g_bg_brush;
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    wc.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON, S(16), S(16), 0));
    wc.lpszClassName = L"LegoDimensionsPcLauncher";
    RegisterClassExW(&wc);
    g_main = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"LEGO Dimensions PC", style, place.left, place.top, place.right, place.bottom,
                             nullptr, nullptr, instance, nullptr);
    const DWORD round = 2; // DWMWCP_ROUND: cantos arredondados no Windows 11
    DwmSetWindowAttribute(g_main, 33, &round, sizeof(round));
    g_version = ReadVersion();
    if(g_self_test) {
        const int result=SelfTest(test_report);DestroyWindow(g_main);CoUninitialize();return result;
    }
    if(!screenshots.empty()) {
        const int result=Screenshots(screenshots);DestroyWindow(g_main);CoUninitialize();return result;
    }
    LoadSettings();
    std::thread(EnsurePythonSilently).detach(); // 4.4.4: confere (e repoe, se faltar) o Python portatil, sem avisar
    WakeMpServer(); // 4.0: com o multiplayer ligado, acorda o servidor enquanto voce navega no launcher
    EnsureTrophyIcons(); // 3.0
    ShowWindow(g_main, show);
    if (GetEnvironmentVariableW(L"LD_LAUNCHER_ABRIR_MP", nullptr, 0)) OpenMpDialog(); // teste da janela da sala
    if (const std::wstring custom_repo = ReadIni(L"repo", L""); !custom_repo.empty()) {
        SetEnvironmentVariableW(L"LD_REPO", custom_repo.c_str());
    }
    LoadXInput(); // issue #3: controle no launcher
    SetTimer(g_main, kPadTimer, 16, nullptr);
    SetTimer(g_main, kUpdateCheckTimer, 1000, nullptr); // verifica atualizacao ao abrir
    SetTimer(g_main, kToypadSyncTimer, 500, nullptr);   // sincroniza persistencia do toypad e fecha com o jogo
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if ((!g_names_window || !IsDialogMessageW(g_names_window, &msg)) && (!g_mp_window || !IsDialogMessageW(g_mp_window, &msg))) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    CoUninitialize();
    return 0;
}
