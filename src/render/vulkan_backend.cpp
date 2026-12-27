#include "render/vulkan_backend.h"
#include "common/simd.h"
#include "render/fsr1_spv.h" // 1.9.1: AMD FidelityFX FSR 1, TAA e entradas dos upscalers (SPIR-V gerado)
#include "render/hdr_spv.h"  // HDR nativo (tools/shaders/gerar_hdr.py)

#include <algorithm>
#include <array>
#include <cmath>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <thread>
#include <cctype>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <tuple>
#include <type_traits>
#include <vector>

#include <windows.h>
#include <dxgi1_6.h> // HDR nativo: estado do HDR do Windows e brilho maximo da tela (carregado em tempo de execucao)

#include <io.h> // Fase 70: _commit

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

// 1.9.1: AMD FSR 2 / 3 / 4 pela FFX API (externals/fidelityfx-sdk, DLLs assinadas carregadas em tempo de execucao)
#ifndef _WINDOWS
#define _WINDOWS 1
#endif
#include "ffx_api_loader.h"
#include "ffx_upscale.h"
#include "vk/ffx_api_vk.h"
#include <xess/xess.h>
#include <xess/xess_vk.h>
#include "render/ngx_vk_abi.h"

namespace render {

std::atomic<u64> g_temp_staging_count{0}; // Fase 59: texturas que foram por um buffer temporario (Fase 61: definido aqui, usado tambem no staging do frame)

namespace {

std::atomic<bool> g_enabled{true};
// Camada de validacao: DESLIGADA por padrao desde a Fase 24.5. Medido: com ela, gravar um frame
// de 6000 draws leva ~60 ms (12 a 14 fps); sem ela, ~2 ms (30 fps, o limite do proprio jogo).
// --vulkan-validation liga (erro encerra o processo); --vulkan-validation-continue liga e so registra.
std::atomic<bool> g_validation{false};
std::atomic<bool> g_validation_abort{true}; // erro de validacao encerra o processo (--vulkan-validation-continue)
std::atomic<u64> g_validation_errors{0}, g_validation_warnings{0};
// HDR nativo (menu Graficos / launcher.ini): pedido, niveis e o que o swapchain atual faz (HdrState)
std::atomic<bool> g_hdr_wanted{false};
std::atomic<float> g_hdr_peak{1000.0f}, g_hdr_paper_white{200.0f};
std::atomic<int> g_hdr_state{0};
std::atomic<float> g_display_peak{0.0f};
bool g_colorspace_ext = false;                 // VK_EXT_swapchain_colorspace na instancia (sem ela, so SRGB_NONLINEAR)
PFN_vkSetHdrMetadataEXT g_set_hdr_metadata = nullptr; // VK_EXT_hdr_metadata (opcional)

// ----------------------- funcoes do Vulkan, carregadas da DLL -----------------------
#define VK_GLOBAL_FUNCTIONS(X) X(vkCreateInstance) X(vkEnumerateInstanceLayerProperties) X(vkEnumerateInstanceExtensionProperties)
#define VK_INSTANCE_FUNCTIONS(X)                                                                   \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties)            \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkEnumerateDeviceExtensionProperties)            \
    X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)           \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR) X(vkGetPhysicalDeviceSurfacePresentModesKHR)           \
    X(vkCreateWin32SurfaceKHR) X(vkDestroySurfaceKHR) X(vkCreateDevice) X(vkGetDeviceProcAddr)       \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFeatures2) X(vkGetPhysicalDeviceProperties2) X(vkGetPhysicalDeviceMemoryProperties2)
#define VK_DEVICE_FUNCTIONS(X)                                                                     \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkCreateSwapchainKHR)             \
    X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR)                   \
    X(vkQueuePresentKHR) X(vkCreateImageView) X(vkDestroyImageView) X(vkCmdBeginRendering)         \
    X(vkCmdEndRendering) X(vkCmdSetBlendConstants) X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask) X(vkCmdSetStencilReference) X(vkCmdDraw) X(vkCmdClearColorImage) X(vkCreateCommandPool) \
    X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkResetCommandBuffer)                    \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer)                                                  \
    X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkCreateFence) X(vkDestroyFence)                  \
    X(vkWaitForFences) X(vkGetFenceStatus) X(vkResetFences) X(vkQueueSubmit) X(vkCreateBuffer) X(vkDestroyBuffer)      \
    X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory)     \
    X(vkMapMemory) X(vkUnmapMemory) X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreatePipelineLayout)      \
    X(vkDestroyPipelineLayout) X(vkCreateGraphicsPipelines) X(vkDestroyPipeline)                   \
    X(vkCreatePipelineCache) X(vkDestroyPipelineCache) X(vkGetPipelineCacheData)                   \
    X(vkCmdBindPipeline) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdPushConstants)              \
    X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCmdDrawIndexed) X(vkCreateImage)         \
    X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateSampler)      \
    X(vkDestroySampler) X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout)             \
    X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) X(vkAllocateDescriptorSets) X(vkFreeDescriptorSets) \
    X(vkUpdateDescriptorSets) X(vkCmdBindDescriptorSets) X(vkCmdPipelineBarrier)                   \
    X(vkCmdCopyBufferToImage) X(vkQueueWaitIdle) X(vkResetDescriptorPool) X(vkCmdCopyImageToBuffer) X(vkCmdClearAttachments) X(vkCmdCopyImage) X(vkCmdBlitImage) \
    X(vkCmdSetCullMode) X(vkCmdSetFrontFace) X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp)    \
    X(vkCmdSetStencilTestEnable) X(vkCmdSetStencilOp) \
    X(vkCreateQueryPool) X(vkDestroyQueryPool) X(vkCmdResetQueryPool) X(vkCmdWriteTimestamp) X(vkGetQueryPoolResults) \
    X(vkCmdBeginQuery) X(vkCmdEndQuery)

#define DECLARE(name) PFN_##name name = nullptr;
struct Functions {
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
    VK_GLOBAL_FUNCTIONS(DECLARE)
    VK_INSTANCE_FUNCTIONS(DECLARE)
    VK_DEVICE_FUNCTIONS(DECLARE)
} vk;
#undef DECLARE

const char* ResultName(VkResult result) {
    switch (result) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_NOT_READY: return "VK_NOT_READY";
    case VK_TIMEOUT: return "VK_TIMEOUT";
    case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
    case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
    case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
    case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR: return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
    default: return "Vulkan error";
    }
}

// ------------------------------- estado -----------------------------------
// Fase 41: o que o draw fixa de rasterizacao e de profundidade / estencil. O pipeline monolitico grava
// isto como estado estatico; os pipelines ligados de bibliotecas (GPL) recebem como estado dinamico
// em cada draw, para cada par ter uma biblioteca so de VS e uma so de PS.
struct FixedState {
    VkCullModeFlags cull = VK_CULL_MODE_NONE;
    VkFrontFace front = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    VkBool32 clamp = VK_FALSE;
    VkBool32 depth_test = VK_FALSE, depth_write = VK_FALSE;
    VkCompareOp depth_compare = VK_COMPARE_OP_NEVER;
    VkBool32 stencil_test = VK_FALSE;
    VkStencilOpState front_ops{}, back_ops{};
};

constexpr u32 kDepthSampleQueries = 2048;
constexpr u64 kConservativeDepthSamples = 0x2ffffff;

struct State {
    std::mutex mutex;
    bool active = false;
    std::string error;
    HMODULE library = nullptr;
    HWND hwnd = nullptr;

    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties properties{};
    u32 queue_family = 0;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;

    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkSurfaceFormatKHR format{};
    // HDR nativo: formato em que a imagem do jogo e as sobreposicoes do port sao desenhadas (pipelines base, FSR 1,
    // reducao, ajustes de imagem). Igual ao do swapchain no SDR; no HDR, uma imagem B8G8R8A8 intermediaria.
    VkFormat window_format = VK_FORMAT_B8G8R8A8_UNORM;
    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    VkExtent2D extent{};
    std::vector<VkImage> images;
    std::vector<VkImageView> views;
    // Fase 20: sem VkRenderPass nem VkFramebuffer; a renderizacao comeca com vkCmdBeginRendering
    // (dynamic rendering, nucleo do Vulkan 1.3) direto nas VkImageView.

    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkSemaphore image_available = VK_NULL_HANDLE;
    // Fase 83: o acquire tambem sinaliza esta fence, e a CPU espera por ela antes do submit (ver DrawFrame)
    VkFence acquire_fence = VK_NULL_HANDLE;
    std::vector<VkSemaphore> abandoned_semaphores; // de acquires que nunca terminaram (so destruidos no fim)
    std::vector<VkFence> abandoned_fences;
    // Um semaforo de "render terminou" por imagem do swapchain: a apresentacao segura o
    // semaforo ate a imagem voltar, entao um unico semaforo podia ser sinalizado ainda em uso
    // (VUID-vkQueueSubmit-pSignalSemaphores-00067, apontado pela validacao na Fase 19).
    std::vector<VkSemaphore> render_finished;
    VkFence in_flight = VK_NULL_HANDLE;

    VkClearColorValue clear{{0.05f, 0.05f, 0.07f, 1.0f}};
    std::atomic<u64> presented{0};
    std::atomic<u64> skipped{0};
    u32 swapchain_rebuilds = 0;
    std::atomic<bool> swapchain_dirty{false};
    std::atomic<bool> samplers_dirty{false};

    // ---- geometria do jogo (Fase 17) ----
    struct HostBuffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        u8* mapped = nullptr;
        u64 size = 0;
        u64 head = 0; // proxima posicao livre do anel
    };
    HostBuffer vertices; // 32 MiB, HOST_VISIBLE | HOST_COHERENT, mapeado o tempo todo
    HostBuffer indices;  // 16 MiB
    VkShaderModule vertex_shader = VK_NULL_HANDLE;
    VkShaderModule fragment_shader = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    // (stride, formato e offset da posicao, tem cor, offset da cor, strip, blend, formato e offset do UV)
    std::map<std::tuple<u32, u32, u32, bool, u32, bool, bool, u32, u32>, VkPipeline> pipelines;
    // ---- texturas (Fase 18) ----
    struct Texture {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        u32 view_type = 0; // 0 = 2D, 1 = cubo, 3 = 3D (mesma numeracao de GameDraw::Image::view_type)
        VkImageView array_view = VK_NULL_HANDLE; // cubo: as 6 faces como array 2D (ha shaders que o declaram assim)
        VkImageView face_view = VK_NULL_HANDLE;  // cubo: so a face 0, como 2D, para slots que o shader declara 2D
        u32 width = 0, height = 0, depth = 1, levels = 1, layers = 1; // para reenvio (UpdateTexture)
        u64 bytes = 0;
        // Fase 59: memoria vinda de um bloco do pool (memory fica nulo): bloco, posicao e tamanho reservado
        u32 pool_chunk = ~0u;
        u64 pool_offset = 0, pool_size = 0;
        u32 last_used = 0; // Fase 59: ultimo frame (frame_serial) que a usou; descarte das esquecidas
    };
    std::unordered_map<u64, Texture> textures; // chave do jogo -> textura; 0 = branco 1x1 (Fase 59: hash, era arvore)
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    HostBuffer staging; // 40 MiB, origem das copias buffer -> imagem
    // Fase 39: staging dos envios gravados no proprio frame. Duas metades alternadas: a do frame em
    // voo so e reescrita depois da fence dele (um frame em voo por vez).
    HostBuffer frame_staging;
    u32 frame_half = 0;
    u64 frame_head = 0;
    // Fase 59: copias para o staging reservadas por threads de textura e ainda em andamento (por metade).
    // O DrawFrame espera zerar as da metade dele antes do vkQueueSubmit.
    std::atomic<int> staging_inflight[2]{};
    // Fase 59: buffers temporarios de envio (textura que nao coube no staging do frame) e o frame que os
    // gravou (0 = ainda nao gravado); destruidos depois que a fence desse frame volta.
    struct TempStaging {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        u64 bytes = 0;
        u32 recorded_serial = 0;
    };
    std::vector<TempStaging> temp_staging;
    std::vector<TempStaging> staging_pool;
    std::mutex staging_pool_mutex;
    struct PendingUpload {
        VkBuffer source = VK_NULL_HANDLE; // Fase 59: buffer temporario (staging do frame cheio); nulo = staging do frame
        VkImage image = VK_NULL_HANDLE;
        VkImageLayout old_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        u32 levels = 1, layers = 1, region_count = 0;
        VkBufferImageCopy regions[16]{};
    };
    std::vector<PendingUpload> pending_uploads;
    VkCommandBuffer upload_command = VK_NULL_HANDLE;
    u64 texture_bytes = 0;
    std::atomic<u64> textured_draws{0};
    bool memory_budget = false; // Fase 59: VK_EXT_memory_budget ligado
    double draw_frame_ms[8] = {}; // Fase 59: etapas do ultimo DrawFrame (ver LastDrawFrameTimes)
    // Fase 75: tempo de GPU de cada quadro (timestamp no comeco e no fim do command buffer do frame). A espera
    // "frame anterior" do [QUADRO-LENTO] dominava os quadros lentos de um jogador (RX 9070 XT, 5 h): este numero
    // diz se a GPU demorou mesmo naquele quadro. LD_GPU_TIME=0 desliga.
    std::atomic<bool> native_boot_raster{true}; // as telas de licenca usam coordenadas 2D do PS4
    VkQueryPool timestamps = VK_NULL_HANDLE;
    VkQueryPool depth_samples = VK_NULL_HANDLE;
    bool precise_depth_samples = false;
    struct DepthDump {
        size_t position; // entre draws na fila, entre consultas depois de gravar o frame
        u64 address;
        VulkanRenderer::DepthSampleSink sink;
        u32 unmeasured = 0;
    };
    std::vector<DepthDump> queued_depth_dumps, submitted_depth_dumps;
    u32 submitted_depth_queries = 0;
    u64 depth_sample_counter = 0;
    double timestamp_period_ns = 0;
    bool timestamps_written = false;
    std::atomic<double> last_gpu_ms{0};
    // ---- shaders do jogo (Fase 19) ----
    bool game_shaders = false; // o dispositivo foi criado com os recursos que os modulos pedem
    bool validation = false;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    struct GamePair {
        VkShaderModule vs = VK_NULL_HANDLE, ps = VK_NULL_HANDLE;
        VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        std::vector<GamePairLayout::Binding> bindings;
        VkPipeline vs_lib = VK_NULL_HANDLE, fs_lib = VK_NULL_HANDLE; // Fase 41: bibliotecas pre-rasterizacao / fragment shader
    };
    std::unordered_map<u64, GamePair> game_pairs; // Fase 59: hash (consultado a cada draw)
    std::unordered_map<u64, VkPipeline> game_pipelines; // hash de 64 bits do estado (Fase 28: antes, um vetor por draw)
    HostBuffer storage;                           // anel de storage buffers (constantes do jogo)
    HostBuffer statics;                           // geometria que nao muda (cache por endereco do jogo)
    bool static_reset = false;                    // encheu: esvazia depois do proximo frame
    std::atomic<u32> static_generation{1};
    VkDescriptorPool frame_pool = VK_NULL_HANDLE; // sets dos draws do jogo; esvaziado a cada frame
    std::unordered_map<u64, VkSampler> game_samplers;
    // ---- leitura de volta de alvos minusculos (Fase 25) ----
    struct Readback {
        u64 address = 0;
        u32 width = 0, height = 0, bytes_per_pixel = 0;
        bool pending = false; // copiado neste frame: os bytes estao no buffer quando a fence sinalizar
    };
    Readback readbacks[8];
    u32 readback_count = 0;
    HostBuffer readback; // 8 x 256 bytes
    std::atomic<u64> game_draws{0};
    // ---- alvos de render do jogo (Fase 20) ----
    struct RenderTarget {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;     // anexo, e amostragem pelos shaders do jogo
        VkImageView raw_view = VK_NULL_HANDLE; // os bytes como estao (UNORM), para copiar a janela
        VkImageView sample_view = VK_NULL_HANDLE; // profundidade: so o aspecto de profundidade, para os shaders
        VkImageView opaque_sample_view = VK_NULL_HANDLE; // fundo da pausa: alpha da cena ignorado
        VkDescriptorSet present_set = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        u32 width = 0, height = 0;
        u32 game_width = 0, game_height = 0; // 1.9.1: o tamanho que o jogo pediu (width/height = o da imagem, escalada)
        bool depth = false;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED; // acompanhado enquanto o frame e gravado
        u64 address = 0;
        // Fase 32: a mesma imagem como array 2D de 1 camada (ha shaders que declaram assim o slot).
        VkImageView array_view = VK_NULL_HANDLE;
        // Fase 32: copia para draws que amostram o proprio alvo (distorcao, brilho, portais). No PS4
        // isso le o que ja esta no alvo; no Vulkan o draw amostra esta copia, tirada antes dele.
        VkImage copy_image = VK_NULL_HANDLE;
        VkDeviceMemory copy_memory = VK_NULL_HANDLE;
        VkImageView copy_view = VK_NULL_HANDLE;
        VkImageLayout copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        bool copy_fresh = false; // a copia ainda vale (nada novo foi desenhado no alvo por fora dela)
    };
    std::unordered_map<u64, RenderTarget> targets;            // (endereco, tamanho, formato) -> alvo (no estavel: ponteiros valem)
    std::unordered_map<u64, RenderTarget*> target_by_address; // o alvo mais recente de cada endereco
    RenderTarget* last_screen = nullptr;            // ultimo alvo de cor grande desenhado
    VkImage fallback_images[2]{};                   // branco 1x1: cubo / array, e 3D
    VkDeviceMemory fallback_memory[2]{};
    VkImageView fallback_views[4]{};                // por tipo de view: 2D (nao usado), cubo, array 2D, 3D
    bool independent_blend = false;
    bool gpl = false; // Fase 41: bibliotecas de pipeline ligadas (extensao + recurso presentes e nao desligado)
    PFN_vkCmdSetDepthClampEnableEXT set_depth_clamp = nullptr;
    // Fase 54: detector de GPU travada. A GPU grava o indice do draw que comecou (offset 0) e do que
    // terminou (offset 4); se o frame nao termina, o relatorio diz qual draw ficou preso.
    PFN_vkCmdWriteBufferMarkerAMD write_marker = nullptr;
    PFN_vkGetDeviceFaultInfoEXT get_fault_info = nullptr;
    HostBuffer markers;
    u32 frame_serial = 0;
    struct DrawInfo {
        u64 pair_key, pipeline_key;
        u32 queue_index, count, instance_count, index_type;
        s32 base_vertex;
        bool indexed;
        u32 color_count, color_w, color_h, color_format;
        u32 depth_w, depth_h;
        u32 image_count, target_images, buffer_count;
        u64 buffer_bytes, vertex_bytes;
        float viewport_w, viewport_h;
        struct Img {
            u32 binding, is_target, w, h, format, depth, levels, view_type, array;
            u64 key;
        } images[4];
        struct Smp {
            u32 binding, wrap_u, wrap_v, point, compare, border, lod, filter;
        } samplers[4];
        u32 sampler_count;
    };
    std::vector<DrawInfo> frame_draws; // draws gravados no ultimo frame enviado
    std::vector<DrawInfo> previous_draws; // Fase 54c: os do frame antes dele
    bool device_lost = false;
    u32 hang_timeouts = 0;             // esperas seguidas pela fence que estouraram o tempo
    bool hang_reported = false;
    // Fase 54b: o que o fim do frame fez (para o relatorio)
    struct TailInfo {
        u32 passes, feedback_copies, readbacks;
        u32 shown_w, shown_h, shown_format;
        u64 shown_address;
        u32 targets_total, targets_new;
    } tail{};
    u32 targets_before_frame = 0;
    // Fase 54e: envios de textura. No comeco do frame (staging do frame) e fora dele (submissao propria).
    u32 staged_last_frame = 0;
    u64 staged_bytes_last_frame = 0;
    u32 immediate_since_frame = 0; // submissoes proprias desde o ultimo frame enviado
    u64 frame_vertex_bytes = 0, frame_index_bytes = 0, frame_storage_bytes = 0;
    u64 peak_vertex_bytes = 0, peak_index_bytes = 0, peak_storage_bytes = 0; // Fase 54f: maior frame
    std::atomic<u64> feedback_skipped{0}, ring_rejected{0}, feedback_copies{0}, feedback_draws{0};
    std::atomic<u32> last_frame_passes{0};
    std::atomic<bool> last_frame_showed_target{false};
    struct QueuedGame {
        const GamePair* pair;
        u64 pair_key; // Fase 54: para o relatorio de GPU travada
        VkPipeline pipeline;
        u64 pipeline_key; // Fase 45: pipeline pendente (compilando nas threads) quando `pipeline` e nulo
        FixedState fixed; // Fase 41: estado dinamico do draw (usado pelos pipelines ligados)
        RenderTarget* colors[8];
        u32 color_count;
        RenderTarget* depth;
        bool clear_depth;
        bool world_camera;
        bool depth_write; // o pipeline grava profundidade (z_enable e z_write do jogo)
        bool stencil_write;       // o teste de estencil esta ligado e alguma operacao altera o valor
        bool clear_stencil;
        bool count_depth_samples;
        u32 clear_stencil_value;
        u32 stencil_ref[2];       // DB_STENCILREFMASK da frente e de tras
        bool stencil_op_value[2]; // a referencia do Vulkan e o valor de operacao (ha REPLACE_OP)
        float clear_depth_value;
        u64 vertex_offsets[8];
        bool vertex_static[8];
        u32 binding_count;
        bool indexed;
        bool index_static;
        u64 index_offset;
        u32 count;
        VkIndexType index_type;
        u32 instance_count;
        s32 base_vertex;
        struct {
            u32 binding;
            u64 offset, bytes;
        } buffers[24];
        u32 buffer_count;
        struct {
            u32 binding;
            VkImageView view;
            RenderTarget* target; // nao nulo: a imagem e um alvo de render
            bool array;           // amostrado pela view de array 2D
            u64 texture_key;      // Fase 45: textura pendente (resolvida no DrawFrame); 0 = ja resolvida
            u32 view_type;
            u64 source_key;       // Fase 54d: textura do jogo (para o relatorio de GPU travada)
        } images[16];
        u32 image_count;
        u32 pending_images; // Fase 45: imagens ainda sem textura; o DrawFrame resolve antes de gravar
        struct {
            u32 binding;
            VkSampler sampler;
            u32 raw[7]; // Fase 54d: wrap_u, wrap_v, point, compare, border, lod, filter (relatorio de GPU travada)
        } samplers[16];
        u32 sampler_count;
        u8 push[120];
        VkViewport viewport;
        VkRect2D scissor;
        float blend_constants[4];
    };
    std::vector<QueuedGame> queue_game;
    struct Queued { // draw do pipeline base: desenhado por cima, direto na imagem da janela
        VkPipeline pipeline;
        u64 vertex_offset, index_offset;
        u32 index_count;
        VkIndexType index_type;
        bool has_color;
        bool extra_binding; // binding 1 (branco fixo) em uso: falta cor ou UV no vertice
        VkDescriptorSet texture;
        float mvp[16];
        VkViewport viewport;
    };
    std::vector<Queued> queue_draws;
    std::atomic<u64> draws_queued{0}, draws_rendered{0}, bytes_uploaded{0};
    std::atomic<u32> last_frame_draws{0};
    u32 pipelines_created = 0;
} g;

VkResult QueueWaitIdle(); // Fase 70b: fila do Vulkan com mutex proprio (ver g_queue_mutex)
VkResult QueueSubmit(u32 count, const VkSubmitInfo* submits, VkFence fence);

constexpr u64 kVertexRingBytes = 256ull << 20; // a cena 3D copia os vertices de cada draw (Fase 20)
constexpr u64 kIndexRingBytes = 128ull << 20; // Fase 54f: 64 -> 128 MiB (metade por frame)
// Inicio do anel de vertices: 4 bytes 0xFF (cor branca dos draws sem cor) e, a partir do byte 16,
// o quad que copia o alvo de render do jogo para a janela (4 vertices: posicao float3 + UV float2).
constexpr u64 kWhiteBytes = 128;
constexpr u64 kPresentQuadOffset = 16;
constexpr u64 kIndexReserved = 16; // inicio do anel de indices: os 6 indices do quad de apresentacao
constexpr size_t kMaxDrawsPerFrame = 16384;
constexpr u32 kMaxTargets = 256;
constexpr u64 kStagingBytes = 40ull << 20;
constexpr u64 kFrameStagingHalf = 256ull << 20; // Fase 39: por metade; Fase 45: 48 -> 128 -> 256 MiB (sem overflow na troca de area)
VulkanRenderer::UploadStats g_upload_stats; // com g.mutex
// Fase 43: modulos e layouts compartilhados entre pares (ver SharedModule)
std::mutex g_shared_mutex;
std::unordered_map<u64, VkShaderModule> g_module_cache;                                     // hash do SPIR-V
std::map<std::vector<u32>, std::pair<VkDescriptorSetLayout, VkPipelineLayout>> g_layout_cache; // bindings
constexpr u32 kMaxTextures = 4096;
constexpr u64 kStorageRingBytes = 128ull << 20; // Fase 54f: 64 -> 128 MiB (metade por frame)
constexpr u64 kStaticBytes = 768ull << 20;
constexpr u64 kZeroBytes = 4096; // inicio do anel de storage: zeros, para bindings sem buffer do jogo

void DestroyPipelines();
bool CreateTexture(u64 key, const TextureData& data);
bool CreateFallbackViews();
void PrewarmTargetPool(); // Fase 61

bool Fail(const char* what, VkResult result = VK_SUCCESS) {
    char text[256];
    if (result != VK_SUCCESS) {
        std::snprintf(text, sizeof(text), "%s: %s (%d)", what, ResultName(result), static_cast<int>(result));
    } else {
        std::snprintf(text, sizeof(text), "%s", what);
    }
    g.error = text;
    return false;
}

bool LoadLibraryAndGlobals() {
    g.library = LoadLibraryA("vulkan-1.dll");
    if (!g.library) {
        return Fail("vulkan-1.dll not found (graphics driver lacks Vulkan support?)");
    }
    vk.vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(g.library, "vkGetInstanceProcAddr"));
    if (!vk.vkGetInstanceProcAddr) {
        return Fail("vkGetInstanceProcAddr missing from vulkan-1.dll");
    }
#define LOAD(name) vk.name = reinterpret_cast<PFN_##name>(vk.vkGetInstanceProcAddr(nullptr, #name));
    VK_GLOBAL_FUNCTIONS(LOAD)
#undef LOAD
    return vk.vkCreateInstance ? true : Fail("vkCreateInstance missing");
}

// Mensagens das camadas de validacao: as 3 primeiras de cada tipo vao para o log, o resto so conta.
VKAPI_ATTR VkBool32 VKAPI_CALL DebugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
                                             const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    static std::mutex mutex;
    static std::map<s32, u32> seen;
    const bool error = severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    ++(error ? g_validation_errors : g_validation_warnings);
    std::lock_guard lock(mutex);
    const u32 count = ++seen[data->messageIdNumber];
    if (error && g_validation_abort) {
        // Erro de validacao e tratado como fatal: a mensagem vai para o log e o processo termina
        // ali mesmo, para o erro nao se perder no meio de milhares de linhas.
        std::printf("[VK-VALIDATION] FATAL ERROR %s: %s\n[VK-VALIDATION] execution aborted (use --vulkan-validation-continue to "
                    "only log)\n",
                    data->pMessageIdName ? data->pMessageIdName : "?", data->pMessage ? data->pMessage : "");
        std::fflush(stdout);
        TerminateProcess(GetCurrentProcess(), 70);
    }
    if (count <= 3) {
        std::printf("[VK-VALIDATION] %s %s: %.1400s\n", error ? "ERROR" : "aviso", data->pMessageIdName ? data->pMessageIdName : "?",
                    data->pMessage ? data->pMessage : "");
        if (count == 3) {
            std::printf("[VK-VALIDATION]   (further repeats of this type are only counted)\n");
        }
        std::fflush(stdout);
    }
    return VK_FALSE;
}

void DestroyUpscalerContexts();

struct XessApi {
    bool tried = false, ok = false;
    HMODULE module = nullptr;
    decltype(&xessGetVersion) GetVersion = nullptr;
    decltype(&xessVKGetRequiredInstanceExtensions) VKGetRequiredInstanceExtensions = nullptr;
    decltype(&xessVKGetRequiredDeviceExtensions) VKGetRequiredDeviceExtensions = nullptr;
    decltype(&xessVKGetRequiredDeviceFeatures) VKGetRequiredDeviceFeatures = nullptr;
    decltype(&xessVKCreateContext) VKCreateContext = nullptr;
    decltype(&xessVKInit) VKInit = nullptr;
    decltype(&xessVKExecute) VKExecute = nullptr;
    decltype(&xessGetOptimalInputResolution) GetOptimalInputResolution = nullptr;
    decltype(&xessSetVelocityScale) SetVelocityScale = nullptr;
    decltype(&xessDestroyContext) DestroyContext = nullptr;
} g_xess_api;
bool g_xess_device_ready = false;
std::atomic<bool> g_xess_wanted{false};
std::atomic<bool> g_xess_native{false};

bool LoadXessApi() {
    if (g_xess_api.tried) {
        return g_xess_api.ok;
    }
    g_xess_api.tried = true;
    wchar_t path[MAX_PATH * 2] = {};
    GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    const std::filesystem::path dll = std::filesystem::path(path).parent_path() / L"libxess.dll";
    g_xess_api.module = LoadLibraryW(dll.c_str());
    if (!g_xess_api.module) {
        return false;
    }
    auto load = [&](auto& fn, const char* name) -> bool {
        fn = reinterpret_cast<std::decay_t<decltype(fn)>>(GetProcAddress(g_xess_api.module, name));
        return fn != nullptr;
    };
    const bool has_core = load(g_xess_api.GetVersion, "xessGetVersion") &&
                          load(g_xess_api.VKGetRequiredInstanceExtensions, "xessVKGetRequiredInstanceExtensions") &&
                          load(g_xess_api.VKGetRequiredDeviceExtensions, "xessVKGetRequiredDeviceExtensions") &&
                          load(g_xess_api.VKGetRequiredDeviceFeatures, "xessVKGetRequiredDeviceFeatures") &&
                          load(g_xess_api.VKCreateContext, "xessVKCreateContext") &&
                          load(g_xess_api.VKInit, "xessVKInit") &&
                          load(g_xess_api.VKExecute, "xessVKExecute") &&
                          load(g_xess_api.SetVelocityScale, "xessSetVelocityScale") &&
                          load(g_xess_api.DestroyContext, "xessDestroyContext");
    load(g_xess_api.GetOptimalInputResolution, "xessGetOptimalInputResolution");
    if (!has_core) {
        std::printf("[XESS] libxess.dll missing required Vulkan exports\n");
        FreeLibrary(g_xess_api.module);
        g_xess_api.module = nullptr;
        return false;
    }
    xess_version_t ver{};
    if (g_xess_api.GetVersion(&ver) == XESS_RESULT_SUCCESS) {
        std::printf("[XESS] Intel XeSS %u.%u.%u DLL loaded\n", ver.major, ver.minor, ver.patch);
    }
    g_xess_api.ok = true;
    return true;
}

// ---- NVIDIA DLSS 4 (Vulkan, dynamic _nvngx.dll + optional nvngx_dlss.dll beside exe) ----
constexpr const char* kDlssProjectId = "f4a7c820-6e31-4c9a-9b12-8a7e5c3d1f01";

struct DlssApi {
    bool tried = false, ok = false, ngx_inited = false;
    HMODULE module = nullptr;
    std::wstring dll_dir;
    std::wstring data_dir;
    const wchar_t* search_paths[1]{};
    ngx::PfnRequiredExtensions RequiredExtensions = nullptr;
    ngx::PfnGetFeatureInstanceExtensions GetInstExts = nullptr;
    ngx::PfnGetFeatureDeviceExtensions GetDevExts = nullptr;
    ngx::PfnGetFeatureRequirements GetFeatureReqs = nullptr;
    ngx::PfnInitProjectIdExt InitProjectIdExt = nullptr;
    ngx::PfnInitProjectId InitProjectId = nullptr;
    ngx::PfnInitExt2 InitExt2 = nullptr;
    ngx::PfnShutdown1 Shutdown1 = nullptr;
    ngx::PfnShutdown Shutdown = nullptr;
    ngx::PfnGetCapabilityParameters GetCapParams = nullptr;
    ngx::PfnAllocateParameters AllocParams = nullptr;
    ngx::PfnDestroyParameters DestroyParams = nullptr;
    ngx::PfnCreateFeature1 CreateFeature1 = nullptr;
    ngx::PfnCreateFeature CreateFeature = nullptr;
    ngx::PfnReleaseFeature ReleaseFeature = nullptr;
    ngx::PfnEvaluateFeature EvaluateFeature = nullptr;
} g_dlss_api;
bool g_dlss_device_ready = false;
std::atomic<bool> g_dlss_wanted{false};
std::atomic<bool> g_dlss_native{false};

void __cdecl DlssLogCallback(const char* message, ngx::LoggingLevel level, ngx::Feature) {
    static u32 count = 0;
    if (!message || !message[0]) return;
    if (level == ngx::kLogVerbose) return;
    if (++count <= 40) {
        std::printf("[DLSS] %s\n", message);
    }
}

void FillDlssCommonInfo(ngx::FeatureCommonInfo* out) {
    *out = ngx::FeatureCommonInfo{};
    g_dlss_api.search_paths[0] = g_dlss_api.dll_dir.c_str();
    out->path_list_info.path = g_dlss_api.search_paths;
    out->path_list_info.length = 1;
    out->logging_info.logging_callback = DlssLogCallback;
    out->logging_info.minimum_logging_level = ngx::kLogOn;
    out->logging_info.disable_other_logging_sinks = true;
}

void FillDlssDiscoveryInfo(ngx::FeatureDiscoveryInfo* out, const ngx::FeatureCommonInfo* common) {
    *out = ngx::FeatureDiscoveryInfo{};
    out->sdk_version = ngx::kVersionApi;
    out->feature_id = ngx::kFeatureSuperSampling;
    out->identifier.identifier_type = ngx::kAppIdTypeProjectId;
    out->identifier.v.project_desc = {kDlssProjectId, ngx::kEngineCustom, "1.0"};
    out->application_data_path = g_dlss_api.data_dir.c_str();
    out->feature_info = common;
}

bool LoadDlssApi() {
    if (g_dlss_api.tried) {
        return g_dlss_api.ok;
    }
    g_dlss_api.tried = true;
    wchar_t path[MAX_PATH * 2] = {};
    GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    const std::filesystem::path exe_dir = std::filesystem::path(path).parent_path();
    const std::filesystem::path dlss_dll = exe_dir / L"nvngx_dlss.dll";
    if (!std::filesystem::exists(dlss_dll)) {
        return false;
    }
    g_dlss_api.dll_dir = exe_dir.wstring();
    std::error_code ec;
    const std::filesystem::path logs_dir = exe_dir / L"logs";
    std::filesystem::create_directories(logs_dir, ec);
    g_dlss_api.data_dir = std::filesystem::exists(logs_dir) ? logs_dir.wstring() : g_dlss_api.dll_dir;

    HMODULE mod = nullptr;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore", 0, KEY_READ, &key) ==
        ERROR_SUCCESS) {
        wchar_t ngx_dir[MAX_PATH * 2] = {};
        DWORD bytes = sizeof(ngx_dir);
        DWORD type = 0;
        if (RegQueryValueExW(key, L"NGXPath", nullptr, &type, reinterpret_cast<LPBYTE>(ngx_dir), &bytes) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ) && ngx_dir[0]) {
            const std::filesystem::path p = std::filesystem::path(ngx_dir) / L"_nvngx.dll";
            mod = LoadLibraryW(p.c_str());
        }
        RegCloseKey(key);
    }
    if (!mod) {
        mod = LoadLibraryW(L"_nvngx.dll");
    }
    if (!mod) {
        return false;
    }
    g_dlss_api.module = mod;
    auto load = [&](auto& fn, const char* name) -> bool {
        fn = reinterpret_cast<std::decay_t<decltype(fn)>>(GetProcAddress(g_dlss_api.module, name));
        return fn != nullptr;
    };
    load(g_dlss_api.RequiredExtensions, "NVSDK_NGX_VULKAN_RequiredExtensions");
    load(g_dlss_api.GetInstExts, "NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements");
    load(g_dlss_api.GetDevExts, "NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements");
    load(g_dlss_api.GetFeatureReqs, "NVSDK_NGX_VULKAN_GetFeatureRequirements");
    load(g_dlss_api.InitProjectIdExt, "NVSDK_NGX_VULKAN_Init_ProjectID_Ext");
    load(g_dlss_api.InitProjectId, "NVSDK_NGX_VULKAN_Init_ProjectID");
    load(g_dlss_api.InitExt2, "NVSDK_NGX_VULKAN_Init_Ext2");
    load(g_dlss_api.Shutdown1, "NVSDK_NGX_VULKAN_Shutdown1");
    load(g_dlss_api.Shutdown, "NVSDK_NGX_VULKAN_Shutdown");
    load(g_dlss_api.GetCapParams, "NVSDK_NGX_VULKAN_GetCapabilityParameters");
    load(g_dlss_api.AllocParams, "NVSDK_NGX_VULKAN_AllocateParameters");
    load(g_dlss_api.DestroyParams, "NVSDK_NGX_VULKAN_DestroyParameters");
    load(g_dlss_api.CreateFeature1, "NVSDK_NGX_VULKAN_CreateFeature1");
    load(g_dlss_api.CreateFeature, "NVSDK_NGX_VULKAN_CreateFeature");
    load(g_dlss_api.ReleaseFeature, "NVSDK_NGX_VULKAN_ReleaseFeature");
    load(g_dlss_api.EvaluateFeature, "NVSDK_NGX_VULKAN_EvaluateFeature");
    const bool has_init = g_dlss_api.InitProjectIdExt || g_dlss_api.InitProjectId || g_dlss_api.InitExt2;
    const bool has_create = g_dlss_api.CreateFeature1 || g_dlss_api.CreateFeature;
    const bool has_core = has_init && has_create && g_dlss_api.GetCapParams && g_dlss_api.AllocParams &&
                          g_dlss_api.DestroyParams && g_dlss_api.ReleaseFeature && g_dlss_api.EvaluateFeature;
    if (!has_core) {
        std::printf("[DLSS] _nvngx.dll missing required Vulkan exports\n");
        FreeLibrary(g_dlss_api.module);
        g_dlss_api.module = nullptr;
        return false;
    }
    std::printf("[DLSS] NVIDIA NGX Core (_nvngx.dll) + nvngx_dlss.dll loaded\n");
    g_dlss_api.ok = true;
    return true;
}

bool InitDlssDevice() {
    if (!g_dlss_device_ready || !g_dlss_api.ok || g_dlss_api.ngx_inited) {
        return g_dlss_device_ready && g_dlss_api.ngx_inited;
    }
    ngx::FeatureCommonInfo common{};
    FillDlssCommonInfo(&common);
    ngx::Result res = 0xBAD00000u;
    if (g_dlss_api.InitProjectIdExt) {
        res = g_dlss_api.InitProjectIdExt(kDlssProjectId, ngx::kEngineCustom, "1.0", g_dlss_api.data_dir.c_str(), g.instance,
                                          g.physical, g.device, vk.vkGetInstanceProcAddr, vk.vkGetDeviceProcAddr, ngx::kVersionApi,
                                          &common);
    } else if (g_dlss_api.InitProjectId) {
        res = g_dlss_api.InitProjectId(kDlssProjectId, ngx::kEngineCustom, "1.0", g_dlss_api.data_dir.c_str(), g.instance,
                                       g.physical, g.device, ngx::kVersionApi, &common);
    } else if (g_dlss_api.InitExt2) {
        res = g_dlss_api.InitExt2(0x10DE0001ull, g_dlss_api.data_dir.c_str(), g.instance, g.physical, g.device,
                                  vk.vkGetInstanceProcAddr, vk.vkGetDeviceProcAddr, ngx::kVersionApi, &common);
    }
    if (!ngx::Succeeded(res)) {
        std::printf("[DLSS] NGX Vulkan init failed (0x%08X)\n", res);
        g_dlss_device_ready = false;
        return false;
    }
    g_dlss_api.ngx_inited = true;
    ngx::Parameter* cap = nullptr;
    int available = 0;
    if (ngx::Succeeded(g_dlss_api.GetCapParams(&cap)) && cap) {
        cap->Get(ngx::kParamSuperSamplingAvailable, &available);
        g_dlss_api.DestroyParams(cap);
    }
    if (!available) {
        std::printf("[DLSS] NGX initialized but DLSS SuperSampling is unavailable on this GPU/driver\n");
        g_dlss_device_ready = false;
        return false;
    }
    std::printf("[DLSS] NVIDIA DLSS Super Resolution ready\n");
    return true;
}

void ShutdownDlssDevice() {
    if (g_dlss_api.ngx_inited && g.device) {
        if (g_dlss_api.Shutdown1) {
            g_dlss_api.Shutdown1(g.device);
        } else if (g_dlss_api.Shutdown) {
            g_dlss_api.Shutdown();
        }
        g_dlss_api.ngx_inited = false;
    }
}

bool CreateInstance() {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "LEGO Dimensions PC";
    app.pEngineName = "lego-dimensions-pc";
    app.apiVersion = VK_API_VERSION_1_3; // os modulos do jogo usam recursos do Vulkan 1.2 / 1.3
    std::vector<const char*> extensions = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    auto add_ext = [&](const char* name) {
        if (!name) return;
        for (const char* e : extensions) {
            if (!std::strcmp(e, name)) return;
        }
        extensions.push_back(name);
    };
    if (LoadDlssApi()) {
        std::vector<VkExtensionProperties> avail;
        if (vk.vkEnumerateInstanceExtensionProperties) {
            u32 ac = 0;
            vk.vkEnumerateInstanceExtensionProperties(nullptr, &ac, nullptr);
            avail.resize(ac);
            vk.vkEnumerateInstanceExtensionProperties(nullptr, &ac, avail.data());
        }
        auto add_dlss_inst_ext = [&](const char* name) {
            if (!name || !name[0]) return;
            const bool present = avail.empty() || std::any_of(avail.begin(), avail.end(), [&](const VkExtensionProperties& p) {
                return !std::strcmp(p.extensionName, name);
            });
            if (present) add_ext(name);
        };
        bool got_exts = false;
        if (g_dlss_api.GetInstExts) {
            ngx::FeatureCommonInfo common{};
            ngx::FeatureDiscoveryInfo disc{};
            FillDlssCommonInfo(&common);
            FillDlssDiscoveryInfo(&disc, &common);
            uint32_t cnt = 0;
            VkExtensionProperties* props = nullptr;
            if (ngx::Succeeded(g_dlss_api.GetInstExts(&disc, &cnt, &props))) {
                for (uint32_t i = 0; i < cnt; ++i) add_dlss_inst_ext(props[i].extensionName);
                got_exts = true;
            }
        }
        if (!got_exts && g_dlss_api.RequiredExtensions) {
            unsigned int ic = 0, dc = 0;
            const char** ie = nullptr;
            const char** de = nullptr;
            if (ngx::Succeeded(g_dlss_api.RequiredExtensions(&ic, &ie, &dc, &de))) {
                for (unsigned int i = 0; i < ic; ++i) add_dlss_inst_ext(ie[i]);
            }
        }
    }
    if (LoadXessApi() && g_xess_api.VKGetRequiredInstanceExtensions) {
        u32 x_cnt = 0;
        const char* const* x_exts = nullptr;
        u32 min_api = 0;
        if (g_xess_api.VKGetRequiredInstanceExtensions(&x_cnt, &x_exts, &min_api) == XESS_RESULT_SUCCESS) {
            if (min_api > app.apiVersion) {
                app.apiVersion = min_api;
            }
            std::vector<VkExtensionProperties> avail;
            if (vk.vkEnumerateInstanceExtensionProperties) {
                u32 ac = 0;
                vk.vkEnumerateInstanceExtensionProperties(nullptr, &ac, nullptr);
                avail.resize(ac);
                vk.vkEnumerateInstanceExtensionProperties(nullptr, &ac, avail.data());
            }
            for (u32 i = 0; i < x_cnt; ++i) {
                const bool present = avail.empty() || std::any_of(avail.begin(), avail.end(), [&](const VkExtensionProperties& p) {
                    return !std::strcmp(p.extensionName, x_exts[i]);
                });
                if (present) {
                    add_ext(x_exts[i]);
                } else {
                    std::printf("[XESS] missing Vulkan instance extension %s\n", x_exts[i]);
                }
            }
        }
    }
    if (vk.vkEnumerateInstanceExtensionProperties) { // HDR nativo: espacos de cor HDR10 / scRGB no swapchain
        u32 count = 0;
        vk.vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> props(count);
        vk.vkEnumerateInstanceExtensionProperties(nullptr, &count, props.data());
        g_colorspace_ext = std::any_of(props.begin(), props.end(), [](const VkExtensionProperties& p) {
            return !std::strcmp(p.extensionName, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
        });
        if (g_colorspace_ext) {
            add_ext(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
        }
    }
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &app;
    // Camadas de validacao (Vulkan SDK), so quando pedidas e instaladas.
    static const char* const kValidationLayer = "VK_LAYER_KHRONOS_validation";
    g.validation = false;
    if (g_validation && vk.vkEnumerateInstanceLayerProperties) {
        u32 layer_count = 0;
        vk.vkEnumerateInstanceLayerProperties(&layer_count, nullptr);
        std::vector<VkLayerProperties> layers(layer_count);
        vk.vkEnumerateInstanceLayerProperties(&layer_count, layers.data());
        for (const VkLayerProperties& layer : layers) {
            g.validation |= !std::strcmp(layer.layerName, kValidationLayer);
        }
        if (g.validation) {
            info.enabledLayerCount = 1;
            info.ppEnabledLayerNames = &kValidationLayer;
            add_ext(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        } else {
            std::printf("[VULKAN] layer %s not found (Vulkan SDK installed?): continuing without validation\n", kValidationLayer);
        }
    }
    info.enabledExtensionCount = static_cast<u32>(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    const VkResult result = vk.vkCreateInstance(&info, nullptr, &g.instance);
    if (result != VK_SUCCESS) {
        return Fail("vkCreateInstance (VK_KHR_surface + VK_KHR_win32_surface)", result);
    }
    bool complete = true;
#define LOAD(name)                                                                                 \
    vk.name = reinterpret_cast<PFN_##name>(vk.vkGetInstanceProcAddr(g.instance, #name));           \
    complete = complete && vk.name;
    VK_INSTANCE_FUNCTIONS(LOAD)
#undef LOAD
    if (g.validation) {
        const auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            vk.vkGetInstanceProcAddr(g.instance, "vkCreateDebugUtilsMessengerEXT"));
        VkDebugUtilsMessengerCreateInfoEXT messenger{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        messenger.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        messenger.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                                VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        messenger.pfnUserCallback = DebugCallback;
        if (create) {
            create(g.instance, &messenger, nullptr, &g.messenger);
        }
    }
    return complete ? true : Fail("Vulkan instance function missing");
}

bool CreateSurface(HWND hwnd) {
    VkWin32SurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    info.hinstance = GetModuleHandleA(nullptr);
    info.hwnd = hwnd;
    const VkResult result = vk.vkCreateWin32SurfaceKHR(g.instance, &info, nullptr, &g.surface);
    return result == VK_SUCCESS ? true : Fail("vkCreateWin32SurfaceKHR", result);
}

// GPU discreta de preferencia; tem de ter fila grafica que apresente na superficie e a
// extensao VK_KHR_swapchain.
bool PickPhysicalDevice() {
    u32 count = 0;
    vk.vkEnumeratePhysicalDevices(g.instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vk.vkEnumeratePhysicalDevices(g.instance, &count, devices.data());
    int best_score = -1;
    for (VkPhysicalDevice device : devices) {
        u32 extension_count = 0;
        vk.vkEnumerateDeviceExtensionProperties(device, nullptr, &extension_count, nullptr);
        std::vector<VkExtensionProperties> extensions(extension_count);
        vk.vkEnumerateDeviceExtensionProperties(device, nullptr, &extension_count, extensions.data());
        const bool has_swapchain = std::any_of(extensions.begin(), extensions.end(), [](const VkExtensionProperties& e) {
            return !std::strcmp(e.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        });
        if (!has_swapchain) {
            continue;
        }
        u32 family_count = 0;
        vk.vkGetPhysicalDeviceQueueFamilyProperties(device, &family_count, nullptr);
        std::vector<VkQueueFamilyProperties> families(family_count);
        vk.vkGetPhysicalDeviceQueueFamilyProperties(device, &family_count, families.data());
        int family = -1;
        for (u32 i = 0; i < family_count && family < 0; ++i) {
            VkBool32 can_present = VK_FALSE;
            vk.vkGetPhysicalDeviceSurfaceSupportKHR(device, i, g.surface, &can_present);
            if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && can_present) {
                family = static_cast<int>(i);
            }
        }
        if (family < 0) {
            continue;
        }
        VkPhysicalDeviceProperties properties;
        vk.vkGetPhysicalDeviceProperties(device, &properties);
        const int score = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? 3
                          : properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
                          : properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU    ? 1
                                                                                            : 0;
        if (score > best_score) {
            best_score = score;
            g.physical = device;
            g.properties = properties;
            g.queue_family = static_cast<u32>(family);
        }
    }
    return best_score >= 0 ? true : Fail("no GPU with VK_KHR_swapchain and graphics queue that presents to this window");
}

// --gpl. Fase 41: desligado por padrao. No driver AMD 26.6.1 (RX 6600) so LIGAR o recurso
// graphicsPipelineLibrary no dispositivo, sem usar, ja deixa a tela preta e o frame em ~380 ms de GPU
// (testado isolando cada parte; a validacao do Vulkan nao acusa nada). O extended_dynamic_state3
// sozinho nao causa isso. Conferir de novo quando o driver for atualizado.
// Fase 74: tres estados. Automatico (padrao): ligado em NVIDIA (0x10DE) e Intel (0x8086), onde as bibliotecas sao o
// caminho recomendado pelos drivers; desligado na AMD (o problema acima) e em outros fabricantes. --gpl / --no-gpl
// (o launcher passa a escolha dele) e LD_GPL=1 / 0 forcam. NVIDIA e Intel NAO foram testadas em hardware real.
int g_gpl_mode = -1; // -1 automatico, 0 desligado, 1 ligado
const char* g_gpl_reason = "";


// Filtro anisotropico (SetAnisotropy): 0 = o pedido do jogo, 2..16 = forcado. Sem o recurso na GPU, desligado.
std::atomic<int> g_anisotropy{16};
bool g_anisotropy_supported = false;
float g_max_anisotropy = 1.0f;

bool CreateDevice() {
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue.queueFamilyIndex = g.queue_family;
    queue.queueCount = 1;
    queue.pQueuePriorities = &priority;
    std::vector<const char*> extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queue;
    // Fase 41: bibliotecas de pipeline + depth clamp dinamico, se o driver tiver
    bool has_pipeline_library = false, has_gpl = false, has_eds3 = false, has_marker = false, has_fault = false, has_budget = false;
    bool has_hdr_metadata = false;
    std::vector<VkExtensionProperties> available;
    {
        u32 count = 0;
        vk.vkEnumerateDeviceExtensionProperties(g.physical, nullptr, &count, nullptr);
        available.resize(count);
        vk.vkEnumerateDeviceExtensionProperties(g.physical, nullptr, &count, available.data());
        for (const auto& e : available) {
            has_pipeline_library |= !std::strcmp(e.extensionName, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
            has_gpl |= !std::strcmp(e.extensionName, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
            has_eds3 |= !std::strcmp(e.extensionName, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
            has_marker |= !std::strcmp(e.extensionName, VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
            has_fault |= !std::strcmp(e.extensionName, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
            has_budget |= !std::strcmp(e.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
            has_hdr_metadata |= !std::strcmp(e.extensionName, VK_EXT_HDR_METADATA_EXTENSION_NAME);
        }
    }
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT have_gpl{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT have_eds3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT want_gpl{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT want_eds3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    // Recursos que os modulos recompilados do jogo declaram (inteiros de 8/16/64 bits, acesso de
    // 8/16 bits a storage buffers, draw parameters, demote) e depth clamp para o espaco de recorte
    // do PS4. Se faltar algum, o dispositivo e criado sem eles e so o pipeline base funciona.
    VkPhysicalDeviceVulkan13Features have13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features have12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &have13};
    VkPhysicalDeviceVulkan11Features have11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &have12};
    VkPhysicalDeviceFeatures2 have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &have11};
    VkPhysicalDeviceVulkan13Features want13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features want12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &want13};
    VkPhysicalDeviceVulkan11Features want11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &want12};
    VkPhysicalDeviceFeatures2 want{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &want11};
    const bool v13 = g.properties.apiVersion >= VK_API_VERSION_1_3;
    if (has_gpl && has_pipeline_library && has_eds3) {
        have_gpl.pNext = &have_eds3;
        have13.pNext = &have_gpl;
    }
    VkPhysicalDeviceFaultFeaturesEXT have_fault{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    VkPhysicalDeviceFaultFeaturesEXT want_fault{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    if (has_fault) {
        have_fault.pNext = have13.pNext;
        have13.pNext = &have_fault;
    }
    if (v13) {
        vk.vkGetPhysicalDeviceFeatures2(g.physical, &have);
    }
    bool fast_linking = false;
    if (v13 && has_gpl) {
        VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT gpl_props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &gpl_props};
        vk.vkGetPhysicalDeviceProperties2(g.physical, &props);
        fast_linking = gpl_props.graphicsPipelineLibraryFastLinking;
    }
    g.game_shaders = v13 && have.features.shaderInt16 && have.features.shaderInt64 && have.features.depthClamp &&
                     have11.storageBuffer16BitAccess && have11.shaderDrawParameters && have12.shaderInt8 &&
                     have12.storageBuffer8BitAccess && have13.shaderDemoteToHelperInvocation;
    if (!v13 || !have13.dynamicRendering) {
        return Fail("GPU does not support dynamic rendering (Vulkan 1.3)");
    }
    g.independent_blend = have.features.independentBlend;
    want13.dynamicRendering = VK_TRUE; // nucleo do 1.3; e o VK_KHR_dynamic_rendering promovido
    want.features.independentBlend = have.features.independentBlend;
    // Filtro anisotropico: sem ele as texturas vistas de lado ou de longe (chao, paredes, cenario distante) caem nos mipmaps
    // pequenos e ficam borradas, com ou sem a profundidade de campo do jogo.
    want.features.samplerAnisotropy = have.features.samplerAnisotropy;
    g_anisotropy_supported = have.features.samplerAnisotropy;
    g_max_anisotropy = std::max(1.0f, g.properties.limits.maxSamplerAnisotropy);
    want.features.shaderImageGatherExtended = have.features.shaderImageGatherExtended; // textureGather com offsets (sombras)
    want.features.sampleRateShading = have.features.sampleRateShading;                 // modulos que leem gl_SampleID / interpolam por amostra
    want.features.occlusionQueryPrecise = have.features.occlusionQueryPrecise;
    g.precise_depth_samples = have.features.occlusionQueryPrecise;
    info.pNext = &want;
    if (g.game_shaders) {
        want.features.shaderInt16 = want.features.shaderInt64 = want.features.depthClamp = VK_TRUE;
        want11.storageBuffer16BitAccess = want11.shaderDrawParameters = VK_TRUE;
        want12.shaderInt8 = want12.storageBuffer8BitAccess = VK_TRUE;
        want13.shaderDemoteToHelperInvocation = VK_TRUE;
        info.pNext = &want;
    }
    int gpl_mode = g_gpl_mode;
    if (const char* env = std::getenv("LD_GPL"); gpl_mode < 0 && env && env[0]) {
        gpl_mode = env[0] != '0';
    }
    const u32 vendor = g.properties.vendorID;
    // Fase 77: retestado na RX 6600 (driver 26.6.1 = Vulkan 2.0.342) com as bibliotecas sob demanda: a imagem sai certa e a GPL
    // tira os engasgos de pipeline novo (sem receitas: 50 -> 7 quadros acima de 25 ms no 1o minuto, espera 749 -> 16 ms), MAS a
    // tela preta da Fase 41 voltou com o mesmo exe depois que o cache do driver dele foi preenchido por outra versao do port (o
    // mesmo build num caminho novo = imagem certa). Intermitente e ligado ao cache do driver: continua desligada sozinha na AMD.
    const bool xess_at_boot = g_xess_wanted.load(std::memory_order_relaxed);
    bool gpl_wanted = gpl_mode >= 0 ? gpl_mode == 1 : vendor == 0x10DE || vendor == 0x8086;
    if (vendor == 0x1002 && xess_at_boot && gpl_wanted) {
        gpl_wanted = false;
        g_gpl_reason = "disabled on AMD when Intel XeSS is active";
    } else {
        g_gpl_reason = gpl_mode >= 0     ? (gpl_mode ? "forced on" : "forced off")
                       : gpl_wanted       ? "automatic: NVIDIA / Intel"
                       : vendor == 0x1002 ? "automatic: AMD (black screen depending on the driver cache, driver 26.6.1)"
                                          : "automatic: untested vendor";
    }
    g.gpl = gpl_wanted && g.game_shaders && has_gpl && has_pipeline_library && has_eds3 && have_gpl.graphicsPipelineLibrary &&
            have_eds3.extendedDynamicState3DepthClampEnable && fast_linking;
    if (g.gpl) {
        extensions.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
        extensions.push_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
        extensions.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
        want_gpl.graphicsPipelineLibrary = VK_TRUE;
        want_eds3.extendedDynamicState3DepthClampEnable = VK_TRUE;
        want_gpl.pNext = &want_eds3;
        want13.pNext = &want_gpl;
    }
    // DIAGNOSTICO (Fase 45): LD_DEV_SO=so|vi|blend liga um recurso no dispositivo, sem usar
    VkPhysicalDeviceShaderObjectFeaturesEXT want_so{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_FEATURES_EXT};
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT want_vi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT want_blend{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    if (const char* test = std::getenv("LD_DEV_SO")) {
        if (!std::strcmp(test, "so")) {
            extensions.push_back(VK_EXT_SHADER_OBJECT_EXTENSION_NAME);
            want_so.shaderObject = VK_TRUE;
            want_so.pNext = want13.pNext;
            want13.pNext = &want_so;
        } else if (!std::strcmp(test, "vi")) {
            extensions.push_back(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
            want_vi.vertexInputDynamicState = VK_TRUE;
            want_vi.pNext = want13.pNext;
            want13.pNext = &want_vi;
        } else if (!g.gpl) {
            extensions.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
            want_blend.extendedDynamicState3ColorBlendEnable = want_blend.extendedDynamicState3ColorBlendEquation =
                want_blend.extendedDynamicState3ColorWriteMask = want_blend.extendedDynamicState3DepthClampEnable = VK_TRUE;
            want_blend.pNext = want13.pNext;
            want13.pNext = &want_blend;
        }
        std::printf("[VULKAN] DIAGNOSTIC: feature '%s' enabled on device (unused)\n", test);
    }
    std::printf("[VULKAN] pipeline libraries (GPL): %s, %s (extension %s, feature %s, fast link %s, dynamic depth clamp %s)\n",
                g.gpl ? "ON" : "off", g_gpl_reason, has_gpl ? "yes" : "no", have_gpl.graphicsPipelineLibrary ? "yes" : "no",
                fast_linking ? "yes" : "no", have_eds3.extendedDynamicState3DepthClampEnable ? "yes" : "no");
    // Fase 54: marcadores de draw e relatorio de falha do dispositivo (diagnostico de GPU travada)
    if (has_marker && !std::getenv("LD_NO_GPU_MARKERS")) {
        extensions.push_back(VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
    } else {
        has_marker = false;
    }
    if (has_fault && have_fault.deviceFault) {
        extensions.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        want_fault.deviceFault = VK_TRUE;
        want_fault.pNext = want13.pNext;
        want13.pNext = &want_fault;
    } else {
        has_fault = false;
    }
    if (has_budget) { // Fase 59: uso e orcamento da memoria de video (linha [STREAM])
        extensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
        g.memory_budget = true;
    }
    if (has_hdr_metadata && g_colorspace_ext) { // HDR nativo: brilho maximo / paper white informados para a tela
        extensions.push_back(VK_EXT_HDR_METADATA_EXTENSION_NAME);
    } else {
        has_hdr_metadata = false;
    }
    const size_t base_ext_count = extensions.size();
    const auto want_clean = want;
    const auto want11_clean = want11;
    const auto want12_clean = want12;
    const auto want13_clean = want13;
    const auto want_gpl_clean = want_gpl;
    const auto want_eds3_clean = want_eds3;
    const auto want_fault_clean = want_fault;
    g_xess_device_ready = false;
    const bool allow_xess_device = !(vendor == 0x1002 && g.gpl);
    if (!allow_xess_device && g_xess_api.ok) {
        std::printf("[XESS] skipped device features on AMD while GPL is forced on (use GPL=Auto/Off for live Intel XeSS)\n");
    }
    if (allow_xess_device && g_xess_api.ok && g_xess_api.VKGetRequiredDeviceExtensions && g_xess_api.VKGetRequiredDeviceFeatures) {
        u32 x_cnt = 0;
        const char* const* x_exts = nullptr;
        bool all_ok = g_xess_api.VKGetRequiredDeviceExtensions(g.instance, g.physical, &x_cnt, &x_exts) == XESS_RESULT_SUCCESS;
        for (u32 i = 0; all_ok && i < x_cnt; ++i) {
            const bool found = std::any_of(available.begin(), available.end(), [&](const VkExtensionProperties& p) {
                return !std::strcmp(p.extensionName, x_exts[i]);
            });
            if (!found) {
                std::printf("[XESS] GPU missing required device extension %s\n", x_exts[i]);
                all_ok = false;
            } else {
                const bool dup = std::any_of(extensions.begin(), extensions.end(), [&](const char* e) { return !std::strcmp(e, x_exts[i]); });
                if (!dup) extensions.push_back(x_exts[i]);
            }
        }
        if (all_ok) {
            void* features_ptr = &want;
            if (g_xess_api.VKGetRequiredDeviceFeatures(g.instance, g.physical, &features_ptr) == XESS_RESULT_SUCCESS) {
                info.pNext = features_ptr;
                g_xess_device_ready = true;
            } else {
                extensions.resize(base_ext_count);
            }
        } else {
            extensions.resize(base_ext_count);
        }
    }
    g_dlss_device_ready = false;
    if (vendor == 0x10DE && g_dlss_api.ok) {
        const size_t pre_dlss_ext_count = extensions.size();
        bool all_ok = true;
        bool got_exts = false;
        auto add_dlss_dev_ext = [&](const char* name) {
            if (!name || !name[0]) return;
            const bool found = std::any_of(available.begin(), available.end(), [&](const VkExtensionProperties& p) {
                return !std::strcmp(p.extensionName, name);
            });
            if (!found) {
                std::printf("[DLSS] GPU missing required device extension %s\n", name);
                all_ok = false;
            } else {
                const bool dup = std::any_of(extensions.begin(), extensions.end(), [&](const char* e) { return !std::strcmp(e, name); });
                if (!dup) extensions.push_back(name);
            }
        };
        if (g_dlss_api.GetDevExts) {
            ngx::FeatureCommonInfo common{};
            ngx::FeatureDiscoveryInfo disc{};
            FillDlssCommonInfo(&common);
            FillDlssDiscoveryInfo(&disc, &common);
            uint32_t cnt = 0;
            VkExtensionProperties* props = nullptr;
            if (ngx::Succeeded(g_dlss_api.GetDevExts(g.instance, g.physical, &disc, &cnt, &props))) {
                for (uint32_t i = 0; all_ok && i < cnt; ++i) add_dlss_dev_ext(props[i].extensionName);
                got_exts = true;
            }
        }
        if (!got_exts && g_dlss_api.RequiredExtensions) {
            unsigned int ic = 0, dc = 0;
            const char** ie = nullptr;
            const char** de = nullptr;
            if (ngx::Succeeded(g_dlss_api.RequiredExtensions(&ic, &ie, &dc, &de))) {
                for (unsigned int i = 0; all_ok && i < dc; ++i) add_dlss_dev_ext(de[i]);
                got_exts = true;
            }
        }
        if (got_exts && all_ok) {
            if (have12.bufferDeviceAddress) {
                want12.bufferDeviceAddress = VK_TRUE;
            }
            g_dlss_device_ready = true;
        } else {
            extensions.resize(pre_dlss_ext_count);
        }
    }
    info.enabledExtensionCount = static_cast<u32>(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    VkResult result = vk.vkCreateDevice(g.physical, &info, nullptr, &g.device);
    if ((g_xess_device_ready || g_dlss_device_ready) && result != VK_SUCCESS) {
        std::printf("[VULKAN] vkCreateDevice failed with upscaler features (%s), retrying without XeSS/DLSS\n", ResultName(result));
        g_xess_device_ready = false;
        g_dlss_device_ready = false;
        want = want_clean;
        want11 = want11_clean;
        want12 = want12_clean;
        want13 = want13_clean;
        want_gpl = want_gpl_clean;
        want_eds3 = want_eds3_clean;
        want_fault = want_fault_clean;
        info.pNext = &want;
        extensions.resize(base_ext_count);
        info.enabledExtensionCount = static_cast<u32>(extensions.size());
        info.ppEnabledExtensionNames = extensions.data();
        result = vk.vkCreateDevice(g.physical, &info, nullptr, &g.device);
    }
    if (result != VK_SUCCESS) {
        return Fail("vkCreateDevice (VK_KHR_swapchain)", result);
    }
    if (has_marker) {
        g.write_marker = reinterpret_cast<PFN_vkCmdWriteBufferMarkerAMD>(vk.vkGetDeviceProcAddr(g.device, "vkCmdWriteBufferMarkerAMD"));
    }
    if (has_fault) {
        g.get_fault_info = reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(vk.vkGetDeviceProcAddr(g.device, "vkGetDeviceFaultInfoEXT"));
    }
    g_set_hdr_metadata = has_hdr_metadata
        ? reinterpret_cast<PFN_vkSetHdrMetadataEXT>(vk.vkGetDeviceProcAddr(g.device, "vkSetHdrMetadataEXT"))
        : nullptr;
    std::printf("[VULKAN] GPU hang detector: per-draw markers %s, driver fault report %s\n",
                g.write_marker ? "yes" : "no", g.get_fault_info ? "yes" : "no");
    bool complete = true;
#define LOAD(name)                                                                                 \
    vk.name = reinterpret_cast<PFN_##name>(vk.vkGetDeviceProcAddr(g.device, #name));               \
    complete = complete && vk.name;
    VK_DEVICE_FUNCTIONS(LOAD)
#undef LOAD
    if (!complete) {
        return Fail("Vulkan device function missing");
    }
    vk.vkGetDeviceQueue(g.device, g.queue_family, 0, &g.queue);
    if (g.gpl) {
        g.set_depth_clamp = reinterpret_cast<PFN_vkCmdSetDepthClampEnableEXT>(vk.vkGetDeviceProcAddr(g.device, "vkCmdSetDepthClampEnableEXT"));
        g.gpl = g.set_depth_clamp != nullptr;
    }
    if (g_dlss_device_ready) {
        InitDlssDevice();
    }
    return true;
}

void DestroySwapchainObjects() {
    for (VkImageView view : g.views) {
        vk.vkDestroyImageView(g.device, view, nullptr);
    }
    for (VkSemaphore semaphore : g.render_finished) {
        vk.vkDestroySemaphore(g.device, semaphore, nullptr);
    }
    g.render_finished.clear();
    g.views.clear();
    g.images.clear();
}

// Swapchain 1280x720 B8G8R8A8_UNORM em modo FIFO. O tamanho segue o que a superficie exige
// (a area cliente da janela, criada com 1280x720); extent 0 = janela minimizada, sem swapchain.
std::atomic<bool> g_unlocked_present{false}; // 1.9.1: FPS desbloqueado -> MAILBOX se houver, senao FIFO (VSync)
std::atomic<bool> g_no_vsync{false};         // 1.9.1: --no-vsync -> IMMEDIATE (pode rasgar a imagem)

// HDR nativo: a tela da janela esta com o HDR do Windows ligado, e qual brilho maximo ela informa (EDID)? O DXGI e
// carregado em tempo de execucao (so para perguntar). *known = false: nao deu para saber (vale o que o driver oferece).
void QueryDisplayHdr(HWND hwnd, bool* known, bool* enabled, float* peak) {
    *known = false;
    *enabled = false;
    *peak = 0.0f;
    static const HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    const HMONITOR monitor = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;
    using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
    const auto create = dxgi ? reinterpret_cast<CreateFactory>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
    IDXGIFactory1* factory = nullptr;
    if (!monitor || !create || FAILED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
        return;
    }
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; !*known && factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        IDXGIOutput* output = nullptr;
        for (UINT o = 0; !*known && adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            IDXGIOutput6* output6 = nullptr;
            DXGI_OUTPUT_DESC1 desc{};
            if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void**>(&output6))) &&
                SUCCEEDED(output6->GetDesc1(&desc)) && desc.Monitor == monitor) {
                *known = true;
                *enabled = desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                *peak = desc.MaxLuminance;
            }
            if (output6) output6->Release();
            output->Release();
        }
        adapter->Release();
    }
    factory->Release();
}

// HDR nativo: brilho maximo e medio informados para a tela (a tela pode ajustar o proprio mapeamento a eles).
void UpdateHdrMetadata(bool force) {
    static float last_peak = -1.0f, last_white = -1.0f;
    const float peak = g_hdr_peak.load(std::memory_order_relaxed), white = g_hdr_paper_white.load(std::memory_order_relaxed);
    if (!g_set_hdr_metadata || !g.swapchain || (!force && peak == last_peak && white == last_white)) {
        return;
    }
    last_peak = peak;
    last_white = white;
    VkHdrMetadataEXT meta{VK_STRUCTURE_TYPE_HDR_METADATA_EXT};
    meta.displayPrimaryRed = {0.708f, 0.292f}; // BT.2020
    meta.displayPrimaryGreen = {0.170f, 0.797f};
    meta.displayPrimaryBlue = {0.131f, 0.046f};
    meta.whitePoint = {0.3127f, 0.3290f};
    meta.maxLuminance = peak;
    meta.minLuminance = 0.0f;
    meta.maxContentLightLevel = peak;
    meta.maxFrameAverageLightLevel = white;
    g_set_hdr_metadata(g.device, 1, &g.swapchain, &meta);
}

bool CreateSwapchain() {
    VkSurfaceCapabilitiesKHR caps;
    VkResult result = vk.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g.physical, g.surface, &caps);
    if (result != VK_SUCCESS) {
        return Fail("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", result);
    }
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == 0xFFFFFFFFu) {
        RECT client_rc{};
        if (g.hwnd && GetClientRect(static_cast<HWND>(g.hwnd), &client_rc) && (client_rc.right > client_rc.left) && (client_rc.bottom > client_rc.top)) {
            extent.width = static_cast<u32>(client_rc.right - client_rc.left);
            extent.height = static_cast<u32>(client_rc.bottom - client_rc.top);
        } else {
            extent.width = 1920;
            extent.height = 1080;
        }
    }
    extent.width = std::clamp<u32>(extent.width, caps.minImageExtent.width, caps.maxImageExtent.width);
    extent.height = std::clamp<u32>(extent.height, caps.minImageExtent.height, caps.maxImageExtent.height);
    if (!extent.width || !extent.height) {
        return Fail("window minimized (0-pixel area): swapchain deferred");
    }
    u32 format_count = 0;
    vk.vkGetPhysicalDeviceSurfaceFormatsKHR(g.physical, g.surface, &format_count, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(format_count);
    vk.vkGetPhysicalDeviceSurfaceFormatsKHR(g.physical, g.surface, &format_count, formats.data());
    if (formats.empty()) {
        return Fail("surface offers no formats");
    }
    g.format = formats[0];
    for (const VkSurfaceFormatKHR& candidate : formats) {
        if (candidate.format == VK_FORMAT_B8G8R8A8_UNORM && candidate.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            g.format = candidate;
        }
    }
    g.window_format = g.format.format;
    // HDR nativo: HDR10 (PQ, BT.2020, 10 bits) de preferencia; scRGB (FP16 linear) se for o que o driver oferece.
    // LD_HDR_FORMAT=scrgb forca o scRGB (teste).
    HdrState hdr_state = HdrState::kOff;
    if (g_hdr_wanted.load(std::memory_order_relaxed)) {
        bool known = false, screen_hdr = false;
        float display_peak = 0.0f;
        QueryDisplayHdr(g.hwnd, &known, &screen_hdr, &display_peak);
        g_display_peak.store(display_peak, std::memory_order_relaxed);
        const char* force = std::getenv("LD_HDR_FORMAT");
        const bool want_scrgb = force && !std::strcmp(force, "scrgb");
        const VkSurfaceFormatKHR* hdr10 = nullptr;
        const VkSurfaceFormatKHR* scrgb = nullptr;
        for (const VkSurfaceFormatKHR& candidate : formats) {
            if (!hdr10 && !want_scrgb && candidate.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT &&
                (candidate.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || candidate.format == VK_FORMAT_A2R10G10B10_UNORM_PACK32)) {
                hdr10 = &candidate;
            }
            if (!scrgb && candidate.colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT && candidate.format == VK_FORMAT_R16G16B16A16_SFLOAT) {
                scrgb = &candidate;
            }
        }
        if ((hdr10 || scrgb) && (!known || screen_hdr)) {
            g.format = hdr10 ? *hdr10 : *scrgb;
            g.window_format = VK_FORMAT_B8G8R8A8_UNORM;
            hdr_state = hdr10 ? HdrState::kHdr10 : HdrState::kScRgb;
        } else {
            hdr_state = HdrState::kUnsupported;
        }
        static int logged_state = -1;
        if (logged_state != static_cast<int>(hdr_state)) {
            logged_state = static_cast<int>(hdr_state);
            std::printf("[HDR] %s | Windows HDR on this display: %s | display peak %.0f nits | levels: peak %.0f nits, paper white %.0f nits\n",
                        hdr_state == HdrState::kHdr10 ? "output HDR10 (PQ, BT.2020)" : hdr_state == HdrState::kScRgb ? "output scRGB (FP16)"
                        : !g_colorspace_ext ? "not available: the Vulkan driver has no VK_EXT_swapchain_colorspace (SDR)"
                        : (hdr10 || scrgb) ? "not available: turn on \"Use HDR\" in Windows display settings (SDR)"
                                           : "not available: the driver offers no HDR format for this display (SDR)",
                        known ? (screen_hdr ? "on" : "off") : "unknown", display_peak, g_hdr_peak.load(), g_hdr_paper_white.load());
        }
    }
    g_hdr_state.store(static_cast<int>(hdr_state), std::memory_order_relaxed);
    g.present_mode = VK_PRESENT_MODE_FIFO_KHR; // sempre disponivel; apresentacao no VSync
    {
        // 1.9.1: FPS desbloqueado sem o teto do VSync: MAILBOX (sem tearing) ou IMMEDIATE. LD_PRESENT=fifo|mailbox|immediate
        u32 mode_count = 0;
        vk.vkGetPhysicalDeviceSurfacePresentModesKHR(g.physical, g.surface, &mode_count, nullptr);
        std::vector<VkPresentModeKHR> modes(mode_count);
        vk.vkGetPhysicalDeviceSurfacePresentModesKHR(g.physical, g.surface, &mode_count, modes.data());
        auto has = [&](VkPresentModeKHR m) { return std::find(modes.begin(), modes.end(), m) != modes.end(); };
        // Desbloqueado: MAILBOX (sem teto e sem tearing) ou, sem ele (driver da AMD no Windows), FIFO = sem o limite de
        // 30 / 60 do jogo mas no VSync (ate os Hz do monitor). IMMEDIATE so com --no-vsync: rasga a imagem (tearing), e foi
        // o "glitch" da sessao de 09/11 (112 FPS num monitor de 60 Hz).
        const char* env = std::getenv("LD_PRESENT");
        std::string wanted = env ? env : g_no_vsync.load() ? "immediate" : (g_unlocked_present.load() ? "mailbox" : "fifo");
        if (wanted == "mailbox") {
            g.present_mode = has(VK_PRESENT_MODE_MAILBOX_KHR) ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;
        } else if (wanted == "immediate" && has(VK_PRESENT_MODE_IMMEDIATE_KHR)) {
            g.present_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        }
    }

    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = g.surface;
    info.minImageCount = caps.minImageCount + 1;
    if (caps.maxImageCount && info.minImageCount > caps.maxImageCount) {
        info.minImageCount = caps.maxImageCount;
    }
    info.imageFormat = g.format.format;
    info.imageColorSpace = g.format.colorSpace;
    info.imageExtent = extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (std::getenv("LD_GRAB_TRIGGER") ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0u);
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    info.presentMode = g.present_mode;
    info.clipped = VK_TRUE;
    info.oldSwapchain = g.swapchain;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    result = vk.vkCreateSwapchainKHR(g.device, &info, nullptr, &swapchain);
    if (result != VK_SUCCESS) {
        return Fail("vkCreateSwapchainKHR", result);
    }
    DestroySwapchainObjects();
    if (g.swapchain) {
        vk.vkDestroySwapchainKHR(g.device, g.swapchain, nullptr);
    }
    g.swapchain = swapchain;
    g.extent = extent;
    if (hdr_state == HdrState::kHdr10 || hdr_state == HdrState::kScRgb) {
        UpdateHdrMetadata(true);
    }

    // Os pipelines base dependem do formato do swapchain: recria junto. Os do jogo desenham nos
    // alvos de render e nao dependem da janela.
    DestroyPipelines();

    u32 image_count = 0;
    vk.vkGetSwapchainImagesKHR(g.device, g.swapchain, &image_count, nullptr);
    g.images.resize(image_count);
    vk.vkGetSwapchainImagesKHR(g.device, g.swapchain, &image_count, g.images.data());
    g.render_finished.assign(image_count, VK_NULL_HANDLE);
    for (VkSemaphore& semaphore : g.render_finished) {
        const VkSemaphoreCreateInfo semaphore_info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (vk.vkCreateSemaphore(g.device, &semaphore_info, nullptr, &semaphore) != VK_SUCCESS) {
            return Fail("vkCreateSemaphore (per swapchain image)");
        }
    }
    for (VkImage image : g.images) {
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = g.format.format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView handle = VK_NULL_HANDLE;
        result = vk.vkCreateImageView(g.device, &view, nullptr, &handle);
        if (result != VK_SUCCESS) {
            return Fail("vkCreateImageView", result);
        }
        g.views.push_back(handle);
    }
    return true;
}

bool CreateFrameObjects() {
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = g.queue_family;
    VkResult result = vk.vkCreateCommandPool(g.device, &pool, nullptr, &g.pool);
    if (result != VK_SUCCESS) {
        return Fail("vkCreateCommandPool", result);
    }
    VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocate.commandPool = g.pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    result = vk.vkAllocateCommandBuffers(g.device, &allocate, &g.command);
    if (result != VK_SUCCESS) {
        return Fail("vkAllocateCommandBuffers", result);
    }
    // Fase 75: dois timestamps por quadro (so ha um quadro em voo: a fence do frame anterior e esperada antes)
    if (const char* env = std::getenv("LD_GPU_TIME"); !(env && env[0] == '0') && g.properties.limits.timestampComputeAndGraphics &&
                                                       g.properties.limits.timestampPeriod > 0) {
        VkQueryPoolCreateInfo query{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        query.queryType = VK_QUERY_TYPE_TIMESTAMP;
        query.queryCount = 2;
        if (vk.vkCreateQueryPool(g.device, &query, nullptr, &g.timestamps) == VK_SUCCESS) {
            g.timestamp_period_ns = g.properties.limits.timestampPeriod;
        } else {
            g.timestamps = VK_NULL_HANDLE;
        }
    }
    VkQueryPoolCreateInfo depth_query{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    depth_query.queryType = VK_QUERY_TYPE_OCCLUSION;
    depth_query.queryCount = kDepthSampleQueries;
    if (vk.vkCreateQueryPool(g.device, &depth_query, nullptr, &g.depth_samples) != VK_SUCCESS) {
        g.depth_samples = VK_NULL_HANDLE;
    }
    VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    if (vk.vkCreateSemaphore(g.device, &semaphore, nullptr, &g.image_available) != VK_SUCCESS ||
        vk.vkCreateFence(g.device, &fence, nullptr, &g.in_flight) != VK_SUCCESS) {
        return Fail("semaphore / fence creation");
    }
    VkFenceCreateInfo acquire_fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk.vkCreateFence(g.device, &acquire_fence, nullptr, &g.acquire_fence) != VK_SUCCESS) {
        return Fail("acquire fence creation");
    }
    return true;
}

// ------------------- shaders proprios, montados palavra a palavra -------------------
// Nao ha compilador GLSL nesta maquina (sem Vulkan SDK), entao os shaders base sao
// escritos direto em SPIR-V. Equivalem a:
//   vertice:   layout(location=0) in vec4 pos; layout(location=1) in vec4 cor;
//              layout(push_constant) uniform PC { mat4 mvp; vec4 tinta; };
//              gl_Position = mvp * vec4(pos.xyz, 1); saida = cor * tinta;
//   fragmento: cor de saida = cor recebida (sem textura).
inline u32 FloatBits(float value) {
    u32 bits;
    std::memcpy(&bits, &value, 4);
    return bits;
}

class SpirvBuilder {
public:
    void Op(u32 opcode, std::initializer_list<u32> operands) {
        words_.push_back((static_cast<u32>(operands.size() + 1) << 16) | opcode);
        words_.insert(words_.end(), operands);
    }
    void OpString(u32 opcode, std::initializer_list<u32> before, const char* text, std::initializer_list<u32> after) {
        std::vector<u32> operands(before);
        const size_t length = std::strlen(text) + 1;
        for (size_t i = 0; i < length; i += 4) {
            u32 word = 0;
            std::memcpy(&word, text + i, std::min<size_t>(4, length - i));
            operands.push_back(word);
        }
        operands.insert(operands.end(), after);
        words_.push_back((static_cast<u32>(operands.size() + 1) << 16) | opcode);
        words_.insert(words_.end(), operands.begin(), operands.end());
    }
    std::vector<u32> Finish(u32 bound) {
        std::vector<u32> module{0x07230203, 0x00010000, 0, bound, 0};
        module.insert(module.end(), words_.begin(), words_.end());
        return module;
    }

private:
    std::vector<u32> words_;
};

std::vector<u32> BuildVertexShader() {
    // layout(location=0) in vec4 pos; (1) in vec4 cor; (2) in vec4 uv;
    // layout(push_constant) uniform PC { mat4 mvp; vec4 tinta; };
    // gl_Position = mvp * vec4(pos.xyz, 1); out(0) = cor * tinta; out(1) = uv;
    enum : u32 { kVoid = 1, kFn, kFloat, kV4, kM4, kPtrInV4, kInPos, kInColor, kInUv, kPtrOutV4, kOutColor, kOutUv, kPc, kPtrPc,
                 kPcVar, kInt, kI0, kI1, kPtrPcM4, kPtrPcV4, kPerVertex, kPtrPerVertex, kPerVertexVar, kOne, kMain, kLabel, kPos,
                 kX, kY, kZ, kVec, kMPtr, kM, kClip, kOutPosPtr, kCol, kTPtr, kT, kTinted, kUv, kBound };
    SpirvBuilder b;
    b.Op(17, {1});       // OpCapability Shader
    b.Op(14, {0, 1});    // OpMemoryModel Logical GLSL450
    b.OpString(15, {0, kMain}, "main", {kInPos, kInColor, kInUv, kOutColor, kOutUv, kPerVertexVar}); // OpEntryPoint Vertex
    b.Op(71, {kInPos, 30, 0});    // Location 0
    b.Op(71, {kInColor, 30, 1});  // Location 1
    b.Op(71, {kInUv, 30, 2});     // Location 2
    b.Op(71, {kOutColor, 30, 0}); // Location 0
    b.Op(71, {kOutUv, 30, 1});    // Location 1
    b.Op(71, {kPc, 2});           // Block
    b.Op(72, {kPc, 0, 35, 0});    // mvp: Offset 0
    b.Op(72, {kPc, 0, 5});        // ColMajor
    b.Op(72, {kPc, 0, 7, 16});    // MatrixStride 16
    b.Op(72, {kPc, 1, 35, 64});   // tinta: Offset 64
    b.Op(71, {kPerVertex, 2});    // Block
    b.Op(72, {kPerVertex, 0, 11, 0}); // BuiltIn Position
    b.Op(19, {kVoid});
    b.Op(33, {kFn, kVoid});
    b.Op(22, {kFloat, 32});
    b.Op(23, {kV4, kFloat, 4});
    b.Op(24, {kM4, kV4, 4});
    b.Op(32, {kPtrInV4, 1, kV4});
    b.Op(59, {kPtrInV4, kInPos, 1});
    b.Op(59, {kPtrInV4, kInColor, 1});
    b.Op(59, {kPtrInV4, kInUv, 1});
    b.Op(32, {kPtrOutV4, 3, kV4});
    b.Op(59, {kPtrOutV4, kOutColor, 3});
    b.Op(59, {kPtrOutV4, kOutUv, 3});
    b.Op(30, {kPc, kM4, kV4});
    b.Op(32, {kPtrPc, 9, kPc});
    b.Op(59, {kPtrPc, kPcVar, 9});
    b.Op(21, {kInt, 32, 1});
    b.Op(43, {kInt, kI0, 0});
    b.Op(43, {kInt, kI1, 1});
    b.Op(32, {kPtrPcM4, 9, kM4});
    b.Op(32, {kPtrPcV4, 9, kV4});
    b.Op(30, {kPerVertex, kV4});
    b.Op(32, {kPtrPerVertex, 3, kPerVertex});
    b.Op(59, {kPtrPerVertex, kPerVertexVar, 3});
    b.Op(43, {kFloat, kOne, 0x3F800000});
    b.Op(54, {kVoid, kMain, 0, kFn});
    b.Op(248, {kLabel});
    b.Op(61, {kV4, kPos, kInPos});
    b.Op(81, {kFloat, kX, kPos, 0});
    b.Op(81, {kFloat, kY, kPos, 1});
    b.Op(81, {kFloat, kZ, kPos, 2});
    b.Op(80, {kV4, kVec, kX, kY, kZ, kOne});
    b.Op(65, {kPtrPcM4, kMPtr, kPcVar, kI0});
    b.Op(61, {kM4, kM, kMPtr});
    b.Op(145, {kV4, kClip, kM, kVec}); // OpMatrixTimesVector
    b.Op(65, {kPtrOutV4, kOutPosPtr, kPerVertexVar, kI0});
    b.Op(62, {kOutPosPtr, kClip});
    b.Op(61, {kV4, kCol, kInColor});
    b.Op(65, {kPtrPcV4, kTPtr, kPcVar, kI1});
    b.Op(61, {kV4, kT, kTPtr});
    b.Op(133, {kV4, kTinted, kCol, kT}); // OpFMul
    b.Op(62, {kOutColor, kTinted});
    b.Op(61, {kV4, kUv, kInUv});
    b.Op(62, {kOutUv, kUv});
    b.Op(253, {});
    b.Op(56, {});
    return b.Finish(kBound);
}

std::vector<u32> BuildFragmentShader() {
    // layout(location=0) in vec4 cor; (1) in vec4 uv;
    // layout(set=0, binding=0) uniform sampler2D textura;
    // saida = cor * texture(textura, uv.xy);
    enum : u32 { kVoid = 1, kFn, kFloat, kV4, kV2, kPtrIn, kInColor, kInUv, kPtrOut, kOut, kImage, kSampled, kPtrSampled, kTexture,
                 kMain, kLabel, kColor, kUv4, kUv2, kLoaded, kTexel, kResult, kBound };
    SpirvBuilder b;
    b.Op(17, {1});
    b.Op(14, {0, 1});
    b.OpString(15, {4, kMain}, "main", {kInColor, kInUv, kOut}); // OpEntryPoint Fragment
    b.Op(16, {kMain, 7});                                        // OriginUpperLeft
    b.Op(71, {kInColor, 30, 0});
    b.Op(71, {kInUv, 30, 1});
    b.Op(71, {kOut, 30, 0});
    b.Op(71, {kTexture, 34, 0}); // DescriptorSet 0
    b.Op(71, {kTexture, 33, 0}); // Binding 0
    b.Op(19, {kVoid});
    b.Op(33, {kFn, kVoid});
    b.Op(22, {kFloat, 32});
    b.Op(23, {kV4, kFloat, 4});
    b.Op(23, {kV2, kFloat, 2});
    b.Op(32, {kPtrIn, 1, kV4});
    b.Op(59, {kPtrIn, kInColor, 1});
    b.Op(59, {kPtrIn, kInUv, 1});
    b.Op(32, {kPtrOut, 3, kV4});
    b.Op(59, {kPtrOut, kOut, 3});
    b.Op(25, {kImage, kFloat, 1, 0, 0, 0, 1, 0}); // OpTypeImage: 2D, sem profundidade, amostrada
    b.Op(27, {kSampled, kImage});                 // OpTypeSampledImage
    b.Op(32, {kPtrSampled, 0, kSampled});         // UniformConstant
    b.Op(59, {kPtrSampled, kTexture, 0});
    b.Op(54, {kVoid, kMain, 0, kFn});
    b.Op(248, {kLabel});
    b.Op(61, {kV4, kColor, kInColor});
    b.Op(61, {kV4, kUv4, kInUv});
    b.Op(79, {kV2, kUv2, kUv4, kUv4, 0, 1}); // OpVectorShuffle: uv.xy
    b.Op(61, {kSampled, kLoaded, kTexture});
    b.Op(87, {kV4, kTexel, kLoaded, kUv2}); // OpImageSampleImplicitLod
    b.Op(133, {kV4, kResult, kColor, kTexel});
    b.Op(62, {kOut, kResult});
    b.Op(253, {});
    b.Op(56, {});
    return b.Finish(kBound);
}

// Fragment shader de controle de imagem em tempo real (F3): nitidez adaptativa, balanco RGB/temperatura/matiz,
// contraste, brilho, gama, saturacao Rec.709 e vibracao seletiva.
std::vector<u32> BuildColorGradeFragmentShader() {
    enum : u32 {
        kGlsl = 1, kVoid, kFn, kBool, kInt, kFloat, kV2, kV3, kV4,
        kImage, kSampled, kPtrSampled, kPtrInV4, kPtrOutV4, kPcStruct, kPtrPc, kPtrPcV4,
        kTex, kFragCoord, kOutColor, kPcVar,
        kI0, kI1, kI2, kI3,
        kF0, kF1, kF0_5, kF0_25, kF0_08, kF0_001, kF1_35, kFeps, kLumaR, kLumaG, kLumaB,
        kV3Zero, kV3One, kV3Half, kV3Eps, kV3EdgePad, kV3LumaW,
        kMain, kEntry,
        kP0, kPcRect, kP1, kPcInvBright, kP2, kPcColor, kP3, kPcRgb,
        kFc, kFcXy, kRectXy, kRectWh, kDeltaXy, kUv, kTexVal, kS0, kCCenter,
        kSharp, kDoSharp, kFilterAA, kDoAA, kDoFilter, kLblSharp, kLblAfterSharp,
        kInvW, kInvH, kDx, kDy, kUvN, kUvS, kUvE, kUvW,
        kSn4, kSs4, kSe4, kSw4, kSn, kSs, kSe, kSw,
        kSumNs, kSumEw, kSum4, kAvg, kDiff, kSAmt, kDiffS, kCBoost,
        kMnNs, kMnEw, kMn4, kMnAll, kMnLo, kMnBound,
        kMxNs, kMxEw, kMx4, kMxAll, kMxHi, kMxBound, kCSharp,
        kLumaN, kLumaS, kLumaE, kLumaW, kLumaMin, kLumaMax, kLumaRange, kAaStrength,
        kLumaNS, kLumaEW, kAbsNS, kAbsEW, kAcrossY, kAcrossWeight, kAcrossNS, kAcrossEW, kEdgeAverage,
        kAxisDelta, kAxisBlend, kAaWeight, kAaDelta, kAaBlend, kFiltered,
        kCBase, kGains, kCRgb,
        kBright, kContrast, kCMid, kCCon, kHalfBright, kV3Hb, kCBc,
        kCPos, kInvGamma, kV3Ig, kCGam,
        kLuma1, kV3Luma1, kSat, kV3Sat, kCSat,
        kCr, kCg, kCb, kMxRg, kMxCh, kMnRg, kMnCh, kSatAmt, kOneMinusSat,
        kVib, kVibBoost, kVibPos, kVibNeg, kIsVibPos, kVibRaw, kVibScale,
        kLuma2, kV3Luma2, kV3Vib, kCVib, kCFinal,
        kRf, kGf, kBf, kOut4, kBound
    };
    SpirvBuilder b;
    b.Op(17, {1}); // OpCapability Shader
    b.OpString(11, {kGlsl}, "GLSL.std.450", {});
    b.Op(14, {0, 1}); // OpMemoryModel Logical GLSL450
    b.OpString(15, {4, kMain}, "main", {kFragCoord, kOutColor});
    b.Op(16, {kMain, 7}); // OriginUpperLeft

    // Annotations
    b.Op(71, {kFragCoord, 11, 15}); // BuiltIn FragCoord
    b.Op(71, {kOutColor, 30, 0});   // Location 0
    b.Op(71, {kTex, 34, 0});        // DescriptorSet 0
    b.Op(71, {kTex, 33, 0});        // Binding 0
    b.Op(71, {kPcStruct, 2});       // Block
    b.Op(72, {kPcStruct, 0, 35, 0});
    b.Op(72, {kPcStruct, 1, 35, 16});
    b.Op(72, {kPcStruct, 2, 35, 32});
    b.Op(72, {kPcStruct, 3, 35, 48});

    // Types
    b.Op(19, {kVoid});
    b.Op(33, {kFn, kVoid});
    b.Op(20, {kBool});
    b.Op(21, {kInt, 32, 1});
    b.Op(22, {kFloat, 32});
    b.Op(23, {kV2, kFloat, 2});
    b.Op(23, {kV3, kFloat, 3});
    b.Op(23, {kV4, kFloat, 4});
    b.Op(25, {kImage, kFloat, 1, 0, 0, 0, 1, 0});
    b.Op(27, {kSampled, kImage});
    b.Op(32, {kPtrSampled, 0, kSampled});
    b.Op(32, {kPtrInV4, 1, kV4});
    b.Op(32, {kPtrOutV4, 3, kV4});
    b.Op(30, {kPcStruct, kV4, kV4, kV4, kV4});
    b.Op(32, {kPtrPc, 9, kPcStruct});
    b.Op(32, {kPtrPcV4, 9, kV4});

    // Constants
    b.Op(43, {kInt, kI0, 0});
    b.Op(43, {kInt, kI1, 1});
    b.Op(43, {kInt, kI2, 2});
    b.Op(43, {kInt, kI3, 3});
    b.Op(43, {kFloat, kF0, FloatBits(0.0f)});
    b.Op(43, {kFloat, kF1, FloatBits(1.0f)});
    b.Op(43, {kFloat, kF0_5, FloatBits(0.5f)});
    b.Op(43, {kFloat, kF0_25, FloatBits(0.25f)});
    b.Op(43, {kFloat, kF0_08, FloatBits(0.08f)});
    b.Op(43, {kFloat, kF0_001, FloatBits(0.001f)});
    b.Op(43, {kFloat, kF1_35, FloatBits(1.35f)});
    b.Op(43, {kFloat, kFeps, FloatBits(1e-6f)});
    b.Op(43, {kFloat, kLumaR, FloatBits(0.2126f)});
    b.Op(43, {kFloat, kLumaG, FloatBits(0.7152f)});
    b.Op(43, {kFloat, kLumaB, FloatBits(0.0722f)});
    b.Op(44, {kV3, kV3Zero, kF0, kF0, kF0});
    b.Op(44, {kV3, kV3One, kF1, kF1, kF1});
    b.Op(44, {kV3, kV3Half, kF0_5, kF0_5, kF0_5});
    b.Op(44, {kV3, kV3Eps, kFeps, kFeps, kFeps});
    b.Op(44, {kV3, kV3EdgePad, kF0_08, kF0_08, kF0_08});
    b.Op(44, {kV3, kV3LumaW, kLumaR, kLumaG, kLumaB});

    // Global variables
    b.Op(59, {kPtrSampled, kTex, 0});
    b.Op(59, {kPtrInV4, kFragCoord, 1});
    b.Op(59, {kPtrOutV4, kOutColor, 3});
    b.Op(59, {kPtrPc, kPcVar, 9});

    // void main()
    b.Op(54, {kVoid, kMain, 0, kFn});
    b.Op(248, {kEntry});
    b.Op(65, {kPtrPcV4, kP0, kPcVar, kI0});
    b.Op(61, {kV4, kPcRect, kP0});
    b.Op(65, {kPtrPcV4, kP1, kPcVar, kI1});
    b.Op(61, {kV4, kPcInvBright, kP1});
    b.Op(65, {kPtrPcV4, kP2, kPcVar, kI2});
    b.Op(61, {kV4, kPcColor, kP2});
    b.Op(65, {kPtrPcV4, kP3, kPcVar, kI3});
    b.Op(61, {kV4, kPcRgb, kP3});

    b.Op(61, {kV4, kFc, kFragCoord});
    b.Op(79, {kV2, kFcXy, kFc, kFc, 0, 1});
    b.Op(79, {kV2, kRectXy, kPcRect, kPcRect, 0, 1});
    b.Op(79, {kV2, kRectWh, kPcRect, kPcRect, 2, 3});
    b.Op(131, {kV2, kDeltaXy, kFcXy, kRectXy});
    b.Op(136, {kV2, kUv, kDeltaXy, kRectWh}); // OpFDiv

    b.Op(61, {kSampled, kTexVal, kTex});
    b.Op(87, {kV4, kS0, kTexVal, kUv});
    b.Op(79, {kV3, kCCenter, kS0, kS0, 0, 1, 2});

    // Optional contrast-adaptive sharpening if sharpness > 0.001
    b.Op(81, {kFloat, kSharp, kPcColor, 3});
    b.Op(186, {kBool, kDoSharp, kSharp, kF0_001}); // OpFOrdGreaterThan
    b.Op(81, {kFloat, kFilterAA, kPcRgb, 3});
    b.Op(186, {kBool, kDoAA, kFilterAA, kF0});
    b.Op(166, {kBool, kDoFilter, kDoSharp, kDoAA}); // OpLogicalOr
    b.Op(247, {kLblAfterSharp, 0});                // OpSelectionMerge
    b.Op(250, {kDoFilter, kLblSharp, kLblAfterSharp}); // OpBranchConditional

    b.Op(248, {kLblSharp});
    b.Op(81, {kFloat, kInvW, kPcInvBright, 0});
    b.Op(81, {kFloat, kInvH, kPcInvBright, 1});
    b.Op(80, {kV2, kDx, kInvW, kF0});
    b.Op(80, {kV2, kDy, kF0, kInvH});
    b.Op(131, {kV2, kUvN, kUv, kDy});
    b.Op(129, {kV2, kUvS, kUv, kDy});
    b.Op(129, {kV2, kUvE, kUv, kDx});
    b.Op(131, {kV2, kUvW, kUv, kDx});
    b.Op(87, {kV4, kSn4, kTexVal, kUvN});
    b.Op(87, {kV4, kSs4, kTexVal, kUvS});
    b.Op(87, {kV4, kSe4, kTexVal, kUvE});
    b.Op(87, {kV4, kSw4, kTexVal, kUvW});
    b.Op(79, {kV3, kSn, kSn4, kSn4, 0, 1, 2});
    b.Op(79, {kV3, kSs, kSs4, kSs4, 0, 1, 2});
    b.Op(79, {kV3, kSe, kSe4, kSe4, 0, 1, 2});
    b.Op(79, {kV3, kSw, kSw4, kSw4, 0, 1, 2});
    b.Op(129, {kV3, kSumNs, kSn, kSs});
    b.Op(129, {kV3, kSumEw, kSe, kSw});
    b.Op(129, {kV3, kSum4, kSumNs, kSumEw});
    b.Op(142, {kV3, kAvg, kSum4, kF0_25});
    b.Op(131, {kV3, kDiff, kCCenter, kAvg});
    b.Op(133, {kFloat, kSAmt, kSharp, kF1_35});
    b.Op(142, {kV3, kDiffS, kDiff, kSAmt});
    b.Op(129, {kV3, kCBoost, kCCenter, kDiffS});
    b.Op(12, {kV3, kMnNs, kGlsl, 37, kSn, kSs}); // FMin
    b.Op(12, {kV3, kMnEw, kGlsl, 37, kSe, kSw});
    b.Op(12, {kV3, kMn4, kGlsl, 37, kMnNs, kMnEw});
    b.Op(12, {kV3, kMnAll, kGlsl, 37, kCCenter, kMn4});
    b.Op(131, {kV3, kMnLo, kMnAll, kV3EdgePad});
    b.Op(12, {kV3, kMnBound, kGlsl, 40, kV3Zero, kMnLo}); // FMax
    b.Op(12, {kV3, kMxNs, kGlsl, 40, kSn, kSs});         // FMax
    b.Op(12, {kV3, kMxEw, kGlsl, 40, kSe, kSw});
    b.Op(12, {kV3, kMx4, kGlsl, 40, kMxNs, kMxEw});
    b.Op(12, {kV3, kMxAll, kGlsl, 40, kCCenter, kMx4});
    b.Op(129, {kV3, kMxHi, kMxAll, kV3EdgePad});
    b.Op(12, {kV3, kMxBound, kGlsl, 37, kV3One, kMxHi}); // FMin
    b.Op(12, {kV3, kCSharp, kGlsl, 43, kCBoost, kMnBound, kMxBound}); // FClamp
    // AA espacial: mistura os vizinhos no eixo que cruza a borda, com peso pelo contraste local.
    b.Op(148, {kFloat, kLumaN, kSn, kV3LumaW}); // OpDot
    b.Op(148, {kFloat, kLumaS, kSs, kV3LumaW});
    b.Op(148, {kFloat, kLumaE, kSe, kV3LumaW});
    b.Op(148, {kFloat, kLumaW, kSw, kV3LumaW});
    b.Op(148, {kFloat, kLumaMin, kMnAll, kV3LumaW});
    b.Op(148, {kFloat, kLumaMax, kMxAll, kV3LumaW});
    b.Op(131, {kFloat, kLumaRange, kLumaMax, kLumaMin});
    b.Op(12, {kFloat, kAaStrength, kGlsl, 49, kF0_08, kF0_25, kLumaRange}); // SmoothStep
    b.Op(131, {kFloat, kLumaNS, kLumaN, kLumaS});
    b.Op(131, {kFloat, kLumaEW, kLumaE, kLumaW});
    b.Op(12, {kFloat, kAbsNS, kGlsl, 4, kLumaNS}); // FAbs
    b.Op(12, {kFloat, kAbsEW, kGlsl, 4, kLumaEW});
    b.Op(186, {kBool, kAcrossY, kAbsNS, kAbsEW});
    b.Op(142, {kV3, kAcrossNS, kSumNs, kF0_5});
    b.Op(142, {kV3, kAcrossEW, kSumEw, kF0_5});
    b.Op(169, {kFloat, kAcrossWeight, kAcrossY, kF1, kF0}); // OpSelect
    b.Op(131, {kV3, kAxisDelta, kAcrossNS, kAcrossEW});
    b.Op(142, {kV3, kAxisBlend, kAxisDelta, kAcrossWeight});
    b.Op(129, {kV3, kEdgeAverage, kAcrossEW, kAxisBlend});
    b.Op(133, {kFloat, kAaWeight, kAaStrength, kFilterAA});
    b.Op(131, {kV3, kAaDelta, kEdgeAverage, kCSharp});
    b.Op(142, {kV3, kAaBlend, kAaDelta, kAaWeight});
    b.Op(129, {kV3, kFiltered, kCSharp, kAaBlend});
    b.Op(249, {kLblAfterSharp}); // OpBranch

    b.Op(248, {kLblAfterSharp});
    b.Op(245, {kV3, kCBase, kFiltered, kLblSharp, kCCenter, kEntry}); // OpPhi

    // RGB gains (temp + tint + R/G/B combined)
    b.Op(79, {kV3, kGains, kPcRgb, kPcRgb, 0, 1, 2});
    b.Op(133, {kV3, kCRgb, kCBase, kGains});

    // Contrast & Brightness
    b.Op(81, {kFloat, kBright, kPcInvBright, 2});
    b.Op(81, {kFloat, kContrast, kPcInvBright, 3});
    b.Op(131, {kV3, kCMid, kCRgb, kV3Half});
    b.Op(142, {kV3, kCCon, kCMid, kContrast});
    b.Op(129, {kFloat, kHalfBright, kF0_5, kBright});
    b.Op(80, {kV3, kV3Hb, kHalfBright, kHalfBright, kHalfBright});
    b.Op(129, {kV3, kCBc, kCCon, kV3Hb});

    // Gamma
    b.Op(12, {kV3, kCPos, kGlsl, 40, kCBc, kV3Eps}); // FMax(..., 1e-6)
    b.Op(81, {kFloat, kInvGamma, kPcColor, 2});
    b.Op(80, {kV3, kV3Ig, kInvGamma, kInvGamma, kInvGamma});
    b.Op(12, {kV3, kCGam, kGlsl, 26, kCPos, kV3Ig}); // Pow

    // Saturation (Rec.709)
    b.Op(148, {kFloat, kLuma1, kCGam, kV3LumaW}); // OpDot
    b.Op(80, {kV3, kV3Luma1, kLuma1, kLuma1, kLuma1});
    b.Op(81, {kFloat, kSat, kPcColor, 0});
    b.Op(80, {kV3, kV3Sat, kSat, kSat, kSat});
    b.Op(12, {kV3, kCSat, kGlsl, 46, kV3Luma1, kCGam, kV3Sat}); // FMix

    // Selective Vibrance
    b.Op(81, {kFloat, kCr, kCSat, 0});
    b.Op(81, {kFloat, kCg, kCSat, 1});
    b.Op(81, {kFloat, kCb, kCSat, 2});
    b.Op(12, {kFloat, kMxRg, kGlsl, 40, kCr, kCg});
    b.Op(12, {kFloat, kMxCh, kGlsl, 40, kMxRg, kCb});
    b.Op(12, {kFloat, kMnRg, kGlsl, 37, kCr, kCg});
    b.Op(12, {kFloat, kMnCh, kGlsl, 37, kMnRg, kCb});
    b.Op(131, {kFloat, kSatAmt, kMxCh, kMnCh});
    b.Op(131, {kFloat, kOneMinusSat, kF1, kSatAmt});
    b.Op(81, {kFloat, kVib, kPcColor, 1});
    b.Op(133, {kFloat, kVibBoost, kVib, kOneMinusSat});
    b.Op(129, {kFloat, kVibPos, kF1, kVibBoost});
    b.Op(129, {kFloat, kVibNeg, kF1, kVib});
    b.Op(190, {kBool, kIsVibPos, kVib, kF0}); // OpFOrdGreaterThanEqual
    b.Op(169, {kFloat, kVibRaw, kIsVibPos, kVibPos, kVibNeg}); // OpSelect
    b.Op(12, {kFloat, kVibScale, kGlsl, 40, kVibRaw, kF0});    // FMax
    b.Op(148, {kFloat, kLuma2, kCSat, kV3LumaW});
    b.Op(80, {kV3, kV3Luma2, kLuma2, kLuma2, kLuma2});
    b.Op(80, {kV3, kV3Vib, kVibScale, kVibScale, kVibScale});
    b.Op(12, {kV3, kCVib, kGlsl, 46, kV3Luma2, kCSat, kV3Vib}); // FMix

    // Clamp & store
    b.Op(12, {kV3, kCFinal, kGlsl, 43, kCVib, kV3Zero, kV3One}); // FClamp
    b.Op(81, {kFloat, kRf, kCFinal, 0});
    b.Op(81, {kFloat, kGf, kCFinal, 1});
    b.Op(81, {kFloat, kBf, kCFinal, 2});
    b.Op(80, {kV4, kOut4, kRf, kGf, kBf, kF1});
    b.Op(62, {kOutColor, kOut4});
    b.Op(253, {});
    b.Op(56, {});
    return b.Finish(kBound);
}

bool CreateHostBuffer(State::HostBuffer& out, u64 size, VkBufferUsageFlags usage, const char* what) {
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = size;
    info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult result = vk.vkCreateBuffer(g.device, &info, nullptr, &out.buffer);
    if (result != VK_SUCCESS) {
        return Fail(what, result);
    }
    VkMemoryRequirements requirements;
    vk.vkGetBufferMemoryRequirements(g.device, out.buffer, &requirements);
    VkPhysicalDeviceMemoryProperties memory;
    vk.vkGetPhysicalDeviceMemoryProperties(g.physical, &memory);
    const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    u32 type = ~0u;
    for (u32 i = 0; i < memory.memoryTypeCount; ++i) {
        if ((requirements.memoryTypeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & wanted) == wanted) {
            type = i;
            break;
        }
    }
    if (type == ~0u) {
        return Fail("no HOST_VISIBLE | HOST_COHERENT memory type for buffer");
    }
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = type;
    result = vk.vkAllocateMemory(g.device, &allocate, nullptr, &out.memory);
    if (result != VK_SUCCESS) {
        return Fail("vkAllocateMemory", result);
    }
    vk.vkBindBufferMemory(g.device, out.buffer, out.memory, 0);
    void* mapped = nullptr;
    result = vk.vkMapMemory(g.device, out.memory, 0, size, 0, &mapped);
    if (result != VK_SUCCESS) {
        return Fail("vkMapMemory", result);
    }
    out.mapped = static_cast<u8*>(mapped);
    out.size = size;
    out.head = 0;
    return true;
}

bool CreateGeometryObjects() {
    if (!CreateHostBuffer(g.vertices, kVertexRingBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, "vkCreateBuffer (vertices, 32 MiB)") ||
        !CreateHostBuffer(g.indices, kIndexRingBytes, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, "vkCreateBuffer (indices, 16 MiB)")) {
        return false;
    }
    if (g.write_marker && !CreateHostBuffer(g.markers, 256, VK_BUFFER_USAGE_TRANSFER_DST_BIT, "vkCreateBuffer (markers)")) {
        g.write_marker = nullptr; // Fase 54: sem o detector, o resto segue
        g.error.clear();
    }
    std::memset(g.vertices.mapped, 0xFF, kWhiteBytes); // "cor branca" para draws sem cor por vertice
    g.vertices.head = kWhiteBytes;
    // Quad de apresentacao: posicao em coordenadas de recorte e UV; (-1, -1) e o canto de cima.
    static const float kQuad[4][5] = {{-1, -1, 0, 0, 0}, {1, -1, 0, 1, 0}, {1, 1, 0, 1, 1}, {-1, 1, 0, 0, 1}};
    std::memcpy(g.vertices.mapped + kPresentQuadOffset, kQuad, sizeof(kQuad));
    static const u16 kQuadIndices[6] = {0, 1, 2, 0, 2, 3};
    std::memcpy(g.indices.mapped, kQuadIndices, sizeof(kQuadIndices));
    g.indices.head = kIndexReserved;
    const std::vector<u32> vertex = BuildVertexShader(), fragment = BuildFragmentShader();
    VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    module.codeSize = vertex.size() * 4;
    module.pCode = vertex.data();
    VkResult result = vk.vkCreateShaderModule(g.device, &module, nullptr, &g.vertex_shader);
    if (result != VK_SUCCESS) {
        return Fail("vkCreateShaderModule (vertex)", result);
    }
    module.codeSize = fragment.size() * 4;
    module.pCode = fragment.data();
    result = vk.vkCreateShaderModule(g.device, &module, nullptr, &g.fragment_shader);
    if (result != VK_SUCCESS) {
        return Fail("vkCreateShaderModule (fragment)", result);
    }
    // Descriptor set 0, binding 0: a textura do draw (imagem + sampler linear), no fragmento.
    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo set_layout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set_layout.bindingCount = 1;
    set_layout.pBindings = &binding;
    result = vk.vkCreateDescriptorSetLayout(g.device, &set_layout, nullptr, &g.set_layout);
    if (result != VK_SUCCESS) {
        return Fail("vkCreateDescriptorSetLayout", result);
    }
    VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxTextures};
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT; // Fase 59: o set de uma textura descartada volta
    pool.maxSets = kMaxTextures;
    pool.poolSizeCount = 1;
    pool.pPoolSizes = &pool_size;
    result = vk.vkCreateDescriptorPool(g.device, &pool, nullptr, &g.descriptor_pool);
    if (result != VK_SUCCESS) {
        return Fail("vkCreateDescriptorPool", result);
    }
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.magFilter = sampler.minFilter = VK_FILTER_LINEAR;
    sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler.maxLod = 0.0f;
    result = vk.vkCreateSampler(g.device, &sampler, nullptr, &g.sampler);
    if (result != VK_SUCCESS) {
        return Fail("vkCreateSampler", result);
    }
    if (!CreateHostBuffer(g.staging, kStagingBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, "vkCreateBuffer (texture staging, 40 MiB)")) {
        return false;
    }
    if (!CreateHostBuffer(g.frame_staging, 2 * kFrameStagingHalf, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                          "vkCreateBuffer (frame texture staging, 96 MiB)")) {
        return false;
    }
    if (!CreateHostBuffer(g.readback, 8 * 256, VK_BUFFER_USAGE_TRANSFER_DST_BIT, "vkCreateBuffer (target readback)")) {
        return false;
    }
    VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocate.commandPool = g.pool;
    allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocate.commandBufferCount = 1;
    result = vk.vkAllocateCommandBuffers(g.device, &allocate, &g.upload_command);
    if (result != VK_SUCCESS) {
        return Fail("vkAllocateCommandBuffers (upload)", result);
    }

    VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT, 0, 80}; // mat4 + vec4
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &g.set_layout;
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &range;
    result = vk.vkCreatePipelineLayout(g.device, &layout, nullptr, &g.pipeline_layout);
    if (result != VK_SUCCESS) {
        return Fail("vkCreatePipelineLayout", result);
    }
    // Shaders do jogo: anel de storage buffers e um pool de descriptor sets refeito a cada frame.
    if (!CreateHostBuffer(g.storage, kStorageRingBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, "vkCreateBuffer (storage)") ||
        !CreateHostBuffer(g.statics, kStaticBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                          "vkCreateBuffer (static geometry, 768 MiB)")) {
        return false;
    }
    std::memset(g.storage.mapped, 0, kZeroBytes);
    g.storage.head = kZeroBytes;
    const VkDescriptorPoolSize frame_sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, static_cast<u32>(kMaxDrawsPerFrame * 24)},
                                                {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, static_cast<u32>(kMaxDrawsPerFrame * 16)},
                                                {VK_DESCRIPTOR_TYPE_SAMPLER, static_cast<u32>(kMaxDrawsPerFrame * 16)}};
    VkDescriptorPoolCreateInfo frame_pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    frame_pool.maxSets = static_cast<u32>(kMaxDrawsPerFrame);
    frame_pool.poolSizeCount = 3;
    frame_pool.pPoolSizes = frame_sizes;
    result = vk.vkCreateDescriptorPool(g.device, &frame_pool, nullptr, &g.frame_pool);
    if (result != VK_SUCCESS) {
        return Fail("vkCreateDescriptorPool (frame)", result);
    }
    if (!CreateFallbackViews()) {
        return false;
    }
    PrewarmTargetPool(); // Fase 61
    // Textura 0: branco 1x1, usada pelos draws sem textura reconhecida.
    const u32 white = 0xFFFFFFFFu;
    TextureData data;
    data.format = TextureData::kRgba8;
    data.width = data.height = 1;
    data.data = &white;
    data.bytes = 4;
    return CreateTexture(0, data);
}

VkComponentSwizzle SwizzleComponent(u32 selector, VkComponentSwizzle identity) {
    switch (selector) {
    case 0: return VK_COMPONENT_SWIZZLE_ZERO;
    case 1: return VK_COMPONENT_SWIZZLE_ONE;
    case 4: return VK_COMPONENT_SWIZZLE_R;
    case 5: return VK_COMPONENT_SWIZZLE_G;
    case 6: return VK_COMPONENT_SWIZZLE_B;
    case 7: return VK_COMPONENT_SWIZZLE_A;
    default: return identity;
    }
}

// Fase 39: copia os pixels para a metade do staging deste frame e anota a copia; o DrawFrame grava
// todas no comeco do command buffer do frame, antes dos draws. Sem espera nenhuma. Devolve false
// se nao coube (o chamador faz a copia antiga, com submissao propria e vkQueueWaitIdle). Com g.mutex.
// Fase 61: buffer de envio proprio (visivel pela CPU), liberado quando o frame em que foi gravado terminar.
bool CreateTempStaging(u64 bytes, State::TempStaging* temp, void** mapped) {
    {
        std::lock_guard lock(g.staging_pool_mutex);
        for (auto it = g.staging_pool.begin(); it != g.staging_pool.end(); ++it) {
            if (it->bytes >= bytes) {
                *temp = *it;
                g.staging_pool.erase(it);
                if (vk.vkMapMemory(g.device, temp->memory, 0, bytes, 0, mapped) == VK_SUCCESS) {
                    return true;
                }
                g.staging_pool.push_back(*temp);
                break;
            }
        }
    }
    const u64 alloc_size = std::max<u64>((bytes + 0xFFFFull) & ~0xFFFFull, 16ull << 20); // 16 MiB minimo
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = alloc_size;
    info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vk.vkCreateBuffer(g.device, &info, nullptr, &temp->buffer) != VK_SUCCESS) {
        temp->buffer = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements requirements;
    vk.vkGetBufferMemoryRequirements(g.device, temp->buffer, &requirements);
    VkPhysicalDeviceMemoryProperties memory;
    vk.vkGetPhysicalDeviceMemoryProperties(g.physical, &memory);
    const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    u32 type = ~0u;
    for (u32 i = 0; i < memory.memoryTypeCount && type == ~0u; ++i) {
        if ((requirements.memoryTypeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & wanted) == wanted) {
            type = i;
        }
    }
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = type;
    const auto t_alloc = std::chrono::steady_clock::now();
    const VkResult res = (type == ~0u) ? VK_ERROR_FEATURE_NOT_PRESENT : vk.vkAllocateMemory(g.device, &allocate, nullptr, &temp->memory);
    const double ms_alloc = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_alloc).count();
    std::printf("[DIAG-MEM] thread=%lu CreateTempStaging alloc=%.2f MiB type=%u took=%.2f ms (res=%d)\n",
                GetCurrentThreadId(), static_cast<double>(requirements.size) / (1024.0 * 1024.0), type, ms_alloc, res);
    if (res != VK_SUCCESS ||
        vk.vkBindBufferMemory(g.device, temp->buffer, temp->memory, 0) != VK_SUCCESS ||
        vk.vkMapMemory(g.device, temp->memory, 0, bytes, 0, mapped) != VK_SUCCESS) {
        if (temp->memory) vk.vkFreeMemory(g.device, temp->memory, nullptr);
        vk.vkDestroyBuffer(g.device, temp->buffer, nullptr);
        temp->buffer = VK_NULL_HANDLE;
        temp->memory = VK_NULL_HANDLE;
        return false;
    }
    temp->bytes = alloc_size;
    return true;
}

bool StageFrameUpload(VkImage image, VkImageLayout old_layout, const TextureData& data, u32 levels, u32 layers, const VkBufferImageCopy* regions) {
    const u64 offset = (g.frame_head + 15) & ~15ull;
    if (!g.frame_staging.mapped) {
        return false;
    }
    u64 base = 0;
    VkBuffer source = VK_NULL_HANDLE;
    if (offset + data.bytes > kFrameStagingHalf) {
        // Fase 61: o staging do frame encheu (entrada de area: centenas de texturas juntas). Antes a thread de render
        // caia no envio imediato, que espera a GPU ficar ociosa (~6 ms por textura); agora vai por um buffer proprio,
        // como as threads de textura ja faziam (UploadThroughTempStaging).
        State::TempStaging temp;
        void* mapped = nullptr;
        if (!CreateTempStaging(data.bytes, &temp, &mapped)) {
            return false;
        }
        std::memcpy(mapped, data.data, data.bytes);
        g.temp_staging.push_back(temp);
        ++g_temp_staging_count;
        source = temp.buffer;
    } else {
        base = g.frame_half * kFrameStagingHalf + offset;
        std::memcpy(g.frame_staging.mapped + base, data.data, data.bytes);
        g.frame_head = offset + data.bytes;
    }
    State::PendingUpload pending;
    pending.source = source;
    pending.image = image;
    pending.old_layout = old_layout;
    pending.levels = levels;
    pending.layers = layers;
    pending.region_count = levels;
    for (u32 i = 0; i < levels; ++i) {
        pending.regions[i] = regions[i];
        pending.regions[i].bufferOffset += base;
    }
    g.pending_uploads.push_back(pending);
    ++g_upload_stats.deferred;
    g_upload_stats.deferred_bytes += data.bytes;
    return true;
}

// No comeco do command buffer do frame (DrawFrame, com g.mutex).
void RecordFrameUploads(VkCommandBuffer command) {
    g.staged_last_frame = static_cast<u32>(g.pending_uploads.size());
    g.staged_bytes_last_frame = g.frame_head;
    for (const State::PendingUpload& pending : g.pending_uploads) {
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = pending.image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, pending.levels, 0, pending.layers};
        barrier.oldLayout = pending.old_layout;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcAccessMask = pending.old_layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_SHADER_READ_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vk.vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                &barrier);
        vk.vkCmdCopyBufferToImage(command, pending.source ? pending.source : g.frame_staging.buffer, pending.image,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, pending.region_count, pending.regions);
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vk.vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                &barrier);
    }
    g.pending_uploads.clear();
    for (State::TempStaging& temp : g.temp_staging) { // Fase 59: gravados neste frame
        if (!temp.recorded_serial) {
            temp.recorded_serial = g.frame_serial + 1;
        }
    }
    g.frame_half ^= 1; // o proximo frame escreve na outra metade (a deste so volta depois da fence dele)
    g.frame_head = 0;
}

// VkImage + memoria + VkImageView + copia dos pixels (staging -> imagem) + descriptor set.
// Chamado com g.mutex. Fase 39: a copia vai para o command buffer do frame (StageFrameUpload); so
// a textura que nao cabe no staging do frame usa a copia antiga, sincrona (vkQueueWaitIdle).
// Fase 45: imagem + memoria + views, sem g.mutex (as chamadas de criacao do Vulkan podem vir de
// qualquer thread). E a parte cara de uma textura nova (vkAllocateMemory por textura): roda na
// thread que leu a textura, e a thread de render so faz a copia para o staging e o registro.
std::atomic<int> g_prepare_inflight{0};
std::atomic<bool> g_prepare_open{false}; // dispositivo vivo

const VkFormat kTextureFormats[TextureData::kFormatCount] = {
    VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC3_UNORM_BLOCK, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_BC2_UNORM_BLOCK,
    VK_FORMAT_BC4_UNORM_BLOCK,      VK_FORMAT_BC5_UNORM_BLOCK, VK_FORMAT_BC7_UNORM_BLOCK,
    // Fase 22: ponto flutuante e 16 bits por canal (8, 8 e 16 bytes por pixel no staging)
    VK_FORMAT_R16G16B16A16_SFLOAT,  VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R32G32B32A32_SFLOAT};
const VkFormat kTextureSrgbFormats[TextureData::kFormatCount] = {
    VK_FORMAT_BC1_RGBA_SRGB_BLOCK, VK_FORMAT_BC3_SRGB_BLOCK,  VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_BC2_SRGB_BLOCK,
    VK_FORMAT_BC4_UNORM_BLOCK,     VK_FORMAT_BC5_UNORM_BLOCK, VK_FORMAT_BC7_SRGB_BLOCK,
    VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R32G32B32A32_SFLOAT};

// ---- Fase 59: pool de memoria das texturas ----
// Cada textura nova pedia o proprio vkAllocateMemory (~0,5-1 ms no driver da AMD, e em serie: o driver
// tranca a alocacao). Na entrada de uma area (50-130 texturas) isso virava a fila mais longa da espera do
// frame, e mais threads de textura so pioravam (8 threads: 100 ms; 2 threads: 60 ms). Agora as texturas
// sao reservadas dentro de blocos de 128 MiB (primeiro encaixe, com os buracos devolvidos e juntados), e
// o teto de alocacoes do driver (4096 no Windows) deixa de pesar. Texturas maiores que meio bloco
// continuam com alocacao propria.
constexpr u64 kTexturePoolChunk = 128ull << 20;
struct TexturePool {
    struct Chunk {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        u32 type = 0;
        std::map<u64, u64> free; // posicao -> tamanho livre
    };
    std::mutex mutex;
    std::vector<Chunk> chunks;
    u64 used = 0;
} g_texture_pool;

bool PoolTake(TexturePool::Chunk& chunk, const VkMemoryRequirements& requirements, u64* offset_out) {
    const u64 alignment = std::max<u64>(requirements.alignment, 256);
    for (auto it = chunk.free.begin(); it != chunk.free.end(); ++it) {
        const u64 start = (it->first + alignment - 1) / alignment * alignment;
        const u64 end = it->first + it->second;
        if (start + requirements.size <= end) {
            const u64 block = it->first;
            chunk.free.erase(it);
            if (start > block) {
                chunk.free[block] = start - block;
            }
            if (end > start + requirements.size) {
                chunk.free[start + requirements.size] = end - (start + requirements.size);
            }
            *offset_out = start;
            return true;
        }
    }
    return false;
}

// Fase 61: o proximo bloco do pool e reservado ANTES de faltar, numa thread propria. Alocar 128 MiB no driver leva
// 10-15 ms, e era pago por quem pedisse a primeira reserva que nao coubesse - na entrada de uma area (225 texturas),
// com o pool travado para todos: uma textura de 4 KB na thread de render levou 13 ms. Livre < 48 MiB de um tipo de
// memoria -> um bloco a mais desse tipo em segundo plano (um por vez por tipo).
constexpr u64 kTexturePoolLowWater = 48ull << 20;
std::atomic<u32> g_pool_growing_types{0}; // bit por tipo de memoria com reserva em andamento
std::atomic<u64> g_pool_grown_ahead{0};

void GrowPoolAhead(u32 type) { // com g_texture_pool.mutex
    u64 free_bytes = 0;
    for (const TexturePool::Chunk& chunk : g_texture_pool.chunks) {
        if (chunk.type == type) {
            for (const auto& [offset, size] : chunk.free) {
                free_bytes += size;
            }
        }
    }
    if (free_bytes >= kTexturePoolLowWater || type >= 32 || (g_pool_growing_types.fetch_or(1u << type) & (1u << type))) {
        return;
    }
    std::thread([type] {
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = kTexturePoolChunk;
        allocate.memoryTypeIndex = type;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        if (g.device && vk.vkAllocateMemory(g.device, &allocate, nullptr, &memory) == VK_SUCCESS) {
            const TimedLock lock(g_texture_pool.mutex);
            TexturePool::Chunk chunk;
            chunk.type = type;
            chunk.memory = memory;
            chunk.free[0] = kTexturePoolChunk;
            g_texture_pool.chunks.push_back(std::move(chunk));
            ++g_pool_grown_ahead;
        }
        g_pool_growing_types.fetch_and(~(1u << type));
    }).detach();
}

bool PoolAllocate(const VkMemoryRequirements& requirements, u32 type, u32* chunk_out, u64* offset_out, VkDeviceMemory* memory_out) {
    if (requirements.size > kTexturePoolChunk || std::getenv("LD_NO_TEXTURE_POOL")) {
        return false;
    }
    const TimedLock lock(g_texture_pool.mutex);
    for (u32 c = 0; c < g_texture_pool.chunks.size(); ++c) {
        TexturePool::Chunk& chunk = g_texture_pool.chunks[c];
        if (chunk.type == type && PoolTake(chunk, requirements, offset_out)) {
            *chunk_out = c;
            *memory_out = chunk.memory;
            g_texture_pool.used += requirements.size;
            GrowPoolAhead(type); // Fase 61
            return true;
        }
    }
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = kTexturePoolChunk;
    allocate.memoryTypeIndex = type;
    TexturePool::Chunk chunk;
    chunk.type = type;
    const auto t_chunk = std::chrono::steady_clock::now();
    const VkResult res_chunk = vk.vkAllocateMemory(g.device, &allocate, nullptr, &chunk.memory);
    const double ms_chunk = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_chunk).count();
    std::printf("[DIAG-MEM] thread=%lu PoolAllocate chunk=128 MiB type=%u took=%.2f ms (res=%d)\n",
                GetCurrentThreadId(), type, ms_chunk, res_chunk);
    if (res_chunk != VK_SUCCESS) {
        return false;
    }
    chunk.free[0] = kTexturePoolChunk;
    g_texture_pool.chunks.push_back(std::move(chunk));
    TexturePool::Chunk& fresh = g_texture_pool.chunks.back();
    if (!PoolTake(fresh, requirements, offset_out)) {
        return false;
    }
    *chunk_out = static_cast<u32>(g_texture_pool.chunks.size() - 1);
    *memory_out = fresh.memory;
    g_texture_pool.used += requirements.size;
    GrowPoolAhead(type); // Fase 61
    return true;
}

void PoolFree(u32 chunk_index, u64 offset, u64 size) {
    const TimedLock lock(g_texture_pool.mutex);
    if (chunk_index >= g_texture_pool.chunks.size() || !size) {
        return;
    }
    auto& free = g_texture_pool.chunks[chunk_index].free;
    auto next = free.lower_bound(offset);
    u64 start = offset, length = size;
    if (next != free.begin()) {
        auto previous = std::prev(next);
        if (previous->first + previous->second == start) { // junta com o buraco de antes
            start = previous->first;
            length += previous->second;
            free.erase(previous);
        }
    }
    if (next != free.end() && next->first == offset + size) { // e com o de depois
        length += next->second;
        free.erase(next);
    }
    free[start] = length;
    g_texture_pool.used -= std::min(g_texture_pool.used, size);
}

void DestroyTextureObjects(State::Texture& texture) {
    if (texture.array_view) vk.vkDestroyImageView(g.device, texture.array_view, nullptr);
    if (texture.face_view) vk.vkDestroyImageView(g.device, texture.face_view, nullptr);
    if (texture.view) vk.vkDestroyImageView(g.device, texture.view, nullptr);
    if (texture.image) vk.vkDestroyImage(g.device, texture.image, nullptr);
    if (texture.memory) vk.vkFreeMemory(g.device, texture.memory, nullptr);
    if (texture.pool_chunk != ~0u) {
        PoolFree(texture.pool_chunk, texture.pool_offset, texture.pool_size);
    }
    texture = State::Texture{};
}

bool CreateTextureObjects(const TextureData& data, State::Texture& texture) {
    if (!data.data || !data.bytes || data.bytes > kStagingBytes || !data.width || !data.height || data.format >= TextureData::kFormatCount) {
        return false;
    }
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    const bool volume = data.depth > 1;
    const bool cube = data.cube && !volume;
    const u32 layers = cube ? 6 : 1;
    texture.view_type = volume ? 3 : cube ? 1 : 0;
    texture.width = data.width;
    texture.height = data.height;
    texture.depth = std::max(1u, data.depth);
    texture.layers = layers;
    texture.bytes = data.bytes;
    image.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    image.imageType = volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    image.format = (data.srgb ? kTextureSrgbFormats : kTextureFormats)[data.format];
    image.extent = {data.width, data.height, std::max(1u, data.depth)};
    const u32 levels = volume ? 1u : std::clamp(data.levels, 1u, 16u);
    texture.levels = levels;
    image.mipLevels = levels;
    image.arrayLayers = layers;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vk.vkCreateImage(g.device, &image, nullptr, &texture.image) != VK_SUCCESS) {
        texture.image = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements requirements;
    vk.vkGetImageMemoryRequirements(g.device, texture.image, &requirements);
    VkPhysicalDeviceMemoryProperties memory;
    vk.vkGetPhysicalDeviceMemoryProperties(g.physical, &memory);
    u32 type = ~0u;
    for (u32 pass = 0; pass < 2 && type == ~0u; ++pass) { // primeiro memoria da placa; senao, qualquer uma
        for (u32 i = 0; i < memory.memoryTypeCount; ++i) {
            const bool local = memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            if ((requirements.memoryTypeBits & (1u << i)) && (local || pass == 1)) {
                type = i;
                break;
            }
        }
    }
    VkDeviceMemory pooled = VK_NULL_HANDLE; // Fase 59: primeiro o pool de blocos
    u32 chunk = ~0u;
    u64 offset = 0;
    if (type != ~0u && PoolAllocate(requirements, type, &chunk, &offset, &pooled)) {
        texture.pool_chunk = chunk;
        texture.pool_offset = offset;
        texture.pool_size = requirements.size;
        if (vk.vkBindImageMemory(g.device, texture.image, pooled, offset) != VK_SUCCESS) {
            DestroyTextureObjects(texture);
            return false;
        }
    } else {
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = type;
        if (type == ~0u || vk.vkAllocateMemory(g.device, &allocate, nullptr, &texture.memory) != VK_SUCCESS) {
            texture.memory = VK_NULL_HANDLE;
            DestroyTextureObjects(texture);
            return false;
        }
        vk.vkBindImageMemory(g.device, texture.image, texture.memory, 0);
    }

    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = texture.image;
    view.viewType = volume ? VK_IMAGE_VIEW_TYPE_3D : cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
    view.format = image.format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, layers};
    if (data.swizzle) { // ordem dos canais do descritor do jogo (ex.: BGRA nas RGBA8)
        view.components = {SwizzleComponent(data.swizzle & 7, VK_COMPONENT_SWIZZLE_R),
                           SwizzleComponent((data.swizzle >> 3) & 7, VK_COMPONENT_SWIZZLE_G),
                           SwizzleComponent((data.swizzle >> 6) & 7, VK_COMPONENT_SWIZZLE_B),
                           SwizzleComponent((data.swizzle >> 9) & 7, VK_COMPONENT_SWIZZLE_A)};
    }
    bool views_ok = vk.vkCreateImageView(g.device, &view, nullptr, &texture.view) == VK_SUCCESS;
    if (views_ok && cube) {
        VkImageViewCreateInfo array_view = view;
        array_view.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        views_ok = vk.vkCreateImageView(g.device, &array_view, nullptr, &texture.array_view) == VK_SUCCESS;
        VkImageViewCreateInfo face_view = view;
        face_view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        face_view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1}; // baseArrayLayer 0, layerCount 1
        views_ok = views_ok && vk.vkCreateImageView(g.device, &face_view, nullptr, &texture.face_view) == VK_SUCCESS;
    } else if (views_ok && !volume) { // Fase 32: 2D num slot que o shader declara como array 2D
        VkImageViewCreateInfo array_view = view;
        array_view.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        views_ok = vk.vkCreateImageView(g.device, &array_view, nullptr, &texture.array_view) == VK_SUCCESS;
    }
    if (!views_ok) {
        DestroyTextureObjects(texture);
        return false;
    }
    return true;
}

// Fase 54e: envio de textura com submissao propria. Se a fila voltar com o dispositivo perdido, este
// envio (ou o que ja estava na fila antes dele) foi o culpado: diz qual textura era.
void CheckImmediateUpload(VkResult waited, const char* where, u64 key, u32 width, u32 height, u32 depth, u32 layers, u32 levels,
                          u32 format, u64 bytes, const VkBufferImageCopy* regions) {
    ++g.immediate_since_frame;
    if (waited == VK_SUCCESS) {
        return;
    }
    std::printf("[GPU HANG] immediate texture upload (%s) returned %s: key 0x%llx %ux%ux%u, %u layers, %u levels, format %u, %llu bytes%s",
                where, ResultName(waited), static_cast<unsigned long long>(key), width, height, depth, layers, levels, format,
                static_cast<unsigned long long>(bytes), "\n");
    for (u32 i = 0; i < levels && i < 16; ++i) {
        std::printf("[GPU HANG]   level %u: offset %llu, %ux%ux%u%s", i, static_cast<unsigned long long>(regions[i].bufferOffset),
                    regions[i].imageExtent.width, regions[i].imageExtent.height, regions[i].imageExtent.depth, "\n");
    }
    std::fflush(stdout);
}

// Um trecho por nivel de mip; em cada nivel, as faces do cubo vem em sequencia no staging.
void TextureRegions(const TextureData& data, const State::Texture& texture, VkBufferImageCopy* regions) {
    for (u32 level = 0; level < texture.levels; ++level) {
        regions[level] = {};
        regions[level].bufferOffset = level == 0 ? 0 : data.level_offsets[level];
        regions[level].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, texture.layers};
        regions[level].imageExtent = {std::max(1u, data.width >> level), std::max(1u, data.height >> level),
                                      level == 0 ? std::max(1u, data.depth) : 1u};
    }
}

bool RegisterTexture(u64 key, const TextureData& data, State::Texture& texture);

// Copia dos pixels (staging do frame, ou a copia antiga com espera) + descriptor set + registro.
// Com g.mutex. Em caso de falha os objetos sao destruidos.
bool FinishTexture(u64 key, const TextureData& data, State::Texture& texture) {
    const bool volume = data.depth > 1;
    const bool cube = data.cube && !volume;
    const u32 layers = texture.layers, levels = texture.levels;
    if (g.textures.size() >= kMaxTextures) {
        DestroyTextureObjects(texture);
        return false;
    }
    VkBufferImageCopy regions[16]{};
    TextureRegions(data, texture, regions);
    const bool staged = StageFrameUpload(texture.image, VK_IMAGE_LAYOUT_UNDEFINED, data, levels, layers, regions);
    if (!staged) {
    ++g_upload_stats.immediate;
    // pixels -> staging -> imagem
    std::memcpy(g.staging.mapped, data.data, data.bytes);
    vk.vkResetCommandBuffer(g.upload_command, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk.vkBeginCommandBuffer(g.upload_command, &begin);
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = texture.image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, layers};
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vk.vkCmdPipelineBarrier(g.upload_command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                            nullptr, 1, &barrier);
    vk.vkCmdCopyBufferToImage(g.upload_command, g.staging.buffer, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, levels, regions);
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vk.vkCmdPipelineBarrier(g.upload_command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                            nullptr, 1, &barrier);
    vk.vkEndCommandBuffer(g.upload_command);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &g.upload_command;
    // Fase 54e: espera o frame em voo terminar antes da copia propria (com esta espera a cutscene da casa
    // dos Simpsons deixou de derrubar o driver) e confere se o que ja estava na fila terminou bem.
    const VkResult before = QueueWaitIdle();
    if (before != VK_SUCCESS) {
        std::printf("[GPU HANG] queue already returned %s BEFORE immediate texture upload 0x%llx%s", ResultName(before),
                    static_cast<unsigned long long>(key), "\n");
    }
    QueueSubmit(1, &submit, VK_NULL_HANDLE);
    CheckImmediateUpload(before == VK_SUCCESS ? QueueWaitIdle() : VK_SUCCESS, "nova", key, data.width, data.height, data.depth,
                         layers, levels, static_cast<u32>(data.format), data.bytes, regions);
    }
    (void)cube;
    return RegisterTexture(key, data, texture);
}

// Descriptor set do pipeline base + entrada no mapa. Com g.mutex. A copia dos pixels ja foi gravada.
bool RegisterTexture(u64 key, const TextureData& data, State::Texture& texture) {
    const bool volume = data.depth > 1;
    const bool cube = data.cube && !volume;
    // (o descriptor set e do pipeline base, que so amostra 2D: as 3D e os cubos ficam sem ele)
    const bool flat = !volume && !cube;
    if (flat) {
        VkDescriptorSetAllocateInfo sets{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        sets.descriptorPool = g.descriptor_pool;
        sets.descriptorSetCount = 1;
        sets.pSetLayouts = &g.set_layout;
        if (vk.vkAllocateDescriptorSets(g.device, &sets, &texture.set) != VK_SUCCESS) {
            // a copia ja pode estar na fila do frame: a imagem so e destruida no fim (fica orfa, rara)
            texture.set = VK_NULL_HANDLE;
            return false;
        }
        VkDescriptorImageInfo image_info{g.sampler, texture.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = texture.set;
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo = &image_info;
        vk.vkUpdateDescriptorSets(g.device, 1, &write, 0, nullptr);
    }
    texture.last_used = g.frame_serial + 1; // Fase 59: recem-chegada nao e descartada
    g.textures[key] = texture;
    g.texture_bytes += data.bytes;
    return true;
}

// VkImage + memoria + VkImageView + copia dos pixels (staging -> imagem) + descriptor set.
// Chamado com g.mutex. Fase 39: a copia vai para o command buffer do frame (StageFrameUpload); so
// a textura que nao cabe no staging do frame usa a copia antiga, sincrona (vkQueueWaitIdle).
bool CreateTexture(u64 key, const TextureData& data) {
    const HitchClock hitch(HitchClock::kTexture);
    if (g.textures.size() >= kMaxTextures) {
        return false;
    }
    State::Texture texture;
    return CreateTextureObjects(data, texture) && FinishTexture(key, data, texture);
}

void DestroyPipelines() {
    for (auto& [key, pipeline] : g.pipelines) {
        vk.vkDestroyPipeline(g.device, pipeline, nullptr);
    }
    g.pipelines.clear();
    g.queue_draws.clear(); // os draws na fila apontam para pipelines que deixaram de existir
}

// ---- Fase 70: cache de pipelines do Vulkan em disco ----
// O driver da AMD ja guarda os pipelines compilados, mas pelo caminho do .exe: outra pasta, outro nome ou
// o cache do driver limpo e a tela de carregamento recompila os ~14 mil pipelines do aquecimento (49 s no
// lugar de 6 s na RX 6600, medido na Fase 69). Este cache e do port (assets\shaders_spv\vk_pipeline_cache.bin; a 1.8.3 tinha um sempre ligado, sem cabecalho proprio, que este substitui):
// lido na abertura, passado a todo vkCreateGraphicsPipelines (inclusive bibliotecas GPL) e salvo quando o
// aquecimento termina, a cada 5 min com pipelines novos e na saida, sempre por arquivo temporario + troca
// (uma sessao que caiu no meio nao estraga o arquivo). Cabecalho proprio (marca, versao, fabricante,
// dispositivo, versao do driver, tamanho e FNV-1a dos dados) alem do cabecalho do Vulkan (fabricante,
// dispositivo, UUID do cache): qualquer diferenca descarta o arquivo. LD_PIPELINE_CACHE=0 desliga.
VkPipelineCache g_vk_cache = VK_NULL_HANDLE;
// Fase 70b: a fila do Vulkan (submit, espera, present) tem um mutex proprio, tomado sempre depois do g.mutex
// quando os dois sao necessarios. Assim o present do frame roda sem o g.mutex.
std::mutex g_queue_mutex;
std::mutex g_vk_cache_save_mutex;
std::atomic<u64> g_vk_cache_new{0};     // pipelines criados desde o ultimo salvamento
std::atomic<bool> g_vk_cache_saving{false};
u64 g_vk_cache_loaded_bytes = 0;
std::chrono::steady_clock::time_point g_vk_cache_saved_at{};
bool g_vk_cache_saved_after_prewarm = false;

struct PipelineCacheFileHeader {
    u32 magic = 0x4350444C; // "LDPC"
    u32 version = 2; // 1: checksum FNV-1a byte a byte (ainda aceito); 2: simd::HashBuffer
    u32 vendor = 0, device = 0, driver = 0, reserved = 0;
    u64 bytes = 0, checksum = 0;
};

u64 Fnv1a64(const u8* data, size_t size) {
    u64 hash = 1469598103934665603ull;
    for (size_t i = 0; i < size; ++i) {
        hash = (hash ^ data[i]) * 1099511628211ull;
    }
    return hash;
}

std::string g_vk_cache_path; // SetPipelineCacheFile; vazio = assets\shaders_spv\vk_pipeline_cache.bin

std::filesystem::path PipelineCachePath() {
    return g_vk_cache_path.empty() ? std::filesystem::path(GameSpirvDirectory()) / "vk_pipeline_cache.bin" : std::filesystem::path(g_vk_cache_path);
}

// Depois do CreateDevice. Le e confere o arquivo; sem arquivo valido, o cache comeca vazio.
void CreatePipelineCache() {
    g_vk_cache_loaded_bytes = 0;
    // Medido na RX 6600 (driver 26.6.1): com um VkPipelineCache do app, o driver da AMD deixa de usar o
    // cache proprio dele. Aquecimento quente 5,8 s -> 27 s (com o arquivo cheio, 171 MB) e o frio nao melhora
    // (49 s -> 48,6 s: as entradas nao valem para outro .exe, o arquivo so dobrou). Por isso desligado na AMD
    // por padrao; ligado nos outros fabricantes. LD_PIPELINE_CACHE=1 / 0 forca.
    const char* env = std::getenv("LD_PIPELINE_CACHE");
    const bool amd = g.properties.vendorID == 0x1002;
    const bool wanted = env && env[0] ? env[0] != '0' : !amd;
    if (!wanted || GameSpirvDirectory().empty()) {
        std::printf("[PIPELINE-CACHE] off%s\n", GameSpirvDirectory().empty() ? " (no data folder)"
                                                     : env && env[0]              ? " (LD_PIPELINE_CACHE=0)"
                                                                                  : " (AMD: the driver's own cache is faster; LD_PIPELINE_CACHE=1 turns it on)");
        return;
    }
    std::vector<u8> data;
    double check_ms = 0;
    const char* why = "no file";
    if (std::FILE* f = _wfopen(PipelineCachePath().c_str(), L"rb")) {
        PipelineCacheFileHeader header;
        const PipelineCacheFileHeader expected{0x4350444C, 2, g.properties.vendorID, g.properties.deviceID, g.properties.driverVersion};
        if (std::fread(&header, sizeof(header), 1, f) != 1 || header.magic != expected.magic ||
            (header.version != 1 && header.version != expected.version)) {
            why = "unknown format, discarded";
        } else if (header.vendor != expected.vendor || header.device != expected.device || header.driver != expected.driver) {
            why = "from another GPU or driver, discarded";
        } else if (header.bytes < 32 || header.bytes > (2ull << 30)) {
            why = "invalid size, discarded";
        } else {
            data.resize(header.bytes);
            // o arquivo passa de 300 MB: o checksum antigo, byte a byte, custava centenas de ms em cada abertura
            const bool complete = std::fread(data.data(), 1, data.size(), f) == data.size();
            const auto check_start = std::chrono::steady_clock::now();
            const u64 checksum = header.version == 1 ? Fnv1a64(data.data(), data.size()) : simd::HashBuffer(data.data(), data.size());
            check_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - check_start).count();
            if (!complete || checksum != header.checksum) {
                why = "corrupted (checksum mismatch), discarded";
                data.clear();
            } else {
                // cabecalho do Vulkan: tamanho, versao 1, fabricante, dispositivo, UUID
                u32 vk_header[4];
                std::memcpy(vk_header, data.data(), sizeof(vk_header));
                if (vk_header[0] < 32 || vk_header[1] != VK_PIPELINE_CACHE_HEADER_VERSION_ONE || vk_header[2] != g.properties.vendorID ||
                    vk_header[3] != g.properties.deviceID ||
                    std::memcmp(data.data() + 16, g.properties.pipelineCacheUUID, VK_UUID_SIZE) != 0) {
                    why = "driver cache UUID changed, discarded";
                    data.clear();
                } else {
                    why = nullptr;
                }
            }
        }
        std::fclose(f);
        if (why) {
            data.clear();
        }
    }
    VkPipelineCacheCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    info.initialDataSize = data.size();
    info.pInitialData = data.empty() ? nullptr : data.data();
    VkResult result = vk.vkCreatePipelineCache(g.device, &info, nullptr, &g_vk_cache);
    if (result != VK_SUCCESS && !data.empty()) { // o driver recusou os dados: comeca vazio
        why = "rejected by the driver, discarded";
        data.clear();
        info.initialDataSize = 0;
        info.pInitialData = nullptr;
        result = vk.vkCreatePipelineCache(g.device, &info, nullptr, &g_vk_cache);
    }
    if (result != VK_SUCCESS) {
        g_vk_cache = VK_NULL_HANDLE;
        std::printf("[PIPELINE-CACHE] vkCreatePipelineCache failed (%s): continuing without cache\n", ResultName(result));
        return;
    }
    g_vk_cache_loaded_bytes = data.size();
    g_vk_cache_saved_at = std::chrono::steady_clock::now();
    if (why) {
        std::printf("[PIPELINE-CACHE] starting empty: %s\n", why);
    } else {
        std::printf("[PIPELINE-CACHE] %.1f MB read from %s (checksum %.1f ms)\n", data.size() / 1048576.0, PipelineCachePath().string().c_str(),
                    check_ms);
    }
}

// Grava o cache (qualquer thread). Arquivo temporario + MoveFileEx: o anterior so e trocado com o novo inteiro.
bool SavePipelineCacheFile(const char* reason) {
    if (!g_vk_cache || !g.device) {
        return false;
    }
    std::lock_guard lock(g_vk_cache_save_mutex);
    const auto start = std::chrono::steady_clock::now();
    const u64 created = g_vk_cache_new.exchange(0);
    size_t size = 0;
    if (vk.vkGetPipelineCacheData(g.device, g_vk_cache, &size, nullptr) != VK_SUCCESS || size < 32) {
        return false;
    }
    std::vector<u8> data(size);
    if (vk.vkGetPipelineCacheData(g.device, g_vk_cache, &size, data.data()) != VK_SUCCESS) {
        return false;
    }
    data.resize(size);
    PipelineCacheFileHeader header{0x4350444C, 2, g.properties.vendorID, g.properties.deviceID, g.properties.driverVersion};
    header.bytes = data.size();
    header.checksum = simd::HashBuffer(data.data(), data.size());
    const std::filesystem::path path = PipelineCachePath();
    std::filesystem::path temp = path;
    temp += L".novo";
    bool ok = false;
    if (std::FILE* f = _wfopen(temp.c_str(), L"wb")) {
        ok = std::fwrite(&header, sizeof(header), 1, f) == 1 && std::fwrite(data.data(), 1, data.size(), f) == data.size() && std::fflush(f) == 0 &&
             _commit(_fileno(f)) == 0;
        ok = std::fclose(f) == 0 && ok;
    }
    ok = ok && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!ok) {
        DeleteFileW(temp.c_str());
        g_vk_cache_new += created;
    }
    g_vk_cache_saved_at = std::chrono::steady_clock::now();
    std::printf("[PIPELINE-CACHE] %s (%s): %.1f MB, %llu new pipelines since the last save, %.0f ms\n", ok ? "saved" : "NOT saved", reason,
                data.size() / 1048576.0, static_cast<unsigned long long>(created),
                std::chrono::duration<double, std::milli>(g_vk_cache_saved_at - start).count());
    return ok;
}

// Thread de render, no fim do DrawFrame: salva em segundo plano quando o aquecimento termina e a cada 5 min.
void MaybeSavePipelineCache(bool prewarm_finished) {
    if (!g_vk_cache || g_vk_cache_saving.load() || !g_vk_cache_new.load()) {
        return;
    }
    const char* reason = nullptr;
    if (prewarm_finished && !g_vk_cache_saved_after_prewarm) {
        g_vk_cache_saved_after_prewarm = true;
        reason = "prewarm finished";
    } else if (std::chrono::steady_clock::now() - g_vk_cache_saved_at > std::chrono::minutes(5)) {
        reason = "5 min";
        g_vk_cache_saved_at = std::chrono::steady_clock::now();
    }
    if (reason) {
        g_vk_cache_saving = true;
        std::thread([reason] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            SavePipelineCacheFile(reason);
            g_vk_cache_saving = false;
        }).detach();
    }
}

VkResult QueueWaitIdle() {
    std::lock_guard lock(g_queue_mutex);
    return vk.vkQueueWaitIdle(g.queue);
}

VkResult QueueSubmit(u32 count, const VkSubmitInfo* submits, VkFence fence) {
    std::lock_guard lock(g_queue_mutex);
    return vk.vkQueueSubmit(g.queue, count, submits, fence);
}

// Todo pipeline grafico do port passa por aqui (com o cache, se houver).
VkResult CreateGraphicsPipeline(const VkGraphicsPipelineCreateInfo* info, VkPipeline* pipeline) {
    const VkResult result = vk.vkCreateGraphicsPipelines(g.device, g_vk_cache, 1, info, nullptr, pipeline);
    if (result == VK_SUCCESS) {
        ++g_vk_cache_new;
    }
    return result;
}

// Pipeline base: sem cull, blend alfa padrao (ou desligado), viewport e scissor dinamicos, e a
// entrada de vertice montada com o stride e os offsets que o fetch shader do draw descreve.
VkPipeline GetPipeline(const DrawCall& draw) {
    const bool strip = draw.primitive == DrawCall::kTriangleStrip;
    const auto key = std::make_tuple(draw.stride, static_cast<u32>(draw.position_format), draw.position_offset, draw.has_color,
                                     draw.color_offset, strip, draw.blend, static_cast<u32>(draw.uv_format), draw.uv_offset);
    if (const auto found = g.pipelines.find(key); found != g.pipelines.end()) {
        return found->second;
    }
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = g.vertex_shader;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = g.fragment_shader;
    stages[1].pName = "main";

    // binding 0 = vertices do jogo; binding 1 = cor branca fixa (por instancia) quando nao ha cor
    VkVertexInputBindingDescription bindings[2]{};
    bindings[0] = {0, draw.stride, VK_VERTEX_INPUT_RATE_VERTEX};
    bindings[1] = {1, 4, VK_VERTEX_INPUT_RATE_INSTANCE};
    static const VkFormat kPositionFormats[] = {VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT,
                                                VK_FORMAT_R16G16B16A16_SFLOAT};
    VkVertexInputAttributeDescription attributes[3]{};
    attributes[0] = {0, 0, kPositionFormats[draw.position_format], draw.position_offset};
    attributes[1] = draw.has_color ? VkVertexInputAttributeDescription{1, 0, VK_FORMAT_R8G8B8A8_UNORM, draw.color_offset}
                                   : VkVertexInputAttributeDescription{1, 1, VK_FORMAT_R8G8B8A8_UNORM, 0};
    // UV: do vertice, ou (sem UV) dois bytes do branco fixo -> (1, 1), que cai na textura branca
    attributes[2] = draw.uv_format == DrawCall::kUvFloat2  ? VkVertexInputAttributeDescription{2, 0, VK_FORMAT_R32G32_SFLOAT, draw.uv_offset}
                    : draw.uv_format == DrawCall::kUvHalf2 ? VkVertexInputAttributeDescription{2, 0, VK_FORMAT_R16G16_SFLOAT, draw.uv_offset}
                                                           : VkVertexInputAttributeDescription{2, 1, VK_FORMAT_R8G8_UNORM, 0};
    VkPipelineVertexInputStateCreateInfo vertex_input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertex_input.vertexBindingDescriptionCount = (draw.has_color && draw.uv_format != DrawCall::kUvNone) ? 1 : 2;
    vertex_input.pVertexBindingDescriptions = bindings;
    vertex_input.vertexAttributeDescriptionCount = 3;
    vertex_input.pVertexAttributeDescriptions = attributes;

    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState attachment{};
    attachment.blendEnable = draw.blend ? VK_TRUE : VK_FALSE;
    attachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    attachment.colorBlendOp = VK_BLEND_OP_ADD;
    attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    attachment.alphaBlendOp = VK_BLEND_OP_ADD;
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamic_states;

    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vertex_input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = g.pipeline_layout;
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &g.window_format;
    info.pNext = &rendering;
    VkPipeline pipeline = VK_NULL_HANDLE;
    const VkResult result = CreateGraphicsPipeline(&info, &pipeline);
    if (result != VK_SUCCESS) {
        Fail("vkCreateGraphicsPipelines", result);
        return VK_NULL_HANDLE;
    }
    ++g.pipelines_created;
    g.pipelines[key] = pipeline;
    return pipeline;
}

VkFormat TargetVkFormat(GameDraw::TargetFormat format) {
    static const VkFormat kFormats[GameDraw::kTargetFormatCount] = {
        VK_FORMAT_R8_UNORM,           VK_FORMAT_R8G8_UNORM,          VK_FORMAT_R8G8B8A8_UNORM,       VK_FORMAT_R8G8B8A8_SRGB,
        VK_FORMAT_R16_UNORM,          VK_FORMAT_R16G16_UNORM,        VK_FORMAT_R16G16B16A16_UNORM,   VK_FORMAT_R16_SFLOAT,
        VK_FORMAT_R16G16_SFLOAT,      VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32_SFLOAT,           VK_FORMAT_R32G32B32A32_SFLOAT,
        VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_A2B10G10R10_UNORM_PACK32,
        VK_FORMAT_D32_SFLOAT_S8_UINT}; // Fase 34: profundidade com estencil de 8 bits
    return format < GameDraw::kTargetFormatCount ? kFormats[format] : VK_FORMAT_UNDEFINED;
}

u32 FindMemoryType(const VkMemoryRequirements& requirements) {
    VkPhysicalDeviceMemoryProperties memory;
    vk.vkGetPhysicalDeviceMemoryProperties(g.physical, &memory);
    for (u32 pass = 0; pass < 2; ++pass) { // primeiro memoria da placa; senao, qualquer uma
        for (u32 i = 0; i < memory.memoryTypeCount; ++i) {
            const bool local = memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            if ((requirements.memoryTypeBits & (1u << i)) && (local || pass == 1)) {
                return i;
            }
        }
    }
    return ~0u;
}

// Barreira de layout simples (estagios "todos os comandos" dos dois lados: correta, sem ajuste fino).
void Transition(VkCommandBuffer command, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, u32 layers = 1) {
    if (from == to) {
        return;
    }
    auto access = [](VkImageLayout layout) -> VkAccessFlags {
        switch (layout) {
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: return VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
            return VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: return VK_ACCESS_SHADER_READ_BIT;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL: return VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:
            return VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return VK_ACCESS_TRANSFER_WRITE_BIT;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return VK_ACCESS_TRANSFER_READ_BIT;
        case VK_IMAGE_LAYOUT_GENERAL: return VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        default: return 0;
        }
    };
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {aspect, 0, 1, 0, layers};
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcAccessMask = access(from);
    barrier.dstAccessMask = access(to);
    vk.vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
                            &barrier);
}

void TransitionTarget(State::RenderTarget* target, VkImageLayout to) {
    Transition(g.command, target->image, target->depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
               target->layout, to);
    target->layout = to;
}

// Fase 61: memoria de um alvo de render (ou da copia dele) dentro dos blocos do pool das texturas. A alocacao
// propria de cada alvo (8 a 16 MiB, zerada pelo driver) levava ~1 ms cada e ate 16 ms para dois alvos grandes
// no mesmo frame. Os alvos so sao liberados no fim do jogo (os blocos inteiros saem juntos). *memory fica
// nulo quando veio do pool; maior que meio bloco, alocacao propria como antes.
bool BindTargetMemory(VkImage image, VkDeviceMemory* memory) {
    VkMemoryRequirements requirements;
    vk.vkGetImageMemoryRequirements(g.device, image, &requirements);
    const u32 type = FindMemoryType(requirements);
    if (type == ~0u) {
        return false;
    }
    u32 chunk = ~0u;
    u64 offset = 0;
    VkDeviceMemory pooled = VK_NULL_HANDLE;
    if (PoolAllocate(requirements, type, &chunk, &offset, &pooled)) {
        *memory = VK_NULL_HANDLE;
        if (vk.vkBindImageMemory(g.device, image, pooled, offset) == VK_SUCCESS) {
            return true;
        }
        PoolFree(chunk, offset, requirements.size);
    }
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = requirements.size;
    allocate.memoryTypeIndex = type;
    const auto t_tgt = std::chrono::steady_clock::now();
    const VkResult res_tgt = vk.vkAllocateMemory(g.device, &allocate, nullptr, memory);
    const double ms_tgt = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_tgt).count();
    if (ms_tgt >= 0.5) {
        std::printf("[DIAG-MEM] thread=%lu BindTargetMemory size=%.2f MiB type=%u took=%.2f ms (res=%d)\n",
                    GetCurrentThreadId(), static_cast<double>(requirements.size) / (1024.0 * 1024.0), type, ms_tgt, res_tgt);
    }
    if (res_tgt != VK_SUCCESS) {
        *memory = VK_NULL_HANDLE;
        return false;
    }
    return vk.vkBindImageMemory(g.device, image, *memory, 0) == VK_SUCCESS;
}

// Fase 61: os blocos do pool (texturas e alvos de render) sao reservados na abertura, e nao no meio do jogo. Uma
// imagem de teste so diz o tipo de memoria.
void PrewarmTargetPool() {
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    image.extent = {64, 64, 1};
    image.mipLevels = 1;
    image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage probe = VK_NULL_HANDLE;
    if (vk.vkCreateImage(g.device, &image, nullptr, &probe) != VK_SUCCESS) {
        return;
    }
    VkMemoryRequirements requirements;
    vk.vkGetImageMemoryRequirements(g.device, probe, &requirements);
    vk.vkDestroyImage(g.device, probe, nullptr);
    const u32 type = FindMemoryType(requirements);
    if (type == ~0u || std::getenv("LD_NO_TEXTURE_POOL")) {
        return;
    }
    // O driver da AMD trava por dentro durante uma alocacao grande: um bloco de 128 MiB alocado no meio do jogo (em
    // qualquer thread) segurava ate a criacao de uma textura de 4 KB na thread de render por 13-15 ms. Por isso o pool
    // ja nasce com 1/8 da memoria de video (1 GiB numa placa de 8 GiB; Vorton usa ~350 MiB, 33 min de jogo ~1,1 GiB).
    VkPhysicalDeviceMemoryProperties properties;
    vk.vkGetPhysicalDeviceMemoryProperties(g.physical, &properties);
    const u64 heap = properties.memoryHeaps[properties.memoryTypes[type].heapIndex].size;
    const u32 chunks = static_cast<u32>(std::clamp<u64>(heap / 8 / kTexturePoolChunk, 4, 8));
    const auto start = std::chrono::steady_clock::now();
    u32 made = 0;
    for (u32 i = 0; i < chunks; ++i) {
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = kTexturePoolChunk;
        allocate.memoryTypeIndex = type;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        if (vk.vkAllocateMemory(g.device, &allocate, nullptr, &memory) != VK_SUCCESS) {
            break;
        }
        const TimedLock lock(g_texture_pool.mutex);
        TexturePool::Chunk chunk;
        chunk.type = type;
        chunk.memory = memory;
        chunk.free[0] = kTexturePoolChunk;
        g_texture_pool.chunks.push_back(std::move(chunk));
        ++made;
    }
    std::printf("[VULKAN] texture and target pool: %u blocks of %llu MiB reserved at startup in %.0f ms\n", made,
                static_cast<unsigned long long>(kTexturePoolChunk >> 20),
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
}

// Alvo de render do jogo: VkImage + VkImageView, criado na primeira vez que o jogo desenha nele e
// guardado por (endereco, tamanho, formato). Cor: anexo + amostragem; os sRGB sao mutaveis para
// terem tambem uma view UNORM (os bytes como estao), usada ao copiar para a janela.
// 1.9.1: resolucao de renderizacao. O jogo (PS4) desenha sempre em 1920x1080; os alvos da tela (1920x1080 e a cadeia de
// meia / quarto / oitavo de resolucao) sao criados no tamanho escolhido e viewport / scissor sao escalados na gravacao.
// Nenhum pixel shader do jogo le a posicao do pixel (SPI_PS_INPUT_ENA sem POS_*): as coordenadas de tela vem
// interpoladas e normalizadas, entao os shaders nao precisam saber da escala.
float g_target_scale_x = 1.0f, g_target_scale_y = 1.0f;
// 1.9.1: tela que nao e 16:9 com SetFillScreen: os alvos tomam a proporcao da tela e a camera do jogo e corrigida na
// copia do buffer de camera (hle_gnm): Hor+ (mais campo dos lados) em ultrawide, Vert- (mais campo em cima e embaixo)
// em 16:10 / 4:3. Sem o cameras.tsv nao da para achar a camera: fica o 16:9 com barras.
float g_camera_scale_x = 1.0f, g_camera_scale_y = 1.0f;
bool g_fill_screen = false;
std::atomic<bool> g_game_menu_paused{false};

bool ScreenFamilyTarget(u32 width, u32 height) {
    // 1080 / 540 / 270 / 135 de altura (a cadeia de brilho segue ate 16, mas esses ficam como estao), paisagem.
    // 1024x540 = 960x540 com a largura arredondada (viewport de 960). Mapas de sombra / atlas sao quadrados.
    // Alturas alinhadas a 8 (1088 / 544 / 272 / 136): a profundidade do PS4 vem assim; fora da escala, o desenho na cor
    // escalada passava dos limites da profundidade e a GPU travava.
    return (height == 1080 || height == 1088 || height == 540 || height == 544 || height == 270 || height == 272 || height == 135 ||
            height == 136) &&
           width >= height * 3 / 2;
}

State::RenderTarget* GetTarget(const GameDraw::Target& wanted, bool depth) {
    const VkFormat format = TargetVkFormat(depth ? GameDraw::kTargetDepth32F : wanted.format);
    if (!wanted.address || !wanted.width || !wanted.height || wanted.width > 8192 || wanted.height > 8192 || format == VK_FORMAT_UNDEFINED) {
        return nullptr;
    }
    const bool scaled = !g.native_boot_raster.load(std::memory_order_relaxed) &&
                        (g_target_scale_x != 1.0f || g_target_scale_y != 1.0f) &&
                        ScreenFamilyTarget(wanted.width, wanted.height);
    const u64 key = wanted.address ^ (static_cast<u64>(wanted.width) << 44) ^ (static_cast<u64>(wanted.height) << 30) ^
                    (static_cast<u64>(format) << 52) ^ (depth ? 1ull << 63 : 0) ^ (scaled ? 1ull << 62 : 0);
    if (const auto found = g.targets.find(key); found != g.targets.end()) {
        if (State::RenderTarget*& latest = g.target_by_address[wanted.address]; latest != &found->second) {
            latest = &found->second;
        }
        return &found->second;
    }
    if (g.targets.size() >= kMaxTargets) {
        return nullptr;
    }
    const HitchClock hitch(HitchClock::kTarget); // Fase 59
    State::RenderTarget target;
    target.format = format;
    target.game_width = wanted.width;
    target.game_height = wanted.height;
    target.width = wanted.width;
    target.height = wanted.height;
    if (g_target_scale_x != 1.0f || g_target_scale_y != 1.0f) {
        if (scaled) {
            target.width = std::clamp<u32>(static_cast<u32>(wanted.width * g_target_scale_x + 0.5f), 1u, 16384u);
            target.height = std::clamp<u32>(static_cast<u32>(wanted.height * g_target_scale_y + 0.5f), 1u, 16384u);
        }
        static u32 logged = 0;
        if (logged++ < 60) {
            std::printf("[TARGET-SCALE] 0x%llx %s %ux%u format %d -> %ux%u%s\n", static_cast<unsigned long long>(wanted.address),
                        depth ? "depth" : "color", wanted.width, wanted.height, static_cast<int>(format), target.width, target.height,
                        scaled ? "" : " (not scaled)");
        }
    }
    target.depth = depth;
    target.address = wanted.address;
    const bool srgb = format == VK_FORMAT_R8G8B8A8_SRGB;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.flags = srgb ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = format;
    image.extent = {target.width, target.height, 1};
    image.mipLevels = 1;
    image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                  VK_IMAGE_USAGE_SAMPLED_BIT;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vk.vkCreateImage(g.device, &image, nullptr, &target.image) != VK_SUCCESS) {
        return nullptr;
    }
    if (!BindTargetMemory(target.image, &target.memory)) {
        vk.vkDestroyImage(g.device, target.image, nullptr);
        return nullptr;
    }
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = target.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = {static_cast<VkImageAspectFlags>(depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
                                                                   : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1};
    bool ok = vk.vkCreateImageView(g.device, &view, nullptr, &target.view) == VK_SUCCESS;
    if (ok && depth) {
        view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        ok = vk.vkCreateImageView(g.device, &view, nullptr, &target.sample_view) == VK_SUCCESS;
    }
    if (ok && srgb) {
        view.format = VK_FORMAT_R8G8B8A8_UNORM;
        ok = vk.vkCreateImageView(g.device, &view, nullptr, &target.raw_view) == VK_SUCCESS;
    }
    if (ok && !depth) { // descriptor set do pipeline base, para o quad de apresentacao
        VkDescriptorSetAllocateInfo sets{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        sets.descriptorPool = g.descriptor_pool;
        sets.descriptorSetCount = 1;
        sets.pSetLayouts = &g.set_layout;
        ok = vk.vkAllocateDescriptorSets(g.device, &sets, &target.present_set) == VK_SUCCESS;
        if (ok) {
            VkDescriptorImageInfo image_info{g.sampler, target.raw_view ? target.raw_view : target.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            write.dstSet = target.present_set;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            write.pImageInfo = &image_info;
            vk.vkUpdateDescriptorSets(g.device, 1, &write, 0, nullptr);
        }
    }
    if (!ok) {
        if (target.raw_view) vk.vkDestroyImageView(g.device, target.raw_view, nullptr);
        if (target.view) vk.vkDestroyImageView(g.device, target.view, nullptr);
        vk.vkDestroyImage(g.device, target.image, nullptr);
        if (target.memory) vk.vkFreeMemory(g.device, target.memory, nullptr); // (nulo: veio do pool, fica para outro alvo)
        return nullptr;
    }
    State::RenderTarget* stored = &(g.targets[key] = target);
    g.target_by_address[wanted.address] = stored;
    return stored;
}

// View de array 2D (1 camada) de um alvo de cor, criada na primeira vez que um shader a pede.
VkImageView TargetArrayView(State::RenderTarget* target) {
    if (!target->array_view && !target->depth) {
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = target->image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        view.format = target->format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vk.vkCreateImageView(g.device, &view, nullptr, &target->array_view) != VK_SUCCESS) {
            target->array_view = VK_NULL_HANDLE;
        }
    }
    return target->array_view;
}

// Imagem de copia de um alvo (mesmo formato e tamanho), para os draws que amostram o proprio alvo.
bool EnsureTargetCopy(State::RenderTarget* target) {
    if (target->copy_view) {
        return true;
    }
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = target->format;
    image.extent = {target->width, target->height, 1};
    image.mipLevels = 1;
    image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vk.vkCreateImage(g.device, &image, nullptr, &target->copy_image) != VK_SUCCESS) {
        target->copy_image = VK_NULL_HANDLE;
        return false;
    }
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = target->format;
    view.subresourceRange = {static_cast<VkImageAspectFlags>(target->depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1};
    bool ok = BindTargetMemory(target->copy_image, &target->copy_memory);
    if (ok) {
        view.image = target->copy_image;
        ok = vk.vkCreateImageView(g.device, &view, nullptr, &target->copy_view) == VK_SUCCESS;
    }
    if (!ok) {
        if (target->copy_memory) vk.vkFreeMemory(g.device, target->copy_memory, nullptr);
        vk.vkDestroyImage(g.device, target->copy_image, nullptr);
        target->copy_image = VK_NULL_HANDLE;
        target->copy_memory = VK_NULL_HANDLE;
        target->copy_view = VK_NULL_HANDLE;
        return false;
    }
    target->copy_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return true;
}

// Texturas brancas 1x1 para os tipos de view que o backend ainda nao envia (cubo, array 2D, 3D):
// o shader declara o tipo, e o descritor tem de ter exatamente esse tipo.
bool CreateFallbackViews() {
    for (u32 i = 0; i < 2; ++i) {
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.flags = i == 0 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
        image.imageType = i == 0 ? VK_IMAGE_TYPE_2D : VK_IMAGE_TYPE_3D;
        image.format = VK_FORMAT_R8G8B8A8_UNORM;
        image.extent = {1, 1, 1};
        image.mipLevels = 1;
        image.arrayLayers = i == 0 ? 6 : 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vk.vkCreateImage(g.device, &image, nullptr, &g.fallback_images[i]) != VK_SUCCESS) {
            return Fail("vkCreateImage (fallback white texture)");
        }
        VkMemoryRequirements requirements;
        vk.vkGetImageMemoryRequirements(g.device, g.fallback_images[i], &requirements);
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = FindMemoryType(requirements);
        if (allocate.memoryTypeIndex == ~0u || vk.vkAllocateMemory(g.device, &allocate, nullptr, &g.fallback_memory[i]) != VK_SUCCESS) {
            return Fail("vkAllocateMemory (fallback white texture)");
        }
        vk.vkBindImageMemory(g.device, g.fallback_images[i], g.fallback_memory[i], 0);
    }
    vk.vkResetCommandBuffer(g.upload_command, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk.vkBeginCommandBuffer(g.upload_command, &begin);
    const VkClearColorValue white{{1.0f, 1.0f, 1.0f, 1.0f}};
    for (u32 i = 0; i < 2; ++i) {
        const u32 layers = i == 0 ? 6 : 1;
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
        Transition(g.upload_command, g.fallback_images[i], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, layers);
        vk.vkCmdClearColorImage(g.upload_command, g.fallback_images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &white, 1, &range);
        Transition(g.upload_command, g.fallback_images[i], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, layers);
    }
    vk.vkEndCommandBuffer(g.upload_command);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &g.upload_command;
    QueueSubmit(1, &submit, VK_NULL_HANDLE);
    QueueWaitIdle();
    const struct {
        u32 image;
        VkImageViewType type;
        u32 layers;
    } kViews[4] = {{0, VK_IMAGE_VIEW_TYPE_2D, 1}, {0, VK_IMAGE_VIEW_TYPE_CUBE, 6}, {0, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 1}, {1, VK_IMAGE_VIEW_TYPE_3D, 1}};
    for (u32 i = 0; i < 4; ++i) {
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = g.fallback_images[kViews[i].image];
        view.viewType = kViews[i].type;
        view.format = VK_FORMAT_R8G8B8A8_UNORM;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, kViews[i].layers};
        if (vk.vkCreateImageView(g.device, &view, nullptr, &g.fallback_views[i]) != VK_SUCCESS) {
            return Fail("vkCreateImageView (fallback white texture)");
        }
    }
    return true;
}

VkBlendFactor BlendFactor(u32 factor) {
    switch (factor) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_ONE;
    case 2: return VK_BLEND_FACTOR_SRC_COLOR;
    case 3: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 5: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_DST_ALPHA;
    case 7: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_DST_COLOR;
    case 9: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA; // BOTH_SRC_ALPHA (alias legado)
    case 12: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; // BOTH_INV_SRC_ALPHA (alias legado)
    case 13: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 14: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 19: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 20: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: {
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1) < 12) {
            std::printf("[BLEND] unsupported blend factor: %u (15..18 = second source); using ONE\n", factor);
        }
        return VK_BLEND_FACTOR_ONE; // fatores de segunda fonte (15..18): nao tratados
    }
    }
}

VkBlendOp BlendOp(u32 func) {
    static const VkBlendOp kOps[] = {VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX, VK_BLEND_OP_REVERSE_SUBTRACT};
    return func < 5 ? kOps[func] : VK_BLEND_OP_ADD;
}

// Pipeline com os modulos do jogo. A chave leva tudo o que o Vulkan fixa no pipeline: par, layout
// de vertice, primitiva, formatos dos alvos e o estado lido do GNM - CB_BLENDn_CONTROL,
// CB_TARGET_MASK, DB_DEPTH_CONTROL, cull. Quando o jogo muda um deles, outro pipeline e criado
// (e fica em cache). Viewport, scissor e constantes de blend sao dinamicos.
// Fase 29: so monta e cria o pipeline; nao toca no estado compartilhado (pode rodar na thread de pipelines).
FixedState MakeFixedState(const GameDraw& draw, bool has_depth) {
    FixedState f;
    f.clamp = draw.depth_clamp ? VK_TRUE : VK_FALSE;
    f.cull = ((draw.cull & 1) ? VK_CULL_MODE_FRONT_BIT : 0) | ((draw.cull & 2) ? VK_CULL_MODE_BACK_BIT : 0);
    f.front = (draw.cull & 4) ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    const u32 depth_state = has_depth ? (draw.depth_control & 0x76) : 0; // z_enable, z_write, funcao
    f.depth_test = (depth_state >> 1) & 1;
    f.depth_write = ((depth_state >> 1) & 1) && ((depth_state >> 2) & 1);
    f.depth_compare = static_cast<VkCompareOp>((depth_state >> 4) & 7); // mesma numeracao do GNM
    if (has_depth && (draw.depth_control & 1)) {
        // Fase 34: teste de estencil. Operacoes do GNM: 0 mantem, 1 zera, 2 uns, 3 troca pelo valor de
        // teste, 4 troca pelo valor de operacao, 5 / 6 soma / subtrai com trava, 7 inverte, 8 / 9 com
        // volta; as bit a bit (10..15) nao existem no Vulkan e ficam como "mantem".
        auto op = [](u32 value) {
            static const VkStencilOp kOps[16] = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_ZERO, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                                                 VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_INCREMENT_AND_CLAMP, VK_STENCIL_OP_DECREMENT_AND_CLAMP,
                                                 VK_STENCIL_OP_INVERT, VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_DECREMENT_AND_WRAP,
                                                 VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                                                 VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP};
            return kOps[value & 15];
        };
        const u32 sc = draw.stencil_control;
        f.stencil_test = VK_TRUE;
        f.front_ops.failOp = op(sc);
        f.front_ops.passOp = op(sc >> 4);
        f.front_ops.depthFailOp = op(sc >> 8);
        f.front_ops.compareOp = static_cast<VkCompareOp>((draw.depth_control >> 8) & 7);
        if ((draw.depth_control >> 7) & 1) { // backface_enable: as faces de tras tem estado proprio
            f.back_ops.failOp = op(sc >> 12);
            f.back_ops.passOp = op(sc >> 16);
            f.back_ops.depthFailOp = op(sc >> 20);
            f.back_ops.compareOp = static_cast<VkCompareOp>((draw.depth_control >> 20) & 7);
        } else {
            f.back_ops = f.front_ops;
        }
    }
    return f;
}

// ---- Fase 41: bibliotecas de pipeline (VK_EXT_graphics_pipeline_library) ----
// Pre-rasterizacao (VS) e fragment shader (PS): uma de cada por par, compiladas quando o par carrega.
// Entrada de vertice e saida de cor (blend + formatos dos alvos): sem shader, baratas, em cache pela
// chave do estado. No draw, o pipeline e so a ligacao rapida das quatro (sem otimizacao no link).
std::mutex g_lib_mutex;
std::unordered_map<u64, VkPipeline> g_vertex_libs, g_output_libs; // protegidos por g_lib_mutex
VulkanRenderer::GplStats g_gpl_stats;                              // protegido por g_lib_mutex

u64 HashBytes(u64 hash, const void* data, size_t bytes) {
    const u8* p = static_cast<const u8*>(data);
    for (size_t i = 0; i < bytes; ++i) {
        hash = (hash ^ p[i]) * 0x100000001b3ull;
    }
    return hash;
}

const VkSpecializationInfo* ColdSpecialization() {
    // Fase 38 (so para medir): LD_COLD_PIPELINES=<n> poe uma constante de especializacao que o shader
    // nao usa. Nao muda nada no resultado, mas muda a chave do cache de shaders do driver: todo
    // pipeline sai compilado do zero, como num shader nunca visto.
    static const u32 cold_seed = std::getenv("LD_COLD_PIPELINES") ? static_cast<u32>(std::strtoul(std::getenv("LD_COLD_PIPELINES"), nullptr, 10)) : 0;
    static const VkSpecializationMapEntry cold_entry{0xFFFF, 0, 4};
    static const VkSpecializationInfo cold_spec{1, &cold_entry, 4, &cold_seed};
    return cold_seed ? &cold_spec : nullptr;
}

// Biblioteca de um estagio de shader do par (thread de pares / aquecimento; sem g.mutex).
VkPipeline CreateShaderLibrary(VkShaderModule module, bool vertex, VkPipelineLayout layout) {
    VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stage.stage = vertex ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
    stage.module = module;
    stage.pName = "main";
    stage.pSpecializationInfo = ColdSpecialization();
    VkGraphicsPipelineLibraryCreateInfoEXT part{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
    part.flags = vertex ? VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT : VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &part};
    info.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    info.stageCount = 1;
    info.pStages = &stage;
    info.layout = layout;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.lineWidth = 1.0f;
    VkPipelineDepthStencilStateCreateInfo depth_stencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    static const VkDynamicState kVertexDynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE,
                                                    VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT};
    static const VkDynamicState kFragmentDynamic[] = {VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
                                                      VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
                                                      VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                                                      VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    if (vertex) {
        info.pViewportState = &viewport;
        info.pRasterizationState = &raster;
        dynamic.dynamicStateCount = 5;
        dynamic.pDynamicStates = kVertexDynamic;
    } else {
        info.pDepthStencilState = &depth_stencil;
        info.pMultisampleState = &multisample;
        dynamic.dynamicStateCount = 8;
        dynamic.pDynamicStates = kFragmentDynamic;
    }
    info.pDynamicState = &dynamic;
    VkPipeline library = VK_NULL_HANDLE;
    if (CreateGraphicsPipeline(&info, &library) != VK_SUCCESS) {
        library = VK_NULL_HANDLE;
    }
    return library;
}

// Bibliotecas sem shader (entrada de vertice / saida de cor), em cache. Com g_lib_mutex.
VkPipeline VertexInputLibrary(const VkPipelineVertexInputStateCreateInfo& vertex_input, const VkPipelineInputAssemblyStateCreateInfo& assembly) {
    u64 key = 0xcbf29ce484222325ull;
    key = HashBytes(key, &assembly.topology, sizeof(assembly.topology));
    key = HashBytes(key, vertex_input.pVertexBindingDescriptions, vertex_input.vertexBindingDescriptionCount * sizeof(VkVertexInputBindingDescription));
    key = HashBytes(key, vertex_input.pVertexAttributeDescriptions, vertex_input.vertexAttributeDescriptionCount * sizeof(VkVertexInputAttributeDescription));
    key ^= vertex_input.vertexBindingDescriptionCount * 0x9E37u + vertex_input.vertexAttributeDescriptionCount;
    if (const auto found = g_vertex_libs.find(key); found != g_vertex_libs.end()) {
        return found->second;
    }
    VkGraphicsPipelineLibraryCreateInfoEXT part{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
    part.flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &part};
    info.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    info.pVertexInputState = &vertex_input;
    info.pInputAssemblyState = &assembly;
    VkPipeline library = VK_NULL_HANDLE;
    if (CreateGraphicsPipeline(&info, &library) != VK_SUCCESS) {
        library = VK_NULL_HANDLE;
    }
    g_vertex_libs[key] = library;
    g_gpl_stats.vertex_libs += library != VK_NULL_HANDLE;
    return library;
}

VkPipeline OutputLibrary(const VkPipelineColorBlendStateCreateInfo& blend, const VkPipelineMultisampleStateCreateInfo& multisample,
                         const VkPipelineRenderingCreateInfo& rendering) {
    u64 key = 0xcbf29ce484222325ull;
    key = HashBytes(key, blend.pAttachments, blend.attachmentCount * sizeof(VkPipelineColorBlendAttachmentState));
    key = HashBytes(key, rendering.pColorAttachmentFormats, rendering.colorAttachmentCount * sizeof(VkFormat));
    key = HashBytes(key, &rendering.depthAttachmentFormat, sizeof(VkFormat));
    key ^= blend.attachmentCount * 0x9E3779B9u;
    if (const auto found = g_output_libs.find(key); found != g_output_libs.end()) {
        return found->second;
    }
    VkGraphicsPipelineLibraryCreateInfoEXT part{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
    part.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
    VkPipelineRenderingCreateInfo rendering_copy = rendering;
    rendering_copy.pNext = &part;
    static const VkDynamicState kOutputDynamic[] = {VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 1;
    dynamic.pDynamicStates = kOutputDynamic;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering_copy};
    info.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    info.pColorBlendState = &blend;
    info.pMultisampleState = &multisample;
    info.pDynamicState = &dynamic;
    VkPipeline library = VK_NULL_HANDLE;
    if (CreateGraphicsPipeline(&info, &library) != VK_SUCCESS) {
        library = VK_NULL_HANDLE;
    }
    g_output_libs[key] = library;
    g_gpl_stats.output_libs += library != VK_NULL_HANDLE;
    return library;
}

thread_local VkPipelineCreateFlags g_pipeline_flags = 0; // Fase 53: medicao (DISABLE_OPTIMIZATION)

VkPipeline BuildGamePipeline(const GameDraw& draw, VkShaderModule vs, VkShaderModule ps, VkPipelineLayout layout,
                             const VkFormat* target_formats, VkFormat depth_format, bool has_depth,
                             VkPipeline vs_lib = VK_NULL_HANDLE, VkPipeline fs_lib = VK_NULL_HANDLE) {
    static const VkFormat kFormats[GameDraw::kFormatCount] = {
        VK_FORMAT_R32_SFLOAT,     VK_FORMAT_R32G32_SFLOAT,       VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT,
        VK_FORMAT_R16G16_SFLOAT,  VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM,   VK_FORMAT_R8G8B8A8_SNORM,
        VK_FORMAT_R16G16_UNORM,   VK_FORMAT_R16G16B16A16_UNORM,  VK_FORMAT_R16G16_SNORM,     VK_FORMAT_R16G16B16A16_SNORM,
        VK_FORMAT_R8G8B8A8_UINT,  VK_FORMAT_R8G8B8A8_SINT,       VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_SINT,
        VK_FORMAT_R32_UINT,       VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_R16G16_UINT,
        VK_FORMAT_R16G16_SINT,    VK_FORMAT_B8G8R8A8_UNORM};
    static const VkPrimitiveTopology kTopologies[] = {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
                                                      VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN,
                                                      VK_PRIMITIVE_TOPOLOGY_LINE_LIST,     VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
                                                      VK_PRIMITIVE_TOPOLOGY_POINT_LIST};
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = ps;
    stages[1].pName = "main";
    stages[0].pSpecializationInfo = stages[1].pSpecializationInfo = ColdSpecialization();
    VkVertexInputBindingDescription bindings[8]{};
    for (u32 i = 0; i < draw.binding_count; ++i) {
        bindings[i] = {i, draw.bindings[i].stride, draw.bindings[i].per_instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
    }
    VkVertexInputAttributeDescription attributes[16]{};
    for (u32 i = 0; i < draw.attribute_count; ++i) {
        attributes[i] = {draw.attributes[i].location, draw.attributes[i].binding, kFormats[draw.attributes[i].format],
                         draw.attributes[i].offset};
    }
    VkPipelineVertexInputStateCreateInfo vertex_input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertex_input.vertexBindingDescriptionCount = draw.binding_count;
    vertex_input.pVertexBindingDescriptions = bindings;
    vertex_input.vertexAttributeDescriptionCount = draw.attribute_count;
    vertex_input.pVertexAttributeDescriptions = attributes;
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = kTopologies[draw.primitive];
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    const FixedState fixed = MakeFixedState(draw, has_depth);
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.depthClampEnable = fixed.clamp;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = fixed.cull;
    raster.frontFace = fixed.front;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth_stencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth_stencil.depthTestEnable = fixed.depth_test;
    depth_stencil.depthWriteEnable = fixed.depth_write;
    depth_stencil.depthCompareOp = fixed.depth_compare;
    depth_stencil.stencilTestEnable = fixed.stencil_test;
    depth_stencil.front = fixed.front_ops;
    depth_stencil.back = fixed.back_ops;
    VkPipelineColorBlendAttachmentState attachments[8]{};
    VkFormat color_formats[8]{};
    for (u32 i = 0; i < draw.color_count; ++i) {
        const u32 control = draw.blend[g.independent_blend ? i : 0];
        VkPipelineColorBlendAttachmentState& a = attachments[i];
        a.blendEnable = (control >> 30) & 1;
        a.srcColorBlendFactor = BlendFactor(control & 0x1F);
        a.colorBlendOp = BlendOp((control >> 5) & 7);
        a.dstColorBlendFactor = BlendFactor((control >> 8) & 0x1F);
        const bool separate = (control >> 29) & 1;
        a.srcAlphaBlendFactor = separate ? BlendFactor((control >> 16) & 0x1F) : a.srcColorBlendFactor;
        a.alphaBlendOp = separate ? BlendOp((control >> 21) & 7) : a.colorBlendOp;
        a.dstAlphaBlendFactor = separate ? BlendFactor((control >> 24) & 0x1F) : a.dstColorBlendFactor;
        if (a.colorBlendOp == VK_BLEND_OP_MIN || a.colorBlendOp == VK_BLEND_OP_MAX) {
            a.srcColorBlendFactor = a.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
        }
        if (a.alphaBlendOp == VK_BLEND_OP_MIN || a.alphaBlendOp == VK_BLEND_OP_MAX) {
            a.srcAlphaBlendFactor = a.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        }
        a.colorWriteMask = (draw.color_mask >> ((g.independent_blend ? i : 0) * 4)) & 0xF; // R, G, B, A: mesmos bits do Vulkan
        color_formats[i] = target_formats[i];
    }
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = draw.color_count;
    blend.pAttachments = attachments;
    const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                                             VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                                             VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 6;
    dynamic.pDynamicStates = dynamic_states;
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.colorAttachmentCount = draw.color_count;
    rendering.pColorAttachmentFormats = color_formats;
    rendering.depthAttachmentFormat = has_depth ? depth_format : VK_FORMAT_UNDEFINED;
    rendering.stencilAttachmentFormat = has_depth ? depth_format : VK_FORMAT_UNDEFINED;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.pNext = &rendering;
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vertex_input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pDepthStencilState = &depth_stencil;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = layout;
    info.flags = g_pipeline_flags;
    VkPipeline pipeline = VK_NULL_HANDLE;
    const HitchClock hitch(HitchClock::kPipeline);
    const auto start = std::chrono::steady_clock::now();
    if (vs_lib && fs_lib) {
        // Fase 41: ligacao rapida das bibliotecas (o driver ja compilou os shaders quando o par carregou)
        const TimedLock lock(g_lib_mutex);
        const VkPipeline libraries[4] = {VertexInputLibrary(vertex_input, assembly), vs_lib, fs_lib, OutputLibrary(blend, multisample, rendering)};
        if (libraries[0] && libraries[3]) {
            VkPipelineLibraryCreateInfoKHR link{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
            link.libraryCount = 4;
            link.pLibraries = libraries;
            VkGraphicsPipelineCreateInfo linked{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &link};
            linked.layout = layout;
            if (CreateGraphicsPipeline(&linked, &pipeline) != VK_SUCCESS) {
                pipeline = VK_NULL_HANDLE;
            }
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (pipeline) {
            ++g_gpl_stats.links;
            g_gpl_stats.link_ms += ms;
            g_gpl_stats.link_worst_ms = std::max(g_gpl_stats.link_worst_ms, ms);
            if (ms >= 1.0 || g_gpl_stats.links <= 12) {
                std::printf("[DIAG-PIPE] thread=%lu GPL link: %.3f ms (hash=%016llx, ok=1)\n",
                            GetCurrentThreadId(), ms, static_cast<unsigned long long>(draw.pair));
            }
            return pipeline;
        }
        ++g_gpl_stats.link_failures; // cai no pipeline monolitico abaixo
    }
    const VkResult result = CreateGraphicsPipeline(&info, &pipeline);
    if (result != VK_SUCCESS) {
        Fail("vkCreateGraphicsPipelines (game shaders)", result);
        pipeline = VK_NULL_HANDLE;
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::printf("[DIAG-PIPE] thread=%lu Monolithic compile: %.3f ms (hash=%016llx, fast=%d, ok=%d)\n",
                GetCurrentThreadId(), ms, static_cast<unsigned long long>(draw.pair), g_pipeline_flags != 0, pipeline != VK_NULL_HANDLE);
    const TimedLock lock(g_lib_mutex);
    ++g_gpl_stats.monolithic;
    g_gpl_stats.monolithic_ms += ms;
    g_gpl_stats.monolithic_worst_ms = std::max(g_gpl_stats.monolithic_worst_ms, ms);
    return pipeline;
}

// ---- Fase 29: pipelines criados fora da thread de render ----
struct PipelineJob {
    u64 hash = 0;
    GameDraw draw; // so o estado e lido (os ponteiros de dados do draw nao sao usados)
    VkShaderModule vs = VK_NULL_HANDLE, ps = VK_NULL_HANDLE;
    VkPipeline vs_lib = VK_NULL_HANDLE, fs_lib = VK_NULL_HANDLE; // Fase 41
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkFormat formats[8]{};
    VkFormat depth_format = VK_FORMAT_UNDEFINED;
    bool has_depth = false;
    std::vector<u32> key; // estado completo (o mesmo vetor da chave): gravado no arquivo de aquecimento
    bool prewarm = false; // veio do arquivo: nao regrava, e conta no progresso
    bool fast = false;    // Fase 56: pedido por um frame: sai sem otimizacao (~1,5x mais rapido) ...
    bool upgrade = false; // ... e depois este job, em segundo plano, troca pela versao otimizada
    u32 level = 0;         // Fase 72: area em que o pipeline foi usado pela primeira vez (0 = desconhecida)
    bool priority = false; // Fase 72: aquecimento da area atual / da ultima sessao: prioridade normal e na frente
    bool predicted = false; // Fase 77: receita prevista (Preparar): so vai para o cache do driver e e destruido
};
std::atomic<bool> g_prewarm_predicted{false}; // Fase 77: --prewarm-only tambem le pipeline_states_previstas.txt
std::atomic<u32> g_predicted_built{0}, g_predicted_failed{0};
// Fase 77: as ~180 mil previstas ficam como chaves compactas e entram na fila de pipelines aos poucos (um job carrega o
// GameDraw inteiro, ~3 KB: todos de uma vez eram centenas de MB a mais no Preparar)
std::mutex g_predicted_mutex;
std::deque<std::vector<u32>> g_predicted_backlog;
std::atomic<u32> g_predicted_in_queue{0};
// Fase 56: pipelines trocados pela versao otimizada. So sao destruidos quando nenhum frame em voo pode
// mais usar (3 frames depois). Protegido por g.mutex.
struct RetiredPipeline {
    VkPipeline pipeline;
    u32 serial;
};
std::vector<RetiredPipeline> g_retired_pipelines;
bool g_fast_first = true; // --no-fast-pipelines
u64 g_fast_built = 0, g_upgraded = 0;
std::string g_pipeline_state_path;
std::mutex g_pipeline_file_mutex;
std::unordered_set<u64> g_pipeline_saved; // hashes ja presentes no arquivo (protegido por g_pipeline_file_mutex)
std::atomic<u32> g_prewarm_total{0}, g_prewarm_done{0};

// ---- Fase 72: aquecimento por area ----
// O radar avisa quando o jogo carrega uma area (\levels\...\<nome>\<nome>.txt). Por 2 min depois disso, cada
// pipeline usado pela primeira vez ganha essa area (pipeline_levels.txt: "<hash> <area>", e "ultima <area>" a cada
// troca; a base distribuida e pipeline_levels_base.txt). No aquecimento, os pipelines da ultima area da sessao
// anterior (e da tela de abertura) vao na frente, na prioridade normal; o resto abaixo do normal. Quando o jogo
// carrega uma area, o que dela ainda estiver na fila passa para a frente. LD_PREWARM_GATE=area faz a tela de
// carregamento do port esperar so pelos prioritarios (o resto termina com o jogo ja rodando; um pipeline que
// faltar no uso ainda espera ate 400 ms, sem sumir objeto). Padrao: espera tudo, como antes.
std::mutex g_level_mutex;
std::vector<std::string> g_level_names{""}; // id -> nome (0 = sem area)
std::unordered_map<std::string, u32> g_level_ids;
std::atomic<u32> g_current_level{0};
std::unordered_map<u64, u32> g_pipeline_level;      // hash da chave -> area (g_level_mutex)
std::vector<std::pair<u64, u32>> g_level_pending;   // a gravar (hash 0 = linha "ultima"); g_level_mutex
std::unordered_set<u64> g_level_noted;              // ja visto nesta sessao (so a thread de render)
std::atomic<u32> g_level_note_until{0};             // frame_serial ate onde o primeiro uso e anotado
std::unordered_set<u32> g_priority_levels;          // g_level_mutex
std::atomic<u32> g_prewarm_priority_total{0}, g_prewarm_priority_done{0};
std::atomic<bool> g_priority_from_session{false}; // ha areas de uma sessao anterior (a trava por area vale)
std::atomic<bool> g_level_writing{false};
std::chrono::steady_clock::time_point g_level_written_at{};
bool g_levels_loaded = false; // g_level_mutex

// Com g_level_mutex.
u32 LevelIdLocked(const std::string& name) {
    if (name.empty()) {
        return 0;
    }
    const auto [it, added] = g_level_ids.emplace(name, static_cast<u32>(g_level_names.size()));
    if (added) {
        g_level_names.push_back(name);
    }
    return it->second;
}

std::filesystem::path LevelsPath(const char* file) {
    return std::filesystem::path(GameSpirvDirectory()) / file;
}

// Uma vez, antes do primeiro aquecimento: base distribuida e depois o arquivo do jogador (vale a primeira area).
void LoadPipelineLevels() {
    std::lock_guard lock(g_level_mutex);
    if (g_levels_loaded || GameSpirvDirectory().empty()) {
        return;
    }
    g_levels_loaded = true;
    std::string last;                // ultima area da sessao anterior
    std::vector<std::string> entry;  // as 3 primeiras areas depois da abertura na sessao anterior (por onde o save entra)
    bool in_session = false;
    u32 entries = 0;
    for (const char* file : {"pipeline_levels_base.txt", "pipeline_levels.txt"}) {
        std::ifstream in(LevelsPath(file));
        std::string line;
        while (std::getline(in, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
                line.pop_back();
            }
            if (line == "sessao") { // uma sessao nova comecou: a entrada e a primeira area dela
                in_session = true;
                entry.clear();
                continue;
            }
            const size_t space = line.find(' ');
            if (line.empty() || line[0] == '#' || space == std::string::npos) {
                continue;
            }
            const std::string name = line.substr(space + 1);
            if (line.compare(0, space, "ultima") == 0) {
                last = name;
                if (in_session && entry.size() < 3 && name != "loading_screen_startup" &&
                    std::find(entry.begin(), entry.end(), name) == entry.end()) {
                    entry.push_back(name);
                }
                continue;
            }
            const u64 hash = std::strtoull(line.c_str(), nullptr, 16);
            if (hash && g_pipeline_level.emplace(hash, LevelIdLocked(name)).second) {
                ++entries;
            }
        }
    }
    g_priority_levels.insert(LevelIdLocked("loading_screen_startup"));
    std::string named = "startup screen";
    g_priority_from_session = !last.empty();
    entry.push_back(last);
    for (const std::string& name : entry) {
        if (!name.empty() && g_priority_levels.insert(LevelIdLocked(name)).second) {
            named += " + " + name;
        }
    }
    std::printf("[PIPELINES] areas: %u pipelines with a known area, %zu areas; prewarm priority: %s\n", entries, g_level_names.size() - 1,
                named.c_str());
}

// Thread de render (GetGamePipeline, com g.mutex), so na janela de 2 min depois de uma troca de area.
void NotePipelineLevel(u64 hash) {
    if (!g_level_noted.insert(hash).second) {
        return;
    }
    std::lock_guard lock(g_level_mutex);
    const u32 level = g_current_level.load();
    if (level && g_pipeline_level.emplace(hash, level).second) {
        g_level_pending.emplace_back(hash, level);
    }
}

// Fim do DrawFrame: grava as anotacoes novas em segundo plano, no maximo a cada 2 s.
void FlushLevelNotes() {
    if (g_level_writing.load() || std::chrono::steady_clock::now() - g_level_written_at < std::chrono::seconds(2)) {
        return;
    }
    std::vector<std::string> lines;
    {
        std::lock_guard lock(g_level_mutex);
        if (g_level_pending.empty()) {
            return;
        }
        for (const auto& [hash, level] : g_level_pending) {
            char text[32];
            if (hash == 1 && !level) {
                lines.push_back("sessao\n");
                continue;
            }
            std::snprintf(text, sizeof(text), hash ? "%llx " : "ultima ", static_cast<unsigned long long>(hash));
            lines.push_back(text + g_level_names[level] + "\n");
        }
        g_level_pending.clear();
    }
    g_level_written_at = std::chrono::steady_clock::now();
    g_level_writing = true;
    std::thread([lines = std::move(lines)] {
        if (std::FILE* f = _wfopen(LevelsPath("pipeline_levels.txt").c_str(), L"a")) {
            for (const std::string& line : lines) {
                std::fputs(line.c_str(), f);
            }
            std::fclose(f);
        }
        g_level_writing = false;
    }).detach();
}

u64 HashPipelineKey(const std::vector<u32>& key) {
    u64 key_hash = 0xcbf29ce484222325ull ^ key.size();
    for (const u32 word : key) {
        key_hash = (key_hash ^ word) * 0x100000001b3ull;
        key_hash ^= key_hash >> 29;
    }
    return key_hash;
}
std::mutex g_pipeline_mutex;
std::condition_variable g_pipeline_cv;
std::deque<PipelineJob> g_pipeline_jobs;
std::unordered_set<u64> g_pipelines_pending; // protegido por g.mutex
std::unordered_map<u64, u32> g_pipeline_failed_at; // Fase 55: hash -> frame da falha (g.mutex)
u64 g_pipeline_failures = 0, g_pipeline_retries = 0;  // Fase 55 (g.mutex)
std::thread g_pipeline_thread;
std::atomic<bool> g_pipeline_stop{false};
std::atomic<bool> g_async_pipelines{true};
std::atomic<u64> g_pipelines_async{0};
// Fase 38: criacao sincrona com orcamento por frame (so a thread de render mexe, com g.mutex)
bool g_sync_pipelines = true;
double g_sync_budget_ms = 50.0; // 4.5: valor da 4.4 (a 4.4.51 baixou para 4 ms: objetos sem material / pop-in)
double g_sync_frame_ms = 0;
bool g_sync_frame_any = false;
VulkanRenderer::SyncPipelineStats g_sync_stats;

void SavePipelineState(u64 hash, const std::vector<u32>& key) {
    if (g_pipeline_state_path.empty()) {
        const std::string dir = render::GameSpirvDirectory().empty() ? "assets/shaders_spv" : render::GameSpirvDirectory();
        g_pipeline_state_path = dir + "/pipeline_states.txt";
    }
    if (key.empty()) {
        return;
    }
    std::lock_guard file_lock(g_pipeline_file_mutex);
    if (g_pipeline_saved.insert(hash).second) {
        if (std::FILE* f = std::fopen(g_pipeline_state_path.c_str(), "a")) {
            std::fseek(f, 0, SEEK_END);
            if (std::ftell(f) == 0) {
                std::fprintf(f, "# ld-pipeline-states 2\n"); // Fase 71: arquivo novo comeca com a versao do formato
            }
            for (const u32 word : key) {
                std::fprintf(f, "%x ", word);
            }
            std::fprintf(f, "\n");
            std::fclose(f);
        }
    }
}

// Fase 45: varias threads de pipeline (6). O driver compila em paralelo; um frame que pede 5 pipelines
// novos espera o mais lento deles, e nao a soma (na sessao do usuario chegavam a 134 ms em fila).
int PipelineThreadCount() {
    static const int count = [] {
        const char* env = std::getenv("LD_PIPE_THREADS");
        if (env) return std::clamp(std::atoi(env), 1, 32);
        const unsigned int hw = std::thread::hardware_concurrency();
        return std::clamp<int>(hw ? static_cast<int>(hw) : 8, 6, 24);
    }();
    return count;
}
std::vector<std::thread> g_pipeline_threads;
std::mutex g_pipeline_done_mutex;
std::condition_variable g_pipeline_done_cv;
std::atomic<u64> g_pipelines_delivered{0};

void PipelineWorker();
void UpgradeWorker(); // Fase 78
int UpgradeMode();
extern std::thread g_upgrade_thread;
bool ResolvePairModules(u64 key, VkShaderModule* vs_out, VkShaderModule* ps_out); // Fase 59 (definidas mais abaixo)
bool ResolvePairModulesLocked(u64 key, State::GamePair& pair);
bool TemporaryPairModules(u64 key, VkShaderModule* vs_out, VkShaderModule* ps_out); // Fase 77
void RefillPredicted();                                                              // Fase 77
void EnsurePairLibraries(u64 key, VkShaderModule vs, VkShaderModule ps, VkPipelineLayout layout, VkPipeline* vs_lib,
                         VkPipeline* fs_lib); // Fase 77

// Com g_pipeline_mutex.
void EnsurePipelineWorkers() {
    if (g_pipeline_threads.empty()) {
        for (int i = 0; i < PipelineThreadCount(); ++i) {
            g_pipeline_threads.emplace_back(PipelineWorker);
        }
        if (UpgradeMode() == 1) {
            g_upgrade_thread = std::thread(UpgradeWorker); // Fase 78
        }
    }
}

// Fase 78: a versao otimizada (Fase 56) de cada pipeline pedido no jogo nunca esta no cache do driver (o Preparar
// cria so a rapida): 30-100 ms de CPU cada. Nas 12 threads de pipeline, a primeira visita a uma area somava ~18 s de
// CPU no primeiro minuto e as texturas esperavam (fim de quadro de 100+ ms). Agora vao para UMA thread de prioridade
// minima, que so trabalha com a fila urgente vazia. LD_PIPE_UPGRADE: 1 (padrao) = assim; 0 = nunca otimiza (como os
// pipelines do Preparar); all = como antes (na fila comum).
int UpgradeMode() {
    static const int mode = [] {
        const char* env = std::getenv("LD_PIPE_UPGRADE");
        if (!env) return 1;
        if (!std::strcmp(env, "all")) return 2;
        return std::clamp(std::atoi(env), 0, 1);
    }();
    return mode;
}
std::deque<PipelineJob> g_upgrade_jobs; // com g_pipeline_mutex
std::thread g_upgrade_thread;

void ProcessPipelineJob(PipelineJob job);

void PipelineWorker() {
    for (;;) {
        PipelineJob job;
        {
            std::unique_lock lock(g_pipeline_mutex);
            g_pipeline_cv.wait(lock, [] { return g_pipeline_stop.load() || !g_pipeline_jobs.empty(); });
            if (g_pipeline_stop.load()) {
                return;
            }
            job = g_pipeline_jobs.front();
            g_pipeline_jobs.pop_front();
        }
        ProcessPipelineJob(std::move(job));
    }
}

void UpgradeWorker() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    for (;;) {
        PipelineJob job;
        {
            std::unique_lock lock(g_pipeline_mutex);
            // so com a fila urgente vazia (a espera curta re-confere: quem esvazia a fila nao avisa esta thread)
            while (!g_pipeline_stop.load() && (g_upgrade_jobs.empty() || !g_pipeline_jobs.empty())) {
                g_pipeline_cv.wait_for(lock, std::chrono::milliseconds(50));
            }
            if (g_pipeline_stop.load()) {
                return;
            }
            job = std::move(g_upgrade_jobs.front());
            g_upgrade_jobs.pop_front();
        }
        ProcessPipelineJob(std::move(job));
    }
}

void ProcessPipelineJob(PipelineJob job) {
    {
        // Fase 59: so o pipeline que um frame espera roda na prioridade normal; versao otimizada (troca),
        // aquecimento e pedidos sem pressa ficam abaixo do normal e nao disputam a CPU com o jogo.
        const bool urgent = job.fast || (!job.upgrade && !job.prewarm) || job.priority; // Fase 72: area atual
        SetThreadPriority(GetCurrentThread(), urgent                             ? THREAD_PRIORITY_NORMAL
                                              : job.upgrade && UpgradeMode() == 1 ? THREAD_PRIORITY_LOWEST
                                                                                   : THREAD_PRIORITY_BELOW_NORMAL);
        g_pipeline_flags = (job.fast || job.prewarm) ? VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT : 0;
        // Fase 77: receita prevista = modulos so para este pipeline (no cache compartilhado, os ~100 mil pares
        // previstos levavam o Preparar a 17 GB de memoria); o cache do driver e por conteudo, nao por modulo
        VkShaderModule temp_vs = VK_NULL_HANDLE, temp_ps = VK_NULL_HANDLE;
        if (job.predicted && (!job.vs || !job.ps) && TemporaryPairModules(job.draw.pair, &temp_vs, &temp_ps)) {
            job.vs = temp_vs;
            job.ps = temp_ps;
        }
        if (!job.vs || !job.ps) {
            ResolvePairModules(job.draw.pair, &job.vs, &job.ps); // Fase 59: par do pacote registrado sem modulos
        }
        if (g.gpl && !temp_vs && job.vs && job.ps && (!job.vs_lib || !job.fs_lib)) {
            EnsurePairLibraries(job.draw.pair, job.vs, job.ps, job.layout, &job.vs_lib, &job.fs_lib); // Fase 77: bibliotecas sob demanda
        }
        const auto build_start = std::chrono::steady_clock::now();
        const VkPipeline pipeline = job.vs && job.ps ? BuildGamePipeline(job.draw, job.vs, job.ps, job.layout, job.formats, job.depth_format,
                                                                         job.has_depth, job.vs_lib, job.fs_lib)
                                                     : VK_NULL_HANDLE;
        if (job.fast) { // Fase 78: pedido do jogo que nao saiu do cache do driver (chave completa, para cruzar com as receitas)
            const double build_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - build_start).count();
            if (build_ms >= 5.0) {
                std::printf("[PIPE-MISS] %.1f ms key %016llx pair %016llx\n", build_ms, static_cast<unsigned long long>(job.hash),
                            static_cast<unsigned long long>(job.draw.pair));
            }
        }
        g_pipeline_flags = 0;
        if (temp_vs) {
            vk.vkDestroyShaderModule(g.device, temp_vs, nullptr);
        }
        if (temp_ps) {
            vk.vkDestroyShaderModule(g.device, temp_ps, nullptr);
        }
        if (job.predicted) { // Fase 77: o driver ja guardou no cache dele; nada fica na memoria deste processo
            if (pipeline) {
                vk.vkDestroyPipeline(g.device, pipeline, nullptr);
                ++g_predicted_built;
            } else {
                ++g_predicted_failed;
            }
            ++g_prewarm_done;
            {
                const TimedLock lock(g.mutex);
                g_pipelines_pending.erase(job.hash);
            }
            --g_predicted_in_queue;
            RefillPredicted();
            return;
        }
        if (job.upgrade) { // Fase 56: versao otimizada pronta: troca (a rapida sai de uso aos poucos)
            if (pipeline) {
                const TimedLock lock(g.mutex);
                VkPipeline& slot = g.game_pipelines[job.hash];
                if (slot) {
                    g_retired_pipelines.push_back({slot, g.frame_serial});
                }
                slot = pipeline;
                ++g_upgraded;
            }
            return;
        }
        if (job.fast && pipeline && UpgradeMode() != 0) {
            PipelineJob upgrade = job;
            upgrade.fast = false;
            upgrade.upgrade = true;
            std::lock_guard lock(g_pipeline_mutex);
            if (UpgradeMode() == 2) {
                g_pipeline_jobs.push_back(std::move(upgrade)); // depois de tudo o que um frame espera
            } else {
                g_upgrade_jobs.push_back(std::move(upgrade)); // Fase 78: so a thread de versao otimizada
            }
        }
        if (job.prewarm) {
            ++g_prewarm_done;
            g_prewarm_priority_done += job.priority; // Fase 72
        } else if (pipeline) {
            SavePipelineState(job.hash, job.key);
        }
        {
            const TimedLock lock(g.mutex);
            g.game_pipelines[job.hash] = pipeline; // falha tambem fica guardada: nao tenta de novo a cada draw
            if (!pipeline) {
                // Fase 55: antes a falha ficava para sempre (o material sumia ate fechar o jogo; cabecas
                // "transparentes" quando so a pele falhava). Agora vai para o log e e tentada de novo.
                g_pipeline_failed_at[job.hash] = g.frame_serial;
                if (++g_pipeline_failures <= 30) {
                    std::printf("[PIPELINE] creation FAILED: pair %016llx pipeline %016llx (%s) - retry in ~300 frames%s",
                                static_cast<unsigned long long>(job.draw.pair), static_cast<unsigned long long>(job.hash), g.error.c_str(),
                                "\n");
                }
            }
            g_pipelines_pending.erase(job.hash);
            ++g_pipelines_async;
            g_fast_built += job.fast && pipeline;
        }
        {
            std::lock_guard done_lock(g_pipeline_done_mutex);
            ++g_pipelines_delivered;
        }
        g_pipeline_done_cv.notify_all();
    }
}

void StopPipelineWorker() {
    g_pipeline_stop = true;
    g_pipeline_cv.notify_all();
    for (auto& thread : g_pipeline_threads) {
        if (thread.joinable()) {
            thread.join();
        }
    }
    g_pipeline_threads.clear();
    if (g_upgrade_thread.joinable()) {
        g_upgrade_thread.join();
    }
}

} // namespace
bool JobFromKey(const std::vector<u32>& key, PipelineJob& job); // definida mais abaixo, fora do namespace anonimo
namespace {
// Fase 78: LD_PIPE_DRAW_JOBS=1 volta a montar o pedido do jogo pelo draw cru (diagnostico)
std::atomic<bool> g_draw_jobs{std::getenv("LD_PIPE_DRAW_JOBS") != nullptr};

// Pipeline com os modulos do jogo, pelo estado do draw. Chamado com g.mutex. Se ainda nao existe,
// o pedido vai para a thread de pipelines e o draw fica de fora ate ele chegar (VK_NULL_HANDLE).
VkPipeline GetGamePipeline(const GameDraw& draw, const State::GamePair& pair, State::RenderTarget* const* colors,
                           const State::RenderTarget* depth, u64* key_out = nullptr, bool* pending_out = nullptr) {
    const u32 depth_state = depth ? (draw.depth_control & 0x76) : 0; // z_enable, z_write, funcao
    // Chamado uma vez por draw (milhares por frame): a chave e montada num vetor reaproveitado e
    // reduzida a um hash de 64 bits, sem alocacao nem comparacao de vetores.
    static thread_local std::vector<u32> key;
    key.assign({static_cast<u32>(draw.pair), static_cast<u32>(draw.pair >> 32), static_cast<u32>(draw.primitive), draw.color_mask,
                depth_state, draw.cull & 7, draw.depth_clamp, depth != nullptr, draw.color_count, draw.binding_count,
                draw.attribute_count, depth != nullptr ? draw.depth_control & 0x00700781u : 0u,
                depth != nullptr && (draw.depth_control & 1) ? draw.stencil_control : 0u});
    for (u32 i = 0; i < draw.color_count; ++i) {
        key.push_back(static_cast<u32>(colors[i]->format));
        key.push_back((draw.blend[i] >> 30) & 1 ? draw.blend[i] & 0x7FFF1FFF : 0);
    }
    for (u32 i = 0; i < draw.binding_count; ++i) {
        key.push_back(draw.bindings[i].stride | (draw.bindings[i].per_instance ? 0x80000000u : 0));
    }
    for (u32 i = 0; i < draw.attribute_count; ++i) {
        key.insert(key.end(), {draw.attributes[i].location, static_cast<u32>(draw.attributes[i].format), draw.attributes[i].offset,
                               draw.attributes[i].binding});
    }
    const u64 key_hash = HashPipelineKey(key);
    if (key_out) {
        *key_out = key_hash;
    }
    if (g.frame_serial < g_level_note_until.load(std::memory_order_relaxed)) {
        NotePipelineLevel(key_hash); // Fase 72
    }
    if (const auto found = g.game_pipelines.find(key_hash); found != g.game_pipelines.end()) {
        if (found->second || !g_pipeline_failed_at.count(key_hash) || g.frame_serial - g_pipeline_failed_at[key_hash] < 300) {
            return found->second;
        }
        g.game_pipelines.erase(found); // Fase 55: falhou ha mais de ~5 s: tenta de novo
        g_pipeline_failed_at.erase(key_hash);
        ++g_pipeline_retries;
    }
    VkFormat formats[8]{};
    for (u32 i = 0; i < draw.color_count; ++i) {
        formats[i] = colors[i]->format;
    }
    if (!g_async_pipelines.load(std::memory_order_relaxed)) {
        ResolvePairModulesLocked(draw.pair, const_cast<State::GamePair&>(pair)); // Fase 59
        const VkPipeline pipeline = pair.vs && pair.ps ? BuildGamePipeline(draw, pair.vs, pair.ps, pair.layout, formats,
                                                                           depth ? depth->format : VK_FORMAT_UNDEFINED, depth != nullptr,
                                                                           pair.vs_lib, pair.fs_lib)
                                                       : VK_NULL_HANDLE;
        g.game_pipelines[key_hash] = pipeline;
        return pipeline;
    }
    // Fase 45: o pedido vai para as threads de pipeline (na frente da fila) e o draw fica no frame
    // como "pendente"; o DrawFrame espera os pendentes ate o teto do frame antes de gravar. A
    // compilacao corre em paralelo e enquanto o jogo ainda monta o resto do frame.
    const bool for_frame = g_sync_pipelines;
    if (for_frame && pending_out) {
        *pending_out = true;
    }
    if (g_pipelines_pending.insert(key_hash).second) {
        PipelineJob job;
        // Fase 78: o pedido do jogo e montado pela CHAVE, como o Preparar e a tela de carregamento montam as receitas e
        // as previsoes. Montado pelo draw cru (bits de profundidade / estencil / blend que a chave descarta, formato real
        // da profundidade), o driver via outro pipeline: nenhum previsto saia do cache dele (117 de 159 faltas medidas
        // eram previstos ja criados). Os pipelines das receitas ja eram usados assim no jogo.
        if (!g_draw_jobs.load(std::memory_order_relaxed) && JobFromKey(key, job)) {
            job.hash = key_hash;
        } else {
            job.hash = key_hash;
            job.draw = draw;
            std::memcpy(job.formats, formats, sizeof(formats));
            job.depth_format = depth ? depth->format : VK_FORMAT_UNDEFINED;
            job.has_depth = depth != nullptr;
        }
        job.vs = pair.vs;
        job.ps = pair.ps;
        job.vs_lib = pair.vs_lib;
        job.fs_lib = pair.fs_lib;
        job.layout = pair.layout;
        job.key = key;
        job.fast = for_frame && g_fast_first; // Fase 56
        {
            std::lock_guard lock(g_pipeline_mutex);
            EnsurePipelineWorkers();
            if (for_frame) {
                g_pipeline_jobs.push_front(job); // o frame atual espera por ele
                ++g_sync_stats.created;
            } else {
                g_pipeline_jobs.push_back(job);
            }
        }
        g_pipeline_cv.notify_one();
    }
    return VK_NULL_HANDLE;
}

// Fase 45: antes de gravar o frame (sem g.mutex), espera os pipelines pendentes dos draws do frame,
// ate o teto. O que nao ficar pronto fica de fora deste frame e entra no proximo.
double g_frame_wait_spent_ms = 0; // Fase 45: espera por texturas deste frame (thread de render)
u64 g_draws_late_texture = 0;

// Fase 55: frame com muitos pipelines novos ao mesmo tempo (comeco de cutscene ou de area: 90 de uma
// vez na cutscene do Mestre Chen). Com o teto normal de 50 ms o frame saia sem esses objetos por quase
// 1 s: a pele das cabecas, que e outro material, sumia e ficava so o rosto. Nesses frames a espera vai
// ate g_burst_wait_ms: um engasgo curto no corte, no lugar de objetos faltando.
// Fase 56: limiar 1 e teto 400 ms: o frame nao sai sem objetos (a 1a vez vira um engasgo no corte, sem
// pop-in). Os pipelines urgentes saem sem otimizacao (Fase 56), o que encurta esse engasgo.
double g_burst_wait_ms = 16.0; // Teto de 1 frame (16 ms) para compilar sem pop-in preto
u32 g_burst_threshold = 1;

void WaitFramePipelines(double minimum_budget_ms = 0.0) {
    const auto start = std::chrono::steady_clock::now();
    double budget = std::max(minimum_budget_ms, std::clamp(g_sync_budget_ms - g_frame_wait_spent_ms, 0.0, 16.0)); // ate 1 frame
    g_frame_wait_spent_ms = 0;
    if (g_burst_wait_ms > budget) {
        std::unordered_set<u64> pending;
        {
            const TimedLock lock(g.mutex);
            for (const auto& draw : g.queue_game) {
                if (!draw.pipeline && draw.pipeline_key && !g.game_pipelines.count(draw.pipeline_key)) {
                    pending.insert(draw.pipeline_key);
                }
            }
        }
        if (pending.size() >= g_burst_threshold) {
            budget = g_burst_wait_ms;
            const TimedLock lock(g.mutex);
            ++g_sync_stats.burst_frames;
        }
    }
    const auto deadline = start + std::chrono::microseconds(static_cast<long long>(budget * 1000.0));
    bool waited = false;
    for (;;) {
        u32 missing = 0;
        u64 seen = 0;
        {
            const TimedLock lock(g.mutex);
            for (const auto& draw : g.queue_game) {
                if (!draw.pipeline && draw.pipeline_key && !g.game_pipelines.count(draw.pipeline_key)) {
                    ++missing;
                }
            }
        }
        if (!missing || std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        waited = true;
        std::unique_lock done_lock(g_pipeline_done_mutex);
        seen = g_pipelines_delivered.load();
        g_pipeline_done_cv.wait_until(done_lock, deadline, [&] { return g_pipelines_delivered.load() != seen; });
    }
    if (waited) {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (ms >= 1.0) {
            std::printf("[DIAG-PIPE-WAIT] thread=%lu frame waited=%.2f ms (budget=%.1f ms)\n",
                        GetCurrentThreadId(), ms, budget);
        }
        const TimedLock lock(g.mutex);
        g_sync_stats.total_ms += ms;
        g_sync_stats.worst_single_ms = std::max(g_sync_stats.worst_single_ms, ms);
        g_sync_frame_ms += ms;
        g_sync_frame_any = true;
    }
}

// View de uma textura enviada para o tipo que o shader declara. Com g.mutex. false = textura ainda
// nao existe; `*view` fica com o fallback quando o tipo nao bate.
bool ResolveTextureView(u64 key, u32 view_type, VkImageView* view) {
    const auto texture = g.textures.find(key);
    if (!key || texture == g.textures.end()) {
        return false;
    }
    texture->second.last_used = g.frame_serial + 1; // Fase 59: o frame em montagem (ainda nao contado)
    if (texture->second.view_type == view_type) {
        *view = texture->second.view;
    } else if ((texture->second.view_type == 1 || texture->second.view_type == 0) && view_type == 2 && texture->second.array_view) {
        *view = texture->second.array_view; // cubo ou 2D num binding declarado como array 2D
    } else if (texture->second.view_type == 1 && view_type == 0) {
        *view = texture->second.face_view; // cubo num binding declarado como 2D: a face 0
    } else {
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1) < 20) {
            std::printf("[VULKAN] texture view type differs from shader declaration (texture %u, shader %u): renders white\n",
                        texture->second.view_type, view_type);
        }
    }
    return true;
}

std::atomic<float> g_upscale_mip_bias{0.0f};

// Nivel anisotropico de um S# (1 = sem). So texturas filtradas com mipmaps e sem comparacao (os alvos da tela e as
// sombras ficam como estao). Forcado pelo ajuste; no "padrao do jogo", a razao do dword 0 quando o filtro de reducao e
// anisotropico (bits 22..23 do dword 2).
u32 SamplerAnisotropy(bool point, u32 compare, u32 filter, u32 word0) {
    const u32 mip_filter = (filter >> 26) & 3;
    if (!g_anisotropy_supported || point || mip_filter == 0 || (compare & 7)) {
        return 1;
    }
    const int forced = g_anisotropy.load(std::memory_order_relaxed);
    const u32 game = ((filter >> 22) & 3) >= 2 ? 1u << std::min<u32>((word0 >> 9) & 7, 4) : 1u;
    u32 level = forced > 0 ? static_cast<u32>(forced) : game;
    // Negative mipLodBias during upscaling requires anisotropic filtering to keep oblique surfaces shimmer-free.
    if (g_upscale_mip_bias.load(std::memory_order_relaxed) < -0.01f && level < 8u) {
        level = 8u;
    }
    return std::clamp<u32>(level, 1, static_cast<u32>(g_max_anisotropy));
}

VkSampler GetGameSampler(u32 wrap_u, u32 wrap_v, bool point, u32 compare, u32 border, u32 lod, u32 filter, u32 word0) {
    const u32 mip_filter = (filter >> 26) & 3; // 0 = sem mip, 1 = ponto, 2 = linear
    const u32 anisotropy = SamplerAnisotropy(point, compare, filter, word0);
    const u64 key = (wrap_u & 3) | ((wrap_v & 3) << 2) | (point ? 16u : 0u) | ((compare & 7) << 5) | ((border & 3) << 8) |
                    (static_cast<u64>(lod & 0xFFFFFF) << 12) | (static_cast<u64>(mip_filter) << 36) | (static_cast<u64>(filter & 0x3FFF) << 38) |
                    (static_cast<u64>(anisotropy & 31) << 52);
    if (const auto found = g.game_samplers.find(key); found != g.game_samplers.end()) {
        return found->second;
    }
    // Fase 21.5: os modos "borda" do GNM viram CLAMP_TO_BORDER com a cor que o S# pede. Antes
    // caiam em CLAMP_TO_EDGE, e os passes de brilho que contam com preto fora da imagem
    // esticavam a ultima linha / coluna em listras.
    static const VkSamplerAddressMode kModes[] = {VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
                                                  VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER};
    static const VkBorderColor kBorders[] = {VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK,
                                             VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE, VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK};
    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    info.magFilter = info.minFilter = point ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    // Fase 25: mipmaps. Sem filtro de mip o S# pede so o nivel base (no Vulkan: maxLod 0.25).
    info.mipmapMode = mip_filter == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.minLod = static_cast<float>(lod & 0xFFF) / 256.0f;
    info.maxLod = std::max(info.minLod, static_cast<float>((lod >> 12) & 0xFFF) / 256.0f);
    if (mip_filter == 0) {
        info.maxLod = std::min(info.maxLod, info.minLod + 0.25f);
    }
    info.mipLodBias = static_cast<float>(static_cast<s32>((filter & 0x3FFF) << 18) >> 18) / 256.0f; // 14 bits com sinal, 6.8
    if (!point && mip_filter != 0 && !(compare & 7)) {
        const float bias = g_upscale_mip_bias.load(std::memory_order_relaxed);
        if (bias < 0.0f) {
            const float max_bias = std::max(0.0f, g.properties.limits.maxSamplerLodBias);
            info.mipLodBias = std::clamp(info.mipLodBias + bias, -max_bias, max_bias);
        }
    }
    if (anisotropy > 1) {
        info.anisotropyEnable = VK_TRUE;
        info.maxAnisotropy = static_cast<float>(anisotropy);
    }
    info.addressModeU = kModes[wrap_u & 3];
    info.addressModeV = kModes[wrap_v & 3];
    info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.borderColor = kBorders[border & 3];
    info.compareEnable = (compare & 7) ? VK_TRUE : VK_FALSE; // sombras: comparacao de profundidade
    info.compareOp = static_cast<VkCompareOp>(compare & 7);
    {   // EXPERIMENTO (LD_SHADOW=always|never): forca o resultado da comparacao dos samplers de sombra
        static const char* force = std::getenv("LD_SHADOW");
        if (force && (compare & 7) >= 1 && (compare & 7) <= 6) {
            info.compareOp = force[0] == 'a' ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_NEVER;
        }
    }
    VkSampler sampler = VK_NULL_HANDLE;
    if (vk.vkCreateSampler(g.device, &info, nullptr, &sampler) != VK_SUCCESS) {
        sampler = g.sampler;
    } else {
        g.game_samplers[key] = sampler;
    }
    return sampler;
}

// Reserva `bytes` (alinhados a `alignment`) no anel; quando nao cabe ate o fim, volta ao inicio.
// O anel e muito maior que um frame, entao os dados do frame que a GPU ainda le nao sao pisados.
// Fase 54f: o jogo monta os draws do frame seguinte enquanto a GPU ainda le os aneis do frame atual.
// Antes um frame podia usar o anel quase inteiro; num frame enorme (entrada da cutscene da casa dos
// Simpsons, 2404 draws) o frame seguinte dava a volta e reescrevia indices e constantes que a GPU
// ainda lia: indices trocados no meio do caminho -> leitura fora dos buffers -> "GPU fault" e queda
// do driver. Agora cada frame usa no maximo metade do anel menos uma margem, e nenhuma alocacao
// passa de 1/16 dele: dois frames seguidos (com o pedaco perdido na volta) nunca se sobrepoem.
constexpr u64 RingMaxAllocation(u64 size) {
    return size / 16;
}
constexpr u64 RingFrameBudget(u64 size, u64 reserved) {
    return (size - reserved) / 2 - RingMaxAllocation(size);
}

u64 RingAllocate(State::HostBuffer& ring, u64 bytes, u64 alignment, u64 reserved) {
    u64 offset = (ring.head + alignment - 1) / alignment * alignment;
    if (offset + bytes > ring.size) {
        offset = (reserved + alignment - 1) / alignment * alignment;
    }
    ring.head = offset + bytes;
    return offset;
}

void DestroyAll() {
    if (g.device) {
        vk.vkDeviceWaitIdle(g.device);
        DestroyPipelines();
        if (g.timestamps) { // Fase 75
            vk.vkDestroyQueryPool(g.device, g.timestamps, nullptr);
            g.timestamps = VK_NULL_HANDLE;
            g.timestamps_written = false;
        }
        if (g_vk_cache) { // Fase 70
            vk.vkDestroyPipelineCache(g.device, g_vk_cache, nullptr);
            g_vk_cache = VK_NULL_HANDLE;
        }
        for (auto& [key, texture] : g.textures) {
            if (texture.array_view) vk.vkDestroyImageView(g.device, texture.array_view, nullptr);
        if (texture.face_view) vk.vkDestroyImageView(g.device, texture.face_view, nullptr);
            vk.vkDestroyImageView(g.device, texture.view, nullptr);
            vk.vkDestroyImage(g.device, texture.image, nullptr);
            vk.vkFreeMemory(g.device, texture.memory, nullptr);
        }
        g.textures.clear();
        g.texture_bytes = 0;
        {
            const TimedLock pool_lock(g_texture_pool.mutex); // Fase 59
            for (auto& chunk : g_texture_pool.chunks) {
                vk.vkFreeMemory(g.device, chunk.memory, nullptr);
            }
            g_texture_pool.chunks.clear();
            g_texture_pool.used = 0;
        }
        for (auto& [key, pair] : g.game_pairs) {
            if (pair.vs_lib) vk.vkDestroyPipeline(g.device, pair.vs_lib, nullptr);
            if (pair.fs_lib) vk.vkDestroyPipeline(g.device, pair.fs_lib, nullptr);
        }
        g.game_pairs.clear();
        {
            std::lock_guard shared_lock(g_shared_mutex); // Fase 43: modulos e layouts sao do cache
            for (auto& [hash, module] : g_module_cache) {
                vk.vkDestroyShaderModule(g.device, module, nullptr);
            }
            g_module_cache.clear();
            for (auto& [list, layouts] : g_layout_cache) {
                vk.vkDestroyPipelineLayout(g.device, layouts.second, nullptr);
                vk.vkDestroyDescriptorSetLayout(g.device, layouts.first, nullptr);
            }
            g_layout_cache.clear();
        }
        for (auto& [key, pipeline] : g.game_pipelines) {
            if (pipeline) vk.vkDestroyPipeline(g.device, pipeline, nullptr);
        }
        for (auto* libs : {&g_vertex_libs, &g_output_libs}) {
            for (auto& [key, library] : *libs) {
                if (library) vk.vkDestroyPipeline(g.device, library, nullptr);
            }
            libs->clear();
        }
        g.game_pipelines.clear();
        g.queue_game.clear();
        for (auto& [key, target] : g.targets) {
            if (target.sample_view) vk.vkDestroyImageView(g.device, target.sample_view, nullptr);
            if (target.opaque_sample_view) vk.vkDestroyImageView(g.device, target.opaque_sample_view, nullptr);
            if (target.array_view) vk.vkDestroyImageView(g.device, target.array_view, nullptr);
            if (target.copy_view) vk.vkDestroyImageView(g.device, target.copy_view, nullptr);
            if (target.copy_image) vk.vkDestroyImage(g.device, target.copy_image, nullptr);
            if (target.copy_memory) vk.vkFreeMemory(g.device, target.copy_memory, nullptr);
            if (target.raw_view) vk.vkDestroyImageView(g.device, target.raw_view, nullptr);
            vk.vkDestroyImageView(g.device, target.view, nullptr);
            vk.vkDestroyImage(g.device, target.image, nullptr);
            if (target.memory) vk.vkFreeMemory(g.device, target.memory, nullptr); // Fase 61: nulo = bloco do pool
        }
        g.targets.clear();
        g.target_by_address.clear();
        g.last_screen = nullptr;
        for (VkImageView& view : g.fallback_views) {
            if (view) vk.vkDestroyImageView(g.device, view, nullptr);
            view = VK_NULL_HANDLE;
        }
        for (u32 i = 0; i < 2; ++i) {
            if (g.fallback_images[i]) vk.vkDestroyImage(g.device, g.fallback_images[i], nullptr);
            if (g.fallback_memory[i]) vk.vkFreeMemory(g.device, g.fallback_memory[i], nullptr);
            g.fallback_images[i] = VK_NULL_HANDLE;
            g.fallback_memory[i] = VK_NULL_HANDLE;
        }
        for (auto& [key, sampler] : g.game_samplers) {
            vk.vkDestroySampler(g.device, sampler, nullptr);
        }
        g.game_samplers.clear();
        if (g.frame_pool) vk.vkDestroyDescriptorPool(g.device, g.frame_pool, nullptr);
        g.frame_pool = VK_NULL_HANDLE;
        if (g.sampler) vk.vkDestroySampler(g.device, g.sampler, nullptr);
        if (g.descriptor_pool) vk.vkDestroyDescriptorPool(g.device, g.descriptor_pool, nullptr); // libera os sets
        if (g.set_layout) vk.vkDestroyDescriptorSetLayout(g.device, g.set_layout, nullptr);
        g.sampler = VK_NULL_HANDLE;
        g.descriptor_pool = VK_NULL_HANDLE;
        g.set_layout = VK_NULL_HANDLE;
        if (g.pipeline_layout) vk.vkDestroyPipelineLayout(g.device, g.pipeline_layout, nullptr);
        if (g.vertex_shader) vk.vkDestroyShaderModule(g.device, g.vertex_shader, nullptr);
        if (g.fragment_shader) vk.vkDestroyShaderModule(g.device, g.fragment_shader, nullptr);
        for (State::HostBuffer* buffer : {&g.vertices, &g.indices, &g.staging, &g.frame_staging, &g.storage, &g.statics, &g.readback}) {
            if (buffer->buffer) vk.vkDestroyBuffer(g.device, buffer->buffer, nullptr);
            if (buffer->memory) vk.vkFreeMemory(g.device, buffer->memory, nullptr); // desfaz o mapeamento junto
            *buffer = State::HostBuffer{};
        }
        DestroyUpscalerContexts();
        g.pipeline_layout = VK_NULL_HANDLE;
        g.vertex_shader = g.fragment_shader = VK_NULL_HANDLE;
        DestroySwapchainObjects();
        if (g.depth_samples) vk.vkDestroyQueryPool(g.device, g.depth_samples, nullptr);
        g.depth_samples = VK_NULL_HANDLE;
        g.queued_depth_dumps.clear();
        g.submitted_depth_dumps.clear();
        g.submitted_depth_queries = 0;
        g.depth_sample_counter = 0;
        g.native_boot_raster = true;
        if (g.in_flight) vk.vkDestroyFence(g.device, g.in_flight, nullptr);
        if (g.image_available) vk.vkDestroySemaphore(g.device, g.image_available, nullptr);
        if (g.acquire_fence) vk.vkDestroyFence(g.device, g.acquire_fence, nullptr);
        for (VkSemaphore old : g.abandoned_semaphores) vk.vkDestroySemaphore(g.device, old, nullptr);
        for (VkFence old : g.abandoned_fences) vk.vkDestroyFence(g.device, old, nullptr);
        g.abandoned_semaphores.clear();
        g.abandoned_fences.clear();
        if (g.pool) vk.vkDestroyCommandPool(g.device, g.pool, nullptr);
        if (g.swapchain) vk.vkDestroySwapchainKHR(g.device, g.swapchain, nullptr);
        {
            std::lock_guard pool_lock(g.staging_pool_mutex);
            for (auto& s : g.staging_pool) {
                if (s.buffer) vk.vkDestroyBuffer(g.device, s.buffer, nullptr);
                if (s.memory) vk.vkFreeMemory(g.device, s.memory, nullptr);
            }
            g.staging_pool.clear();
        }
        vk.vkDestroyDevice(g.device, nullptr);
    }
    if (g.surface) vk.vkDestroySurfaceKHR(g.instance, g.surface, nullptr);
    if (g.messenger) {
        const auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            vk.vkGetInstanceProcAddr(g.instance, "vkDestroyDebugUtilsMessengerEXT"));
        if (destroy) destroy(g.instance, g.messenger, nullptr);
        g.messenger = VK_NULL_HANDLE;
    }
    if (g.instance) vk.vkDestroyInstance(g.instance, nullptr);
    g.in_flight = VK_NULL_HANDLE;
    g.image_available = VK_NULL_HANDLE;
    g.acquire_fence = VK_NULL_HANDLE;
    g.pool = VK_NULL_HANDLE;
    g.command = VK_NULL_HANDLE;
    g.swapchain = VK_NULL_HANDLE;
    g.device = VK_NULL_HANDLE;
    g.surface = VK_NULL_HANDLE;
    g.instance = VK_NULL_HANDLE;
    g.physical = VK_NULL_HANDLE;
    g.active = false;
}

} // namespace

static std::string g_spirv_directory;

void SetGameSpirvDirectory(const std::string& directory) {
    g_spirv_directory = directory;
}

const std::string& GameSpirvDirectory() {
    return g_spirv_directory;
}


void SetVulkanValidation(bool enabled) {
    g_validation = enabled;
}

void SetVulkanValidationAbort(bool enabled) {
    g_validation_abort = enabled;
}

void SetVulkanEnabled(bool enabled) {
    g_enabled = enabled;
}

bool VulkanEnabled() {
    return g_enabled;
}

VulkanRenderer& VulkanRenderer::Instance() {
    static VulkanRenderer renderer;
    return renderer;
}

bool VulkanRenderer::Initialize(void* hwnd) {
    const TimedLock lock(g.mutex);
    if (g.active) {
        return true;
    }
    if (!g_enabled) {
        return Fail("Vulkan disabled (--no-vulkan)");
    }
    g.hwnd = static_cast<HWND>(hwnd);
    g.error.clear();
    const bool ok = (g.library || LoadLibraryAndGlobals()) && CreateInstance() && CreateSurface(g.hwnd) && PickPhysicalDevice() &&
                    CreateDevice() && CreateSwapchain() && CreateFrameObjects() && CreateGeometryObjects();
    if (!ok) {
        const std::string error = g.error;
        DestroyAll();
        g.error = error;
        return false;
    }
    CreatePipelineCache(); // Fase 70
    g.active = true;
    g_prepare_open = true;
    return true;
}

// Fase 54b: marcador de etapa (0xFFFF0 + etapa) nos dois offsets: comecou e terminou.
void TailMarker(u32 phase) {
    if (g.write_marker) {
        const u32 marker = ((g.frame_serial & 0xFFFu) << 20) | (0xFFFF0u + phase);
        g.write_marker(g.command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g.markers.buffer, 0, marker);
        g.write_marker(g.command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g.markers.buffer, 4, marker);
    }
}

const char* TailPhaseName(u32 value) {
    switch (value) {
    case 0xFFFF1: return "end of game passes";
    case 0xFFFF2: return "tiny target readback";
    case 0xFFFF3: return "window quad";
    case 0xFFFF4: return "end of frame";
    default: return nullptr;
    }
}

// Fase 54: a fence do frame nao sinalizou no tempo. Na 4a vez seguida (~1 s), le os marcadores e diz
// qual draw a GPU comecou e nao terminou; se o dispositivo caiu, pede o relatorio de falha ao driver.
// Com g.mutex.
void NoteGpuTimeout() {
    ++g.hang_timeouts;
    if (g.hang_reported || g.hang_timeouts < 4) {
        return;
    }
    g.hang_reported = true;
    const VkResult status = vk.vkGetFenceStatus(g.device, g.in_flight);
    std::printf("[GPU HANG] frame %u did not finish within %.1f s (%s); %zu game draws recorded in it\n", g.frame_serial,
                g.hang_timeouts * 0.25, status == VK_ERROR_DEVICE_LOST ? "device LOST" : "GPU is still inside it",
                g.frame_draws.size());
    std::printf("[GPU HANG] rings: largest frame so far vertices %.1f MiB, indices %.1f MiB, constants %.1f MiB | frame being built %.1f / %.1f / %.1f MiB%s",
                g.peak_vertex_bytes / 1048576.0, g.peak_index_bytes / 1048576.0, g.peak_storage_bytes / 1048576.0, g.frame_vertex_bytes / 1048576.0,
                g.frame_index_bytes / 1048576.0, g.frame_storage_bytes / 1048576.0, "\n");
    std::printf("[GPU HANG] texture uploads: %u recorded at start of last frame (%llu staging bytes), %u with own submission afterward%s",
                g.staged_last_frame, static_cast<unsigned long long>(g.staged_bytes_last_frame), g.immediate_since_frame, "\n");
    if (g.write_marker && g.markers.mapped) {
        u32 started = 0, finished = 0;
        std::memcpy(&started, g.markers.mapped, 4);
        std::memcpy(&finished, g.markers.mapped + 4, 4);
        u32 serial = g.frame_serial & 0xFFFu;
        const std::vector<State::DrawInfo>* draws = &g.frame_draws;
        if ((started >> 20) == ((g.frame_serial - 1) & 0xFFFu)) { // Fase 54c: os marcadores sao do frame anterior
            serial = (g.frame_serial - 1) & 0xFFFu;
            draws = &g.previous_draws;
            std::printf("[GPU HANG] markers belong to PREVIOUS frame (%u, %zu game draws): that frame hung%s", g.frame_serial - 1,
                        draws->size(), "\n");
        }
        u32 first = (started >> 20) == serial ? started & 0xFFFFF : 0;
        u32 last_done = (finished >> 20) == serial ? finished & 0xFFFFF : 0;
        const State::TailInfo& t = g.tail;
        std::printf("[GPU HANG] end of frame: %u passes, %u feedback copies, %u readbacks, displayed target %ux%u format %u (0x%llx), "
                    "%u render targets (%u created this frame)%s",
                    t.passes, t.feedback_copies, t.readbacks, t.shown_w, t.shown_h, t.shown_format,
                    static_cast<unsigned long long>(t.shown_address), t.targets_total, t.targets_new, "\n");
        if (TailPhaseName(first) || TailPhaseName(last_done)) {
            std::printf("[GPU HANG] stages: last STARTED was \"%s\", last FINISHED was \"%s\"%s",
                        TailPhaseName(first) ? TailPhaseName(first) : "(game draw)",
                        TailPhaseName(last_done) ? TailPhaseName(last_done) : "(game draw)", "\n");
            first = TailPhaseName(first) ? static_cast<u32>(draws->size()) : first;
            last_done = TailPhaseName(last_done) ? static_cast<u32>(draws->size()) : last_done;
        }
        std::printf("[GPU HANG] markers: last draw STARTED was #%u, last FINISHED was #%u%s\n", first, last_done,
                    first == 0 ? " (no game draw started: hung earlier in start-of-frame copies/uploads)"
                    : last_done >= draws->size() ? " (all game draws finished: hung afterward)" : "");
        const u32 from = last_done + 1, to = std::max(first, from);
        for (u32 n = from; n <= to && n <= draws->size() && n < from + 8; ++n) {
            const State::DrawInfo& d = (*draws)[n - 1];
            std::printf("[GPU HANG]   draw #%u (queue %u): pair %016llx pipeline %016llx | %s %u %s x %u instances, base %d | "
                        "target %ux%u (%u colors, format %u) depth %ux%u | viewport %.0fx%.0f | %u images (%u render targets), %u buffers (%llu bytes)\n",
                        n, d.queue_index, static_cast<unsigned long long>(d.pair_key), static_cast<unsigned long long>(d.pipeline_key),
                        d.indexed ? "indexado" : "no indices", d.count, d.indexed ? (d.index_type == 32 ? "u32 indices" : "u16 indices") : "vertices",
                        d.instance_count, d.base_vertex, d.color_w, d.color_h, d.color_count, d.color_format, d.depth_w, d.depth_h, d.viewport_w,
                        d.viewport_h, d.image_count, d.target_images, d.buffer_count, static_cast<unsigned long long>(d.buffer_bytes));
            for (u32 i = 0; i < d.image_count && i < 4; ++i) {
                auto im = d.images[i];
                if (!im.is_target) {
                    if (const auto tex = g.textures.find(im.key); tex != g.textures.end()) {
                        im.w = tex->second.width;
                        im.h = tex->second.height;
                        im.levels = tex->second.levels;
                        im.depth = tex->second.depth;
                    } else {
                        im.w = im.h = 0; // textura branca / reserva
                    }
                }
                std::printf("[GPU HANG]     image binding %u: %s 0x%llx %ux%u format %u depth %u levels %u | shader declares type %u%s%s", im.binding,
                            im.is_target ? "ALVO" : "texture", static_cast<unsigned long long>(im.key), im.w, im.h, im.format, im.depth, im.levels,
                            im.view_type, im.array ? " (array view)" : "", "\n");
            }
            for (u32 i = 0; i < d.sampler_count && i < 4; ++i) {
                const auto& sm = d.samplers[i];
                std::printf("[GPU HANG]     sampler binding %u: wrap %u/%u point %u comparison %u border %u lod 0x%x filter 0x%x%s", sm.binding, sm.wrap_u,
                            sm.wrap_v, sm.point, sm.compare, sm.border, sm.lod, sm.filter, "\n");
            }
        }
    }
    if ((status == VK_ERROR_DEVICE_LOST || g.device_lost) && g.get_fault_info) {
        VkDeviceFaultCountsEXT counts{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
        if (g.get_fault_info(g.device, &counts, nullptr) == VK_SUCCESS) {
            std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
            std::vector<VkDeviceFaultVendorInfoEXT> vendor(counts.vendorInfoCount);
            VkDeviceFaultInfoEXT fault{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
            fault.pAddressInfos = addresses.data();
            fault.pVendorInfos = vendor.data();
            counts.vendorBinarySize = 0;
            const VkResult got = g.get_fault_info(g.device, &counts, &fault);
            if (got == VK_SUCCESS || got == VK_INCOMPLETE) {
                std::printf("[GPU HANG] driver report: %s\n", fault.description);
                for (const auto& a : addresses) {
                    std::printf("[GPU HANG]   address: type %d, 0x%llx (precision 0x%llx)\n", static_cast<int>(a.addressType),
                                static_cast<unsigned long long>(a.reportedAddress), static_cast<unsigned long long>(a.addressPrecision));
                }
                for (const auto& v : vendor) {
                    std::printf("[GPU HANG]   driver: %s (code 0x%llx, data 0x%llx)\n", v.description,
                                static_cast<unsigned long long>(v.vendorFaultCode), static_cast<unsigned long long>(v.vendorFaultData));
                }
            }
        }
    }
    std::fflush(stdout);
}

// Fase 59: o port nunca descartava textura. Cada fase traz ~500 (0,5 GB) e o teto era 4096: numa sessao
// longa a memoria de video enchia (o Windows passa a mover memoria entre a placa e a RAM: travadas longas)
// e, no teto, texturas novas saiam brancas. Agora, passou de 3000 texturas, de 2,5 GB ou de 85% do
// orcamento de video do processo, as que nenhum frame usou nos ultimos ~30 s sao destruidas (64 por frame,
// as mais antigas primeiro). Se o jogo voltar a usar uma, ela e lida de novo da memoria dele.
u64 g_textures_evicted = 0;
void EvictForgottenTextures() {
    static u32 last_check = 0;
    static bool over_video = false;
    if (!g.game_shaders || std::getenv("LD_NO_TEXTURE_EVICTION")) {
        return;
    }
    if (g.memory_budget && g.frame_serial - last_check >= 120) { // a consulta ao driver a cada ~2 s
        last_check = g.frame_serial;
        VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
        VkPhysicalDeviceMemoryProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &budget};
        vk.vkGetPhysicalDeviceMemoryProperties2(g.physical, &props);
        u64 used = 0, total = 0;
        for (u32 i = 0; i < props.memoryProperties.memoryHeapCount; ++i) {
            if (props.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                used += budget.heapUsage[i];
                total += budget.heapBudget[i];
            }
        }
        over_video = total && used > total / 100 * 85;
    }
    // TESTE (LD_EVICT_TEST=N): limite de N texturas e ~2 s sem uso, para exercitar o descarte numa rota curta
    static const u32 test_limit = std::getenv("LD_EVICT_TEST") ? static_cast<u32>(std::atoi(std::getenv("LD_EVICT_TEST"))) : 0;
    const bool over = test_limit ? g.textures.size() > test_limit : g.textures.size() > 3000 || g.texture_bytes > (2560ull << 20) || over_video;
    if (!over) {
        return;
    }
    const u32 kForgottenFrames = test_limit ? 120 : 1800; // ~30 s a 60 quadros/s
    // Quando nada pode ser descartado, evita varrer milhares de texturas de novo a cada quadro.
    static u32 last_empty_scan = 0;
    if (!test_limit && last_empty_scan && g.frame_serial - last_empty_scan < 8) return;
    std::vector<std::pair<u32, u64>> candidates; // (ultimo uso, chave)
    for (const auto& [key, texture] : g.textures) {
        if (key && texture.last_used + kForgottenFrames < g.frame_serial) {
            candidates.emplace_back(texture.last_used, key);
        }
    }
    if (candidates.empty()) {
        last_empty_scan = g.frame_serial;
        return;
    }
    const size_t count = std::min<size_t>(candidates.size(), 64);
    std::partial_sort(candidates.begin(), candidates.begin() + count, candidates.end());
    for (size_t i = 0; i < count; ++i) {
        const auto it = g.textures.find(candidates[i].second);
        State::Texture& texture = it->second;
        if (texture.set) {
            vk.vkFreeDescriptorSets(g.device, g.descriptor_pool, 1, &texture.set);
        }
        g.texture_bytes -= std::min(g.texture_bytes, texture.bytes);
        DestroyTextureObjects(texture);
        g.textures.erase(it);
        ++g_textures_evicted;
    }
}

// ---- 1.9.1: AMD FidelityFX FSR 1 (EASU + RCAS) na apresentacao ----
// Quando a imagem do jogo e menor que a area dela na janela (escala de renderizacao abaixo de 100%, ou janela maior que a
// resolucao de render), a ampliacao bilinear vira EASU (para uma imagem intermediaria do tamanho da saida) + RCAS (nitidez,
// direto na janela). SPIR-V em fsr1_spv.h (tools/shaders/gerar_fsr1.py).
namespace {
std::atomic<int> g_active_upscaler{0};
std::atomic<int> g_active_aa{0};
std::atomic<int> g_upscaler{0};       // 0 = bilinear, 1 = FSR 1
std::atomic<float> g_fsr_sharpness{0.25f}; // em "stops" (0 = maxima)

struct FsrState {
    bool tried = false, ok = false;
    VkShaderModule vert = VK_NULL_HANDLE, easu_fs = VK_NULL_HANDLE, rcas_fs = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline easu = VK_NULL_HANDLE, rcas = VK_NULL_HANDLE, rcas_rt = VK_NULL_HANDLE;
    VkFormat rcas_format = VK_FORMAT_UNDEFINED;
    VkDescriptorSet easu_set = VK_NULL_HANDLE, rcas_set = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    u32 width = 0, height = 0;
} g_fsr;

struct FsrPush {
    u32 con[4][4];
    float origin[2];
};

VkShaderModule FsrModule(const u32* code, size_t bytes) {
    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = bytes;
    info.pCode = code;
    VkShaderModule module = VK_NULL_HANDLE;
    return vk.vkCreateShaderModule(g.device, &info, nullptr, &module) == VK_SUCCESS ? module : VK_NULL_HANDLE;
}

VkPipeline FsrPipeline(VkShaderModule fragment, VkFormat format, VkShaderModule vert = VK_NULL_HANDLE,
                       VkPipelineLayout layout = VK_NULL_HANDLE, u32 count = 1, const VkFormat* formats = nullptr) {
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vert ? vert : g_fsr.vert,
                 "main"};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fragment, "main"};
    VkPipelineVertexInputStateCreateInfo vertex{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState attachment[4]{};
    for (auto& a : attachment) {
        a.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    }
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = count;
    blend.pAttachments = attachment;
    const VkDynamicState dynamic_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamic_states;
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.colorAttachmentCount = count;
    rendering.pColorAttachmentFormats = formats ? formats : &format;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.pNext = &rendering;
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vertex;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = layout ? layout : g_fsr.layout;
    VkPipeline pipeline = VK_NULL_HANDLE;
    return vk.vkCreateGraphicsPipelines(g.device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) == VK_SUCCESS ? pipeline : VK_NULL_HANDLE;
}

// Pipelines, layout e descriptor sets (uma vez); o RCAS e refeito se o formato da janela mudar.
bool EnsureFsr() {
    if (!g_fsr.tried) {
        g_fsr.tried = true;
        g_fsr.vert = FsrModule(kFullscreenVert, sizeof(kFullscreenVert));
        g_fsr.easu_fs = FsrModule(kFsr1EasuFrag, sizeof(kFsr1EasuFrag));
        g_fsr.rcas_fs = FsrModule(kFsr1RcasFrag, sizeof(kFsr1RcasFrag));
        VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FsrPush)};
        VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout.setLayoutCount = 1;
        layout.pSetLayouts = &g.set_layout;
        layout.pushConstantRangeCount = 1;
        layout.pPushConstantRanges = &range;
        VkDescriptorSet sets[2]{};
        const VkDescriptorSetLayout set_layouts[2] = {g.set_layout, g.set_layout};
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.descriptorPool = g.descriptor_pool;
        allocate.descriptorSetCount = 2;
        allocate.pSetLayouts = set_layouts;
        g_fsr.ok = g_fsr.vert && g_fsr.easu_fs && g_fsr.rcas_fs &&
                   vk.vkCreatePipelineLayout(g.device, &layout, nullptr, &g_fsr.layout) == VK_SUCCESS &&
                   vk.vkAllocateDescriptorSets(g.device, &allocate, sets) == VK_SUCCESS;
        g_fsr.easu_set = sets[0];
        g_fsr.rcas_set = sets[1];
        if (g_fsr.ok) {
            g_fsr.easu = FsrPipeline(g_fsr.easu_fs, VK_FORMAT_R8G8B8A8_UNORM);
            g_fsr.rcas_rt = FsrPipeline(g_fsr.rcas_fs, VK_FORMAT_R8G8B8A8_UNORM);
            g_fsr.ok = g_fsr.easu != VK_NULL_HANDLE;
        }
        std::printf("[FSR] AMD FidelityFX FSR 1: %s\n", g_fsr.ok ? "ready" : "FAILED (bilinear instead)");
    }
    if (g_fsr.ok && g_fsr.rcas_format != g.window_format) {
        if (g_fsr.rcas) {
            vk.vkDestroyPipeline(g.device, g_fsr.rcas, nullptr);
        }
        g_fsr.rcas = FsrPipeline(g_fsr.rcas_fs, g.window_format);
        g_fsr.rcas_format = g.window_format;
        g_fsr.ok = g_fsr.rcas != VK_NULL_HANDLE;
    }
    return g_fsr.ok;
}

// Imagem intermediaria (saida do EASU) do tamanho da imagem do jogo na janela.
bool EnsureFsrImage(u32 width, u32 height) {
    if (g_fsr.image && g_fsr.width == width && g_fsr.height == height) {
        return true;
    }
    if (g_fsr.view) vk.vkDestroyImageView(g.device, g_fsr.view, nullptr);
    if (g_fsr.image) vk.vkDestroyImage(g.device, g_fsr.image, nullptr);
    if (g_fsr.memory) vk.vkFreeMemory(g.device, g_fsr.memory, nullptr);
    g_fsr.view = VK_NULL_HANDLE;
    g_fsr.image = VK_NULL_HANDLE;
    g_fsr.memory = VK_NULL_HANDLE;
    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_R8G8B8A8_UNORM;
    image.extent = {width, height, 1};
    image.mipLevels = 1;
    image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (vk.vkCreateImage(g.device, &image, nullptr, &g_fsr.image) != VK_SUCCESS) {
        g_fsr.image = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements needs{};
    vk.vkGetImageMemoryRequirements(g.device, g_fsr.image, &needs);
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = needs.size;
    allocate.memoryTypeIndex = FindMemoryType(needs);
    if (allocate.memoryTypeIndex == UINT32_MAX || vk.vkAllocateMemory(g.device, &allocate, nullptr, &g_fsr.memory) != VK_SUCCESS ||
        vk.vkBindImageMemory(g.device, g_fsr.image, g_fsr.memory, 0) != VK_SUCCESS) {
        vk.vkDestroyImage(g.device, g_fsr.image, nullptr);
        g_fsr.image = VK_NULL_HANDLE;
        return false;
    }
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = g_fsr.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = VK_FORMAT_R8G8B8A8_UNORM;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vk.vkCreateImageView(g.device, &view, nullptr, &g_fsr.view) != VK_SUCCESS) {
        g_fsr.view = VK_NULL_HANDLE;
        return false;
    }
    g_fsr.width = width;
    g_fsr.height = height;
    VkDescriptorImageInfo info{g.sampler, g_fsr.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = g_fsr.rcas_set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    vk.vkUpdateDescriptorSets(g.device, 1, &write, 0, nullptr);
    return true;
}

// EASU: imagem do jogo -> intermediaria (fora de qualquer passagem de render). Devolve se o RCAS deve ser usado.
void PointRcas(VkImageView view);

bool FsrEasuPass(VkImageView source, u32 in_w, u32 in_h, u32 out_w, u32 out_h) {
    if (!out_w || !out_h || out_w < in_w || out_h < in_h || (out_w == in_w && out_h == in_h) || !EnsureFsr() ||
        !EnsureFsrImage(out_w, out_h)) {
        return false;
    }
    VkDescriptorImageInfo info{g.sampler, source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = g_fsr.easu_set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    vk.vkUpdateDescriptorSets(g.device, 1, &write, 0, nullptr);
    Transition(g.command, g_fsr.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = g_fsr.view;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea = {{0, 0}, {out_w, out_h}};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &color;
    vk.vkCmdBeginRendering(g.command, &rendering);
    const VkViewport viewport{0.0f, 0.0f, static_cast<float>(out_w), static_cast<float>(out_h), 0.0f, 1.0f};
    const VkRect2D scissor{{0, 0}, {out_w, out_h}};
    vk.vkCmdBindPipeline(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, g_fsr.easu);
    vk.vkCmdSetViewport(g.command, 0, 1, &viewport);
    vk.vkCmdSetScissor(g.command, 0, 1, &scissor);
    FsrPush push{};
    const float iw = static_cast<float>(in_w), ih = static_cast<float>(in_h), ow = static_cast<float>(out_w), oh = static_cast<float>(out_h);
    // FsrEasuCon (ffx_fsr1.h): a imagem inteira e a area renderizada
    const float c[16] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f,
                         1.0f / iw, 1.0f / ih, 1.0f / iw, -1.0f / ih,
                         -1.0f / iw, 2.0f / ih, 1.0f / iw, 2.0f / ih,
                         0.0f, 4.0f / ih, 0.0f, 0.0f};
    for (int i = 0; i < 16; ++i) {
        push.con[i / 4][i % 4] = (i >= 14) ? 0u : FloatBits(c[i]);
    }
    vk.vkCmdPushConstants(g.command, g_fsr.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    vk.vkCmdBindDescriptorSets(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, g_fsr.layout, 0, 1, &g_fsr.easu_set, 0, nullptr);
    vk.vkCmdDraw(g.command, 3, 1, 0, 0);
    vk.vkCmdEndRendering(g.command);
    Transition(g.command, g_fsr.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    PointRcas(g_fsr.view);
    return true;
}

// Imagem que o RCAS le (a saida do EASU, ou a do TAA quando nao ha ampliacao).
void PointRcas(VkImageView view) {
    VkDescriptorImageInfo info{g.sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = g_fsr.rcas_set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    vk.vkUpdateDescriptorSets(g.device, 1, &write, 0, nullptr);
}

// RCAS: intermediaria -> destino (janela ou RT intermediaria), na area (x, y, w, h).
void FsrRcasDraw(float x, float y, float w, float h, VkPipeline target_pipeline = VK_NULL_HANDLE) {
    const VkViewport viewport{x, y, w, h, 0.0f, 1.0f};
    const VkRect2D scissor{{static_cast<s32>(x), static_cast<s32>(y)}, {static_cast<u32>(w), static_cast<u32>(h)}};
    vk.vkCmdBindPipeline(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, target_pipeline ? target_pipeline : g_fsr.rcas);
    vk.vkCmdSetViewport(g.command, 0, 1, &viewport);
    vk.vkCmdSetScissor(g.command, 0, 1, &scissor);
    FsrPush push{};
    push.con[0][0] = FloatBits(std::exp2(-std::max(0.0f, g_fsr_sharpness.load(std::memory_order_relaxed)))); // FsrRcasCon
    push.origin[0] = x;
    push.origin[1] = y;
    vk.vkCmdPushConstants(g.command, g_fsr.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    vk.vkCmdBindDescriptorSets(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, g_fsr.layout, 0, 1, &g_fsr.rcas_set, 0, nullptr);
    vk.vkCmdDraw(g.command, 3, 1, 0, 0);
}

// ---- 1.9.1: anti-aliasing temporal (TAA) ----
// O jogo desenha cada quadro com as matrizes de projecao deslocadas menos de um pixel (hle_gnm PatchProjection, Halton
// 2/3 de 16 posicoes) e esta passagem mistura a imagem do quadro com o historico, reprojetado pela profundidade da cena e
// pelas cameras deste quadro e do anterior (taa.frag). A camera da cena e a profundidade vem dos desenhos com o buffer de
// camera nos alvos da tela (NoteSceneCamera): a que mais desenhou no quadro.
std::atomic<int> g_aa_mode{0}; // 0 = nenhum, 1 = TAA, 2 = espacial
std::atomic<float> g_jitter_x{0.0f}, g_jitter_y{0.0f};
std::mutex g_scene_mutex;
struct SceneCamera {
    float m[16];
    u64 depth;
    u32 draws;
};
std::vector<SceneCamera> g_scene_cameras; // deste quadro
// 4.0: a ultima camera escolhida e onde a imagem foi mostrada (nomes dos jogadores do multiplayer)
std::mutex g_view_mutex;
float g_view_proj[16] = {};
float g_view_rect[4] = {}, g_view_extent[2] = {};
bool g_view_valid = false;

struct OwnImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkFormat format = VK_FORMAT_UNDEFINED;
    u32 width = 0, height = 0;
};

void DestroyOwnImage(OwnImage& image) {
    if (image.view) vk.vkDestroyImageView(g.device, image.view, nullptr);
    if (image.image) vk.vkDestroyImage(g.device, image.image, nullptr);
    if (image.memory) vk.vkFreeMemory(g.device, image.memory, nullptr);
    image = OwnImage{};
}

bool EnsureOwnImage(OwnImage& image, u32 width, u32 height, VkFormat format, VkImageUsageFlags usage) {
    if (image.image && image.width == width && image.height == height && image.format == format) {
        return true;
    }
    DestroyOwnImage(image);
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {width, height, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    if (vk.vkCreateImage(g.device, &info, nullptr, &image.image) != VK_SUCCESS) {
        image.image = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements needs{};
    vk.vkGetImageMemoryRequirements(g.device, image.image, &needs);
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = needs.size;
    allocate.memoryTypeIndex = FindMemoryType(needs);
    if (allocate.memoryTypeIndex == UINT32_MAX || vk.vkAllocateMemory(g.device, &allocate, nullptr, &image.memory) != VK_SUCCESS ||
        vk.vkBindImageMemory(g.device, image.image, image.memory, 0) != VK_SUCCESS) {
        DestroyOwnImage(image);
        return false;
    }
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = image.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = format;
    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vk.vkCreateImageView(g.device, &view, nullptr, &image.view) != VK_SUCCESS) {
        image.view = VK_NULL_HANDLE;
        DestroyOwnImage(image);
        return false;
    }
    image.width = width;
    image.height = height;
    image.format = format;
    return true;
}

void MoveOwnImage(OwnImage& image, VkImageLayout to) {
    if (image.layout != to) {
        Transition(g.command, image.image, VK_IMAGE_ASPECT_COLOR_BIT, image.layout, to);
        image.layout = to;
    }
}

struct TaaState {
    bool tried = false, ok = false;
    VkShaderModule vert = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkSampler nearest = VK_NULL_HANDLE;
    VkDescriptorSet sets[2]{};         // entradas da passagem que escreve na imagem i
    VkDescriptorSet present_sets[2]{}; // a imagem i para a janela / FSR (layout do pipeline base)
    VkImage images[2]{};
    VkDeviceMemory memory[2]{};
    VkImageView views[2]{};
    VkImageLayout layouts[2] = {VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED};
    u32 width = 0, height = 0, current = 0;
    bool history_valid = false, have_previous = false;
    double previous[16]{};
    u64 frame = 0;
    OwnImage depth_copy[2];     // profundidade de cada quadro (R32F): a anterior mostra quem se moveu sozinho
    bool depth_valid[2] = {};
} g_taa;

struct TaaPush {
    float reproject[16];
    float size[4];
    float params[4];
    float depth_scale[4];
    float camera[4]; // P22 e P32 deste quadro e do anterior (distancia a partir da profundidade)
};

bool Invert4(const double m[16], double out[16]) {
    double inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (!(std::fabs(det) > 1e-30)) {
        return false;
    }
    for (int i = 0; i < 16; ++i) {
        out[i] = inv[i] / det;
    }
    return true;
}

float Halton(u32 index, u32 base) {
    float f = 1.0f, r = 0.0f;
    for (u32 i = index; i > 0; i /= base) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(i % base);
    }
    return r;
}


// Camera do quadro (a que mais desenhou nos alvos da tela), alvo de profundidade e a reprojecao para o quadro anterior.
// Uma vez por quadro, antes do TAA / FSR 2-4 / DLSS.
struct FrameTemporal {
    bool camera = false, reprojected = false;
    State::RenderTarget* depth = nullptr; // nao nulo = ha profundidade (view / tamanho abaixo)
    VkImageView depth_view = VK_NULL_HANDLE;
    VkImage depth_image = VK_NULL_HANDLE;
    VkFormat depth_format = VK_FORMAT_UNDEFINED;
    u32 depth_w = 0, depth_h = 0;
    float reproject[16]{};
    float fov_y = 0.0f;
    float p22 = 0.0f, p32 = 0.0f, prev_p22 = 0.0f, prev_p32 = 0.0f; // distancia = P32 / (profundidade - P22)
    bool prev_camera = false;
} g_frame_temporal;
float g_prev_p22 = 0.0f, g_prev_p32 = 0.0f;
double g_previous_camera[16]{};
bool g_have_previous_camera = false;
u64 g_previous_camera_frame = 0;
u32 g_previous_depth_w = 0, g_previous_depth_h = 0;

// 2.0: copia da profundidade da CENA. Depois de desenhar o cenario o jogo limpa o buffer de profundidade para o HUD 3D
// (rostos, pecas): no fim do quadro ele so tem o HUD, e o TAA / FSR reprojetavam tudo como se fosse ceu - certo parado,
// errado andando (sombras e texturas tremendo). A copia e tirada na primeira limpeza depois do cenario (DrawFrame).
struct DepthSnapshot {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE; // so profundidade, para amostrar
    VkFormat format = VK_FORMAT_UNDEFINED;
    u32 width = 0, height = 0;
    u64 address = 0;
    bool valid = false; // tirada neste quadro
} g_depth_snap;

// Endereco da profundidade da camera que mais desenhou ate agora no quadro (sem consumir a lista).
u64 PeekSceneDepth() {
    std::lock_guard lock(g_scene_mutex);
    u64 address = 0;
    u32 best = 0;
    for (const SceneCamera& c : g_scene_cameras) {
        if (c.draws > best) {
            best = c.draws;
            address = c.depth;
        }
    }
    return address;
}

bool EnsureDepthSnapshot(const State::RenderTarget* target) {
    if (g_depth_snap.image && g_depth_snap.width == target->width && g_depth_snap.height == target->height &&
        g_depth_snap.format == target->format) {
        return true;
    }
    if (g_depth_snap.view) vk.vkDestroyImageView(g.device, g_depth_snap.view, nullptr);
    if (g_depth_snap.image) vk.vkDestroyImage(g.device, g_depth_snap.image, nullptr);
    if (g_depth_snap.memory) vk.vkFreeMemory(g.device, g_depth_snap.memory, nullptr);
    g_depth_snap = DepthSnapshot{};
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = target->format;
    info.extent = {target->width, target->height, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (vk.vkCreateImage(g.device, &info, nullptr, &g_depth_snap.image) != VK_SUCCESS) {
        g_depth_snap.image = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements needs{};
    vk.vkGetImageMemoryRequirements(g.device, g_depth_snap.image, &needs);
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = needs.size;
    allocate.memoryTypeIndex = FindMemoryType(needs);
    if (allocate.memoryTypeIndex == UINT32_MAX || vk.vkAllocateMemory(g.device, &allocate, nullptr, &g_depth_snap.memory) != VK_SUCCESS ||
        vk.vkBindImageMemory(g.device, g_depth_snap.image, g_depth_snap.memory, 0) != VK_SUCCESS) {
        return false;
    }
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = g_depth_snap.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = target->format;
    view.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    if (vk.vkCreateImageView(g.device, &view, nullptr, &g_depth_snap.view) != VK_SUCCESS) {
        g_depth_snap.view = VK_NULL_HANDLE;
        return false;
    }
    g_depth_snap.width = target->width;
    g_depth_snap.height = target->height;
    g_depth_snap.format = target->format;
    return true;
}

void SnapshotSceneDepth(State::RenderTarget* target) {
    if (!EnsureDepthSnapshot(target)) {
        return;
    }
    TransitionTarget(target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const VkImageAspectFlags whole = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    Transition(g.command, g_depth_snap.image, whole, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    region.extent = {target->width, target->height, 1};
    vk.vkCmdCopyImage(g.command, target->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_depth_snap.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      1, &region);
    Transition(g.command, g_depth_snap.image, whole, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    g_depth_snap.address = target->address;
    g_depth_snap.valid = true;
    static bool logged = false;
    if (!logged) {
        logged = true;
        std::printf("[TAA] scene depth saved before the game clears it for the HUD (%ux%u)\n", target->width, target->height);
    }
}

void UpdateFrameTemporal() {
    SceneCamera camera{};
    bool have = false;
    {
        std::lock_guard lock(g_scene_mutex);
        for (const SceneCamera& c : g_scene_cameras) {
            if (c.draws > camera.draws) {
                camera = c;
                have = true;
            }
        }
        static const bool camera_debug = std::getenv("LD_MP_DEBUG") != nullptr; // 4.0: diagnostico dos nomes do multiplayer
        static u64 camera_frames = 0;
        if (camera_debug && ++camera_frames % 300 == 0) {
            for (const SceneCamera& c : g_scene_cameras) {
                std::printf("[MP] camera candidata: %u desenhos, prof %llx | w %.3f %.3f %.3f %.3f | t %.3f %.3f %.3f\n", c.draws,
                            static_cast<unsigned long long>(c.depth), c.m[3], c.m[7], c.m[11], c.m[15], c.m[12], c.m[13], c.m[14]);
            }
        }
        g_scene_cameras.clear();
    }
    g_frame_temporal = FrameTemporal{};
    if (!have) {
        g_have_previous_camera = false;
        return;
    }
    const bool adjacent_camera = g_have_previous_camera && g_previous_camera_frame + 1 == g.frame_serial;
    {
        std::lock_guard lock(g_view_mutex);
        std::memcpy(g_view_proj, camera.m, sizeof(g_view_proj));
        g_view_valid = true;
    }
    g_frame_temporal.camera = true;
    {   // projecao D3D (vetor-linha): coluna w = eixo z da vista; coluna z = P22 * coluna w (+ P32 na translacao)
        const float* m = camera.m;
        const float ww = m[3] * m[3] + m[7] * m[7] + m[11] * m[11];
        const float p22 = ww > 0.0f ? (m[2] * m[3] + m[6] * m[7] + m[10] * m[11]) / ww : 0.0f;
        g_frame_temporal.p22 = p22;
        g_frame_temporal.p32 = m[14] - m[15] * p22;
        g_frame_temporal.prev_p22 = g_prev_p22;
        g_frame_temporal.prev_p32 = g_prev_p32;
        g_frame_temporal.prev_camera = adjacent_camera;
        g_prev_p22 = g_frame_temporal.p22;
        g_prev_p32 = g_frame_temporal.p32;
    }
    {   // a cada 600 quadros: de onde veio a profundidade dos passes temporais
        static u64 calls = 0, from_copy = 0;
        ++calls;
        from_copy += g_depth_snap.valid && g_depth_snap.address == camera.depth;
        if (calls % 600 == 0) {
            std::printf("[TAA] depth from the copy taken before the HUD clear in %llu of the last 600 frames (scene depth 0x%llx, copy 0x%llx)\n",
                        static_cast<unsigned long long>(from_copy), static_cast<unsigned long long>(camera.depth),
                        static_cast<unsigned long long>(g_depth_snap.address));
            from_copy = 0;
        }
    }
    if (g_depth_snap.valid && g_depth_snap.address == camera.depth) {
        // a copia tirada antes da limpeza do HUD (ja em SHADER_READ_ONLY)
        if (const auto found = g.target_by_address.find(camera.depth); found != g.target_by_address.end()) {
            g_frame_temporal.depth = found->second;
            g_frame_temporal.depth_view = g_depth_snap.view;
            g_frame_temporal.depth_image = g_depth_snap.image;
            g_frame_temporal.depth_format = g_depth_snap.format;
            g_frame_temporal.depth_w = g_depth_snap.width;
            g_frame_temporal.depth_h = g_depth_snap.height;
        }
    } else if (const auto found = g.target_by_address.find(camera.depth); found != g.target_by_address.end() && found->second->depth &&
                                                                         found->second->sample_view &&
                                                                         found->second->layout != VK_IMAGE_LAYOUT_UNDEFINED) {
        g_frame_temporal.depth = found->second;
        g_frame_temporal.depth_view = found->second->sample_view;
        g_frame_temporal.depth_image = found->second->image;
        g_frame_temporal.depth_format = found->second->format;
        g_frame_temporal.depth_w = found->second->width;
        g_frame_temporal.depth_h = found->second->height;
        TransitionTarget(found->second, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    g_depth_snap.valid = false;
    if (g.native_boot_raster.load(std::memory_order_relaxed) && g_frame_temporal.depth && camera.draws >= 24) {
        // As logos tambem usam uma camera, mas tem poucos desenhos. A cena 3D tem profundidade e varios objetos.
        g.native_boot_raster = false;
    }
    const float p11 = std::sqrt(camera.m[1] * camera.m[1] + camera.m[5] * camera.m[5] + camera.m[9] * camera.m[9]);
    g_frame_temporal.fov_y = p11 > 0.0f ? 2.0f * std::atan(1.0f / p11) : 0.0f;
    double now[16], inverse[16];
    for (int i = 0; i < 16; ++i) {
        now[i] = camera.m[i];
    }
    if (g_frame_temporal.depth && adjacent_camera && g_previous_depth_w == g_frame_temporal.depth_w &&
        g_previous_depth_h == g_frame_temporal.depth_h && Invert4(now, inverse)) {
        // vetor-linha (o jogo faz posicao * matriz): recorte anterior = ndc * inverse(atual) * anterior
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                double sum = 0.0;
                for (int k = 0; k < 4; ++k) {
                    sum += inverse[r * 4 + k] * g_previous_camera[k * 4 + c];
                }
                g_frame_temporal.reproject[r * 4 + c] = static_cast<float>(sum);
            }
        }
        g_frame_temporal.reprojected = true;
    }
    std::memcpy(g_previous_camera, now, sizeof(now));
    g_have_previous_camera = g_frame_temporal.depth != nullptr;
    g_previous_depth_w = g_frame_temporal.depth_w;
    g_previous_depth_h = g_frame_temporal.depth_h;
    g_previous_camera_frame = g.frame_serial;
}

// Deslocamento do proximo quadro (Halton 2 / 3) em pixels do render e em NDC (o que o hle soma na projecao). Mesma
// convencao do FSR: NDC x += 2 * px / largura, NDC y -= 2 * py / altura (Y do recorte para cima).
float g_jitter_px_x = 0.0f, g_jitter_px_y = 0.0f; // o do quadro que esta sendo apresentado (depois: o do proximo)
u64 g_jitter_index = 0;

void SetNextJitter(u32 phases, u32 render_w, u32 render_h) {
    const u32 phase = static_cast<u32>(g_jitter_index++ % std::max(phases, 1u)) + 1;
    g_jitter_px_x = Halton(phase, 2) - 0.5f;
    g_jitter_px_y = Halton(phase, 3) - 0.5f;
    g_jitter_x = 2.0f * g_jitter_px_x / static_cast<float>(std::max(render_w, 1u));
    g_jitter_y = -2.0f * g_jitter_px_y / static_cast<float>(std::max(render_h, 1u));
}

void ClearJitter() {
    g_jitter_px_x = g_jitter_px_y = 0.0f;
    g_jitter_x = 0.0f;
    g_jitter_y = 0.0f;
}

bool EnsureTaa() {
    if (g_taa.tried) {
        return g_taa.ok;
    }
    g_taa.tried = true;
    g_taa.vert = FsrModule(kFullscreenVert, sizeof(kFullscreenVert));
    g_taa.fs = FsrModule(kTaaFrag, sizeof(kTaaFrag));
    VkDescriptorSetLayoutBinding bindings[4]{};
    for (u32 i = 0; i < 4; ++i) {
        bindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo set_layout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set_layout.bindingCount = 4;
    set_layout.pBindings = bindings;
    VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 10};
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets = 4;
    pool.poolSizeCount = 1;
    pool.pPoolSizes = &pool_size;
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.magFilter = sampler.minFilter = VK_FILTER_NEAREST;
    sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(TaaPush)};
    bool ok = g_taa.vert && g_taa.fs && vk.vkCreateDescriptorSetLayout(g.device, &set_layout, nullptr, &g_taa.set_layout) == VK_SUCCESS &&
              vk.vkCreateDescriptorPool(g.device, &pool, nullptr, &g_taa.pool) == VK_SUCCESS &&
              vk.vkCreateSampler(g.device, &sampler, nullptr, &g_taa.nearest) == VK_SUCCESS;
    if (ok) {
        VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout.setLayoutCount = 1;
        layout.pSetLayouts = &g_taa.set_layout;
        layout.pushConstantRangeCount = 1;
        layout.pPushConstantRanges = &range;
        const VkDescriptorSetLayout layouts[4] = {g_taa.set_layout, g_taa.set_layout, g.set_layout, g.set_layout};
        VkDescriptorSet sets[4]{};
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.descriptorPool = g_taa.pool;
        allocate.descriptorSetCount = 4;
        allocate.pSetLayouts = layouts;
        ok = vk.vkCreatePipelineLayout(g.device, &layout, nullptr, &g_taa.layout) == VK_SUCCESS &&
             vk.vkAllocateDescriptorSets(g.device, &allocate, sets) == VK_SUCCESS;
        g_taa.sets[0] = sets[0];
        g_taa.sets[1] = sets[1];
        g_taa.present_sets[0] = sets[2];
        g_taa.present_sets[1] = sets[3];
    }
    if (ok) {
        const VkFormat formats[2] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32_SFLOAT}; // + copia da profundidade
        g_taa.pipeline = FsrPipeline(g_taa.fs, formats[0], g_taa.vert, g_taa.layout, 2, formats);
        ok = g_taa.pipeline != VK_NULL_HANDLE;
    }
    g_taa.ok = ok;
    std::printf("[TAA] temporal anti-aliasing: %s\n", ok ? "ready" : "FAILED (off)");
    return ok;
}

bool EnsureTaaImages(u32 width, u32 height) {
    if (g_taa.images[0] && g_taa.width == width && g_taa.height == height) {
        return true;
    }
    for (u32 i = 0; i < 2; ++i) {
        if (g_taa.views[i]) vk.vkDestroyImageView(g.device, g_taa.views[i], nullptr);
        if (g_taa.images[i]) vk.vkDestroyImage(g.device, g_taa.images[i], nullptr);
        if (g_taa.memory[i]) vk.vkFreeMemory(g.device, g_taa.memory[i], nullptr);
        g_taa.views[i] = VK_NULL_HANDLE;
        g_taa.images[i] = VK_NULL_HANDLE;
        g_taa.memory[i] = VK_NULL_HANDLE;
        g_taa.layouts[i] = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    g_taa.history_valid = false;
    g_taa.width = g_taa.height = 0;
    for (u32 i = 0; i < 2; ++i) {
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        image.extent = {width, height, 1};
        image.mipLevels = 1;
        image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (vk.vkCreateImage(g.device, &image, nullptr, &g_taa.images[i]) != VK_SUCCESS) {
            g_taa.images[i] = VK_NULL_HANDLE;
            return false;
        }
        VkMemoryRequirements needs{};
        vk.vkGetImageMemoryRequirements(g.device, g_taa.images[i], &needs);
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = needs.size;
        allocate.memoryTypeIndex = FindMemoryType(needs);
        if (allocate.memoryTypeIndex == UINT32_MAX || vk.vkAllocateMemory(g.device, &allocate, nullptr, &g_taa.memory[i]) != VK_SUCCESS ||
            vk.vkBindImageMemory(g.device, g_taa.images[i], g_taa.memory[i], 0) != VK_SUCCESS) {
            return false;
        }
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = g_taa.images[i];
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vk.vkCreateImageView(g.device, &view, nullptr, &g_taa.views[i]) != VK_SUCCESS) {
            g_taa.views[i] = VK_NULL_HANDLE;
            return false;
        }
        VkDescriptorImageInfo info{g.sampler, g_taa.views[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = g_taa.present_sets[i];
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo = &info;
        vk.vkUpdateDescriptorSets(g.device, 1, &write, 0, nullptr);
    }
    g_taa.width = width;
    g_taa.height = height;
    return true;
}

// Passagem do TAA (fora de qualquer passagem de render). Devolve a imagem resultante (view + set para a janela) ou falso
// (TAA desligado / falhou: a janela usa a imagem do jogo como antes). Tambem escolhe o deslocamento do proximo quadro.
bool TaaPass(State::RenderTarget* shown, VkImageView* out_view, VkDescriptorSet* out_set) {
    if (g_aa_mode.load(std::memory_order_relaxed) != 1 || !shown || !g_frame_temporal.depth ||
        GameMenuPaused() || !EnsureTaa() || !EnsureTaaImages(shown->width, shown->height)) {
        g_taa.history_valid = false;
        return false;
    }
    const u32 out = g_taa.current ^ 1, past = g_taa.current;
    State::RenderTarget* depth = g_frame_temporal.depth;
    TaaPush push{};
    std::memcpy(push.reproject, g_frame_temporal.reproject, sizeof(push.reproject));
    const bool reprojected = g_frame_temporal.reprojected;
    push.size[0] = static_cast<float>(shown->width);
    push.size[1] = static_cast<float>(shown->height);
    push.size[2] = 1.0f / push.size[0];
    push.size[3] = 1.0f / push.size[1];
    push.params[0] = g_taa.history_valid ? 1.0f : 0.0f;
    push.params[1] = reprojected ? 1.0f : 0.0f;
    push.params[2] = 0.08f; // 2.0: um pouco mais de historico (mais estavel)
    push.depth_scale[0] = depth ? static_cast<float>(shown->width) / static_cast<float>(g_frame_temporal.depth_w) : 1.0f;
    push.depth_scale[1] = depth ? static_cast<float>(shown->height) / static_cast<float>(g_frame_temporal.depth_h) : 1.0f;
    const VkImageUsageFlags copy_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!EnsureOwnImage(g_taa.depth_copy[0], shown->width, shown->height, VK_FORMAT_R32_SFLOAT, copy_usage) ||
        !EnsureOwnImage(g_taa.depth_copy[1], shown->width, shown->height, VK_FORMAT_R32_SFLOAT, copy_usage)) {
        return false;
    }
    const bool prev_depth = reprojected && g_frame_temporal.prev_camera && g_taa.depth_valid[past] && g_taa.history_valid;
    push.params[3] = prev_depth ? 1.0f : 0.0f;
    push.camera[0] = g_frame_temporal.p22;
    push.camera[1] = g_frame_temporal.p32;
    push.camera[2] = g_frame_temporal.prev_p22;
    push.camera[3] = g_frame_temporal.prev_p32;
    MoveOwnImage(g_taa.depth_copy[past], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    if (g_taa.layouts[past] != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        Transition(g.command, g_taa.images[past], VK_IMAGE_ASPECT_COLOR_BIT, g_taa.layouts[past], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        g_taa.layouts[past] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    VkDescriptorImageInfo infos[4] = {
        {g.sampler, shown->raw_view ? shown->raw_view : shown->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {g.sampler, g_taa.views[past], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {g_taa.nearest, depth ? g_frame_temporal.depth_view : g_taa.views[past], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {g_taa.nearest, g_taa.depth_copy[past].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkWriteDescriptorSet writes[4]{};
    for (u32 i = 0; i < 4; ++i) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = g_taa.sets[out];
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &infos[i];
    }
    vk.vkUpdateDescriptorSets(g.device, 4, writes, 0, nullptr);
    Transition(g.command, g_taa.images[out], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    g_taa.depth_copy[out].layout = VK_IMAGE_LAYOUT_UNDEFINED;
    MoveOwnImage(g_taa.depth_copy[out], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo color[2]{};
    for (u32 i = 0; i < 2; ++i) {
        color[i] = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color[i].imageView = i ? g_taa.depth_copy[out].view : g_taa.views[out];
        color[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color[i].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea = {{0, 0}, {shown->width, shown->height}};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 2;
    rendering.pColorAttachments = color;
    vk.vkCmdBeginRendering(g.command, &rendering);
    const VkViewport viewport{0.0f, 0.0f, push.size[0], push.size[1], 0.0f, 1.0f};
    const VkRect2D scissor{{0, 0}, {shown->width, shown->height}};
    vk.vkCmdBindPipeline(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, g_taa.pipeline);
    vk.vkCmdSetViewport(g.command, 0, 1, &viewport);
    vk.vkCmdSetScissor(g.command, 0, 1, &scissor);
    vk.vkCmdPushConstants(g.command, g_taa.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    vk.vkCmdBindDescriptorSets(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, g_taa.layout, 0, 1, &g_taa.sets[out], 0, nullptr);
    vk.vkCmdDraw(g.command, 3, 1, 0, 0);
    vk.vkCmdEndRendering(g.command);
    Transition(g.command, g_taa.images[out], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    g_taa.layouts[out] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    MoveOwnImage(g_taa.depth_copy[out], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    g_taa.depth_valid[out] = reprojected;
    g_taa.current = out;
    g_taa.history_valid = true;
    SetNextJitter(16, shown->width, shown->height); // TAA x16
    *out_view = g_taa.views[out];
    *out_set = g_taa.present_sets[out];
    return true;
}

// ---- 1.9.1: AMD FSR 2 / 3 / 4 pela FFX API (SDK FSR 2.4.0: amd_fidelityfx_loader_vk.dll + amd_fidelityfx_upscaler_vk.dll) ----
// Entradas na resolucao de render, feitas por temporal_inputs.frag: cor (RGBA16F), vetores de movimento (so da camera, em
// uv) e profundidade (R32F). A saida (tamanho da area da imagem na janela) vai para a janela no lugar da imagem do jogo.
// O deslocamento por quadro e o mesmo mecanismo do TAA (SetNextJitter), com o numero de fases que o FSR pede.
std::atomic<int> g_ffx_wanted{0}; // 0 = desligado; 2 / 3 / 4 = versao maior do FSR; 9 = a mais nova
std::atomic<bool> g_ffx_native{false}; // FSR AA: mesmo sem ampliar (escala 100%)

struct FfxState {
    bool tried = false, ok = false, failed_context = false, needs_reactive = true;
    HMODULE module = nullptr;
    ffxFunctions fn{};
    ffxContext context = nullptr;
    VkDeviceContext device{};
    u32 render_w = 0, render_h = 0, out_w = 0, out_h = 0;
    int wanted = 0, actual_major = 0;
    std::string version;
    std::vector<std::pair<u64, std::string>> versions;
    OwnImage color, motion, depth[2], reactive, output;
    u32 depth_index = 0;
    bool depth_valid[2] = {};
    VkPipeline inputs = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet inputs_set = VK_NULL_HANDLE, present_set = VK_NULL_HANDLE;
    std::chrono::steady_clock::time_point last{};
    bool reset = true;
    u32 last_level = 0;
} g_ffx;

void FfxMessage(uint32_t type, const wchar_t* message) {
    static u32 count = 0;
    if (++count <= 40) {
        std::printf("[FSR] %s: %ls\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", message);
    }
}

// Carrega a DLL e lista as versoes do upscaler (uma vez).
bool LoadFfx() {
    if (g_ffx.tried) {
        return g_ffx.ok;
    }
    g_ffx.tried = true;
    wchar_t path[MAX_PATH * 2] = {};
    GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    const std::filesystem::path dll = std::filesystem::path(path).parent_path() / L"amd_fidelityfx_loader_vk.dll";
    g_ffx.module = LoadLibraryW(dll.c_str());
    if (!g_ffx.module) {
        std::printf("[FSR] %ls not found: AMD FSR 2 / 3 / 4 unavailable\n", dll.c_str());
        return false;
    }
    ffxLoadFunctions(&g_ffx.fn, g_ffx.module);
    if (!g_ffx.fn.CreateContext || !g_ffx.fn.Dispatch || !g_ffx.fn.Query) {
        std::printf("[FSR] amd_fidelityfx_loader_vk.dll without the FFX API functions\n");
        return false;
    }
    g_ffx.device = {g.device, g.physical, vk.vkGetDeviceProcAddr};
    u64 count = 0;
    ffxQueryDescGetVersions versions{};
    versions.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    versions.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    versions.device = &g_ffx.device;
    versions.outputCount = &count;
    g_ffx.fn.Query(nullptr, &versions.header);
    std::vector<u64> ids(count);
    std::vector<const char*> names(count);
    versions.versionIds = ids.data();
    versions.versionNames = names.data();
    if (count) {
        g_ffx.fn.Query(nullptr, &versions.header);
    }
    std::string list;
    for (u64 i = 0; i < count; ++i) {
        g_ffx.versions.push_back({ids[i], names[i] ? names[i] : "?"});
        list += (i ? ", " : "") + g_ffx.versions.back().second;
    }
    std::printf("[FSR] FFX API loaded: %llu upscaler version(s): %s\n", static_cast<unsigned long long>(count), list.c_str());
    g_ffx.ok = count > 0;
    return g_ffx.ok;
}

// Versao maior de um nome ("FSR 3.1.6", "4.1.2"...): o primeiro digito
int FfxMajor(const std::string& name) {
    for (char c : name) {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
    }
    return 0;
}

void DestroyFfxContext() {
    if (g_ffx.context) {
        vk.vkDeviceWaitIdle(g.device);
        g_ffx.fn.DestroyContext(&g_ffx.context, nullptr);
        g_ffx.context = nullptr;
    }
}

bool EnsureFfxContext(u32 render_w, u32 render_h, u32 out_w, u32 out_h) {
    const int wanted = g_ffx_wanted.load(std::memory_order_relaxed);
    if (g_ffx.context && g_ffx.render_w == render_w && g_ffx.render_h == render_h && g_ffx.out_w == out_w && g_ffx.out_h == out_h &&
        g_ffx.wanted == wanted) {
        return true;
    }
    if (g_ffx.failed_context && g_ffx.wanted == wanted && g_ffx.render_w == render_w && g_ffx.out_w == out_w) {
        return false;
    }
    DestroyFfxContext();
    g_ffx.render_w = render_w;
    g_ffx.render_h = render_h;
    g_ffx.out_w = out_w;
    g_ffx.out_h = out_h;
    g_ffx.wanted = wanted;
    g_ffx.failed_context = false;
    // versao: a maior com a versao maior pedida (9 = a mais nova de todas)
    const std::pair<u64, std::string>* pick = nullptr;
    for (const auto& v : g_ffx.versions) {
        const int major = FfxMajor(v.second);
        if ((wanted == 9 || major == wanted) && (!pick || major > FfxMajor(pick->second) ||
                                                 (major == FfxMajor(pick->second) && v.second > pick->second))) {
            pick = &v;
        }
    }
    if (!pick) { // essa versao nao existe para esta GPU / DLL: a mais nova que houver
        for (const auto& v : g_ffx.versions) {
            if (!pick || FfxMajor(v.second) > FfxMajor(pick->second)) {
                pick = &v;
            }
        }
        if (!pick) {
            g_ffx.failed_context = true;
            return false;
        }
        std::printf("[FSR] no FSR %d upscaler in this AMD DLL: using %s\n", wanted, pick->second.c_str());
    }
    ffxCreateBackendVKDesc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    backend.deviceContext = g_ffx.device;
    ffxOverrideVersion version{};
    version.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    version.versionId = pick->first;
    ffxCreateContextDescUpscaleVersion api{};
    api.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    api.version = FFX_UPSCALER_VERSION;
    ffxCreateContextDescUpscale create{};
    create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    // 2.0: a projecao do jogo tem o plano distante praticamente no infinito (P22 ~ 1): o FSR precisa saber disso
    create.flags = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE | FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
    create.maxRenderSize = {render_w, render_h};
    create.maxUpscaleSize = {out_w, out_h};
    create.fpMessage = FfxMessage;
    create.header.pNext = &backend.header;
    backend.header.pNext = &version.header;
    version.header.pNext = &api.header;
    const ffxReturnCode_t result = g_ffx.fn.CreateContext(&g_ffx.context, &create.header, nullptr);
    if (result != FFX_API_RETURN_OK || !g_ffx.context) {
        std::printf("[FSR] %s: context creation failed (code %u) for %ux%u -> %ux%u\n", pick->second.c_str(), result, render_w, render_h,
                    out_w, out_h);
        g_ffx.context = nullptr;
        g_ffx.failed_context = true;
        return false;
    }
    g_ffx.version = pick->second;
    g_ffx.reset = true;
    const int chosen_major = FfxMajor(pick->second);
    g_ffx.actual_major = chosen_major;
    g_ffx.needs_reactive = chosen_major <= 3;
    ffxQueryDescUpscaleGetResourceRequirements req{};
    req.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS;
    if (g_ffx.fn.Query(&g_ffx.context, &req.header) == FFX_API_RETURN_OK) {
        g_ffx.needs_reactive = (req.required_resources & FFX_API_QUERY_RESOURCE_INPUT_REACTIVEMASK) != 0 ||
                               (chosen_major <= 3 && (req.optional_resources & FFX_API_QUERY_RESOURCE_INPUT_REACTIVEMASK) != 0);
    }
    if (chosen_major == 3) {
        // FSR 3.1+ keys (ignored by FSR 2.x): keep full velocity factor & boost shading/reactive sensitivity
        // because this port supplies camera-only motion vectors without per-object velocities.
        auto env_float = [](const char* name, float fallback) -> float {
            if (const char* v = std::getenv(name); v && v[0]) {
                return static_cast<float>(std::atof(v));
            }
            return fallback;
        };
        float velocity = std::clamp(env_float("LD_FSR3_VELOCITY", 1.0f), 0.0f, 1.0f);
        float reactiveness = std::max(0.0f, env_float("LD_FSR3_REACTIVE", 1.35f));
        float shading = std::max(0.0f, env_float("LD_FSR3_SHADING", 1.35f));
        float accum = std::clamp(env_float("LD_FSR3_ACCUM", 0.25f), 0.0f, 1.0f);
        ffxConfigureDescUpscaleKeyValue key{};
        key.header.type = FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE;
        key.key = FFX_API_CONFIGURE_UPSCALE_KEY_FVELOCITYFACTOR;
        key.ptr = &velocity;
        g_ffx.fn.Configure(&g_ffx.context, &key.header);
        key.key = FFX_API_CONFIGURE_UPSCALE_KEY_FREACTIVENESSSCALE;
        key.ptr = &reactiveness;
        g_ffx.fn.Configure(&g_ffx.context, &key.header);
        key.key = FFX_API_CONFIGURE_UPSCALE_KEY_FSHADINGCHANGESCALE;
        key.ptr = &shading;
        g_ffx.fn.Configure(&g_ffx.context, &key.header);
        key.key = FFX_API_CONFIGURE_UPSCALE_KEY_FACCUMULATIONADDEDPERFRAME;
        key.ptr = &accum;
        g_ffx.fn.Configure(&g_ffx.context, &key.header);
    }
    std::printf("[FSR] AMD %s ready: %ux%u -> %ux%u (reactive %s)\n", pick->second.c_str(), render_w, render_h, out_w, out_h,
                g_ffx.needs_reactive ? "on" : "auto");
    return true;
}

bool EnsureFfxPipelines() {
    if (g_ffx.inputs) {
        return true;
    }
    static bool tried = false;
    if (tried || !EnsureTaa()) {
        return false;
    }
    tried = true;
    static VkShaderModule fs = FsrModule(kTemporalInputsFrag, sizeof(kTemporalInputsFrag));
    const VkFormat formats[4] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R8_UNORM};
    g_ffx.inputs = fs ? FsrPipeline(fs, formats[0], g_taa.vert, g_taa.layout, 4, formats) : VK_NULL_HANDLE;
    VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 5};
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets = 2;
    pool.poolSizeCount = 1;
    pool.pPoolSizes = &pool_size;
    const VkDescriptorSetLayout layouts[2] = {g_taa.set_layout, g.set_layout};
    VkDescriptorSet sets[2]{};
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorSetCount = 2;
    allocate.pSetLayouts = layouts;
    if (!g_ffx.inputs || vk.vkCreateDescriptorPool(g.device, &pool, nullptr, &g_ffx.pool) != VK_SUCCESS) {
        g_ffx.inputs = VK_NULL_HANDLE;
        return false;
    }
    allocate.descriptorPool = g_ffx.pool;
    if (vk.vkAllocateDescriptorSets(g.device, &allocate, sets) != VK_SUCCESS) {
        g_ffx.inputs = VK_NULL_HANDLE;
        return false;
    }
    g_ffx.inputs_set = sets[0];
    g_ffx.present_set = sets[1];
    return true;
}

FfxApiResource FfxImage(const OwnImage& image, u32 usage, u32 state) {
    FfxApiResource resource{};
    resource.resource = reinterpret_cast<void*>(image.image);
    resource.state = state;
    resource.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    resource.description.format = ffxApiGetSurfaceFormatVK(image.format);
    resource.description.width = image.width;
    resource.description.height = image.height;
    resource.description.depth = 1;
    resource.description.mipCount = 1;
    resource.description.flags = FFX_API_RESOURCE_FLAGS_NONE;
    resource.description.usage = usage;
    return resource;
}

bool PrepareTemporalInputs(State::RenderTarget* shown, bool reset_history, u32* out_depth_idx) {
    const VkImageUsageFlags input_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!EnsureOwnImage(g_ffx.color, shown->width, shown->height, VK_FORMAT_R16G16B16A16_SFLOAT, input_usage) ||
        !EnsureOwnImage(g_ffx.motion, shown->width, shown->height, VK_FORMAT_R16G16_SFLOAT, input_usage) ||
        !EnsureOwnImage(g_ffx.depth[0], shown->width, shown->height, VK_FORMAT_R32_SFLOAT, input_usage) ||
        !EnsureOwnImage(g_ffx.depth[1], shown->width, shown->height, VK_FORMAT_R32_SFLOAT, input_usage) ||
        !EnsureOwnImage(g_ffx.reactive, shown->width, shown->height, VK_FORMAT_R8_UNORM, input_usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        return false;
    }
    const FrameTemporal& frame = g_frame_temporal;
    State::RenderTarget* depth = frame.depth;
    const VkImageView color_view = shown->raw_view ? shown->raw_view : shown->view;
    const u32 now_depth = g_ffx.depth_index ^ 1, past_depth = g_ffx.depth_index;
    MoveOwnImage(g_ffx.depth[past_depth], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VkDescriptorImageInfo infos[4] = {{g.sampler, color_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                      {g.sampler, color_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                      {g_taa.nearest, depth ? frame.depth_view : color_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                      {g_taa.nearest, g_ffx.depth[past_depth].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkWriteDescriptorSet writes[4]{};
    for (u32 i = 0; i < 4; ++i) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = g_ffx.inputs_set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[i].pImageInfo = &infos[i];
    }
    vk.vkUpdateDescriptorSets(g.device, 4, writes, 0, nullptr);
    TaaPush push{};
    std::memcpy(push.reproject, frame.reproject, sizeof(push.reproject));
    push.size[0] = static_cast<float>(shown->width);
    push.size[1] = static_cast<float>(shown->height);
    push.size[2] = 1.0f / push.size[0];
    push.size[3] = 1.0f / push.size[1];
    push.params[1] = frame.reprojected ? 1.0f : 0.0f;
    push.depth_scale[0] = depth ? push.size[0] / static_cast<float>(frame.depth_w) : 1.0f;
    push.depth_scale[1] = depth ? push.size[1] / static_cast<float>(frame.depth_h) : 1.0f;
    push.params[3] = frame.reprojected && frame.prev_camera && g_ffx.depth_valid[past_depth] && !reset_history ? 1.0f : 0.0f;
    if (const char* show = std::getenv("LD_SHOW_REACTIVE"); show && show[0] == '2') {
        push.params[0] = 2.0f; // DIAGNOSTICO: a diferenca em vez da mascara
    }
    push.camera[0] = frame.p22;
    push.camera[1] = frame.p32;
    push.camera[2] = frame.prev_p22;
    push.camera[3] = frame.prev_p32;
    OwnImage* attachments[4] = {&g_ffx.color, &g_ffx.motion, &g_ffx.depth[now_depth], &g_ffx.reactive};
    VkRenderingAttachmentInfo color[4]{};
    for (u32 i = 0; i < 4; ++i) {
        attachments[i]->layout = VK_IMAGE_LAYOUT_UNDEFINED; // conteudo antigo descartado
        MoveOwnImage(*attachments[i], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        color[i] = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color[i].imageView = attachments[i]->view;
        color[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color[i].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea = {{0, 0}, {shown->width, shown->height}};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 4;
    rendering.pColorAttachments = color;
    vk.vkCmdBeginRendering(g.command, &rendering);
    const VkViewport viewport{0.0f, 0.0f, push.size[0], push.size[1], 0.0f, 1.0f};
    const VkRect2D scissor{{0, 0}, {shown->width, shown->height}};
    vk.vkCmdBindPipeline(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ffx.inputs);
    vk.vkCmdSetViewport(g.command, 0, 1, &viewport);
    vk.vkCmdSetScissor(g.command, 0, 1, &scissor);
    vk.vkCmdPushConstants(g.command, g_taa.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    vk.vkCmdBindDescriptorSets(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, g_taa.layout, 0, 1, &g_ffx.inputs_set, 0, nullptr);
    vk.vkCmdDraw(g.command, 3, 1, 0, 0);
    vk.vkCmdEndRendering(g.command);
    for (OwnImage* image : attachments) {
        MoveOwnImage(*image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    g_ffx.depth_valid[now_depth] = frame.reprojected;
    g_ffx.depth_index = now_depth;
    *out_depth_idx = now_depth;
    return true;
}

// FSR 2 / 3 / 4: imagem do jogo (render) -> saida (out_w x out_h). Devolve a saida para a janela, ou falso.
bool FfxPass(State::RenderTarget* shown, u32 out_w, u32 out_h, VkImageView* out_view, VkDescriptorSet* out_set) {
    const FrameTemporal& frame = g_frame_temporal;
    if (!g_ffx_wanted.load(std::memory_order_relaxed) || !shown || !out_w || !out_h ||
        g_game_menu_paused.load(std::memory_order_relaxed) || !frame.depth ||
        (!g_ffx_native.load(std::memory_order_relaxed) && out_w <= shown->width && out_h <= shown->height)) {
        // Nao reutiliza o historico de outra tela ou de um quadro sem profundidade valida.
        g_ffx.reset = true;
        return false;
    }
    if (g_ffx_native.load(std::memory_order_relaxed)) {
        out_w = shown->width;
        out_h = shown->height;
    } else if (out_w < shown->width || out_h < shown->height) {
        g_ffx.reset = true;
        return false;
    }
    if (!LoadFfx() || !EnsureFfxPipelines() || !EnsureFfxContext(shown->width, shown->height, out_w, out_h) ||
        !EnsureOwnImage(g_ffx.output, out_w, out_h, VK_FORMAT_R16G16B16A16_SFLOAT,
                        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        return false;
    }
    // 1. entradas (cor, movimento, profundidade) numa passagem
    u32 now_depth = 0;
    const u32 level = g_current_level.load(std::memory_order_relaxed);
    g_ffx.reset |= level != g_ffx.last_level;
    if (!PrepareTemporalInputs(shown, g_ffx.reset, &now_depth)) {
        g_ffx.reset = true;
        return false;
    }
    g_ffx.last_level = level;
    static const bool show_reactive = std::getenv("LD_SHOW_REACTIVE") != nullptr;
    static const bool fsr4_reactive = [] {
        const char* env = std::getenv("LD_FSR4_REACTIVE");
        return !env || env[0] != '0';
    }();
    // O port reprojeta a camera, mas nao tem vetores proprios dos objetos.
    // A mascara marca as mudancas de profundidade que esses vetores nao descrevem.
    const bool use_reactive = g_ffx.needs_reactive || show_reactive || (g_ffx.actual_major == 4 && fsr4_reactive);
    if (!use_reactive) {
        MoveOwnImage(g_ffx.reactive, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkClearColorValue zero{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk.vkCmdClearColorImage(g.command, g_ffx.reactive.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
        MoveOwnImage(g_ffx.reactive, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    VkDescriptorImageInfo present_info{g.sampler, show_reactive ? g_ffx.reactive.view : g_ffx.output.view,
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet present_write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    present_write.dstSet = g_ffx.present_set;
    present_write.descriptorCount = 1;
    present_write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    present_write.pImageInfo = &present_info;
    vk.vkUpdateDescriptorSets(g.device, 1, &present_write, 0, nullptr);
    g_ffx.output.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    MoveOwnImage(g_ffx.output, VK_IMAGE_LAYOUT_GENERAL);
    // 2. o upscaler da AMD grava os comandos dele no mesmo command buffer
    const auto now = std::chrono::steady_clock::now();
    const float delta = g_ffx.last.time_since_epoch().count() ? std::chrono::duration<float, std::milli>(now - g_ffx.last).count() : 16.7f;
    g_ffx.last = now;
    ffxDispatchDescUpscale dispatch{};
    dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dispatch.commandList = g.command;
    dispatch.color = FfxImage(g_ffx.color, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    dispatch.depth = FfxImage(g_ffx.depth[now_depth], FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    dispatch.reactive = FfxImage(g_ffx.reactive, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    dispatch.motionVectors = FfxImage(g_ffx.motion, FFX_API_RESOURCE_USAGE_READ_ONLY, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    dispatch.output = FfxImage(g_ffx.output, FFX_API_RESOURCE_USAGE_UAV, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    dispatch.jitterOffset = {g_jitter_px_x, g_jitter_px_y};
    dispatch.motionVectorScale = {static_cast<float>(shown->width), static_cast<float>(shown->height)};
    dispatch.renderSize = {shown->width, shown->height};
    dispatch.upscaleSize = {out_w, out_h};
    // 2.0: sem nitidez extra no FSR AA (mesmo tamanho): ela amplificava o tremor de sombras e texturas finas. Ampliando, leve.
    dispatch.enableSharpening = g_ffx.actual_major < 4 && out_w > shown->width;
    dispatch.sharpness = 0.2f;
    dispatch.frameTimeDelta = std::clamp(delta, 1.0f, 100.0f);
    dispatch.preExposure = 1.0f;
    dispatch.reset = g_ffx.reset || !frame.reprojected;
    // 2.0: plano proximo da propria matriz do jogo (z_ndc = P22 + P32 / z -> 0 em z = -P32 / P22; ~0,05 em Vorton). Antes
    // 0,2 / 500 fixos: o FSR via 'pixel novo' onde nao havia e mostrava o quadro cru com o deslocamento - tremia andando.
    dispatch.cameraNear = frame.p22 != 0.0f && -frame.p32 / frame.p22 > 0.0f ? -frame.p32 / frame.p22 : 0.05f;
    dispatch.cameraFar = 1.0e6f;
    dispatch.cameraFovAngleVertical = frame.fov_y > 0.0f ? frame.fov_y : 0.66f;
    dispatch.viewSpaceToMetersFactor = 1.0f;
    dispatch.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
    const ffxReturnCode_t result = g_ffx.fn.Dispatch(&g_ffx.context, &dispatch.header);
    g_ffx.reset = result != FFX_API_RETURN_OK;
    // o upscaler devolve os recursos nos estados informados
    if (result != FFX_API_RETURN_OK) {
        static u32 logged = 0;
        if (logged++ < 5) {
            std::printf("[FSR] dispatch failed (code %u)\n", result);
        }
        MoveOwnImage(g_ffx.output, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return false;
    }
    MoveOwnImage(g_ffx.output, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    // 3. deslocamento do proximo quadro: as fases que o FSR pede para essa proporcao
    int32_t phases = 16;
    ffxQueryDescUpscaleGetJitterPhaseCount phase_query{};
    phase_query.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
    phase_query.renderWidth = shown->width;
    phase_query.displayWidth = out_w;
    phase_query.pOutPhaseCount = &phases;
    g_ffx.fn.Query(&g_ffx.context, &phase_query.header);
    SetNextJitter(static_cast<u32>(std::max(phases, 1)), shown->width, shown->height);
    *out_view = g_ffx.output.view;
    *out_set = g_ffx.present_set;
    return true;
}

std::atomic<u64> g_upscale_target{0};
std::atomic<u64> g_presented_render_size{0};
std::atomic<u64> g_configured_render_size{(1920ull << 32) | 1080u};

struct XessRuntime {
    xess_context_handle_t context = nullptr;
    OwnImage output;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet present_set = VK_NULL_HANDLE;
    u32 render_w = 0, render_h = 0, out_w = 0, out_h = 0;
    bool failed = false, reset = true;
    xess_quality_settings_t quality = XESS_QUALITY_SETTING_QUALITY;
} g_xess;

const char* XessQualityName(xess_quality_settings_t q) {
    switch (q) {
    case XESS_QUALITY_SETTING_ULTRA_PERFORMANCE: return "Ultra Performance";
    case XESS_QUALITY_SETTING_PERFORMANCE: return "Performance";
    case XESS_QUALITY_SETTING_BALANCED: return "Balanced";
    case XESS_QUALITY_SETTING_QUALITY: return "Quality";
    case XESS_QUALITY_SETTING_ULTRA_QUALITY: return "Ultra Quality";
    case XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS: return "Ultra Quality Plus";
    case XESS_QUALITY_SETTING_AA: return "Native AA";
    default: return "Custom";
    }
}

void DestroyXessContext() {
    if (g_xess.context) {
        if (g.device) {
            vk.vkDeviceWaitIdle(g.device);
        }
        if (g_xess_api.DestroyContext) {
            g_xess_api.DestroyContext(g_xess.context);
        }
        g_xess.context = nullptr;
    }
}

bool EnsureXessContext(u32 render_w, u32 render_h, u32 out_w, u32 out_h) {
    if (!g_xess_device_ready || !g_xess_api.ok || !EnsureFfxPipelines()) {
        return false;
    }
    if (g_xess.context && g_xess.render_w == render_w && g_xess.render_h == render_h && g_xess.out_w == out_w &&
        g_xess.out_h == out_h) {
        return true;
    }
    if (g_xess.failed && g_xess.render_w == render_w && g_xess.render_h == render_h && g_xess.out_w == out_w && g_xess.out_h == out_h) {
        return false;
    }
    DestroyXessContext();
    g_xess.render_w = render_w;
    g_xess.render_h = render_h;
    g_xess.out_w = out_w;
    g_xess.out_h = out_h;
    g_xess.failed = false;
    if (!g_xess.present_set) {
        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
        VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool.maxSets = 1;
        pool.poolSizeCount = 1;
        pool.pPoolSizes = &size;
        VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        alloc.descriptorSetCount = 1;
        alloc.pSetLayouts = &g.set_layout;
        if (vk.vkCreateDescriptorPool(g.device, &pool, nullptr, &g_xess.pool) != VK_SUCCESS) {
            g_xess.failed = true;
            return false;
        }
        alloc.descriptorPool = g_xess.pool;
        if (vk.vkAllocateDescriptorSets(g.device, &alloc, &g_xess.present_set) != VK_SUCCESS) {
            g_xess.failed = true;
            return false;
        }
    }
    if (g_xess_api.VKCreateContext(g.instance, g.physical, g.device, &g_xess.context) != XESS_RESULT_SUCCESS || !g_xess.context) {
        std::printf("[XESS] xessVKCreateContext failed\n");
        g_xess.context = nullptr;
        g_xess.failed = true;
        return false;
    }
    xess_quality_settings_t pick = XESS_QUALITY_SETTING_AA;
    if (render_w < out_w || render_h < out_h) {
        const float ratio = std::max(static_cast<float>(out_w) / render_w, static_cast<float>(out_h) / render_h);
        pick = ratio <= 1.38f ? XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS
             : ratio <= 1.58f ? XESS_QUALITY_SETTING_ULTRA_QUALITY
             : ratio <= 1.85f ? XESS_QUALITY_SETTING_QUALITY
             : ratio <= 2.15f ? XESS_QUALITY_SETTING_BALANCED
             : ratio <= 2.60f ? XESS_QUALITY_SETTING_PERFORMANCE
                              : XESS_QUALITY_SETTING_ULTRA_PERFORMANCE;
        if (g_xess_api.GetOptimalInputResolution) {
            const xess_2d_t out_res{out_w, out_h};
            xess_2d_t opt{}, mn{}, mx{};
            if (g_xess_api.GetOptimalInputResolution(g_xess.context, &out_res, pick, &opt, &mn, &mx) != XESS_RESULT_SUCCESS ||
                render_w < mn.x || render_w > mx.x || render_h < mn.y || render_h > mx.y) {
                static const xess_quality_settings_t kOrder[] = {
                    XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS, XESS_QUALITY_SETTING_ULTRA_QUALITY, XESS_QUALITY_SETTING_QUALITY,
                    XESS_QUALITY_SETTING_BALANCED,           XESS_QUALITY_SETTING_PERFORMANCE,   XESS_QUALITY_SETTING_ULTRA_PERFORMANCE};
                for (xess_quality_settings_t q : kOrder) {
                    if (g_xess_api.GetOptimalInputResolution(g_xess.context, &out_res, q, &opt, &mn, &mx) == XESS_RESULT_SUCCESS &&
                        render_w >= mn.x && render_w <= mx.x && render_h >= mn.y && render_h <= mx.y) {
                        pick = q;
                        break;
                    }
                }
            }
        }
    }
    g_xess.quality = pick;
    xess_vk_init_params_t init{};
    init.outputResolution = {out_w, out_h};
    init.qualitySetting = pick;
    init.initFlags = XESS_INIT_FLAG_LDR_INPUT_COLOR;
    const xess_result_t res = g_xess_api.VKInit(g_xess.context, &init);
    if (res != XESS_RESULT_SUCCESS) {
        std::printf("[XESS] xessVKInit failed (code %d) for %ux%u -> %ux%u (%s)\n", static_cast<int>(res), render_w, render_h, out_w,
                    out_h, XessQualityName(pick));
        DestroyXessContext();
        g_xess.failed = true;
        return false;
    }
    g_xess_api.SetVelocityScale(g_xess.context, static_cast<float>(render_w), static_cast<float>(render_h));
    g_xess.reset = true;
    std::printf("[XESS] Intel XeSS ready (%s): %ux%u -> %ux%u\n", XessQualityName(pick), render_w, render_h, out_w, out_h);
    return true;
}

bool XessPass(State::RenderTarget* shown, u32 out_w, u32 out_h, VkImageView* out_view, VkDescriptorSet* out_set) {
    if (!g_xess_wanted.load(std::memory_order_relaxed) || !shown || !out_w || !out_h || GameMenuPaused() ||
        !g_frame_temporal.depth ||
        (!g_xess_native.load(std::memory_order_relaxed) && out_w <= shown->width && out_h <= shown->height)) {
        g_xess.reset = true;
        return false;
    }
    if (g_xess_native.load(std::memory_order_relaxed)) {
        out_w = shown->width;
        out_h = shown->height;
    } else if (out_w < shown->width || out_h < shown->height) {
        g_xess.reset = true;
        return false;
    }
    if (!EnsureXessContext(shown->width, shown->height, out_w, out_h) ||
        !EnsureOwnImage(g_xess.output, out_w, out_h, VK_FORMAT_R16G16B16A16_SFLOAT,
                        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        return false;
    }
    u32 now_depth = 0;
    if (!PrepareTemporalInputs(shown, g_xess.reset, &now_depth)) {
        g_xess.reset = true;
        return false;
    }
    const FrameTemporal& frame = g_frame_temporal;
    g_xess.output.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    MoveOwnImage(g_xess.output, VK_IMAGE_LAYOUT_GENERAL);
    xess_vk_execute_params_t exec{};
    exec.colorTexture = {g_ffx.color.view, g_ffx.color.image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, g_ffx.color.format, shown->width,
                         shown->height};
    exec.velocityTexture = {g_ffx.motion.view, g_ffx.motion.image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, g_ffx.motion.format, shown->width,
                            shown->height};
    if (frame.depth_image != VK_NULL_HANDLE && frame.depth_view != VK_NULL_HANDLE && frame.depth_w == shown->width &&
        frame.depth_h == shown->height) {
        exec.depthTexture = {frame.depth_view, frame.depth_image, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}, frame.depth_format, shown->width,
                             shown->height};
    } else {
        exec.depthTexture = {g_ffx.depth[now_depth].view, g_ffx.depth[now_depth].image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                             g_ffx.depth[now_depth].format, shown->width, shown->height};
    }
    exec.outputTexture = {g_xess.output.view, g_xess.output.image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, g_xess.output.format, out_w,
                          out_h};
    exec.jitterOffsetX = g_jitter_px_x;
    exec.jitterOffsetY = g_jitter_px_y;
    exec.exposureScale = 1.0f;
    exec.resetHistory = (g_xess.reset || !frame.reprojected) ? 1u : 0u;
    exec.inputWidth = shown->width;
    exec.inputHeight = shown->height;
    const xess_result_t res = g_xess_api.VKExecute(g_xess.context, g.command, &exec);
    g_xess.reset = false;
    MoveOwnImage(g_xess.output, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (res != XESS_RESULT_SUCCESS) {
        static u32 logged = 0;
        if (logged++ < 5) {
            std::printf("[XESS] xessVKExecute failed (code %d)\n", static_cast<int>(res));
        }
        return false;
    }
    VkDescriptorImageInfo info{g.sampler, g_xess.output.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = g_xess.present_set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    vk.vkUpdateDescriptorSets(g.device, 1, &write, 0, nullptr);
    const float area_scale = static_cast<float>(out_w * out_h) / static_cast<float>(std::max(1u, shown->width * shown->height));
    const u32 phases = std::clamp<u32>(static_cast<u32>(std::ceil(8.0f * area_scale)), 8u, 32u);
    SetNextJitter(phases, shown->width, shown->height);
    *out_view = g_xess.output.view;
    *out_set = g_xess.present_set;
    return true;
}

struct DlssRuntime {
    ngx::Handle* handle = nullptr;
    ngx::Parameter* params = nullptr;
    OwnImage output;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet present_set = VK_NULL_HANDLE;
    u32 render_w = 0, render_h = 0, out_w = 0, out_h = 0;
    bool failed = false, reset = true;
    u32 last_level = 0;
    ngx::PerfQuality quality = ngx::kPerfQualityMaxQuality;
} g_dlss;

const char* DlssQualityName(ngx::PerfQuality q) {
    switch (q) {
    case ngx::kPerfQualityUltraPerformance: return "Ultra Performance";
    case ngx::kPerfQualityMaxPerf: return "Performance";
    case ngx::kPerfQualityBalanced: return "Balanced";
    case ngx::kPerfQualityMaxQuality: return "Quality";
    case ngx::kPerfQualityUltraQuality: return "Ultra Quality";
    case ngx::kPerfQualityDLAA: return "DLAA";
    default: return "Custom";
    }
}

void DestroyDlssContext() {
    if (g_dlss.handle || g_dlss.params) {
        if (g.device) {
            vk.vkDeviceWaitIdle(g.device);
        }
        if (g_dlss.handle && g_dlss_api.ReleaseFeature) {
            g_dlss_api.ReleaseFeature(g_dlss.handle);
        }
        if (g_dlss.params && g_dlss_api.DestroyParams) {
            g_dlss_api.DestroyParams(g_dlss.params);
        }
        g_dlss.handle = nullptr;
        g_dlss.params = nullptr;
    }
}

bool EnsureDlssContext(u32 render_w, u32 render_h, u32 out_w, u32 out_h, bool* created_now) {
    *created_now = false;
    if (!g_dlss_device_ready || !g_dlss_api.ok || !g_dlss_api.ngx_inited || !EnsureFfxPipelines()) {
        return false;
    }
    if (g_dlss.handle && g_dlss.params && g_dlss.render_w == render_w && g_dlss.render_h == render_h && g_dlss.out_w == out_w &&
        g_dlss.out_h == out_h) {
        return true;
    }
    if (g_dlss.failed && g_dlss.render_w == render_w && g_dlss.render_h == render_h && g_dlss.out_w == out_w && g_dlss.out_h == out_h) {
        return false;
    }
    DestroyDlssContext();
    g_dlss.render_w = render_w;
    g_dlss.render_h = render_h;
    g_dlss.out_w = out_w;
    g_dlss.out_h = out_h;
    g_dlss.failed = false;
    if (!g_dlss.present_set) {
        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
        VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool.maxSets = 1;
        pool.poolSizeCount = 1;
        pool.pPoolSizes = &size;
        VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        alloc.descriptorSetCount = 1;
        alloc.pSetLayouts = &g.set_layout;
        if (vk.vkCreateDescriptorPool(g.device, &pool, nullptr, &g_dlss.pool) != VK_SUCCESS) {
            g_dlss.failed = true;
            return false;
        }
        alloc.descriptorPool = g_dlss.pool;
        if (vk.vkAllocateDescriptorSets(g.device, &alloc, &g_dlss.present_set) != VK_SUCCESS) {
            g_dlss.failed = true;
            return false;
        }
    }
    if (!ngx::Succeeded(g_dlss_api.AllocParams(&g_dlss.params)) || !g_dlss.params) {
        std::printf("[DLSS] AllocateParameters failed\n");
        g_dlss.failed = true;
        return false;
    }
    ngx::PerfQuality pick = ngx::kPerfQualityDLAA;
    if (render_w < out_w || render_h < out_h) {
        const float ratio = std::max(static_cast<float>(out_w) / render_w, static_cast<float>(out_h) / render_h);
        pick = ratio <= 1.60f ? ngx::kPerfQualityMaxQuality
             : ratio <= 1.85f ? ngx::kPerfQualityBalanced
             : ratio <= 2.25f ? ngx::kPerfQualityMaxPerf
                              : ngx::kPerfQualityUltraPerformance;
    }
    g_dlss.quality = pick;
    const int flags = ngx::kDlssFlagMVLowRes; // post-tonemap LDR sRGB color, non-inverted depth (0=near, 1=far)
    g_dlss.params->Set(ngx::kParamCreationNodeMask, 1u);
    g_dlss.params->Set(ngx::kParamVisibilityNodeMask, 1u);
    g_dlss.params->Set(ngx::kParamWidth, render_w);
    g_dlss.params->Set(ngx::kParamHeight, render_h);
    g_dlss.params->Set(ngx::kParamOutWidth, out_w);
    g_dlss.params->Set(ngx::kParamOutHeight, out_h);
    g_dlss.params->Set(ngx::kParamPerfQualityValue, static_cast<int>(pick));
    g_dlss.params->Set(ngx::kParamDlssFeatureCreateFlags, flags);
    g_dlss.params->Set(ngx::kParamDlssEnableOutputSubrects, 0);

    const auto select_preset = [&]() -> std::pair<uint32_t, const char*> {
        if (const char* env = std::getenv("LD_DLSS_PRESET"); env && env[0]) {
            switch (std::toupper(static_cast<unsigned char>(env[0]))) {
            case 'E': return {ngx::kPresetE, "E/CNN (env)"};
            case 'J': return {ngx::kPresetJ, "J/Transformer (env)"};
            case 'K': return {ngx::kPresetK, "K/Transformer (env)"};
            case 'L': return {ngx::kPresetL, "L/Transformer (env)"};
            case 'M': return {ngx::kPresetM, "M/Transformer (env)"};
            default: return {ngx::kPresetDefault, "Default/Transformer (env)"};
            }
        }
        // Auto-select by RTX generation: Turing (RTX 20xx) & Ampere (RTX 30xx) lack FP8 Tensor Cores, so DLSS 4
        // Transformer (Preset K/M) is 4-5x slower than CNN (Preset E). Ada (RTX 40xx, PCI ID >= 0x2600) & Blackwell
        // (RTX 50xx) run Transformer natively at full speed.
        const std::string dev_name(g.properties.deviceName);
        const bool is_ada_or_newer = g.properties.deviceID >= 0x2600u ||
                                     dev_name.find("RTX 40") != std::string::npos ||
                                     dev_name.find("RTX 50") != std::string::npos;
        if (!is_ada_or_newer) {
            return {ngx::kPresetE, "E/CNN (auto RTX 20/30)"};
        }
        return {ngx::kPresetDefault, "Default/Transformer (auto RTX 40/50)"};
    };
    const auto [preset, preset_name] = select_preset();
    if (preset != ngx::kPresetDefault) {
        g_dlss.params->Set(ngx::kParamPresetDLAA, preset);
        g_dlss.params->Set(ngx::kParamPresetUltraQuality, preset);
        g_dlss.params->Set(ngx::kParamPresetQuality, preset);
        g_dlss.params->Set(ngx::kParamPresetBalanced, preset);
        g_dlss.params->Set(ngx::kParamPresetPerformance, preset);
        g_dlss.params->Set(ngx::kParamPresetUltraPerformance, preset);
    }

    ngx::Result res = g_dlss_api.CreateFeature1
                          ? g_dlss_api.CreateFeature1(g.device, g.command, ngx::kFeatureSuperSampling, g_dlss.params, &g_dlss.handle)
                          : g_dlss_api.CreateFeature(g.command, ngx::kFeatureSuperSampling, g_dlss.params, &g_dlss.handle);
    if (!ngx::Succeeded(res) || !g_dlss.handle) {
        std::printf("[DLSS] CreateFeature failed (0x%08X) for %ux%u -> %ux%u (%s)\n", res, render_w, render_h, out_w, out_h,
                    DlssQualityName(pick));
        DestroyDlssContext();
        g_dlss.failed = true;
        return false;
    }
    g_dlss.reset = true;
    *created_now = true;
    std::printf("[DLSS] NVIDIA DLSS ready (%s, preset %s): %ux%u -> %ux%u\n", DlssQualityName(pick), preset_name, render_w, render_h,
                out_w, out_h);
    return true;
}

bool DlssPass(State::RenderTarget* shown, u32 out_w, u32 out_h, VkImageView* out_view, VkDescriptorSet* out_set) {
    if (!g_dlss_wanted.load(std::memory_order_relaxed) || !shown || !out_w || !out_h || GameMenuPaused() ||
        !g_frame_temporal.depth ||
        (!g_dlss_native.load(std::memory_order_relaxed) && out_w <= shown->width && out_h <= shown->height)) {
        g_dlss.reset = true;
        return false;
    }
    if (g_dlss_native.load(std::memory_order_relaxed)) {
        out_w = shown->width;
        out_h = shown->height;
    } else if (out_w < shown->width || out_h < shown->height) {
        g_dlss.reset = true;
        return false;
    }
    bool created_now = false;
    if (!EnsureDlssContext(shown->width, shown->height, out_w, out_h, &created_now) ||
        !EnsureOwnImage(g_dlss.output, out_w, out_h, VK_FORMAT_R16G16B16A16_SFLOAT,
                        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        return false;
    }
    if (created_now) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vk.vkCmdPipelineBarrier(g.command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0,
                                nullptr, 0, nullptr);
    }
    u32 now_depth = 0;
    const u32 level = g_current_level.load(std::memory_order_relaxed);
    g_dlss.reset |= level != g_dlss.last_level;
    if (!PrepareTemporalInputs(shown, g_dlss.reset, &now_depth)) {
        g_dlss.reset = true;
        return false;
    }
    g_dlss.last_level = level;
    const FrameTemporal& frame = g_frame_temporal;
    g_dlss.output.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    MoveOwnImage(g_dlss.output, VK_IMAGE_LAYOUT_GENERAL);

    auto make_res = [](VkImageView view, VkImage img, VkImageAspectFlags aspect, VkFormat fmt, u32 w, u32 h, bool rw) {
        ngx::ResourceVk r{};
        r.resource.image_view_info = {view, img, {aspect, 0, 1, 0, 1}, fmt, w, h};
        r.type = ngx::kResourceVkImageView;
        r.read_write = rw;
        return r;
    };
    ngx::ResourceVk color_res =
        make_res(g_ffx.color.view, g_ffx.color.image, VK_IMAGE_ASPECT_COLOR_BIT, g_ffx.color.format, shown->width, shown->height, false);
    ngx::ResourceVk mv_res =
        make_res(g_ffx.motion.view, g_ffx.motion.image, VK_IMAGE_ASPECT_COLOR_BIT, g_ffx.motion.format, shown->width, shown->height, false);
    ngx::ResourceVk depth_res =
        (frame.depth_image != VK_NULL_HANDLE && frame.depth_view != VK_NULL_HANDLE && frame.depth_w == shown->width &&
         frame.depth_h == shown->height)
            ? make_res(frame.depth_view, frame.depth_image, VK_IMAGE_ASPECT_DEPTH_BIT, frame.depth_format, shown->width, shown->height,
                       false)
            : make_res(g_ffx.depth[now_depth].view, g_ffx.depth[now_depth].image, VK_IMAGE_ASPECT_COLOR_BIT,
                       g_ffx.depth[now_depth].format, shown->width, shown->height, false);
    ngx::ResourceVk bias_res = make_res(g_ffx.reactive.view, g_ffx.reactive.image, VK_IMAGE_ASPECT_COLOR_BIT, g_ffx.reactive.format,
                                        shown->width, shown->height, false);
    ngx::ResourceVk out_res =
        make_res(g_dlss.output.view, g_dlss.output.image, VK_IMAGE_ASPECT_COLOR_BIT, g_dlss.output.format, out_w, out_h, true);

    static const bool use_bias_mask = [] {
        const char* env = std::getenv("LD_DLSS_BIAS");
        return !env || env[0] != '0';
    }();
    g_dlss.params->Set(ngx::kParamColor, static_cast<void*>(&color_res));
    g_dlss.params->Set(ngx::kParamOutput, static_cast<void*>(&out_res));
    g_dlss.params->Set(ngx::kParamDepth, static_cast<void*>(&depth_res));
    g_dlss.params->Set(ngx::kParamMotionVectors, static_cast<void*>(&mv_res));
    g_dlss.params->Set(ngx::kParamDlssBiasMask, use_bias_mask ? static_cast<void*>(&bias_res) : nullptr);
    g_dlss.params->Set(ngx::kParamJitterOffsetX, g_jitter_px_x);
    g_dlss.params->Set(ngx::kParamJitterOffsetY, g_jitter_px_y);
    g_dlss.params->Set(ngx::kParamMVScaleX, static_cast<float>(shown->width));
    g_dlss.params->Set(ngx::kParamMVScaleY, static_cast<float>(shown->height));
    g_dlss.params->Set(ngx::kParamDlssRenderSubrectWidth, shown->width);
    g_dlss.params->Set(ngx::kParamDlssRenderSubrectHeight, shown->height);
    g_dlss.params->Set(ngx::kParamDlssPreExposure, 1.0f);
    g_dlss.params->Set(ngx::kParamDlssExposureScale, 1.0f);
    g_dlss.params->Set(ngx::kParamReset, (g_dlss.reset || !frame.reprojected) ? 1 : 0);

    const ngx::Result res = g_dlss_api.EvaluateFeature(g.command, g_dlss.handle, g_dlss.params, nullptr);
    g_dlss.reset = false;
    MoveOwnImage(g_dlss.output, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!ngx::Succeeded(res)) {
        static u32 logged = 0;
        if (logged++ < 5) {
            std::printf("[DLSS] EvaluateFeature failed (0x%08X)\n", res);
        }
        return false;
    }
    VkDescriptorImageInfo info{g.sampler, g_dlss.output.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = g_dlss.present_set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    vk.vkUpdateDescriptorSets(g.device, 1, &write, 0, nullptr);
    const float area_scale = static_cast<float>(out_w * out_h) / static_cast<float>(std::max(1u, shown->width * shown->height));
    const u32 phases = std::clamp<u32>(static_cast<u32>(std::ceil(8.0f * area_scale)), 8u, 32u);
    SetNextJitter(phases, shown->width, shown->height);
    *out_view = g_dlss.output.view;
    *out_set = g_dlss.present_set;
    return true;
}

// ---- Native-resolution 2D/3D UI separation ----
// Runs the active upscaler / temporal AA on the clean 3D scene right before the first UI draw, blits the
// upscaled 3D scene into a native-resolution RGBA8_UNORM canvas, and redirects all subsequent screen-space
// UI draws (plus 3D HUD portraits and the final screen-warp pass) onto that native canvas.
struct UiSepState {
    State::RenderTarget canvas[2]{};
    State::RenderTarget depth{};
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet present_set = VK_NULL_HANDLE;
    u32 last_src_w = 0, last_src_h = 0, last_out_w = 0, last_out_h = 0;
} g_ui_sep;

struct RetiredUiSepTarget {
    State::RenderTarget rt;
    u64 serial = 0;
};
std::vector<RetiredUiSepTarget> g_retired_ui_sep;

void DestroyUiSepTarget(State::RenderTarget& rt) {
    if (!g.device) return;
    if (rt.copy_view) vk.vkDestroyImageView(g.device, rt.copy_view, nullptr);
    if (rt.copy_image) vk.vkDestroyImage(g.device, rt.copy_image, nullptr);
    if (rt.copy_memory) vk.vkFreeMemory(g.device, rt.copy_memory, nullptr);
    if (rt.sample_view && rt.sample_view != rt.view) vk.vkDestroyImageView(g.device, rt.sample_view, nullptr);
    if (rt.raw_view && rt.raw_view != rt.view) vk.vkDestroyImageView(g.device, rt.raw_view, nullptr);
    if (rt.view) vk.vkDestroyImageView(g.device, rt.view, nullptr);
    if (rt.image) vk.vkDestroyImage(g.device, rt.image, nullptr);
    if (rt.memory) vk.vkFreeMemory(g.device, rt.memory, nullptr);
    rt = State::RenderTarget{};
}

// Defer destruction of active UI-SEP images until in-flight command buffers finish (safe across 2 frames in flight
// and mid-frame depth-format changes without calling QueueWaitIdle() mid-recording).
void RetireUiSepTarget(State::RenderTarget& rt) {
    if (rt.image || rt.view || rt.memory || rt.copy_image || rt.copy_view || rt.copy_memory) {
        g_retired_ui_sep.push_back({rt, g.frame_serial});
        rt = State::RenderTarget{};
    }
}

void DestroyUiSepResources() {
    for (RetiredUiSepTarget& r : g_retired_ui_sep) {
        DestroyUiSepTarget(r.rt);
    }
    g_retired_ui_sep.clear();
    DestroyUiSepTarget(g_ui_sep.canvas[0]);
    DestroyUiSepTarget(g_ui_sep.canvas[1]);
    DestroyUiSepTarget(g_ui_sep.depth);
    if (g_ui_sep.pool && g.device) {
        vk.vkDestroyDescriptorPool(g.device, g_ui_sep.pool, nullptr);
        g_ui_sep.pool = VK_NULL_HANDLE;
        g_ui_sep.present_set = VK_NULL_HANDLE;
    }
    g_ui_sep.last_src_w = g_ui_sep.last_src_h = g_ui_sep.last_out_w = g_ui_sep.last_out_h = 0;
}

bool EnsureUiSepCanvas(u32 w, u32 h, u32 game_w, u32 game_h) {
    if (!w || !h) return false;
    if (g_ui_sep.canvas[0].image && g_ui_sep.canvas[0].width == w && g_ui_sep.canvas[0].height == h) {
        g_ui_sep.canvas[0].game_width = g_ui_sep.canvas[1].game_width = game_w;
        g_ui_sep.canvas[0].game_height = g_ui_sep.canvas[1].game_height = game_h;
        return true;
    }
    RetireUiSepTarget(g_ui_sep.canvas[0]);
    RetireUiSepTarget(g_ui_sep.canvas[1]);
    if (!g_ui_sep.present_set) {
        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
        VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool.maxSets = 1;
        pool.poolSizeCount = 1;
        pool.pPoolSizes = &size;
        VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        alloc.descriptorSetCount = 1;
        alloc.pSetLayouts = &g.set_layout;
        if (vk.vkCreateDescriptorPool(g.device, &pool, nullptr, &g_ui_sep.pool) != VK_SUCCESS) return false;
        alloc.descriptorPool = g_ui_sep.pool;
        if (vk.vkAllocateDescriptorSets(g.device, &alloc, &g_ui_sep.present_set) != VK_SUCCESS) return false;
    }
    for (u32 i = 0; i < 2; ++i) {
        State::RenderTarget& rt = g_ui_sep.canvas[i];
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = VK_FORMAT_R8G8B8A8_UNORM;
        info.extent = {w, h, 1};
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (vk.vkCreateImage(g.device, &info, nullptr, &rt.image) != VK_SUCCESS) {
            DestroyUiSepTarget(g_ui_sep.canvas[0]);
            DestroyUiSepTarget(g_ui_sep.canvas[1]);
            return false;
        }
        VkMemoryRequirements needs{};
        vk.vkGetImageMemoryRequirements(g.device, rt.image, &needs);
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = needs.size;
        allocate.memoryTypeIndex = FindMemoryType(needs);
        if (allocate.memoryTypeIndex == UINT32_MAX || vk.vkAllocateMemory(g.device, &allocate, nullptr, &rt.memory) != VK_SUCCESS ||
            vk.vkBindImageMemory(g.device, rt.image, rt.memory, 0) != VK_SUCCESS) {
            DestroyUiSepTarget(g_ui_sep.canvas[0]);
            DestroyUiSepTarget(g_ui_sep.canvas[1]);
            return false;
        }
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = rt.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = VK_FORMAT_R8G8B8A8_UNORM;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vk.vkCreateImageView(g.device, &view, nullptr, &rt.view) != VK_SUCCESS) {
            DestroyUiSepTarget(g_ui_sep.canvas[0]);
            DestroyUiSepTarget(g_ui_sep.canvas[1]);
            return false;
        }
        rt.format = VK_FORMAT_R8G8B8A8_UNORM;
        rt.width = w;
        rt.height = h;
        rt.game_width = game_w;
        rt.game_height = game_h;
        rt.depth = false;
        rt.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    return true;
}

bool EnsureUiSepDepth(u32 w, u32 h, VkFormat fmt, u32 game_w, u32 game_h) {
    if (!w || !h || fmt == VK_FORMAT_UNDEFINED) return false;
    if (g_ui_sep.depth.image && g_ui_sep.depth.width == w && g_ui_sep.depth.height == h && g_ui_sep.depth.format == fmt) {
        g_ui_sep.depth.game_width = game_w;
        g_ui_sep.depth.game_height = game_h;
        return true;
    }
    RetireUiSepTarget(g_ui_sep.depth);
    State::RenderTarget& rt = g_ui_sep.depth;
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = fmt;
    info.extent = {w, h, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (vk.vkCreateImage(g.device, &info, nullptr, &rt.image) != VK_SUCCESS) {
        rt = State::RenderTarget{};
        return false;
    }
    VkMemoryRequirements needs{};
    vk.vkGetImageMemoryRequirements(g.device, rt.image, &needs);
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = needs.size;
    allocate.memoryTypeIndex = FindMemoryType(needs);
    if (allocate.memoryTypeIndex == UINT32_MAX || vk.vkAllocateMemory(g.device, &allocate, nullptr, &rt.memory) != VK_SUCCESS ||
        vk.vkBindImageMemory(g.device, rt.image, rt.memory, 0) != VK_SUCCESS) {
        DestroyUiSepTarget(rt);
        return false;
    }
    const bool has_stencil = fmt == VK_FORMAT_D32_SFLOAT_S8_UINT || fmt == VK_FORMAT_D24_UNORM_S8_UINT || fmt == VK_FORMAT_D16_UNORM_S8_UINT;
    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view.image = rt.image;
    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view.format = fmt;
    view.subresourceRange = {static_cast<VkImageAspectFlags>(VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)),
                             0, 1, 0, 1};
    if (vk.vkCreateImageView(g.device, &view, nullptr, &rt.view) != VK_SUCCESS) {
        DestroyUiSepTarget(rt);
        return false;
    }
    view.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    if (vk.vkCreateImageView(g.device, &view, nullptr, &rt.sample_view) != VK_SUCCESS) {
        DestroyUiSepTarget(rt);
        return false;
    }
    rt.format = fmt;
    rt.width = w;
    rt.height = h;
    rt.game_width = game_w;
    rt.game_height = game_h;
    rt.depth = true;
    rt.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return true;
}

void ComputeUpscaleExtent(u32 src_w, u32 src_h, u32* out_w, u32* out_h) {
    float ow = static_cast<float>(g.extent.width), oh = static_cast<float>(g.extent.height);
    if (src_w && src_h) {
        const float img_aspect = static_cast<float>(src_w) / src_h;
        const float win_aspect = ow / oh;
        if (win_aspect > img_aspect * 1.01f) {
            ow = std::floor(oh * img_aspect);
        } else if (win_aspect < img_aspect * 0.99f) {
            oh = std::floor(ow / img_aspect);
        }
    }
    u32 uw = static_cast<u32>(ow), uh = static_cast<u32>(oh);
    const u64 target = g_upscale_target.load(std::memory_order_relaxed);
    const u32 target_w = static_cast<u32>(target >> 32), target_h = static_cast<u32>(target);
    if (target_w && target_h && src_w && src_h) {
        const float img_aspect = static_cast<float>(src_w) / src_h;
        const float tgt_aspect = static_cast<float>(target_w) / target_h;
        if (tgt_aspect > img_aspect * 1.01f) {
            uh = target_h;
            uw = static_cast<u32>(std::floor(target_h * img_aspect));
        } else if (tgt_aspect < img_aspect * 0.99f) {
            uw = target_w;
            uh = static_cast<u32>(std::floor(target_w / img_aspect));
        } else {
            uw = target_w;
            uh = target_h;
        }
    }
    *out_w = std::max(1u, uw);
    *out_h = std::max(1u, uh);
}

void DestroyPostPipelines();

void DestroyUpscalerContexts() {
    DestroyPostPipelines();
    DestroyUiSepResources();
    DestroyDlssContext();
    DestroyOwnImage(g_dlss.output);
    if (g_dlss.pool && g.device) {
        vk.vkDestroyDescriptorPool(g.device, g_dlss.pool, nullptr);
        g_dlss.pool = VK_NULL_HANDLE;
        g_dlss.present_set = VK_NULL_HANDLE;
    }
    ShutdownDlssDevice();
    DestroyXessContext();
    DestroyOwnImage(g_xess.output);
    if (g_xess.pool && g.device) {
        vk.vkDestroyDescriptorPool(g.device, g_xess.pool, nullptr);
        g_xess.pool = VK_NULL_HANDLE;
        g_xess.present_set = VK_NULL_HANDLE;
    }
    DestroyFfxContext();
    DestroyOwnImage(g_ffx.color);
    DestroyOwnImage(g_ffx.motion);
    DestroyOwnImage(g_ffx.depth[0]);
    DestroyOwnImage(g_ffx.depth[1]);
    DestroyOwnImage(g_ffx.reactive);
    DestroyOwnImage(g_ffx.output);
}

// ---- DIAGNOSTICO 1.9.1 (LD_GRAB_TRIGGER=<arquivo>, LD_GRAB_DIR=<pasta>, LD_GRAB_COUNT=n): quadros consecutivos ----
// Quando o arquivo-gatilho aparece, os proximos n quadros sao gravados em <pasta>: a imagem do jogo (antes do AA, "jogo_NNN")
// e a que vai para a janela (TAA / FSR / a mesma, "saida_NNN"), em PPM 8 bits. Para achar cintilacao entre quadros.
struct GrabState {
    bool enabled = false, init = false;
    std::filesystem::path trigger, dir;
    u32 count = 24, done = 0, active = 0;
    State::HostBuffer buffers[2];
    u32 width[2]{}, height[2]{}, bpp[2]{};
    bool half[2]{}, pending = false;
    u64 checks = 0;
} g_grab;

bool GrabWanted() {
    if (!g_grab.init) {
        g_grab.init = true;
        const char* trigger = std::getenv("LD_GRAB_TRIGGER");
        const char* dir = std::getenv("LD_GRAB_DIR");
        g_grab.enabled = trigger && dir;
        if (g_grab.enabled) {
            g_grab.trigger = trigger;
            g_grab.dir = dir;
            if (const char* n = std::getenv("LD_GRAB_COUNT")) {
                g_grab.count = std::clamp(std::atoi(n), 1, 240);
            }
        }
    }
    if (!g_grab.enabled) {
        return false;
    }
    if (!g_grab.active && (++g_grab.checks % 15) == 0 && std::filesystem::exists(g_grab.trigger)) {
        std::error_code ec;
        std::filesystem::remove(g_grab.trigger, ec);
        std::filesystem::create_directories(g_grab.dir, ec);
        g_grab.active = g_grab.count;
        // a numeracao continua entre gatilhos (parado 000-023, andando 024-047...)
        std::printf("[GRAB] recording %u consecutive frames to %s\n", g_grab.count, g_grab.dir.string().c_str());
    }
    return g_grab.active > 0;
}

// Copia a imagem (em SHADER_READ_ONLY) para o buffer i; o arquivo sai no proximo quadro (depois da cerca).
void GrabImage(u32 i, VkImage image, u32 width, u32 height, VkFormat format,
               VkImageLayout layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
    const bool half = format == VK_FORMAT_R16G16B16A16_SFLOAT;
    const u32 bpp = half ? 8 : 4;
    const u64 bytes = static_cast<u64>(width) * height * bpp;
    if (!g_grab.buffers[i].buffer || g_grab.buffers[i].size < bytes) {
        if (g_grab.buffers[i].buffer) {
            return; // tamanho mudou no meio: ignora
        }
        if (!CreateHostBuffer(g_grab.buffers[i], bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, "grab")) {
            return;
        }
    }
    Transition(g.command, image, VK_IMAGE_ASPECT_COLOR_BIT, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {width, height, 1};
    vk.vkCmdCopyImageToBuffer(g.command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_grab.buffers[i].buffer, 1, &region);
    Transition(g.command, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout);
    g_grab.width[i] = width;
    g_grab.height[i] = height;
    g_grab.bpp[i] = bpp;
    g_grab.half[i] = half;
    g_grab.pending = true;
}

float HalfToFloat(u16 h) {
    const u32 sign = (h >> 15) & 1, exp = (h >> 10) & 31, mant = h & 1023;
    float v = exp == 0 ? std::ldexp(static_cast<float>(mant), -24) : exp == 31 ? 65504.0f : std::ldexp(static_cast<float>(mant | 1024), static_cast<int>(exp) - 25);
    return sign ? -v : v;
}

// Depois da cerca do quadro anterior: grava os PPM.
void GrabFlush() {
    if (!g_grab.pending) {
        return;
    }
    g_grab.pending = false;
    static const char* names[2] = {"jogo", "janela"};
    for (u32 i = 0; i < 2; ++i) {
        if (!g_grab.width[i]) {
            continue;
        }
        // bruto (rapido; o script converte): cabecalho "LDGRAB largura altura bytes_por_pixel meio_float" + pixels
        char name[64];
        std::snprintf(name, sizeof(name), "%s_%03u.raw", names[i], g_grab.done);
        FILE* f = _wfopen((g_grab.dir / name).c_str(), L"wb");
        if (!f) {
            continue;
        }
        std::fprintf(f, "LDGRAB %u %u %u %u\n", g_grab.width[i], g_grab.height[i], g_grab.bpp[i], g_grab.half[i] ? 1u : 0u);
        std::fwrite(g_grab.buffers[i].mapped, 1, static_cast<size_t>(g_grab.width[i]) * g_grab.height[i] * g_grab.bpp[i], f);
        std::fclose(f);
        g_grab.width[i] = 0;
    }
    ++g_grab.done;
}

// ---- 1.9.1: reducao para a janela (imagem maior que a area dela) com filtro de area: downscale.frag ----
struct DownState {
    bool tried = false;
    VkShaderModule fs = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE, pipeline_rt = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkDescriptorSet set = VK_NULL_HANDLE;
} g_down;

bool EnsureDown() {
    if (!EnsureFsr()) { // layout, vertex shader e pipeline base do FSR 1
        return false;
    }
    if (!g_down.tried) {
        g_down.tried = true;
        g_down.fs = FsrModule(kDownscaleFrag, sizeof(kDownscaleFrag));
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.descriptorPool = g.descriptor_pool;
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts = &g.set_layout;
        if (vk.vkAllocateDescriptorSets(g.device, &allocate, &g_down.set) != VK_SUCCESS) {
            g_down.set = VK_NULL_HANDLE;
        }
        if (g_down.fs) {
            g_down.pipeline_rt = FsrPipeline(g_down.fs, VK_FORMAT_R8G8B8A8_UNORM);
        }
    }
    if (!g_down.fs || !g_down.set) {
        return false;
    }
    if (g_down.format != g.window_format) {
        if (g_down.pipeline) {
            vk.vkDestroyPipeline(g.device, g_down.pipeline, nullptr);
        }
        g_down.pipeline = FsrPipeline(g_down.fs, g.window_format);
        g_down.format = g.window_format;
    }
    return g_down.pipeline != VK_NULL_HANDLE;
}

void DownscaleDraw(VkImageView view, u32 src_w, u32 src_h, float x, float y, float w, float h,
                   VkPipeline target_pipeline = VK_NULL_HANDLE) {
    VkDescriptorImageInfo info{g.sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = g_down.set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    vk.vkUpdateDescriptorSets(g.device, 1, &write, 0, nullptr);
    const VkViewport viewport{x, y, w, h, 0.0f, 1.0f};
    const VkRect2D scissor{{static_cast<s32>(x), static_cast<s32>(y)}, {static_cast<u32>(w), static_cast<u32>(h)}};
    vk.vkCmdBindPipeline(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, target_pipeline ? target_pipeline : g_down.pipeline);
    vk.vkCmdSetViewport(g.command, 0, 1, &viewport);
    vk.vkCmdSetScissor(g.command, 0, 1, &scissor);
    FsrPush push{};
    const float sw = static_cast<float>(src_w), sh = static_cast<float>(src_h);
    const float c[8] = {sw, sh, 1.0f / sw, 1.0f / sh, w, h, std::max(1.0f, sw / w), std::max(1.0f, sh / h)};
    for (int i = 0; i < 8; ++i) {
        push.con[i / 4][i % 4] = FloatBits(c[i]);
    }
    push.origin[0] = x;
    push.origin[1] = y;
    vk.vkCmdPushConstants(g.command, g_fsr.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    vk.vkCmdBindDescriptorSets(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, g_fsr.layout, 0, 1, &g_down.set, 0, nullptr);
    vk.vkCmdDraw(g.command, 3, 1, 0, 0);
}

// ---- Controle de imagem em tempo real (painel F3): cor, brilho, contraste, saturacao, vibracao, gama, temperatura, nitidez ----
std::mutex g_grade_mutex;
ImageColorSettings g_grade_cfg;
std::atomic<float> g_videoout_gamma{1.0f};

bool IsColorGradeActive(const ImageColorSettings& s) {
    return std::fabs(s.brightness) > 1e-3f || std::fabs(s.contrast - 1.0f) > 1e-3f ||
           std::fabs(s.saturation - 1.0f) > 1e-3f || std::fabs(s.vibrance) > 1e-3f ||
           std::fabs(s.gamma - 1.0f) > 1e-3f || std::fabs(s.temperature) > 1e-3f ||
           std::fabs(s.tint) > 1e-3f || std::fabs(s.red - 1.0f) > 1e-3f ||
           std::fabs(s.green - 1.0f) > 1e-3f || std::fabs(s.blue - 1.0f) > 1e-3f ||
           std::fabs(s.sharpness) > 1e-3f;
}

struct ColorGradePush {
    float rect[4];           // x, y, w, h
    float inv_src_bright[4]; // 1/src_w, 1/src_h, brightness, contrast
    float color_params[4];   // saturation, vibrance, inv_gamma, sharpness
    float rgb_gain[4];       // gain_r, gain_g, gain_b, peso do AA espacial
};
static_assert(sizeof(ColorGradePush) == 64);

OwnImage g_spatial_output;
VkDescriptorSet g_spatial_present_set = VK_NULL_HANDLE;

// O RCAS le um pixel por texel. Quando o alvo e diferente da janela, finalize o FSR no proprio alvo.
bool FsrOutput(VkImageView* view, VkDescriptorSet* set) {
    const auto width = g_fsr.width, height = g_fsr.height;
    const bool update_set = !g_spatial_present_set || width != g_spatial_output.width || height != g_spatial_output.height;
    if (!g_fsr.rcas_rt || !EnsureOwnImage(g_spatial_output, width, height, VK_FORMAT_R8G8B8A8_UNORM,
                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) return false;
    if (!g_spatial_present_set) {
        VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        alloc.descriptorPool = g.descriptor_pool;
        alloc.descriptorSetCount = 1;
        alloc.pSetLayouts = &g.set_layout;
        if (vk.vkAllocateDescriptorSets(g.device, &alloc, &g_spatial_present_set) != VK_SUCCESS) return false;
    }
    Transition(g.command, g_spatial_output.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = g_spatial_output.view;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea = {{0, 0}, {width, height}};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &color;
    vk.vkCmdBeginRendering(g.command, &rendering);
    FsrRcasDraw(0, 0, static_cast<float>(width), static_cast<float>(height), g_fsr.rcas_rt);
    vk.vkCmdEndRendering(g.command);
    Transition(g.command, g_spatial_output.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (update_set) {
        VkDescriptorImageInfo image{g.sampler, g_spatial_output.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = g_spatial_present_set;
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo = &image;
        vk.vkUpdateDescriptorSets(g.device, 1, &write, 0, nullptr);
    }
    *view = g_spatial_output.view;
    *set = g_spatial_present_set;
    return true;
}

struct ColorGradeState {
    bool tried = false, ok = false;
    VkShaderModule vert = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkDescriptorSet set = VK_NULL_HANDLE;
    OwnImage rt;
} g_grade;

bool EnsureColorGrade() {
    if (!g_grade.tried) {
        g_grade.tried = true;
        g_grade.vert = FsrModule(kFullscreenVert, sizeof(kFullscreenVert));
        const std::vector<u32> spv = BuildColorGradeFragmentShader();
        g_grade.fs = FsrModule(spv.data(), spv.size() * sizeof(u32));
        VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(ColorGradePush)};
        VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout.setLayoutCount = 1;
        layout.pSetLayouts = &g.set_layout;
        layout.pushConstantRangeCount = 1;
        layout.pPushConstantRanges = &range;
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.descriptorPool = g.descriptor_pool;
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts = &g.set_layout;
        g_grade.ok = g_grade.vert && g_grade.fs &&
                     vk.vkCreatePipelineLayout(g.device, &layout, nullptr, &g_grade.layout) == VK_SUCCESS &&
                     vk.vkAllocateDescriptorSets(g.device, &allocate, &g_grade.set) == VK_SUCCESS;
    }
    if (!g_grade.ok) {
        return false;
    }
    if (g_grade.format != g.window_format) {
        if (g_grade.pipeline) {
            vk.vkDestroyPipeline(g.device, g_grade.pipeline, nullptr);
        }
        g_grade.pipeline = FsrPipeline(g_grade.fs, g.window_format, g_grade.vert, g_grade.layout);
        g_grade.format = g.window_format;
        g_grade.ok = g_grade.pipeline != VK_NULL_HANDLE;
    }
    return g_grade.ok;
}

void ColorGradeDraw(VkImageView view, u32 src_w, u32 src_h, float x, float y, float w, float h,
                    const ImageColorSettings& cfg, bool spatial_aa) {
    VkDescriptorImageInfo info{g.sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = g_grade.set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &info;
    vk.vkUpdateDescriptorSets(g.device, 1, &write, 0, nullptr);
    const VkViewport viewport{x, y, w, h, 0.0f, 1.0f};
    const VkRect2D scissor{{static_cast<s32>(x), static_cast<s32>(y)}, {static_cast<u32>(w), static_cast<u32>(h)}};
    vk.vkCmdBindPipeline(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, g_grade.pipeline);
    vk.vkCmdSetViewport(g.command, 0, 1, &viewport);
    vk.vkCmdSetScissor(g.command, 0, 1, &scissor);

    const float temp = std::clamp(cfg.temperature, -1.0f, 1.0f);
    const float tint = std::clamp(cfg.tint, -1.0f, 1.0f);
    const float temp_r = std::max(0.1f, 1.0f + 0.18f * temp);
    const float temp_g = std::max(0.1f, 1.0f + 0.04f * temp);
    const float temp_b = std::max(0.1f, 1.0f - 0.18f * temp);
    const float tint_r = std::max(0.1f, 1.0f + 0.08f * tint);
    const float tint_g = std::max(0.1f, 1.0f - 0.15f * tint);
    const float tint_b = std::max(0.1f, 1.0f + 0.08f * tint);
    const ColorGradePush push{
        {x, y, std::max(1.0f, w), std::max(1.0f, h)},
        {1.0f / static_cast<float>(std::max(1u, src_w)),
         1.0f / static_cast<float>(std::max(1u, src_h)),
         std::clamp(cfg.brightness, -0.5f, 0.5f),
         std::clamp(cfg.contrast, 0.1f, 3.0f)},
        {std::clamp(cfg.saturation, 0.0f, 3.0f),
         std::clamp(cfg.vibrance, -1.0f, 1.0f),
         1.0f / std::clamp(cfg.gamma, 0.25f, 4.0f),
         std::clamp(cfg.sharpness, 0.0f, 1.0f)},
        {std::clamp(cfg.red, 0.1f, 2.0f) * temp_r * tint_r,
         std::clamp(cfg.green, 0.1f, 2.0f) * temp_g * tint_g,
         std::clamp(cfg.blue, 0.1f, 2.0f) * temp_b * tint_b,
         spatial_aa ? 0.55f : 0.0f},
    };
    vk.vkCmdPushConstants(g.command, g_grade.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    vk.vkCmdBindDescriptorSets(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, g_grade.layout, 0, 1, &g_grade.set, 0, nullptr);
    vk.vkCmdDraw(g.command, 3, 1, 0, 0);
}

void ResetDynamicPipelineState() {
    if (!g.gpl) {
        return;
    }
    vk.vkCmdSetCullMode(g.command, VK_CULL_MODE_NONE);
    vk.vkCmdSetFrontFace(g.command, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    if (g.set_depth_clamp) {
        g.set_depth_clamp(g.command, VK_FALSE);
    }
    vk.vkCmdSetDepthTestEnable(g.command, VK_FALSE);
    vk.vkCmdSetDepthWriteEnable(g.command, VK_FALSE);
    vk.vkCmdSetDepthCompareOp(g.command, VK_COMPARE_OP_ALWAYS);
    vk.vkCmdSetStencilTestEnable(g.command, VK_FALSE);
}

// ---- HDR nativo: a cena HDR do jogo devolve os realces na saida HDR10 / scRGB (shaders hdr_*.frag) ----
// No jogo, a cena e desenhada num alvo RGBA16F (luz linear), o tonemap a comprime num alvo RGBA8, alguns passes de tela
// cheia (profundidade de campo, AA) seguem nele e so depois vem a interface (HUD, textos, menus). O quadro e acompanhado
// no DrawFrame: o draw que le um alvo HDR do tamanho da tela e grava num RGBA8 do mesmo tamanho e o tonemap; o primeiro
// draw depois dele que nao e um passe de tela cheia (3 vertices, so alvos como textura) comeca a interface, e o alvo
// e copiado ali (a imagem SDR sem interface). Na apresentacao: escala cena -> SDR (hdr_exposure + hdr_reduce),
// acrescimo por pixel (hdr_delta) e a saida (hdr_output), com a interface e as sobreposicoes do port no paper white.
struct HdrPush {
    float v[16];
};
static_assert(sizeof(HdrPush) == 64);
constexpr u32 kHdrGridW = 32, kHdrGridH = 18;
constexpr u32 kHdrBindings = 5; // imagens por set (todas as passagens usam o mesmo layout; as que sobram ficam sem uso)

struct HdrPassState {
    bool tried = false, ok = false;
    VkShaderModule vert = VK_NULL_HANDLE, exposure_fs = VK_NULL_HANDLE, reduce_fs = VK_NULL_HANDLE, delta_fs = VK_NULL_HANDLE,
                   output_fs = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSet sets[4]{}; // grade, reducao, acrescimo, saida
    VkPipeline exposure = VK_NULL_HANDLE, reduce = VK_NULL_HANDLE, delta = VK_NULL_HANDLE, output = VK_NULL_HANDLE;
    VkFormat output_format = VK_FORMAT_UNDEFINED;
    OwnImage sdr;      // o alvo SDR do jogo logo antes da interface (copia, RGBA8)
    OwnImage ui;       // a imagem com a interface logo antes da distorcao final da tela (copia, RGBA8)
    OwnImage prewarp;  // a imagem que entrou na malha de distorcao, quando ela vem antes da interface (copia, RGBA8)
    OwnImage stats;    // grade kHdrGridW x kHdrGridH (RGBA16F)
    OwnImage scale[2]; // 1x1 (RGBA16F): a do quadro anterior e a deste
    u32 scale_index = 0;
    OwnImage gain;     // acrescimo HDR, resolucao de render (RGBA16F)
    OwnImage window;   // imagem do jogo na janela, SDR (B8G8R8A8)
    OwnImage overlay;  // sobreposicoes do port (B8G8R8A8, alfa pre-multiplicado)
    std::chrono::steady_clock::time_point last_reduce{};
} g_hdrp;

// O que o DrawFrame achou no quadro que esta gravando.
struct HdrFrame {
    State::RenderTarget* scene = nullptr;      // cena HDR lida pelo tonemap
    State::RenderTarget* tonemapped = nullptr; // alvo SDR gravado pelo tonemap
    bool snapshot = false;                     // g_hdrp.sdr tem a imagem antes da interface deste quadro
    bool scene_overwritten = false;            // algo gravou na cena depois do tonemap (nao serve mais)
    bool ui_started = false;                   // houve interface depois do tonemap (sem ela, a imagem final ja e a sem interface)
    bool ui_copy = false;                      // g_hdrp.ui tem a imagem com interface antes da distorcao da tela
    bool prewarp_copy = false;                 // g_hdrp.prewarp tem a imagem antes da distorcao (sem interface)
} g_hdr_frame;

// Depois da interface, o jogo ainda passa a tela inteira por uma malha de 16x16 quads (distorcao de tela: portais,
// ondulacoes; parada, e a identidade). Comparar a imagem final com a sem interface marcaria a tela toda como interface
// nos quadros em que a malha mexe; a comparacao usa a imagem que entra nela.
constexpr u64 kHdrScreenWarpPair = 0x6ce1c53845654d05ull;

bool HdrOutputActive() {
    const int state = g_hdr_state.load(std::memory_order_relaxed);
    return state == static_cast<int>(HdrState::kHdr10) || state == static_cast<int>(HdrState::kScRgb);
}

bool EnsureHdrPasses() {
    if (!g_hdrp.tried) {
        g_hdrp.tried = true;
        g_hdrp.vert = FsrModule(kFullscreenVert, sizeof(kFullscreenVert));
        g_hdrp.exposure_fs = FsrModule(kHdrExposureFrag, sizeof(kHdrExposureFrag));
        g_hdrp.reduce_fs = FsrModule(kHdrReduceFrag, sizeof(kHdrReduceFrag));
        g_hdrp.delta_fs = FsrModule(kHdrDeltaFrag, sizeof(kHdrDeltaFrag));
        g_hdrp.output_fs = FsrModule(kHdrOutputFrag, sizeof(kHdrOutputFrag));
        VkDescriptorSetLayoutBinding bindings[kHdrBindings]{};
        for (u32 i = 0; i < kHdrBindings; ++i) {
            bindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        }
        VkDescriptorSetLayoutCreateInfo set_layout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        set_layout.bindingCount = kHdrBindings;
        set_layout.pBindings = bindings;
        VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 * kHdrBindings};
        VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool.maxSets = 4;
        pool.poolSizeCount = 1;
        pool.pPoolSizes = &pool_size;
        VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(HdrPush)};
        bool ok = g_hdrp.vert && g_hdrp.exposure_fs && g_hdrp.reduce_fs && g_hdrp.delta_fs && g_hdrp.output_fs &&
                  vk.vkCreateDescriptorSetLayout(g.device, &set_layout, nullptr, &g_hdrp.set_layout) == VK_SUCCESS &&
                  vk.vkCreateDescriptorPool(g.device, &pool, nullptr, &g_hdrp.pool) == VK_SUCCESS;
        if (ok) {
            VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            layout.setLayoutCount = 1;
            layout.pSetLayouts = &g_hdrp.set_layout;
            layout.pushConstantRangeCount = 1;
            layout.pPushConstantRanges = &range;
            const VkDescriptorSetLayout layouts[4] = {g_hdrp.set_layout, g_hdrp.set_layout, g_hdrp.set_layout, g_hdrp.set_layout};
            VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            allocate.descriptorPool = g_hdrp.pool;
            allocate.descriptorSetCount = 4;
            allocate.pSetLayouts = layouts;
            ok = vk.vkCreatePipelineLayout(g.device, &layout, nullptr, &g_hdrp.layout) == VK_SUCCESS &&
                 vk.vkAllocateDescriptorSets(g.device, &allocate, g_hdrp.sets) == VK_SUCCESS;
        }
        if (ok) {
            g_hdrp.exposure = FsrPipeline(g_hdrp.exposure_fs, VK_FORMAT_R16G16B16A16_SFLOAT, g_hdrp.vert, g_hdrp.layout);
            g_hdrp.reduce = FsrPipeline(g_hdrp.reduce_fs, VK_FORMAT_R16G16B16A16_SFLOAT, g_hdrp.vert, g_hdrp.layout);
            g_hdrp.delta = FsrPipeline(g_hdrp.delta_fs, VK_FORMAT_R16G16B16A16_SFLOAT, g_hdrp.vert, g_hdrp.layout);
            ok = g_hdrp.exposure && g_hdrp.reduce && g_hdrp.delta;
        }
        g_hdrp.ok = ok;
        std::printf("[HDR] passes: %s\n", ok ? "ready" : "FAILED (SDR image on the HDR output)");
    }
    if (g_hdrp.ok && g_hdrp.output_format != g.format.format) {
        if (g_hdrp.output) {
            vk.vkDestroyPipeline(g.device, g_hdrp.output, nullptr);
        }
        g_hdrp.output = FsrPipeline(g_hdrp.output_fs, g.format.format, g_hdrp.vert, g_hdrp.layout);
        g_hdrp.output_format = g.format.format;
    }
    return g_hdrp.ok && g_hdrp.output;
}

void HdrBind(VkDescriptorSet set, std::initializer_list<VkImageView> views) {
    VkDescriptorImageInfo infos[kHdrBindings]{};
    VkWriteDescriptorSet writes[kHdrBindings]{};
    u32 count = 0;
    for (VkImageView view : views) {
        if (count == kHdrBindings) {
            break;
        }
        infos[count] = {g.sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        writes[count] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[count].dstSet = set;
        writes[count].dstBinding = count;
        writes[count].descriptorCount = 1;
        writes[count].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[count].pImageInfo = &infos[count];
        ++count;
    }
    vk.vkUpdateDescriptorSets(g.device, count, writes, 0, nullptr);
}

// Um triangulo de tela cheia de `pipeline` em `target` (w x h), com o set e as constantes dados.
void HdrRun(VkPipeline pipeline, VkDescriptorSet set, VkImageView target, u32 width, u32 height, const HdrPush& push) {
    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = target;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea = {{0, 0}, {width, height}};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &color;
    vk.vkCmdBeginRendering(g.command, &rendering);
    ResetDynamicPipelineState();
    const VkViewport viewport{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
    const VkRect2D scissor{{0, 0}, {width, height}};
    vk.vkCmdBindPipeline(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vk.vkCmdSetViewport(g.command, 0, 1, &viewport);
    vk.vkCmdSetScissor(g.command, 0, 1, &scissor);
    vk.vkCmdPushConstants(g.command, g_hdrp.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
    vk.vkCmdBindDescriptorSets(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, g_hdrp.layout, 0, 1, &set, 0, nullptr);
    vk.vkCmdDraw(g.command, 3, 1, 0, 0);
    vk.vkCmdEndRendering(g.command);
}

// Copia o alvo SDR do jogo (antes do primeiro draw da interface). Fora de um passe.
bool HdrSnapshotSdr(State::RenderTarget* target, OwnImage& copy) {
    if (!EnsureOwnImage(copy, target->width, target->height, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        return false;
    }
    TransitionTarget(target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    copy.layout = VK_IMAGE_LAYOUT_UNDEFINED; // o conteudo antigo nao interessa
    MoveOwnImage(copy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {target->width, target->height, 1};
    vk.vkCmdCopyImage(g.command, target->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy.image,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    MoveOwnImage(copy, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return true;
}

// Na apresentacao (fora de passes, `shown` ja em SHADER_READ_ONLY): grade, escala e acrescimo. false = quadro sem cena
// HDR reconhecida (telas de carregamento, pausa, videos): a saida fica so com a imagem SDR no paper white.
bool HdrPrepare(State::RenderTarget* shown) {
    HdrFrame& frame = g_hdr_frame;
    if (!shown || !frame.scene || (frame.ui_started && !frame.snapshot) || frame.scene_overwritten ||
        frame.scene->layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        return false;
    }
    const u32 width = shown->width, height = shown->height;
    if ((frame.snapshot && (g_hdrp.sdr.width != width || g_hdrp.sdr.height != height)) || frame.scene->width != width ||
        frame.scene->height != height) {
        return false;
    }
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!EnsureOwnImage(g_hdrp.stats, kHdrGridW, kHdrGridH, VK_FORMAT_R16G16B16A16_SFLOAT, usage) ||
        !EnsureOwnImage(g_hdrp.gain, width, height, VK_FORMAT_R16G16B16A16_SFLOAT, usage)) {
        return false;
    }
    for (OwnImage& scale : g_hdrp.scale) {
        if (scale.image) {
            continue;
        }
        if (!EnsureOwnImage(scale, 1, 1, VK_FORMAT_R16G16B16A16_SFLOAT, usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
            return false;
        }
        MoveOwnImage(scale, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); // comeca "sem escala" (ja vale = 0)
        const VkClearColorValue zero{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk.vkCmdClearColorImage(g.command, scale.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
    }
    TransitionTarget(frame.scene, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const VkImageView shown_view = shown->raw_view ? shown->raw_view : shown->view;
    const VkImageView final_view = frame.ui_copy ? g_hdrp.ui.view : shown_view;
    const VkImageView sdr_view = frame.snapshot ? g_hdrp.sdr.view : final_view;
    // a malha de distorcao do jogo: antes da interface, a imagem que entrou nela x a SDR; depois, a com interface que
    // entrou x a final. Sem ela, a SDR x ela mesma (parada).
    const bool warp_after_ui = frame.ui_copy;
    const VkImageView warp_before = warp_after_ui ? g_hdrp.ui.view : frame.prewarp_copy ? g_hdrp.prewarp.view : sdr_view;
    const VkImageView warp_after = warp_after_ui ? shown_view : sdr_view;

    // 1. grade: log2(SDR / cena) nos tons medios
    HdrPush push{};
    push.v[0] = static_cast<float>(width);
    push.v[1] = static_cast<float>(height);
    push.v[2] = static_cast<float>(kHdrGridW);
    push.v[3] = static_cast<float>(kHdrGridH);
    push.v[4] = 0.03f; // tons medios (luma linear do SDR): longe do preto e antes do joelho do tonemap
    push.v[5] = 0.45f;
    g_hdrp.stats.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    MoveOwnImage(g_hdrp.stats, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    HdrBind(g_hdrp.sets[0], {sdr_view, frame.scene->view, warp_before, warp_after});
    HdrRun(g_hdrp.exposure, g_hdrp.sets[0], g_hdrp.stats.view, kHdrGridW, kHdrGridH, push);
    MoveOwnImage(g_hdrp.stats, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    // 2. reducao 1x1, suavizada no tempo (constante de ~0,25 s, igual em 30 ou 240 FPS)
    const auto now = std::chrono::steady_clock::now();
    const double dt = g_hdrp.last_reduce.time_since_epoch().count()
        ? std::clamp(std::chrono::duration<double>(now - g_hdrp.last_reduce).count(), 0.0, 0.5) : 0.5;
    g_hdrp.last_reduce = now;
    OwnImage& previous = g_hdrp.scale[g_hdrp.scale_index];
    OwnImage& current = g_hdrp.scale[g_hdrp.scale_index ^ 1];
    MoveOwnImage(previous, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    current.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    MoveOwnImage(current, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    push = {};
    push.v[0] = static_cast<float>(kHdrGridW);
    push.v[1] = static_cast<float>(kHdrGridH);
    push.v[2] = static_cast<float>(1.0 - std::exp(-dt / 0.25));
    push.v[3] = 2.0f; // pontos validos minimos (em fracoes de celula: ~128 pontos)
    push.v[4] = 0.03f; // diferenca media (gama) de um bloco parado da malha de distorcao
    push.v[5] = 0.6f;  // fracao de blocos parados para a cena corresponder (as faixas de cinema ocupam ~25%)
    HdrBind(g_hdrp.sets[1], {g_hdrp.stats.view, previous.view});
    HdrRun(g_hdrp.reduce, g_hdrp.sets[1], current.view, 1, 1, push);
    MoveOwnImage(current, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    g_hdrp.scale_index ^= 1;

    // 3. acrescimo por pixel
    const float paper_white = std::clamp(g_hdr_paper_white.load(std::memory_order_relaxed), 80.0f, 500.0f);
    const float peak = std::clamp(g_hdr_peak.load(std::memory_order_relaxed), 400.0f, 10000.0f);
    push = {};
    push.v[0] = 0.35f; // realce: o maior canal SDR (linear) a partir do qual o pixel comeca a ganhar brilho...
    push.v[1] = 0.95f; // ... e onde ganha tudo
    push.v[2] = 0.60f; // quanto da cor da cena volta nos realces fortes (luz saturada que o tonemap lavou de branco)
    push.v[4] = 1.5f;  // contraste local (pixel / entorno) a partir do qual o realce e uma fonte de luz...
    push.v[5] = 4.0f;  // ... e onde e uma por inteiro
    push.v[6] = 0.12f; // fracao do ganho que uma area clara grande (parede branca, ceu) recebe
    push.v[8] = 0.012f; // diferenca (gama) entre a imagem final e a sem interface: a partir daqui o pixel e interface...
    push.v[9] = 0.050f; // ... e daqui em diante, interface opaca
    push.v[10] = std::max(1.0f, peak / paper_white); // ganho maximo: o branco de uma luz vai ao brilho maximo
    push.v[11] = warp_after_ui ? 1.0f : 0.0f;
    push.v[12] = static_cast<float>(width);
    push.v[13] = static_cast<float>(height);
    g_hdrp.gain.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    MoveOwnImage(g_hdrp.gain, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    HdrBind(g_hdrp.sets[2], {final_view, sdr_view, frame.scene->view, current.view, g_hdrp.stats.view});
    HdrRun(g_hdrp.delta, g_hdrp.sets[2], g_hdrp.gain.view, width, height, push);
    MoveOwnImage(g_hdrp.gain, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return true;
}

// Saida no swapchain (imagem `image_index`, deixada em COLOR_ATTACHMENT_OPTIMAL). window e overlay em SHADER_READ_ONLY.
void HdrOutput(u32 image_index, bool delta, float x, float y, float w, float h) {
    static const int debug = std::getenv("LD_HDR_DEBUG") ? std::atoi(std::getenv("LD_HDR_DEBUG")) : 0;
    const float paper_white = std::clamp(g_hdr_paper_white.load(std::memory_order_relaxed), 80.0f, 500.0f);
    const float peak = std::clamp(g_hdr_peak.load(std::memory_order_relaxed), 400.0f, 10000.0f);
    UpdateHdrMetadata(false);
    Transition(g.command, g.images[image_index], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    HdrPush push{};
    push.v[0] = x;
    push.v[1] = y;
    push.v[2] = std::max(1.0f, w);
    push.v[3] = std::max(1.0f, h);
    push.v[4] = paper_white;
    push.v[5] = peak;
    // joelho da curva: o SDR (ate o paper white) nunca e comprimido; acima, linear ate 60% do maximo e depois suave
    push.v[6] = std::min(std::max(paper_white, 0.6f * peak), peak);
    push.v[7] = g.format.colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT ? 1.0f : 0.0f;
    push.v[8] = delta ? 1.0f : 0.0f;
    push.v[9] = static_cast<float>(debug);
    HdrBind(g_hdrp.sets[3], {g_hdrp.window.view, g_hdrp.overlay.view, delta ? g_hdrp.gain.view : g_hdrp.window.view});
    HdrRun(g_hdrp.output, g_hdrp.sets[3], g.views[image_index], g.extent.width, g.extent.height, push);
}

void DestroyHdrPasses() {
    for (OwnImage* image : {&g_hdrp.sdr, &g_hdrp.ui, &g_hdrp.prewarp, &g_hdrp.stats, &g_hdrp.scale[0], &g_hdrp.scale[1], &g_hdrp.gain, &g_hdrp.window, &g_hdrp.overlay}) {
        DestroyOwnImage(*image);
    }
    for (VkPipeline pipeline : {g_hdrp.exposure, g_hdrp.reduce, g_hdrp.delta, g_hdrp.output}) {
        if (pipeline) vk.vkDestroyPipeline(g.device, pipeline, nullptr);
    }
    for (VkShaderModule module : {g_hdrp.vert, g_hdrp.exposure_fs, g_hdrp.reduce_fs, g_hdrp.delta_fs, g_hdrp.output_fs}) {
        if (module) vk.vkDestroyShaderModule(g.device, module, nullptr);
    }
    if (g_hdrp.layout) vk.vkDestroyPipelineLayout(g.device, g_hdrp.layout, nullptr);
    if (g_hdrp.pool) vk.vkDestroyDescriptorPool(g.device, g_hdrp.pool, nullptr);
    if (g_hdrp.set_layout) vk.vkDestroyDescriptorSetLayout(g.device, g_hdrp.set_layout, nullptr);
    g_hdrp = HdrPassState{};
    g_hdr_frame = HdrFrame{};
}

void DestroyPostPipelines() {
    if (!g.device) {
        return;
    }
    DestroyHdrPasses();
    DestroyOwnImage(g_grade.rt);
    DestroyOwnImage(g_spatial_output);
    g_spatial_present_set = VK_NULL_HANDLE;
    g_active_upscaler = 0;
    g_active_aa = 0;
    g_presented_render_size = 0;
    if (g_grade.pipeline) vk.vkDestroyPipeline(g.device, g_grade.pipeline, nullptr);
    if (g_grade.layout) vk.vkDestroyPipelineLayout(g.device, g_grade.layout, nullptr);
    if (g_grade.fs) vk.vkDestroyShaderModule(g.device, g_grade.fs, nullptr);
    if (g_grade.vert) vk.vkDestroyShaderModule(g.device, g_grade.vert, nullptr);
    g_grade = ColorGradeState{};

    if (g_down.pipeline) vk.vkDestroyPipeline(g.device, g_down.pipeline, nullptr);
    if (g_down.pipeline_rt) vk.vkDestroyPipeline(g.device, g_down.pipeline_rt, nullptr);
    if (g_down.fs) vk.vkDestroyShaderModule(g.device, g_down.fs, nullptr);
    g_down = DownState{};

    if (g_fsr.easu) vk.vkDestroyPipeline(g.device, g_fsr.easu, nullptr);
    if (g_fsr.rcas) vk.vkDestroyPipeline(g.device, g_fsr.rcas, nullptr);
    if (g_fsr.rcas_rt) vk.vkDestroyPipeline(g.device, g_fsr.rcas_rt, nullptr);
    if (g_fsr.layout) vk.vkDestroyPipelineLayout(g.device, g_fsr.layout, nullptr);
    if (g_fsr.vert) vk.vkDestroyShaderModule(g.device, g_fsr.vert, nullptr);
    if (g_fsr.easu_fs) vk.vkDestroyShaderModule(g.device, g_fsr.easu_fs, nullptr);
    if (g_fsr.rcas_fs) vk.vkDestroyShaderModule(g.device, g_fsr.rcas_fs, nullptr);
    if (g_fsr.view) vk.vkDestroyImageView(g.device, g_fsr.view, nullptr);
    if (g_fsr.image) vk.vkDestroyImage(g.device, g_fsr.image, nullptr);
    if (g_fsr.memory) vk.vkFreeMemory(g.device, g_fsr.memory, nullptr);
    g_fsr = FsrState{};
}
// A fence usada para reciclar o frame tambem cobre os resultados de oclusao.
void PublishDepthSampleDumps() {
    if (g.submitted_depth_dumps.empty()) return;
    std::array<u64, kDepthSampleQueries> samples;
    const u32 count = g.submitted_depth_queries;
    const bool ready = count == 0 ||
        vk.vkGetQueryPoolResults(g.device, g.depth_samples, 0, count, count * sizeof(u64), samples.data(),
                                 sizeof(u64), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS;
    static bool reported = false;
    if (ready && count && !reported) {
        reported = true;
        const auto hidden = std::count(samples.begin(), samples.begin() + count, 0);
        std::printf("[OCCLUSION] %u intervalos medidos pelo Vulkan, %zu sem amostras visiveis\n",
                    count, static_cast<size_t>(hidden));
    }
    size_t query = 0;
    u32 unmeasured = 0;
    for (const auto& dump : g.submitted_depth_dumps) {
        while (query < dump.position) {
            const u64 value = ready ? samples[query] : 1;
            g.depth_sample_counter += ready && g.precise_depth_samples ? value : (value ? kConservativeDepthSamples : 0);
            ++query;
        }
        g.depth_sample_counter += kConservativeDepthSamples * (dump.unmeasured - unmeasured);
        unmeasured = dump.unmeasured;
        dump.sink(dump.address, g.depth_sample_counter);
    }
    g.submitted_depth_dumps.clear();
    g.submitted_depth_queries = 0;
}
} // namespace

bool VulkanRenderer::DrawFrame(u64 display_address) {
    // Fase 59: etapas cronometradas (0 pipelines, 1 lock, 2 fence, 3 acquire, 4 gravacao, 5 submit, 6 present)
    auto lap_start = std::chrono::steady_clock::now();
    auto lap = [&](int i) {
        const auto now = std::chrono::steady_clock::now();
        g.draw_frame_ms[i] = std::chrono::duration<double, std::milli>(now - lap_start).count();
        lap_start = now;
    };
    for (double& ms : g.draw_frame_ms) {
        ms = 0;
    }
    WaitFramePipelines(); // Fase 45: sem g.mutex (as threads de pipeline precisam dele para entregar)
    lap(0);
    TimedLock lock(g.mutex);
    lap(1);
    for (State::QueuedGame& draw : g.queue_game) { // Fase 45: pendentes que ficaram prontos
        for (u32 i = 0; i < draw.image_count && draw.pending_images; ++i) {
            auto& image = draw.images[i];
            if (image.texture_key && ResolveTextureView(image.texture_key, image.view_type, &image.view)) {
                image.texture_key = 0;
                --draw.pending_images;
            }
        }
        g_draws_late_texture += draw.pending_images != 0;
        if (!draw.pipeline && draw.pipeline_key) {
            if (const auto found = g.game_pipelines.find(draw.pipeline_key); found != g.game_pipelines.end()) {
                draw.pipeline = found->second;
            }
            if (!draw.pipeline) {
                ++g_sync_stats.over_budget; // nao ficou pronto a tempo: o draw fica de fora deste frame
            }
        }
    }
    // Fase 38: fecha a conta de criacao sincrona do frame que termina aqui
    g_sync_stats.worst_frame_ms = std::max(g_sync_stats.worst_frame_ms, g_sync_frame_ms);
    g_sync_stats.frames_with_sync += g_sync_frame_any;
    g_sync_frame_ms = 0;
    g_sync_frame_any = false;
    if (!g.active) {
        return false;
    }
    auto skip = [&](bool rebuild) {
        ++g.skipped;
        if (rebuild) {
            vk.vkDeviceWaitIdle(g.device);
            ++g.swapchain_rebuilds;
            CreateSwapchain(); // se falhar (janela minimizada), o proximo frame tenta de novo
        }
        return false;
    };
    if (g.swapchain_dirty.exchange(false)) {
        return skip(true);
    }
    if (g.views.empty()) {
        return skip(true);
    }
    const u64 timeout_ns = 250'000'000ull; // nunca prende a thread de render do jogo
    if (vk.vkWaitForFences(g.device, 1, &g.in_flight, VK_TRUE, timeout_ns) != VK_SUCCESS) {
        NoteGpuTimeout();
        return skip(false);
    }
    PublishDepthSampleDumps();
    lap(2);
    GrabFlush(); // DIAGNOSTICO (LD_GRAB_TRIGGER)
    g.hang_timeouts = 0;
    EvictForgottenTextures(); // Fase 59
    if (!g.temp_staging.empty()) { // Fase 59: buffers temporarios de envio cujo frame ja terminou
        size_t kept = 0;
        for (State::TempStaging& temp : g.temp_staging) {
            if (temp.recorded_serial && temp.recorded_serial <= g.frame_serial) {
                vk.vkUnmapMemory(g.device, temp.memory);
                temp.recorded_serial = 0;
                std::lock_guard pool_lock(g.staging_pool_mutex);
                if (g.staging_pool.size() < 64) {
                    g.staging_pool.push_back(temp);
                } else {
                    vk.vkDestroyBuffer(g.device, temp.buffer, nullptr);
                    vk.vkFreeMemory(g.device, temp.memory, nullptr);
                }
            } else {
                g.temp_staging[kept++] = temp;
            }
        }
        g.temp_staging.resize(kept);
    }
    if (!g_retired_pipelines.empty()) { // Fase 56: versoes rapidas que nenhum frame em voo usa mais
        size_t kept = 0;
        for (const RetiredPipeline& r : g_retired_pipelines) {
            if (g.frame_serial - r.serial >= 3) {
                vk.vkDestroyPipeline(g.device, r.pipeline, nullptr);
            } else {
                g_retired_pipelines[kept++] = r;
            }
        }
        g_retired_pipelines.resize(kept);
    }
    if (!g_retired_ui_sep.empty()) {
        size_t kept = 0;
        for (RetiredUiSepTarget& r : g_retired_ui_sep) {
            if (g.frame_serial - r.serial >= 3) {
                DestroyUiSepTarget(r.rt);
            } else {
                g_retired_ui_sep[kept++] = r;
            }
        }
        g_retired_ui_sep.resize(kept);
    }
    static const u32 marker_check = std::getenv("LD_GPU_MARKER_CHECK") ? std::atoi(std::getenv("LD_GPU_MARKER_CHECK")) : 0;
    if (marker_check && g.frame_serial == marker_check && g.markers.mapped) { // Fase 54: so para conferir os marcadores
        u32 started = 0, finished = 0;
        std::memcpy(&started, g.markers.mapped, 4);
        std::memcpy(&finished, g.markers.mapped + 4, 4);
        std::printf("[GPU TEST] frame %u: started #%u (frame %u), finished #%u (frame %u), %zu draws recorded\n", g.frame_serial,
                    started & 0xFFFFF, started >> 20, finished & 0xFFFFF, finished >> 20, g.frame_draws.size());
    }
    u32 image_index = 0;
    // Fase 83: em ~25% das partidas (AMD, quadro 6 da tela de carregamento) a GPU ficava esperando para sempre o
    // semaforo do acquire: a fence do frame nunca mais sinalizava e TODO quadro perdia 250 + 250 ms (2 FPS ate fechar
    // o jogo; no jogo, picos de ~500 ms). Agora o acquire tambem sinaliza uma fence e a CPU espera a imagem ficar
    // livre de verdade antes do submit (custa ~0,2 ms). Se nao ficar em 100 ms, o quadro e descartado e o swapchain
    // refeito - a GPU nunca recebe uma espera que pode nao terminar. (Medido: 8 travadas em 24 partidas antes, 0 em 11.)
    VkResult result = vk.vkAcquireNextImageKHR(g.device, g.swapchain, timeout_ns, g.image_available, g.acquire_fence, &image_index);
    if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
        const VkResult ready = vk.vkWaitForFences(g.device, 1, &g.acquire_fence, VK_TRUE, 100'000'000ull);
        if (ready != VK_SUCCESS) {
            static u32 logged = 0;
            if (logged++ < 8) {
                std::printf("[ACQUIRE] frame %u: swapchain image %u not free after 100 ms (%s): frame dropped, swapchain rebuilt\n",
                            g.frame_serial + 1, image_index, ResultName(ready));
                std::fflush(stdout);
            }
            // o semaforo e a fence ainda podem ser sinalizados pelo acquire pendente: nao servem mais
            g.abandoned_semaphores.push_back(g.image_available);
            g.abandoned_fences.push_back(g.acquire_fence);
            g.image_available = VK_NULL_HANDLE;
            g.acquire_fence = VK_NULL_HANDLE;
            VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (vk.vkCreateSemaphore(g.device, &semaphore, nullptr, &g.image_available) != VK_SUCCESS ||
                vk.vkCreateFence(g.device, &fence, nullptr, &g.acquire_fence) != VK_SUCCESS) {
                Fail("acquire semaphore / fence re-creation");
                return false;
            }
            return skip(true);
        }
        vk.vkResetFences(g.device, 1, &g.acquire_fence);
    }
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        return skip(true);
    }
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
        return skip(false);
    }
    vk.vkResetFences(g.device, 1, &g.in_flight);
    lap(3);
    if (g.timestamps && g.timestamps_written) { // Fase 75: o frame anterior ja terminou (fence esperada acima)
        u64 stamps[2] = {};
        if (vk.vkGetQueryPoolResults(g.device, g.timestamps, 0, 2, sizeof(stamps), stamps, sizeof(u64), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
            stamps[1] >= stamps[0]) {
            g.last_gpu_ms = (stamps[1] - stamps[0]) * g.timestamp_period_ns / 1e6;
        }
    }

    vk.vkResetCommandBuffer(g.command, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk.vkBeginCommandBuffer(g.command, &begin);
    if (g.timestamps) {
        vk.vkCmdResetQueryPool(g.command, g.timestamps, 0, 2);
        vk.vkCmdWriteTimestamp(g.command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g.timestamps, 0);
    }
    if (!g.queued_depth_dumps.empty()) {
        vk.vkCmdResetQueryPool(g.command, g.depth_samples, 0, kDepthSampleQueries);
    }
    vk.vkResetDescriptorPool(g.device, g.frame_pool, 0); // o frame anterior ja terminou (fence)
    const u32 upload_half = g.frame_half; // Fase 59: metade do staging que este frame envia
    RecordFrameUploads(g.command); // Fase 39: texturas criadas / reescritas desde o ultimo frame

    // ---------- 1. draws do jogo, cada um no alvo de render que o jogo escolheu ----------
    // Draws seguidos com os mesmos alvos ficam no mesmo vkCmdBeginRendering. Um passe novo comeca
    // quando os alvos mudam, quando o draw pede limpeza de profundidade, ou quando ele amostra um
    // alvo que ainda esta em layout de anexo (a barreira tem de ficar fora do passe).
    bool open = false;
    State::RenderTarget* current_colors[8]{};
    u32 current_count = 0;
    State::RenderTarget* current_depth = nullptr;
    VkImageLayout current_depth_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkExtent2D area{};
    VkPipeline bound = VK_NULL_HANDLE;
    u32 passes = 0;
    size_t next_dump = 0;
    u32 depth_queries = 0, unmeasured = 0;
    bool depth_query_open = false;
    auto end_depth_query = [&] {
        if (!depth_query_open) return;
        vk.vkCmdEndQuery(g.command, g.depth_samples, depth_queries++);
        depth_query_open = false;
    };
    auto record_depth_dumps = [&](size_t position) {
        while (next_dump < g.queued_depth_dumps.size() && g.queued_depth_dumps[next_dump].position == position) {
            end_depth_query();
            auto& dump = g.queued_depth_dumps[next_dump++];
            dump.position = depth_queries;
            dump.unmeasured = unmeasured;
        }
    };
    auto end_pass = [&] {
        if (open) {
            end_depth_query();
            vk.vkCmdEndRendering(g.command);
            open = false;
        }
    };
    for (auto& [key, target] : g.targets) {
        target.copy_fresh = false;
    }
    ++g.frame_serial;
    g.previous_draws.swap(g.frame_draws);
    g.frame_draws.clear();
    g.hang_reported = false;
    g.tail = {};
    const u64 feedback_before = g.feedback_copies;
    u32 queue_index = 0;
    // Fase 59: ultimo estado dinamico gravado. Todos os pipelines do jogo tem os mesmos estados dinamicos
    // (viewport, scissor, constantes de blend, mascaras e referencia do estencil), entao o valor vale de um
    // draw para o outro; so o que muda e gravado (eram 9 chamadas ao driver por draw). Zera a cada passe.
    struct DynamicCache {
        bool valid = false, stencil = false, fixed_valid = false;
        VkViewport viewport{};
        VkRect2D scissor{};
        float blend[4]{};
        u32 stencil_values[6]{};
        FixedState fixed{};
    } dynamic;
    // 2.0: profundidade da cena guardada antes da limpeza do HUD (TAA / FSR / XeSS / DLSS). So com um deles ligado.
    const u64 scene_depth =
        (!GameMenuPaused() && (g_aa_mode.load(std::memory_order_relaxed) == 1 || g_ffx_wanted.load(std::memory_order_relaxed) ||
         g_xess_wanted.load(std::memory_order_relaxed) || g_dlss_wanted.load(std::memory_order_relaxed)))
            ? PeekSceneDepth()
            : 0;
    u32 scene_depth_draws = 0;
    bool scene_depth_saved = false;
    g_depth_snap.valid = false; // Never carry a previous frame's HUD-clear depth snapshot into this frame's UI-SEP!
    // HDR nativo: acha o tonemap e o inicio da interface (ver HdrFrame)
    g_hdr_frame = HdrFrame{};
    const bool hdr_track = HdrOutputActive() && EnsureHdrPasses();
    bool hdr_ui_started = false;
    // Native-res UI separation (runs upscaler/temporal AA on 3D scene before UI, renders UI at native output res).
    static const bool ui_sep_env = [] {
        const char* env = std::getenv("LD_UI_SEP");
        return !env || env[0] != '0';
    }();
    const bool any_upscaler_or_taa = g_dlss_wanted.load(std::memory_order_relaxed) ||
                                     g_ffx_wanted.load(std::memory_order_relaxed) != 0 ||
                                     g_xess_wanted.load(std::memory_order_relaxed) ||
                                     g_upscaler.load(std::memory_order_relaxed) != 0 ||
                                     g_aa_mode.load(std::memory_order_relaxed) == 1;
    const bool want_ui_sep = ui_sep_env && !GameMenuPaused() && !hdr_track && any_upscaler_or_taa;
    // Lookahead pre-scan over g.queue_game to find the exact 3D-scene -> UI boundary:
    // finds tonemap, scans past ALL post-tonemap 3D geometry (e.g. vortex car, starry vortex dome that write
    // or sample the 3D scene depth buffer before the HUD depth-only clear), and picks the first real screen-LDR
    // UI draw strictly after the last 3D draw.
    u32 ui_sep_trigger_idx = 0;
    float ui_sep_hud_clear_depth = 1.0f;
    u32 ui_sep_hud_clear_stencil = 0;
    if (want_ui_sep) {
        u32 tm_idx = 0, tm_w = 0, tm_h = 0;
        for (u32 idx = 0; idx < g.queue_game.size(); ++idx) {
            const State::QueuedGame& d = g.queue_game[idx];
            if (!d.pipeline || d.pending_images || !d.color_count) continue;
            const State::RenderTarget* out = d.colors[0];
            if (out->format != VK_FORMAT_R8G8B8A8_UNORM || out->width < 640 || out->height < 360) continue;
            for (u32 i = 0; i < d.image_count; ++i) {
                const State::RenderTarget* s = d.images[i].target;
                if (s && !s->depth && s->width == out->width && s->height == out->height &&
                    (s->format == VK_FORMAT_R16G16B16A16_SFLOAT || s->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32)) {
                    tm_idx = idx + 1;
                    tm_w = out->width;
                    tm_h = out->height;
                    break;
                }
            }
            if (tm_idx) break;
        }
        if (tm_idx) {
            u32 last_3d = tm_idx;
            for (u32 idx = tm_idx; idx < g.queue_game.size(); ++idx) {
                const State::QueuedGame& d = g.queue_game[idx];
                if (!d.pipeline || d.pending_images) continue;
                // Depth-only HUD clear: everything strictly after this is HUD.
                if (d.color_count == 0 && d.clear_depth && d.depth && d.depth->width >= 640 && d.depth->height >= 360) {
                    ui_sep_hud_clear_depth = d.clear_depth_value;
                    if (d.clear_stencil) ui_sep_hud_clear_stencil = d.clear_stencil_value;
                    break;
                }
                bool is_3d = (d.depth && d.fixed.depth_write && !d.clear_depth) || (d.world_camera && !d.clear_depth);
                for (u32 i = 0; !is_3d && i < d.image_count; ++i) {
                    if (d.images[i].target && d.images[i].target->depth) is_3d = true;
                }
                if (is_3d) {
                    last_3d = idx + 1;
                }
            }
            for (u32 idx = last_3d; idx < g.queue_game.size(); ++idx) {
                const State::QueuedGame& d = g.queue_game[idx];
                if (!d.pipeline || d.pending_images || d.color_count != 1) continue;
                const State::RenderTarget* out = d.colors[0];
                if (out->format != VK_FORMAT_R8G8B8A8_UNORM || out->width != tm_w || out->height != tm_h) continue;
                bool post = d.count <= 6 && d.image_count > 0;
                for (u32 i = 0; post && i < d.image_count; ++i) {
                    post = d.images[i].target != nullptr;
                }
                if (d.pair_key == kHdrScreenWarpPair) post = true;
                if (!post) {
                    ui_sep_trigger_idx = idx + 1;
                    break;
                }
            }
        }
    }
    struct UiSepFrame {
        State::RenderTarget* mapped_rt = nullptr;
        u32 cur = 0;
        u32 src_w = 0, src_h = 0, out_w = 0, out_h = 0;
        u32 game_w = 1920, game_h = 1080;
        bool active = false;
        bool dlss = false, ffx = false, xess = false, taa = false, fsr1 = false;
    } ui_sep{};
    bool temporal_updated = false;
    // DIAGNOSTICO (LD_HDR_LOG=<n>): a cada n quadros, os draws depois do tonemap
    static const u32 hdr_log_every = std::getenv("LD_HDR_LOG") ? std::atoi(std::getenv("LD_HDR_LOG")) : 0;
    const bool hdr_log = hdr_track && hdr_log_every && g.frame_serial % hdr_log_every == 0;
    for (const State::QueuedGame& draw : g.queue_game) {
        record_depth_dumps(queue_index);
        const bool count_samples = next_dump < g.queued_depth_dumps.size() && draw.count_depth_samples;
        if (!count_samples) end_depth_query();
        ++queue_index;
        if (scene_depth && !scene_depth_saved && !ui_sep.active && draw.pipeline && !draw.pending_images && draw.depth &&
            draw.depth->address == scene_depth) {
            if (draw.clear_depth) {
                if (scene_depth_draws >= 20) { // a cena ja foi desenhada: esta limpeza e a do HUD
                    end_pass();
                    SnapshotSceneDepth(draw.depth);
                    scene_depth_saved = true;
                }
                scene_depth_draws = 0;
            } else {
                ++scene_depth_draws;
            }
        }
        if (!draw.pipeline || draw.pending_images) {
            unmeasured += count_samples;
            continue; // Fase 45: pipeline ainda compilando ou textura ainda sendo lida
        }
        // At the exact pre-scanned 3D-scene -> UI boundary, upscale the clean 3D scene into a native-res UI canvas.
        if (want_ui_sep && !ui_sep.active && queue_index == ui_sep_trigger_idx && draw.color_count) {
            State::RenderTarget* out = draw.colors[0];
            if (out->layout != VK_IMAGE_LAYOUT_UNDEFINED) {
                end_pass();
                if (!temporal_updated) {
                    UpdateFrameTemporal();
                    temporal_updated = true;
                }
                TransitionTarget(out, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                u32 up_w = 0, up_h = 0;
                ComputeUpscaleExtent(out->width, out->height, &up_w, &up_h);
                VkImage src_img = VK_NULL_HANDLE;
                VkImageLayout src_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                u32 src_out_w = up_w, src_out_h = up_h;
                VkImageView tmp_view = VK_NULL_HANDLE;
                VkDescriptorSet tmp_set = VK_NULL_HANDLE;
                if (DlssPass(out, up_w, up_h, &tmp_view, &tmp_set)) {
                    src_img = g_dlss.output.image;
                    src_layout = g_dlss.output.layout;
                    src_out_w = g_dlss.output.width;
                    src_out_h = g_dlss.output.height;
                    ui_sep.dlss = true;
                } else if (FfxPass(out, up_w, up_h, &tmp_view, &tmp_set)) {
                    src_img = g_ffx.output.image;
                    src_layout = g_ffx.output.layout;
                    src_out_w = g_ffx.output.width;
                    src_out_h = g_ffx.output.height;
                    ui_sep.ffx = true;
                } else if (XessPass(out, up_w, up_h, &tmp_view, &tmp_set)) {
                    src_img = g_xess.output.image;
                    src_layout = g_xess.output.layout;
                    src_out_w = g_xess.output.width;
                    src_out_h = g_xess.output.height;
                    ui_sep.xess = true;
                } else if (TaaPass(out, &tmp_view, &tmp_set)) {
                    src_img = g_taa.images[g_taa.current];
                    src_layout = g_taa.layouts[g_taa.current];
                    src_out_w = (up_w > out->width || up_h > out->height) ? up_w : out->width;
                    src_out_h = (up_w > out->width || up_h > out->height) ? up_h : out->height;
                    ui_sep.taa = true;
                } else if (g_upscaler.load(std::memory_order_relaxed) && (up_w > out->width || up_h > out->height) &&
                           FsrEasuPass(out->raw_view ? out->raw_view : out->view, out->width, out->height, up_w, up_h)) {
                    ui_sep.fsr1 = true;
                    if (FsrOutput(&tmp_view, &tmp_set)) {
                        src_img = g_spatial_output.image;
                        src_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                        src_out_w = g_spatial_output.width;
                        src_out_h = g_spatial_output.height;
                    }
                }
                const u32 src_in_w = ui_sep.taa ? out->width : src_out_w;
                const u32 src_in_h = ui_sep.taa ? out->height : src_out_h;
                const u32 gw = out->game_width ? out->game_width : 1920u;
                const u32 gh = out->game_height ? out->game_height : 1080u;
                if (src_img != VK_NULL_HANDLE && EnsureUiSepCanvas(src_out_w, src_out_h, gw, gh)) {
                    Transition(g.command, src_img, VK_IMAGE_ASPECT_COLOR_BIT, src_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                    Transition(g.command, g_ui_sep.canvas[0].image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                    VkImageBlit blit{};
                    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    blit.srcOffsets[1] = {static_cast<s32>(src_in_w), static_cast<s32>(src_in_h), 1};
                    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    blit.dstOffsets[1] = {static_cast<s32>(src_out_w), static_cast<s32>(src_out_h), 1};
                    const VkFilter blit_filter =
                        (src_in_w != src_out_w || src_in_h != src_out_h) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                    vk.vkCmdBlitImage(g.command, src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_ui_sep.canvas[0].image,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, blit_filter);
                    Transition(g.command, src_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, src_layout);
                    g_ui_sep.canvas[0].layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                    g_ui_sep.canvas[0].copy_fresh = false;
                    g_ui_sep.canvas[1].layout = VK_IMAGE_LAYOUT_UNDEFINED;
                    g_ui_sep.canvas[1].copy_fresh = false;
                    g_ui_sep.depth.layout = VK_IMAGE_LAYOUT_UNDEFINED;
                    g_ui_sep.depth.copy_fresh = false;
                    ui_sep.active = true;
                    ui_sep.cur = 0;
                    ui_sep.mapped_rt = out;
                    ui_sep.src_w = out->width;
                    ui_sep.src_h = out->height;
                    ui_sep.out_w = src_out_w;
                    ui_sep.out_h = src_out_h;
                    ui_sep.game_w = gw;
                    ui_sep.game_h = gh;
                    if (g_ui_sep.last_src_w != out->width || g_ui_sep.last_src_h != out->height ||
                        g_ui_sep.last_out_w != src_out_w || g_ui_sep.last_out_h != src_out_h) {
                        g_ui_sep.last_src_w = out->width;
                        g_ui_sep.last_src_h = out->height;
                        g_ui_sep.last_out_w = src_out_w;
                        g_ui_sep.last_out_h = src_out_h;
                        std::printf("[UI-SEP] native UI active: 3D scene %ux%u -> UI canvas %ux%u (first UI draw #%u pair=%016llx vc=%u)\n",
                                    out->width, out->height, src_out_w, src_out_h, queue_index,
                                    static_cast<unsigned long long>(draw.pair_key), draw.count);
                    }
                }
                bound = VK_NULL_HANDLE;
            }
        }
        // Resolve effective targets/views for this draw (substituting native UI canvas/depth once UI starts).
        State::RenderTarget* eff_colors[8]{};
        for (u32 k = 0; k < draw.color_count; ++k) eff_colors[k] = draw.colors[k];
        State::RenderTarget* eff_depth = draw.depth;
        State::RenderTarget* eff_img_targets[16]{};
        VkImageView eff_img_views[16]{};
        for (u32 i = 0; i < draw.image_count; ++i) {
            eff_img_targets[i] = draw.images[i].target;
            eff_img_views[i] = draw.images[i].view;
        }
        if (ui_sep.active) {
            bool samples_mapped = false;
            for (u32 i = 0; i < draw.image_count; ++i) {
                if (draw.images[i].target == ui_sep.mapped_rt) samples_mapped = true;
            }
            if (draw.color_count == 1 && draw.colors[0] == ui_sep.mapped_rt) {
                eff_colors[0] = &g_ui_sep.canvas[ui_sep.cur];
                for (u32 i = 0; i < draw.image_count; ++i) {
                    if (draw.images[i].target == ui_sep.mapped_rt) {
                        eff_img_targets[i] = &g_ui_sep.canvas[ui_sep.cur];
                        eff_img_views[i] = g_ui_sep.canvas[ui_sep.cur].view;
                    }
                }
            } else if (draw.color_count == 1 && samples_mapped && draw.colors[0]->format == VK_FORMAT_R8G8B8A8_UNORM &&
                       draw.colors[0]->width == ui_sep.src_w && draw.colors[0]->height == ui_sep.src_h) {
                const u32 prev_idx = ui_sep.cur;
                const u32 next_idx = prev_idx ^ 1;
                for (u32 i = 0; i < draw.image_count; ++i) {
                    if (draw.images[i].target == ui_sep.mapped_rt) {
                        eff_img_targets[i] = &g_ui_sep.canvas[prev_idx];
                        eff_img_views[i] = g_ui_sep.canvas[prev_idx].view;
                    }
                }
                g_ui_sep.canvas[next_idx].layout = VK_IMAGE_LAYOUT_UNDEFINED;
                g_ui_sep.canvas[next_idx].copy_fresh = false;
                eff_colors[0] = &g_ui_sep.canvas[next_idx];
                ui_sep.cur = next_idx;
                ui_sep.mapped_rt = draw.colors[0];
            } else if (samples_mapped) {
                for (u32 i = 0; i < draw.image_count; ++i) {
                    if (draw.images[i].target == ui_sep.mapped_rt) {
                        eff_img_targets[i] = &g_ui_sep.canvas[ui_sep.cur];
                        eff_img_views[i] = g_ui_sep.canvas[ui_sep.cur].view;
                    }
                }
            }
            if (draw.depth &&
                ((draw.color_count == 1 && eff_colors[0] == &g_ui_sep.canvas[ui_sep.cur]) ||
                 (draw.color_count == 0 && (draw.clear_depth || draw.clear_stencil) &&
                  draw.depth->width >= ui_sep.src_w && draw.depth->height >= ui_sep.src_h))) {
                if (EnsureUiSepDepth(ui_sep.out_w, ui_sep.out_h, draw.depth->format, ui_sep.game_w, ui_sep.game_h)) {
                    eff_depth = &g_ui_sep.depth;
                }
            }
        }
        // Fase 26: os passes diferidos de luz (sol, nevoa) AMOSTRAM o buffer de profundidade com ele
        // ligado para o teste de profundidade, sem gravar. Isso e valido com o layout somente-leitura;
        // antes o draw era tratado como realimentacao e descartado, e a cena ficava sem a luz do sol.
        bool feedback = false, barrier = false, depth_read = false;
        u32 copy_mask = 0; // imagens deste draw que sao um alvo em que ele mesmo grava: amostram a copia
        for (u32 i = 0; i < draw.image_count; ++i) {
            State::RenderTarget* sampled = eff_img_targets[i];
            if (!sampled) {
                continue;
            }
            feedback |= sampled->layout == VK_IMAGE_LAYOUT_UNDEFINED; // nada foi desenhado nele ainda
            if (sampled == eff_depth) {
                if (draw.depth_write || draw.clear_depth) {
                    copy_mask |= 1u << i;
                } else {
                    depth_read = true;
                }
                continue;
            }
            bool own = false;
            for (u32 k = 0; k < draw.color_count; ++k) {
                own |= sampled == eff_colors[k];
            }
            if (own) {
                copy_mask |= 1u << i;
                feedback |= draw.images[i].array; // (a copia so tem view 2D)
            } else {
                barrier |= sampled->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            }
        }
        for (u32 i = 0; i < draw.image_count && !feedback; ++i) {
            if ((copy_mask >> i) & 1) {
                feedback |= !EnsureTargetCopy(eff_img_targets[i]);
            }
        }
        if (feedback) { // amostra um alvo em que nada foi desenhado ainda (ou a copia nao pode ser criada)
            ++g.feedback_skipped;
            unmeasured += count_samples;
            continue;
        }
        if (hdr_log && g_hdr_frame.tonemapped && draw.color_count) {
            std::printf("[HDR-LOG] %u pair %016llx n %u img %u rt %llx %ux%u fmt %d%s\n", queue_index, static_cast<unsigned long long>(draw.pair_key),
                        draw.count, draw.image_count, static_cast<unsigned long long>(draw.colors[0]->address), draw.colors[0]->width,
                        draw.colors[0]->height, static_cast<int>(draw.colors[0]->format), hdr_ui_started ? " ui" : "");
            for (u32 i = 0; i < draw.image_count; ++i) {
                if (draw.images[i].target) std::printf("[HDR-LOG]     T%u %llx\n", draw.images[i].binding, static_cast<unsigned long long>(draw.images[i].target->address));
            }
        }
        if (hdr_track && draw.color_count && !hdr_ui_started) {
            HdrFrame& hdr = g_hdr_frame;
            State::RenderTarget* out = draw.colors[0];
            const bool screen_ldr = out->format == VK_FORMAT_R8G8B8A8_UNORM && out->width >= 640 && out->height >= 360;
            if (!hdr.tonemapped) {
                // tonemap: grava num RGBA8 do tamanho da tela lendo a cena HDR do mesmo tamanho
                for (u32 i = 0; screen_ldr && i < draw.image_count && !hdr.tonemapped; ++i) {
                    State::RenderTarget* sampled = draw.images[i].target;
                    if (sampled && !sampled->depth && sampled->width == out->width && sampled->height == out->height &&
                        (sampled->format == VK_FORMAT_R16G16B16A16_SFLOAT || sampled->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32)) {
                        hdr.scene = sampled;
                        hdr.tonemapped = out;
                    }
                }
            } else {
                for (u32 k = 0; k < draw.color_count; ++k) {
                    hdr.scene_overwritten |= draw.colors[k] == hdr.scene;
                }
                // passes de tela cheia depois do tonemap (profundidade de campo, AA, copias): poucos vertices e so
                // alvos como textura. O primeiro draw que nao e um deles, num alvo SDR do tamanho da tela, e interface.
                bool post = draw.count <= 6 && draw.image_count > 0;
                for (u32 i = 0; post && i < draw.image_count; ++i) {
                    post = draw.images[i].target != nullptr;
                }
                if (draw.pair_key == kHdrScreenWarpPair) { // a malha de distorcao (sem interface antes dela)
                    post = true;
                    State::RenderTarget* source = draw.image_count ? draw.images[0].target : nullptr;
                    if (source && source != out && source->format == VK_FORMAT_R8G8B8A8_UNORM && source->width == out->width &&
                        source->height == out->height && source->layout != VK_IMAGE_LAYOUT_UNDEFINED) {
                        end_pass();
                        hdr.prewarp_copy = HdrSnapshotSdr(source, g_hdrp.prewarp);
                    }
                }
                if (!post && screen_ldr && out->width == hdr.tonemapped->width && out->height == hdr.tonemapped->height) {
                    hdr_ui_started = true;
                    hdr.ui_started = true;
                    if (out->layout != VK_IMAGE_LAYOUT_UNDEFINED && !hdr.scene_overwritten) {
                        end_pass();
                        hdr.snapshot = HdrSnapshotSdr(out, g_hdrp.sdr);
                    }
                }
            }
        } else if (hdr_track && g_hdr_frame.scene && draw.color_count) {
            for (u32 k = 0; k < draw.color_count; ++k) {
                g_hdr_frame.scene_overwritten |= draw.colors[k] == g_hdr_frame.scene;
            }
            State::RenderTarget* source = draw.image_count ? draw.images[0].target : nullptr;
            if (draw.pair_key == kHdrScreenWarpPair && g_hdr_frame.snapshot && source && source != draw.colors[0] &&
                source->format == VK_FORMAT_R8G8B8A8_UNORM && source->width == g_hdrp.sdr.width && source->height == g_hdrp.sdr.height &&
                source->layout != VK_IMAGE_LAYOUT_UNDEFINED) {
                end_pass();
                g_hdr_frame.ui_copy = HdrSnapshotSdr(source, g_hdrp.ui);
            }
        }
        // Fase 32: tira a copia do alvo antes do draw que o amostra e grava nele ao mesmo tempo.
        for (u32 i = 0; i < draw.image_count; ++i) {
            State::RenderTarget* sampled = eff_img_targets[i];
            if (!((copy_mask >> i) & 1) || sampled->copy_fresh) {
                continue;
            }
            end_pass();
            const VkImageAspectFlags aspect = sampled->depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            TransitionTarget(sampled, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            const VkImageAspectFlags whole = sampled->depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : aspect;
            Transition(g.command, sampled->copy_image, whole, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageCopy region{};
            region.srcSubresource = {aspect, 0, 0, 1};
            region.dstSubresource = {aspect, 0, 0, 1};
            region.extent = {sampled->width, sampled->height, 1};
            vk.vkCmdCopyImage(g.command, sampled->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sampled->copy_image,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            Transition(g.command, sampled->copy_image, whole, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            sampled->copy_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            sampled->copy_fresh = true;
            ++g.feedback_copies;
        }
        g.feedback_draws += copy_mask != 0;
        // quem grava num alvo sem estar usando a copia dele a deixa desatualizada
        for (u32 k = 0; k < draw.color_count; ++k) {
            bool uses_copy = false;
            for (u32 i = 0; i < draw.image_count; ++i) {
                uses_copy |= ((copy_mask >> i) & 1) && eff_img_targets[i] == eff_colors[k];
            }
            if (!uses_copy) {
                eff_colors[k]->copy_fresh = false;
            }
        }
        if (eff_depth && (draw.depth_write || draw.clear_depth)) {
            bool uses_copy = false;
            for (u32 i = 0; i < draw.image_count; ++i) {
                uses_copy |= ((copy_mask >> i) & 1) && eff_img_targets[i] == eff_depth;
            }
            if (!uses_copy) {
                eff_depth->copy_fresh = false;
            }
        }
        // Fase 34: profundidade amostrada (so leitura) com estencil gravado -> layout misto.
        const VkImageLayout wanted_depth_layout = !depth_read            ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                                                  : draw.stencil_write || draw.clear_stencil ? VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL
                                                                         : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        if (depth_read && eff_depth && eff_depth->layout != wanted_depth_layout) {
            barrier = true;
        }
        bool same = open && !barrier && draw.color_count == current_count && eff_depth == current_depth &&
                    (!eff_depth || wanted_depth_layout == current_depth_layout);
        for (u32 k = 0; same && k < draw.color_count; ++k) {
            same = eff_colors[k] == current_colors[k];
        }
        if (!same) {
            end_pass();
            for (u32 i = 0; i < draw.image_count; ++i) {
                if (eff_img_targets[i] && eff_img_targets[i] != eff_depth && !((copy_mask >> i) & 1)) {
                    TransitionTarget(eff_img_targets[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                }
            }
            VkRenderingAttachmentInfo colors[8]{};
            area = {16384, 16384};
            for (u32 k = 0; k < draw.color_count; ++k) {
                State::RenderTarget* target = eff_colors[k];
                colors[k].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
                colors[k].imageView = target->view;
                colors[k].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                colors[k].loadOp = target->layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                colors[k].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                TransitionTarget(target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                area.width = std::min(area.width, target->width);
                area.height = std::min(area.height, target->height);
                current_colors[k] = target;
            }
            VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            if (eff_depth) {
                depth.imageView = eff_depth->view;
                const VkImageLayout depth_layout = wanted_depth_layout;
                depth.imageLayout = depth_layout;
                depth.loadOp = eff_depth->layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                depth.storeOp = depth_layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL ? VK_ATTACHMENT_STORE_OP_NONE
                                                                                                : VK_ATTACHMENT_STORE_OP_STORE;
                depth.clearValue.depthStencil = {
                    draw.clear_depth ? draw.clear_depth_value : (eff_depth == &g_ui_sep.depth ? ui_sep_hud_clear_depth : 1.0f),
                    draw.clear_stencil ? draw.clear_stencil_value
                                       : (eff_depth == &g_ui_sep.depth ? ui_sep_hud_clear_stencil : 0u),
                };
                TransitionTarget(eff_depth, depth_layout);
                area.width = std::min(area.width, eff_depth->width);
                area.height = std::min(area.height, eff_depth->height);
            }
            current_count = draw.color_count;
            current_depth = eff_depth;
            current_depth_layout = wanted_depth_layout;
            VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
            rendering.renderArea = {{0, 0}, area};
            rendering.layerCount = 1;
            rendering.colorAttachmentCount = draw.color_count;
            rendering.pColorAttachments = colors;
            rendering.pDepthAttachment = eff_depth ? &depth : nullptr;
            rendering.pStencilAttachment = eff_depth ? &depth : nullptr;
            vk.vkCmdBeginRendering(g.command, &rendering);
            open = true;
            ++passes;
            dynamic = {};
        }
        if (draw.pipeline != bound) {
            vk.vkCmdBindPipeline(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, draw.pipeline);
            bound = draw.pipeline;
            dynamic.fixed_valid = false;
        }
        // 1.9.1: alvo criado em outra resolucao (g_target_scale_*): viewport e scissor do jogo (em pixels de 1080p) escalados
        VkViewport viewport = draw.viewport;
        VkRect2D scissor = draw.scissor;
        if (const State::RenderTarget* sized = draw.color_count ? eff_colors[0] : eff_depth;
            sized && sized->game_width && (sized->width != sized->game_width || sized->height != sized->game_height)) {
            const float sx = static_cast<float>(sized->width) / sized->game_width, sy = static_cast<float>(sized->height) / sized->game_height;
            viewport.x *= sx;
            viewport.y *= sy;
            viewport.width *= sx;
            viewport.height *= sy;
            const s32 x0 = static_cast<s32>(std::floor(scissor.offset.x * sx)), y0 = static_cast<s32>(std::floor(scissor.offset.y * sy));
            const s64 x1 = static_cast<s64>(std::ceil((static_cast<double>(scissor.offset.x) + scissor.extent.width) * sx));
            const s64 y1 = static_cast<s64>(std::ceil((static_cast<double>(scissor.offset.y) + scissor.extent.height) * sy));
            scissor.offset = {x0, y0};
            scissor.extent = {static_cast<u32>(std::max<s64>(0, std::min<s64>(x1, 0x7FFFFFFF) - x0)),
                              static_cast<u32>(std::max<s64>(0, std::min<s64>(y1, 0x7FFFFFFF) - y0))};
        }
        if (!dynamic.valid || std::memcmp(&dynamic.viewport, &viewport, sizeof(VkViewport))) {
            vk.vkCmdSetViewport(g.command, 0, 1, &viewport);
            dynamic.viewport = viewport;
        }
        scissor.offset.x = std::clamp<s32>(scissor.offset.x, 0, static_cast<s32>(area.width));
        scissor.offset.y = std::clamp<s32>(scissor.offset.y, 0, static_cast<s32>(area.height));
        scissor.extent.width = std::min<u32>(scissor.extent.width, area.width - scissor.offset.x);
        scissor.extent.height = std::min<u32>(scissor.extent.height, area.height - scissor.offset.y);
        if (!dynamic.valid || std::memcmp(&dynamic.scissor, &scissor, sizeof(VkRect2D))) {
            vk.vkCmdSetScissor(g.command, 0, 1, &scissor);
            dynamic.scissor = scissor;
        }
        // Fase 26: limpeza de profundidade do jogo (DB_RENDER_CONTROL.depth_clear). No PS4 o draw de
        // limpeza grava o valor de DB_DEPTH_CLEAR so dentro do seu retangulo; antes a imagem INTEIRA
        // era limpa (loadOp CLEAR). No mapa de sombras, que tem 4 cascatas na mesma imagem e uma
        // limpeza por cascata, sobrava so a ultima: quase tudo saia "na sombra". O draw em si nao e
        // desenhado quando so tem profundidade (o Z do quad nao e o valor de limpeza).
        if ((draw.clear_depth || draw.clear_stencil) && draw.depth) {
            if (scissor.extent.width && scissor.extent.height) {
                VkClearAttachment clear{};
                clear.aspectMask = (draw.clear_depth && !depth_read ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                                   (draw.clear_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
                clear.clearValue.depthStencil = {draw.clear_depth_value, draw.clear_stencil_value};
                const VkClearRect rect{scissor, 0, 1};
                if (clear.aspectMask) {
                    vk.vkCmdClearAttachments(g.command, 1, &clear, 1, &rect);
                }
            }
            if (draw.color_count == 0) {
                continue;
            }
        }
        if (draw.depth) { // mascaras e referencia do estencil (dinamicas)
            u32 values[6];
            for (u32 face = 0; face < 2; ++face) {
                const u32 ref = draw.stencil_ref[face];
                values[face * 3 + 0] = (ref >> 8) & 0xFF;
                values[face * 3 + 1] = draw.clear_stencil ? 0u : (ref >> 16) & 0xFF;
                values[face * 3 + 2] = draw.stencil_op_value[face] ? (ref >> 24) & 0xFF : ref & 0xFF;
            }
            if (!dynamic.valid || !dynamic.stencil || std::memcmp(dynamic.stencil_values, values, sizeof(values))) {
                for (u32 face = 0; face < 2; ++face) {
                    const VkStencilFaceFlags which = face == 0 ? VK_STENCIL_FACE_FRONT_BIT : VK_STENCIL_FACE_BACK_BIT;
                    vk.vkCmdSetStencilCompareMask(g.command, which, values[face * 3 + 0]);
                    vk.vkCmdSetStencilWriteMask(g.command, which, values[face * 3 + 1]);
                    vk.vkCmdSetStencilReference(g.command, which, values[face * 3 + 2]);
                }
                std::memcpy(dynamic.stencil_values, values, sizeof(values));
                dynamic.stencil = true;
            }
        }
        if (!dynamic.valid || std::memcmp(dynamic.blend, draw.blend_constants, sizeof(dynamic.blend))) {
            vk.vkCmdSetBlendConstants(g.command, draw.blend_constants);
            std::memcpy(dynamic.blend, draw.blend_constants, sizeof(dynamic.blend));
        }
        dynamic.valid = true;
        if (g.gpl) { // Fase 41: o que os pipelines ligados deixam dinamico (os monoliticos ignoram)
            const FixedState& f = draw.fixed;
            const FixedState& last = dynamic.fixed;
            const bool fresh = !dynamic.fixed_valid;
            if (fresh || f.cull != last.cull) vk.vkCmdSetCullMode(g.command, f.cull);
            if (fresh || f.front != last.front) vk.vkCmdSetFrontFace(g.command, f.front);
            if (g.set_depth_clamp && (fresh || f.clamp != last.clamp)) {
                g.set_depth_clamp(g.command, f.clamp);
            }
            if (fresh || f.depth_test != last.depth_test) vk.vkCmdSetDepthTestEnable(g.command, f.depth_test);
            if (fresh || f.depth_write != last.depth_write) vk.vkCmdSetDepthWriteEnable(g.command, f.depth_write);
            if (fresh || f.depth_compare != last.depth_compare) vk.vkCmdSetDepthCompareOp(g.command, f.depth_compare);
            if (fresh || f.stencil_test != last.stencil_test) vk.vkCmdSetStencilTestEnable(g.command, f.stencil_test);
            const auto set_stencil = [&](VkStencilFaceFlags face, const VkStencilOpState& ops, const VkStencilOpState& prev) {
                if (fresh || ops.failOp != prev.failOp || ops.passOp != prev.passOp ||
                    ops.depthFailOp != prev.depthFailOp || ops.compareOp != prev.compareOp) {
                    vk.vkCmdSetStencilOp(g.command, face, ops.failOp, ops.passOp, ops.depthFailOp, ops.compareOp);
                }
            };
            set_stencil(VK_STENCIL_FACE_FRONT_BIT, f.front_ops, last.front_ops);
            set_stencil(VK_STENCIL_FACE_BACK_BIT, f.back_ops, last.back_ops);
            dynamic.fixed = f;
            dynamic.fixed_valid = true;
        }
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.descriptorPool = g.frame_pool;
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts = &draw.pair->set_layout;
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (vk.vkAllocateDescriptorSets(g.device, &allocate, &set) != VK_SUCCESS) {
            unmeasured += count_samples;
            continue;
        }
        VkDescriptorBufferInfo buffer_infos[24];
        VkDescriptorImageInfo image_infos[32];
        VkWriteDescriptorSet writes[56]{};
        u32 write_count = 0, image_count = 0;
        for (u32 i = 0; i < draw.buffer_count; ++i) {
            buffer_infos[i] = {g.storage.buffer, draw.buffers[i].offset, draw.buffers[i].bytes};
            VkWriteDescriptorSet& write = writes[write_count++];
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = set;
            write.dstBinding = draw.buffers[i].binding;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            write.pBufferInfo = &buffer_infos[i];
        }
        for (u32 i = 0; i < draw.image_count; ++i) {
            const bool from_copy = (copy_mask >> i) & 1;
            image_infos[image_count] = {VK_NULL_HANDLE, from_copy ? eff_img_targets[i]->copy_view : eff_img_views[i],
                                        !from_copy && eff_img_targets[i] && eff_img_targets[i] == eff_depth
                                            ? current_depth_layout
                                            : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkWriteDescriptorSet& write = writes[write_count++];
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = set;
            write.dstBinding = draw.images[i].binding;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            write.pImageInfo = &image_infos[image_count++];
        }
        for (u32 i = 0; i < draw.sampler_count; ++i) {
            image_infos[image_count] = {draw.samplers[i].sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
            VkWriteDescriptorSet& write = writes[write_count++];
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = set;
            write.dstBinding = draw.samplers[i].binding;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            write.pImageInfo = &image_infos[image_count++];
        }
        vk.vkUpdateDescriptorSets(g.device, write_count, writes, 0, nullptr);
        vk.vkCmdBindDescriptorSets(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, draw.pair->layout, 0, 1, &set, 0, nullptr);
        vk.vkCmdPushConstants(g.command, draw.pair->layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 120, draw.push);
        if (draw.binding_count) {
            VkBuffer buffers[8];
            for (u32 i = 0; i < draw.binding_count; ++i) {
                buffers[i] = draw.vertex_static[i] ? g.statics.buffer : g.vertices.buffer;
            }
            vk.vkCmdBindVertexBuffers(g.command, 0, draw.binding_count, buffers, draw.vertex_offsets);
        }
        // Fase 54: marcador antes (comecou) e depois (terminou) de cada draw; o indice vai com o numero do frame
        const u32 marker = ((g.frame_serial & 0xFFFu) << 20) | static_cast<u32>(g.frame_draws.size() + 1);
        if (g.write_marker) {
            State::DrawInfo info{};
            info.pair_key = draw.pair_key;
            info.pipeline_key = draw.pipeline_key;
            info.queue_index = queue_index;
            info.count = draw.count;
            info.instance_count = draw.instance_count;
            info.index_type = draw.indexed ? (draw.index_type == VK_INDEX_TYPE_UINT32 ? 32 : 16) : 0;
            info.base_vertex = draw.base_vertex;
            info.indexed = draw.indexed;
            info.color_count = draw.color_count;
            if (draw.color_count) {
                info.color_w = draw.colors[0]->width;
                info.color_h = draw.colors[0]->height;
                info.color_format = static_cast<u32>(draw.colors[0]->format);
            }
            if (draw.depth) {
                info.depth_w = draw.depth->width;
                info.depth_h = draw.depth->height;
            }
            info.image_count = draw.image_count;
            for (u32 i = 0; i < draw.image_count; ++i) {
                info.target_images += draw.images[i].target != nullptr;
            }
            info.buffer_count = draw.buffer_count;
            for (u32 i = 0; i < draw.buffer_count; ++i) {
                info.buffer_bytes += draw.buffers[i].bytes;
            }
            info.viewport_w = draw.viewport.width;
            info.viewport_h = draw.viewport.height;
            for (u32 i = 0; i < draw.image_count && i < 4; ++i) {
                auto& im = info.images[i];
                im.binding = draw.images[i].binding;
                im.view_type = draw.images[i].view_type;
                im.array = draw.images[i].array;
                if (const State::RenderTarget* t = draw.images[i].target) {
                    im.is_target = 1;
                    im.w = t->width;
                    im.h = t->height;
                    im.format = static_cast<u32>(t->format);
                    im.depth = t->depth;
                    im.levels = 1;
                    im.key = t->address;
                } else {
                    im.key = draw.images[i].source_key; // detalhes so na hora do relatorio
                }
            }
            info.sampler_count = draw.sampler_count;
            for (u32 i = 0; i < draw.sampler_count && i < 4; ++i) {
                const u32* r = draw.samplers[i].raw;
                info.samplers[i] = {draw.samplers[i].binding, r[0], r[1], r[2], r[3], r[4], r[5], r[6]};
            }
            g.frame_draws.push_back(info);
            g.write_marker(g.command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g.markers.buffer, 0, marker);
        }
        if (count_samples && !depth_query_open) {
            if (depth_queries < kDepthSampleQueries) {
                vk.vkCmdBeginQuery(g.command, g.depth_samples, depth_queries,
                                   g.precise_depth_samples ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
                depth_query_open = true;
            } else {
                ++unmeasured;
            }
        }
        if (draw.indexed) {
            vk.vkCmdBindIndexBuffer(g.command, draw.index_static ? g.statics.buffer : g.indices.buffer, draw.index_offset, draw.index_type);
            vk.vkCmdDrawIndexed(g.command, draw.count, draw.instance_count, 0, draw.base_vertex, 0);
        } else {
            vk.vkCmdDraw(g.command, draw.count, draw.instance_count, 0, 0);
        }
        if (g.write_marker) {
            g.write_marker(g.command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g.markers.buffer, 4, marker);
        }
    }
    record_depth_dumps(queue_index);
    end_pass();

    TailMarker(1);
    g.tail.passes = passes;
    g.tail.feedback_copies = static_cast<u32>(g.feedback_copies - feedback_before);
    g.tail.targets_total = static_cast<u32>(g.targets.size());
    g.tail.targets_new = static_cast<u32>(g.targets.size()) - std::min<u32>(g.targets_before_frame, static_cast<u32>(g.targets.size()));
    g.targets_before_frame = static_cast<u32>(g.targets.size());
    // ---------- 1b. leitura de volta dos alvos minusculos (luminancia) ----------
    for (u32 i = 0; i < g.readback_count; ++i) {
        State::Readback& readback = g.readbacks[i];
        const auto found = g.target_by_address.find(readback.address);
        if (found == g.target_by_address.end() || found->second->depth || found->second->layout == VK_IMAGE_LAYOUT_UNDEFINED) {
            continue;
        }
        State::RenderTarget* target = found->second;
        u32 bytes = 0;
        switch (target->format) {
        case VK_FORMAT_R8_UNORM: bytes = 1; break;
        case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SFLOAT: bytes = 2; break;
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SFLOAT:
        case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: bytes = 4; break;
        case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SFLOAT: bytes = 8; break;
        case VK_FORMAT_R32G32B32A32_SFLOAT: bytes = 16; break;
        default: break;
        }
        const u32 width = std::min(readback.width, target->width), height = std::min(readback.height, target->height);
        if (!bytes || !width || !height || static_cast<u64>(width) * height * bytes > 256) {
            continue;
        }
        const VkImageLayout before = target->layout;
        TransitionTarget(target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy region{};
        region.bufferOffset = i * 256ull;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {width, height, 1};
        vk.vkCmdCopyImageToBuffer(g.command, target->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.readback.buffer, 1, &region);
        TransitionTarget(target, before);
        readback.width = width;
        readback.height = height;
        readback.bytes_per_pixel = bytes;
        readback.pending = true;
        ++g.tail.readbacks;
    }
    TailMarker(2);

    // ---------- 2. janela: copia do alvo que o jogo mandou exibir + draws do pipeline base ----------
    State::RenderTarget* shown = nullptr;
    if (const auto found = g.target_by_address.find(display_address); display_address && found != g.target_by_address.end()) {
        shown = found->second;
    }
    // Fase 21.5: se o alvo que o jogo mandou exibir ainda nao esta pronto (nunca desenhado, ou
    // recem-recriado), repete o alvo do frame anterior. Antes caia no "ultimo alvo grande
    // desenhado", que podia ser um buffer intermediario (normais, velocidade): um quadro de
    // cores piscando na tela.
    // When UI-SEP redirected the final pass onto g_ui_sep.canvas, the guest display target
    // itself stays UNDEFINED (its content lives in g_ui_sep.canvas[ui_sep.cur]), so accept it directly.
    const bool ui_sep_owns_shown = ui_sep.active && shown && shown == ui_sep.mapped_rt;
    if (!ui_sep_owns_shown && (!shown || shown->depth || shown->layout == VK_IMAGE_LAYOUT_UNDEFINED)) {
        shown = g.last_screen;
    } else if (shown && !shown->depth && shown->layout != VK_IMAGE_LAYOUT_UNDEFINED) {
        g.last_screen = shown;
    }
    {   // DIAGNOSTICO (LD_SHOW_RT=<endereco em hexa>): mostra na janela um alvo intermediario do jogo
        static const u64 show = std::getenv("LD_SHOW_RT") ? std::strtoull(std::getenv("LD_SHOW_RT"), nullptr, 16) : 0;
        if (const auto found = g.target_by_address.find(show); show && found != g.target_by_address.end()) {
            shown = found->second;
        }
    }
    const bool ui_sep_matches_shown = ui_sep.active && shown && shown == ui_sep.mapped_rt;
    if (shown && (shown->depth || (!ui_sep_matches_shown && shown->layout == VK_IMAGE_LAYOUT_UNDEFINED) || !shown->present_set)) {
        shown = nullptr;
    }
    VkPipeline present_pipeline = VK_NULL_HANDLE;
    if (shown) {
        const u64 size = (static_cast<u64>(shown->width) << 32) | shown->height;
        if (g_presented_render_size.load(std::memory_order_relaxed) != size) {
            g_presented_render_size.store(size, std::memory_order_relaxed);
            std::printf("[RENDER] game frame: %ux%u | swapchain: %ux%u\n",
                        shown->width, shown->height, g.extent.width, g.extent.height);
        }
        g.tail.shown_w = shown->width;
        g.tail.shown_h = shown->height;
        g.tail.shown_format = static_cast<u32>(shown->format);
        g.tail.shown_address = shown->address;
        DrawCall quad; // posicao float3 + UV float2, sem cor, sem blend
        quad.stride = 20;
        quad.uv_format = DrawCall::kUvFloat2;
        quad.uv_offset = 12;
        quad.blend = false;
        present_pipeline = GetPipeline(quad);
        if (!ui_sep_matches_shown) {
            TransitionTarget(shown, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    }
    // 1.9.1: area da imagem do jogo na janela, na proporcao dela (16:9) - faixas pretas fora
    float out_x = 0.0f, out_y = 0.0f, out_w = static_cast<float>(g.extent.width), out_h = static_cast<float>(g.extent.height);
    if (shown && shown->width && shown->height) {
        const float image_aspect = static_cast<float>(shown->width) / shown->height, window_aspect = out_w / out_h;
        if (window_aspect > image_aspect * 1.01f) {
            out_w = std::floor(out_h * image_aspect);
            out_x = std::floor((static_cast<float>(g.extent.width) - out_w) * 0.5f);
        } else if (window_aspect < image_aspect * 0.99f) {
            out_h = std::floor(out_w / image_aspect);
            out_y = std::floor((static_cast<float>(g.extent.height) - out_h) * 0.5f);
        }
    }
    // 1.9.1: TAA (a imagem do jogo misturada com o historico); a janela e o FSR passam a ler o resultado
    VkImageView present_view = shown ? (shown->raw_view ? shown->raw_view : shown->view) : VK_NULL_HANDLE;
    VkDescriptorSet present_set = shown ? shown->present_set : VK_NULL_HANDLE;
    bool taa = false;
    {
        std::lock_guard lock(g_view_mutex);
        g_view_rect[0] = out_x, g_view_rect[1] = out_y, g_view_rect[2] = out_w, g_view_rect[3] = out_h;
        g_view_extent[0] = static_cast<float>(g.extent.width), g_view_extent[1] = static_cast<float>(g.extent.height);
    }
    if (!temporal_updated) {
        UpdateFrameTemporal();
    }
    u32 upscale_w = static_cast<u32>(out_w), upscale_h = static_cast<u32>(out_h);
    const u64 target = g_upscale_target.load(std::memory_order_relaxed);
    const u32 target_w = static_cast<u32>(target >> 32), target_h = static_cast<u32>(target);
    if (target_w && target_h && shown && shown->width && shown->height) {
        const float img_aspect = static_cast<float>(shown->width) / shown->height;
        const float tgt_aspect = static_cast<float>(target_w) / target_h;
        if (tgt_aspect > img_aspect * 1.01f) {
            upscale_h = target_h;
            upscale_w = static_cast<u32>(std::floor(target_h * img_aspect));
        } else if (tgt_aspect < img_aspect * 0.99f) {
            upscale_w = target_w;
            upscale_h = static_cast<u32>(std::floor(target_w / img_aspect));
        } else {
            upscale_w = target_w;
            upscale_h = target_h;
        }
    }
    // 1.9.1 / 2.0: NVIDIA DLSS 4, AMD FSR 2 / 3 / 4 ou Intel XeSS 3.0.2 (ampliacao temporal ou Native AA)
    // Never invoke a second upscaler pass in the same command buffer if UI-SEP already ran one mid-frame.
    const bool ui_sep_ran_upscaler = ui_sep.active || ui_sep.dlss || ui_sep.ffx || ui_sep.xess || ui_sep.taa || ui_sep.fsr1;
    bool ffx = false, xess = false, dlss = false;
    bool ui_sep_present = false;
    if (ui_sep.active && shown && shown == ui_sep.mapped_rt && present_pipeline) {
        State::RenderTarget& fin = g_ui_sep.canvas[ui_sep.cur];
        TransitionTarget(&fin, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        VkDescriptorImageInfo pinfo{g.sampler, fin.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet pwrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        pwrite.dstSet = g_ui_sep.present_set;
        pwrite.descriptorCount = 1;
        pwrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        pwrite.pImageInfo = &pinfo;
        vk.vkUpdateDescriptorSets(g.device, 1, &pwrite, 0, nullptr);
        present_view = fin.view;
        present_set = g_ui_sep.present_set;
        dlss = ui_sep.dlss;
        ffx = ui_sep.ffx;
        xess = ui_sep.xess;
        taa = ui_sep.taa;
        ui_sep_present = true;
    } else if (!ui_sep_ran_upscaler) {
        if (VkImageView dlss_view = VK_NULL_HANDLE;
            present_pipeline && DlssPass(shown, upscale_w, upscale_h, &dlss_view, &present_set)) {
            present_view = dlss_view;
            dlss = true;
        } else if (VkImageView ffx_view = VK_NULL_HANDLE;
                   present_pipeline && FfxPass(shown, upscale_w, upscale_h, &ffx_view, &present_set)) {
            present_view = ffx_view;
            ffx = true;
        } else if (VkImageView xess_view = VK_NULL_HANDLE;
                   present_pipeline && XessPass(shown, upscale_w, upscale_h, &xess_view, &present_set)) {
            present_view = xess_view;
            xess = true;
        } else if (VkImageView taa_view = VK_NULL_HANDLE; TaaPass(present_pipeline ? shown : nullptr, &taa_view, &present_set)) {
            present_view = taa_view;
            taa = true;
        }
    }
    if (!dlss && !ffx && !xess && !taa && !ui_sep_ran_upscaler) {
        ClearJitter();
    }
    bool grab_window = false;
    if (shown && present_pipeline && GrabWanted()) { // DIAGNOSTICO: quadros consecutivos: a imagem do jogo e a janela
        GrabImage(0, shown->image, shown->width, shown->height, shown->format);
        grab_window = true;
        --g_grab.active;
    }
    const bool native_ffx = g_ffx_wanted && g_ffx_native;
    const bool native_xess = g_xess_wanted && g_xess_native;
    const bool native_dlss = g_dlss_wanted && g_dlss_native;
    const bool allow_spatial_upscale = g_upscaler || (!GameMenuPaused() &&
                                       ((g_ffx_wanted && !native_ffx) || (g_xess_wanted && !native_xess) ||
                                        (g_dlss_wanted && !native_dlss)));
    bool fsr = shown && present_pipeline && allow_spatial_upscale && !ui_sep_ran_upscaler && !dlss && !ffx && !xess &&
               FsrEasuPass(present_view, shown->width, shown->height, upscale_w, upscale_h);
    bool spatial_output = ui_sep_present && ui_sep.fsr1;
    if (fsr && (upscale_w != static_cast<u32>(out_w) || upscale_h != static_cast<u32>(out_h))) {
        spatial_output = FsrOutput(&present_view, &present_set);
        fsr = false; // Com um alvo separado, a janela recebe a imagem pronta.
    }
    // imagem maior que a area na janela (resolucao acima do monitor): reducao com filtro de area em vez do bilinear
    const u32 present_w = ui_sep_present ? ui_sep.out_w : dlss ? g_dlss.output.width : ffx ? g_ffx.output.width : xess ? g_xess.output.width : spatial_output ? upscale_w : shown ? shown->width : 0;
    const u32 present_h = ui_sep_present ? ui_sep.out_h : dlss ? g_dlss.output.height : ffx ? g_ffx.output.height : xess ? g_xess.output.height : spatial_output ? upscale_h : shown ? shown->height : 0;
    // Com escala exata de 2:1, uma amostra bilinear central calcula a media dos quatro texels.
    // O filtro de area mais largo so e necessario para outras proporcoes.
    const bool exact_box = (present_w == out_w || present_w == 2 * out_w) &&
                           (present_h == out_h || present_h == 2 * out_h);
    const bool down = !fsr && present_pipeline && !exact_box &&
                      (present_w > out_w * 1.01f || present_h > out_h * 1.01f) && EnsureDown();
    ImageColorSettings grade_cfg = GetImageColorSettings();
    grade_cfg.gamma = std::clamp(grade_cfg.gamma * GetVideoOutGamma(), 0.25f, 4.0f);
    VkImageView grade_view = present_view;
    u32 grade_src_w = present_w ? present_w : (shown ? shown->width : 1);
    u32 grade_src_h = present_h ? present_h : (shown ? shown->height : 1);
    const int requested_aa = g_aa_mode.load(std::memory_order_relaxed);
    const bool spatial_aa = !GameMenuPaused() && (requested_aa == 2 ||
                            (!dlss && !ffx && !xess && !taa && (requested_aa == 1 || native_ffx || native_xess || native_dlss)));
    bool grade = shown && present_pipeline && (spatial_aa || IsColorGradeActive(grade_cfg)) && EnsureColorGrade();
    if (grade && ((fsr && !g_fsr.rcas_rt) || (down && !g_down.pipeline_rt))) {
        grade = false;
    }
    if (grade && (fsr || down)) {
        const u32 uw = std::max(1u, static_cast<u32>(out_w));
        const u32 uh = std::max(1u, static_cast<u32>(out_h));
        if (EnsureOwnImage(g_grade.rt, uw, uh, VK_FORMAT_R8G8B8A8_UNORM,
                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)) {
            Transition(g.command, g_grade.rt.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                       VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            VkRenderingAttachmentInfo rt_att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            rt_att.imageView = g_grade.rt.view;
            rt_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            rt_att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            rt_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo rt_info{VK_STRUCTURE_TYPE_RENDERING_INFO};
            rt_info.renderArea = {{0, 0}, {uw, uh}};
            rt_info.layerCount = 1;
            rt_info.colorAttachmentCount = 1;
            rt_info.pColorAttachments = &rt_att;
            vk.vkCmdBeginRendering(g.command, &rt_info);
            ResetDynamicPipelineState();
            if (fsr) {
                FsrRcasDraw(0.0f, 0.0f, static_cast<float>(uw), static_cast<float>(uh), g_fsr.rcas_rt);
            } else {
                DownscaleDraw(present_view, present_w, present_h, 0.0f, 0.0f, static_cast<float>(uw), static_cast<float>(uh), g_down.pipeline_rt);
            }
            vk.vkCmdEndRendering(g.command);
            Transition(g.command, g_grade.rt.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            grade_view = g_grade.rt.view;
            grade_src_w = uw;
            grade_src_h = uh;
        } else {
            grade = false;
        }
    }
    if (shown && present_pipeline && !GameMenuPaused()) {
        g_active_upscaler.store(dlss && !native_dlss ? 6 : ffx && !native_ffx ? g_ffx.actual_major : xess && !native_xess ? 5 : fsr || spatial_output ? 1 : 0,
                                std::memory_order_relaxed);
        g_active_aa.store(dlss && native_dlss ? 6 : ffx && native_ffx ? (g_ffx.actual_major == 4 ? 3 : 2) : xess && native_xess ? 4 :
                          taa ? 1 : spatial_aa && grade ? 5 : 0, std::memory_order_relaxed);
    }
    // HDR nativo: a imagem do jogo vai para uma imagem SDR intermediaria do tamanho da janela, as sobreposicoes do port
    // para outra (transparente), e hdr_output.frag junta as duas com o acrescimo HDR no swapchain.
    const VkImageUsageFlags hdr_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const bool hdr_out = HdrOutputActive() && EnsureHdrPasses() &&
                         EnsureOwnImage(g_hdrp.window, g.extent.width, g.extent.height, VK_FORMAT_B8G8R8A8_UNORM, hdr_usage) &&
                         EnsureOwnImage(g_hdrp.overlay, g.extent.width, g.extent.height, VK_FORMAT_B8G8R8A8_UNORM, hdr_usage);
    const bool hdr_delta = hdr_out && present_pipeline && HdrPrepare(shown);
    if (hdr_out) {
        g_hdrp.window.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        MoveOwnImage(g_hdrp.window, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    } else {
        Transition(g.command, g.images[image_index], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    VkRenderingAttachmentInfo window{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    window.imageView = hdr_out ? g_hdrp.window.view : g.views[image_index];
    window.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    window.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    window.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    window.clearValue.color = g.clear;
    if (present_pipeline) {
        window.clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}}; // 1.9.1: faixas pretas fora da imagem do jogo
    }
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea = {{0, 0}, g.extent};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &window;
    vk.vkCmdBeginRendering(g.command, &rendering);
    // Fase 41: o driver nao restaura o estado estatico de um pipeline ligado depois de vkCmdSet*:
    // sem isto o quad de apresentacao herdava o cull / profundidade do ultimo draw do jogo (tela
    // preta ou branca). Volta aos valores dos pipelines estaticos daqui (sem cull, sem profundidade).
    ResetDynamicPipelineState();
    static const float kTint[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    static const float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const VkBuffer vertex_buffers[2] = {g.vertices.buffer, g.vertices.buffer};
    if (grade) {
        ColorGradeDraw(grade_view, grade_src_w, grade_src_h, out_x, out_y, out_w, out_h, grade_cfg, spatial_aa);
    } else if (fsr) {
        FsrRcasDraw(out_x, out_y, out_w, out_h); // 1.9.1: FSR 1 (nitidez) direto na janela
    } else if (down) {
        DownscaleDraw(present_view, present_w, present_h, out_x, out_y, out_w, out_h);
    } else if (present_pipeline) {
        // 1.9.1: a imagem do jogo mantem a proporcao dela (16:9) numa janela de outra proporcao (ultrawide, 16:10, 4:3):
        // centralizada, com faixas, em vez de esticada
        const VkViewport viewport{out_x, out_y, out_w, out_h, 0.0f, 1.0f};
        const VkRect2D scissor{{0, 0}, g.extent};
        const VkDeviceSize offsets[2] = {kPresentQuadOffset, 0};
        vk.vkCmdBindPipeline(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, present_pipeline);
        vk.vkCmdSetViewport(g.command, 0, 1, &viewport);
        vk.vkCmdSetScissor(g.command, 0, 1, &scissor);
        vk.vkCmdPushConstants(g.command, g.pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 64, kIdentity);
        vk.vkCmdPushConstants(g.command, g.pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT, 64, 16, kTint);
        vk.vkCmdBindDescriptorSets(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pipeline_layout, 0, 1, &present_set, 0, nullptr);
        vk.vkCmdBindVertexBuffers(g.command, 0, 2, vertex_buffers, offsets);
        vk.vkCmdBindIndexBuffer(g.command, g.indices.buffer, 0, VK_INDEX_TYPE_UINT16);
        vk.vkCmdDrawIndexed(g.command, 6, 1, 0, 0, 0);
    }
    bound = grade ? g_grade.pipeline : fsr ? g_fsr.rcas : down ? g_down.pipeline : present_pipeline;
    if (hdr_out) {
        vk.vkCmdEndRendering(g.command);
        MoveOwnImage(g_hdrp.window, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        g_hdrp.overlay.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        MoveOwnImage(g_hdrp.overlay, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        window.imageView = g_hdrp.overlay.view;
        window.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        window.clearValue.color = {{0.0f, 0.0f, 0.0f, 0.0f}}; // transparente: o blend do pipeline base deixa alfa pre-multiplicado
        vk.vkCmdBeginRendering(g.command, &rendering);
        ResetDynamicPipelineState();
        bound = VK_NULL_HANDLE;
    }
    for (const State::Queued& draw : g.queue_draws) {
        if (draw.pipeline != bound) {
            vk.vkCmdBindPipeline(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, draw.pipeline);
            bound = draw.pipeline;
        }
        // 1.9.1: deslocamento + tamanho dentro da imagem da janela (antes so o tamanho era limitado: com a janela de
        // outro tamanho, o retangulo passava da area de render - invalido no Vulkan; suspeito do travamento no quadro 6)
        const s32 sx0 = std::clamp<s32>(static_cast<s32>(draw.viewport.x), 0, static_cast<s32>(g.extent.width));
        const s32 sy0 = std::clamp<s32>(static_cast<s32>(draw.viewport.y), 0, static_cast<s32>(g.extent.height));
        const VkRect2D scissor{{sx0, sy0},
                               {std::min<u32>(g.extent.width - sx0, static_cast<u32>(std::max(0.0f, draw.viewport.width) + 0.5f)),
                                std::min<u32>(g.extent.height - sy0, static_cast<u32>(std::max(0.0f, draw.viewport.height) + 0.5f))}};
        vk.vkCmdSetScissor(g.command, 0, 1, &scissor);
        vk.vkCmdSetViewport(g.command, 0, 1, &draw.viewport);
        vk.vkCmdPushConstants(g.command, g.pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 64, draw.mvp);
        vk.vkCmdPushConstants(g.command, g.pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT, 64, 16, kTint);
        vk.vkCmdBindDescriptorSets(g.command, VK_PIPELINE_BIND_POINT_GRAPHICS, g.pipeline_layout, 0, 1, &draw.texture, 0, nullptr);
        const VkDeviceSize offsets[2] = {draw.vertex_offset, 0}; // binding 1 = branco fixo, no inicio do anel
        vk.vkCmdBindVertexBuffers(g.command, 0, draw.extra_binding ? 2 : 1, vertex_buffers, offsets);
        vk.vkCmdBindIndexBuffer(g.command, g.indices.buffer, draw.index_offset, draw.index_type);
        vk.vkCmdDrawIndexed(g.command, draw.index_count, 1, 0, 0, 0);
    }
    vk.vkCmdEndRendering(g.command);
    if (hdr_out) {
        MoveOwnImage(g_hdrp.overlay, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        HdrOutput(image_index, hdr_delta, out_x, out_y, out_w, out_h);
    }
    TailMarker(3);
    if (grab_window && hdr_out && hdr_delta && g_hdr_frame.scene->format == VK_FORMAT_R16G16B16A16_SFLOAT) {
        // DIAGNOSTICO: no HDR, a cena HDR do jogo (RGBA16F, antes do tonemap), para calibrar a escala
        GrabImage(1, g_hdr_frame.scene->image, g_hdr_frame.scene->width, g_hdr_frame.scene->height, g_hdr_frame.scene->format,
                  g_hdr_frame.scene->layout);
    } else if (grab_window && hdr_out) { // DIAGNOSTICO: no HDR, a imagem SDR da janela (antes do acrescimo)
        GrabImage(1, g_hdrp.window.image, g.extent.width, g.extent.height, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    } else if (grab_window) { // DIAGNOSTICO: o que vai para a tela (BGRA)
        GrabImage(1, g.images[image_index], g.extent.width, g.extent.height, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    Transition(g.command, g.images[image_index], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    TailMarker(4);
    g.draws_rendered += g.queue_draws.size() + g.queue_game.size();
    g.last_frame_draws = static_cast<u32>(g.queue_draws.size() + g.queue_game.size());
    g.last_frame_passes = passes;
    g.last_frame_showed_target = shown != nullptr;
    g.queue_draws.clear();
    g.queue_game.clear();
    g.peak_vertex_bytes = std::max(g.peak_vertex_bytes, g.frame_vertex_bytes);
    g.peak_index_bytes = std::max(g.peak_index_bytes, g.frame_index_bytes);
    g.peak_storage_bytes = std::max(g.peak_storage_bytes, g.frame_storage_bytes);
    g.frame_vertex_bytes = g.frame_index_bytes = g.frame_storage_bytes = 0;
    if (g.timestamps) {
        vk.vkCmdWriteTimestamp(g.command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g.timestamps, 1);
        g.timestamps_written = true;
    }
    vk.vkEndCommandBuffer(g.command);

    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &g.image_available;
    submit.pWaitDstStageMask = &wait_stage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &g.command;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &g.render_finished[image_index];
    // Fase 59: copias de pixels que threads de textura reservaram nesta metade e ainda estao copiando
    // (sem o g.mutex): a GPU so pode ler o staging depois delas.
    for (int spin = 0; g.staging_inflight[upload_half].load(std::memory_order_acquire) > 0; ++spin) {
        if (spin < 64) {
            std::this_thread::yield();
        } else {
            Sleep(0);
        }
    }
    lap(4);
    result = QueueSubmit(1, &submit, g.in_flight);
    lap(5);
    if (result == VK_SUCCESS) {
        g.immediate_since_frame = 0; // Fase 54e
    }
    if (result != VK_SUCCESS) {
        g.queued_depth_dumps.clear();
        Fail("vkQueueSubmit", result);
        std::printf("[VULKAN] ERROR: vkQueueSubmit for frame %u failed: %s\n", g.frame_serial, g.error.c_str()); // Fase 54b
        if (result == VK_ERROR_DEVICE_LOST && !g.device_lost) { // Fase 54c: relatorio na hora
            g.device_lost = true;
            g.hang_timeouts = 4;
            NoteGpuTimeout();
        }
        return skip(false);
    }
    g.submitted_depth_dumps.swap(g.queued_depth_dumps);
    g.submitted_depth_queries = depth_queries;
    if (g.static_reset) {
        // O buffer estatico encheu: espera este frame terminar de le-lo e recomeca do zero. A
        // geracao avanca, e quem guardou posicoes (o cache do GnmDriver) as descarta.
        QueueWaitIdle();
        g.statics.head = 0;
        g.static_reset = false;
        ++g.static_generation;
    }
    if (g.samplers_dirty.exchange(false, std::memory_order_acq_rel)) {
        QueueWaitIdle();
        for (auto& [key, sampler] : g.game_samplers) {
            if (sampler) vk.vkDestroySampler(g.device, sampler, nullptr);
        }
        g.game_samplers.clear();
        std::printf("[RENDER] rebuilt game samplers (AF %dx, mipLodBias %.2f)\n",
                    g_anisotropy.load(std::memory_order_relaxed), g_upscale_mip_bias.load(std::memory_order_relaxed));
    }

    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &g.render_finished[image_index];
    present.swapchainCount = 1;
    present.pSwapchains = &g.swapchain;
    present.pImageIndices = &image_index;
    // Fase 70b: o present (FIFO: pode esperar o VSync e depender da thread da janela) roda sem o g.mutex. Antes
    // as threads de pipeline / textura esperavam por ele a cada quadro para entregar o resultado, e fechar a janela
    // com o present preso podia travar a saida. LD_PRESENT_LOCK=1 volta ao jeito antigo.
    static const bool present_locked = [] {
        const char* env = std::getenv("LD_PRESENT_LOCK");
        return env && env[0] == '1';
    }();
    if (!present_locked) {
        lock.unlock();
    }
    {
        std::lock_guard queue_lock(g_queue_mutex);
        result = vk.vkQueuePresentKHR(g.queue, &present);
    }
    if (!present_locked) {
        lock.lock();
    }
    lap(6);
    MaybeSavePipelineCache(g_prewarm_total.load() && g_prewarm_done.load() >= g_prewarm_total.load()); // Fase 70
    FlushLevelNotes(); // Fase 72
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR) {
        // apresentou (SUBOPTIMAL) ou nao (OUT_OF_DATE); de todo modo o swapchain e refeito
        const bool was_shown = result == VK_SUBOPTIMAL_KHR;
        vk.vkDeviceWaitIdle(g.device);
        ++g.swapchain_rebuilds;
        CreateSwapchain();
        if (was_shown) {
            ++g.presented;
        } else {
            ++g.skipped;
        }
        return was_shown;
    }
    if (result != VK_SUCCESS) {
        Fail("vkQueuePresentKHR", result);
        ++g.skipped;
        return false;
    }
    ++g.presented;
    return true;
}

namespace {

// Copia vertices e indices para os aneis e preenche a parte de geometria do draw na fila.
// Indices: os do jogo (copia direta), ou gerados - sequenciais, ou dois triangulos por quad.
bool UploadGeometry(State::Queued& queued, const void* vertex_data, u32 vertex_count, u32 stride, const void* index_data,
                    u32 draw_index_count, u32 draw_index_size, DrawCall::Primitive primitive) {
    const bool quads = primitive == DrawCall::kQuadList;
    const u32 source_count = index_data ? draw_index_count : vertex_count;
    const u32 index_count = quads ? source_count / 4 * 6 : source_count;
    const bool copy_direct = index_data && !quads;
    const u32 index_size = copy_direct ? draw_index_size : 4;
    const u64 vertex_bytes = static_cast<u64>(vertex_count) * stride;
    const u64 index_bytes = static_cast<u64>(index_count) * index_size;
    if (!index_count || vertex_bytes > kVertexRingBytes / 4 || index_bytes > kIndexRingBytes / 4) {
        return false;
    }
    queued.vertex_offset = RingAllocate(g.vertices, vertex_bytes, 4, kWhiteBytes);
    std::memcpy(g.vertices.mapped + queued.vertex_offset, vertex_data, vertex_bytes);
    queued.index_offset = RingAllocate(g.indices, index_bytes, 4, kIndexReserved);
    u8* out = g.indices.mapped + queued.index_offset;
    auto source_index = [&](u32 i) -> u32 {
        if (!index_data) {
            return i;
        }
        return draw_index_size == 2 ? static_cast<const u16*>(index_data)[i] : static_cast<const u32*>(index_data)[i];
    };
    if (copy_direct) {
        std::memcpy(out, index_data, index_bytes);
    } else {
        u32* out32 = reinterpret_cast<u32*>(out);
        if (quads) {
            for (u32 q = 0; q < source_count / 4; ++q) {
                static const u32 kCorner[6] = {0, 1, 2, 0, 2, 3};
                for (u32 k = 0; k < 6; ++k) {
                    out32[q * 6 + k] = source_index(q * 4 + kCorner[k]);
                }
            }
        } else {
            for (u32 i = 0; i < index_count; ++i) {
                out32[i] = i;
            }
        }
    }
    queued.index_count = index_count;
    queued.index_type = index_size == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    g.bytes_uploaded += vertex_bytes + index_bytes;
    return true;
}

} // namespace

bool VulkanRenderer::GameShadersSupported() const {
    return g.active && g.game_shaders;
}

bool VulkanRenderer::HasGamePair(u64 key) const {
    const TimedLock lock(g.mutex);
    return g.game_pairs.count(key) != 0;
}

// ---- Fase 43: modulos e layouts compartilhados ----
// Com todos os pares do pacote AOT carregados na abertura (82 mil variantes), cada uma com seus dois
// modulos e dois layouts, seriam ~330 mil objetos. As variantes repetem os mesmos 68 mil shaders e
// poucas centenas de combinacoes de bindings: o modulo sai do cache pelo conteudo do SPIR-V e os
// layouts pela lista de bindings. Os objetos do cache vivem ate o fim (os pares nao os destroem).
// (os caches ficam no topo do arquivo: g_shared_mutex, g_module_cache, g_layout_cache)

VkShaderModule SharedModule(const std::vector<u32>& words) {
    u64 hash = 0xcbf29ce484222325ull ^ (words.size() * 0x9E3779B97F4A7C15ull);
    for (const u32 w : words) {
        hash = (hash ^ w) * 0x100000001b3ull;
    }
    {
        std::lock_guard lock(g_shared_mutex);
        if (const auto found = g_module_cache.find(hash); found != g_module_cache.end()) {
            return found->second;
        }
    }
    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = words.size() * 4;
    info.pCode = words.data();
    VkShaderModule module = VK_NULL_HANDLE;
    if (vk.vkCreateShaderModule(g.device, &info, nullptr, &module) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    std::lock_guard lock(g_shared_mutex);
    const auto [it, inserted] = g_module_cache.try_emplace(hash, module);
    if (!inserted) { // outra thread criou o mesmo ao mesmo tempo
        vk.vkDestroyShaderModule(g.device, module, nullptr);
    }
    return it->second;
}

bool SharedLayouts(const std::vector<GamePairLayout::Binding>& list, VkDescriptorSetLayout* set_out, VkPipelineLayout* layout_out) {
    std::vector<u32> key;
    for (const auto& b : list) {
        key.push_back(b.binding);
        key.push_back(static_cast<u32>(b.kind));
    }
    std::lock_guard lock(g_shared_mutex); // criar layout e rapido: pode ser com o lock
    if (const auto found = g_layout_cache.find(key); found != g_layout_cache.end()) {
        *set_out = found->second.first;
        *layout_out = found->second.second;
        return true;
    }
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    for (const GamePairLayout::Binding& b : list) {
        VkDescriptorSetLayoutBinding binding{};
        binding.binding = b.binding;
        binding.descriptorType = b.kind == GamePairLayout::kBuffer  ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                                 : b.kind == GamePairLayout::kImage ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                                                    : VK_DESCRIPTOR_TYPE_SAMPLER;
        binding.descriptorCount = 1;
        binding.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        bindings.push_back(binding);
    }
    VkDescriptorSetLayoutCreateInfo set_layout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set_layout.bindingCount = static_cast<u32>(bindings.size());
    set_layout.pBindings = bindings.data();
    VkDescriptorSetLayout set = VK_NULL_HANDLE;
    if (vk.vkCreateDescriptorSetLayout(g.device, &set_layout, nullptr, &set) != VK_SUCCESS) {
        return false;
    }
    // Bloco de push constants dos modulos recompilados: 120 bytes, visto pelos dois estagios.
    const VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 120};
    VkPipelineLayoutCreateInfo pipeline_layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipeline_layout.setLayoutCount = 1;
    pipeline_layout.pSetLayouts = &set;
    pipeline_layout.pushConstantRangeCount = 1;
    pipeline_layout.pPushConstantRanges = &range;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (vk.vkCreatePipelineLayout(g.device, &pipeline_layout, nullptr, &layout) != VK_SUCCESS) {
        vk.vkDestroyDescriptorSetLayout(g.device, set, nullptr);
        return false;
    }
    g_layout_cache[key] = {set, layout};
    *set_out = set;
    *layout_out = layout;
    return true;
}

void VulkanRenderer::GetSharedObjectCounts(u64* modules, u64* layouts) const {
    std::lock_guard lock(g_shared_mutex);
    *modules = g_module_cache.size();
    *layouts = g_layout_cache.size();
}

// ---- Fase 59: modulos sob demanda ----
// A abertura criava os VkShaderModule dos 170 mil pares do pacote AOT (106 mil modulos): +2,65 GB de RAM em
// uso so com a copia que o driver guarda de cada um. Agora os pares do pacote entram registrados SEM
// modulos (layouts sim); o primeiro pipeline de um par pede os modulos ao carregador (o SPIR-V sai do
// pacote, que fica na memoria comprimido, ~790 MB) na propria thread de pipeline, longe da de render.
namespace {

VulkanRenderer::ModuleLoader g_module_loader = nullptr;
std::atomic<u64> g_lazy_modules_loaded{0}, g_lazy_modules_failed{0};

// Com g.mutex ja tomado (caminho sincrono, raro).
bool ResolvePairModulesLocked(u64 key, State::GamePair& pair) {
    if (pair.vs && pair.ps) {
        return true;
    }
    std::vector<u32> vs, ps;
    if (!g_module_loader || !g_module_loader(key, &vs, &ps)) {
        ++g_lazy_modules_failed;
        return false;
    }
    pair.vs = SharedModule(vs);
    pair.ps = SharedModule(ps);
    g_lazy_modules_loaded += pair.vs && pair.ps;
    return pair.vs && pair.ps;
}

// Sem g.mutex (threads de pipeline).
bool ResolvePairModules(u64 key, VkShaderModule* vs_out, VkShaderModule* ps_out) {
    {
        const TimedLock lock(g.mutex);
        const auto pair = g.game_pairs.find(key);
        if (pair == g.game_pairs.end()) {
            return false;
        }
        if (pair->second.vs && pair->second.ps) {
            *vs_out = pair->second.vs;
            *ps_out = pair->second.ps;
            return true;
        }
    }
    std::vector<u32> vs_code, ps_code;
    if (!g_module_loader || !g_module_loader(key, &vs_code, &ps_code)) {
        ++g_lazy_modules_failed;
        return false;
    }
    const VkShaderModule vs = SharedModule(vs_code), ps = SharedModule(ps_code); // (cache por conteudo: sem duplicata)
    if (!vs || !ps) {
        ++g_lazy_modules_failed;
        return false;
    }
    const TimedLock lock(g.mutex);
    if (const auto pair = g.game_pairs.find(key); pair != g.game_pairs.end()) {
        pair->second.vs = vs;
        pair->second.ps = ps;
    }
    *vs_out = vs;
    *ps_out = ps;
    ++g_lazy_modules_loaded;
    return true;
}

// Fase 77: com GPL, as bibliotecas de shader do par sao criadas no primeiro pipeline dele (antes: no registro de cada
// uma das 170 mil variantes do pacote AOT = 446 s de tela de carregamento fria, 48 s quente e 23 GB de memoria na RX 6600).
void EnsurePairLibraries(u64 key, VkShaderModule vs, VkShaderModule ps, VkPipelineLayout layout, VkPipeline* vs_lib, VkPipeline* fs_lib) {
    {
        const TimedLock lock(g.mutex);
        if (const auto pair = g.game_pairs.find(key); pair != g.game_pairs.end() && pair->second.vs_lib && pair->second.fs_lib) {
            *vs_lib = pair->second.vs_lib;
            *fs_lib = pair->second.fs_lib;
            return;
        }
    }
    const auto start = std::chrono::steady_clock::now();
    VkPipeline new_vs = CreateShaderLibrary(vs, true, layout);
    VkPipeline new_fs = CreateShaderLibrary(ps, false, layout);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    {
        const TimedLock lock(g_lib_mutex);
        if (new_vs && new_fs) {
            g_gpl_stats.shader_libs += 2;
            g_gpl_stats.shader_lib_ms += ms;
            g_gpl_stats.shader_lib_worst_ms = std::max(g_gpl_stats.shader_lib_worst_ms, ms);
        } else {
            ++g_gpl_stats.lib_failures;
        }
    }
    if (!new_vs || !new_fs) { // o par usa o pipeline monolitico
        if (new_vs) vk.vkDestroyPipeline(g.device, new_vs, nullptr);
        if (new_fs) vk.vkDestroyPipeline(g.device, new_fs, nullptr);
        return;
    }
    const TimedLock lock(g.mutex);
    const auto pair = g.game_pairs.find(key);
    if (pair == g.game_pairs.end() || (pair->second.vs_lib && pair->second.fs_lib)) { // outra thread criou antes
        g_retired_pipelines.push_back({new_vs, g.frame_serial});
        g_retired_pipelines.push_back({new_fs, g.frame_serial});
        if (pair != g.game_pairs.end()) {
            *vs_lib = pair->second.vs_lib;
            *fs_lib = pair->second.fs_lib;
        }
        return;
    }
    pair->second.vs_lib = *vs_lib = new_vs;
    pair->second.fs_lib = *fs_lib = new_fs;
}

bool TemporaryPairModules(u64 key, VkShaderModule* vs_out, VkShaderModule* ps_out) {
    std::vector<u32> code[2];
    if (!g_module_loader || !g_module_loader(key, &code[0], &code[1])) {
        return false;
    }
    VkShaderModule modules[2] = {};
    for (int i = 0; i < 2; ++i) {
        VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        info.codeSize = code[i].size() * 4;
        info.pCode = code[i].data();
        if (vk.vkCreateShaderModule(g.device, &info, nullptr, &modules[i]) != VK_SUCCESS) {
            if (i) {
                vk.vkDestroyShaderModule(g.device, modules[0], nullptr);
            }
            return false;
        }
    }
    *vs_out = modules[0];
    *ps_out = modules[1];
    return true;
}

} // namespace

void VulkanRenderer::SetModuleLoader(ModuleLoader loader) {
    g_module_loader = loader;
}

bool VulkanRenderer::RegisterGamePairLazy(u64 key, const std::vector<GamePairLayout::Binding>& bindings) {
    {
        const TimedLock lock(g.mutex);
        if (!g.active || !g.game_shaders || !g_module_loader) { // Fase 77: com GPL tambem (bibliotecas sob demanda)
            return false;
        }
        if (g.game_pairs.count(key)) {
            return true;
        }
    }
    State::GamePair pair;
    pair.bindings = bindings;
    if (!SharedLayouts(bindings, &pair.set_layout, &pair.layout)) {
        return false;
    }
    const TimedLock lock(g.mutex);
    g.game_pairs.emplace(key, std::move(pair));
    return true;
}

void VulkanRenderer::LazyModuleStats(u64* loaded, u64* failed) const {
    *loaded = g_lazy_modules_loaded.load();
    *failed = g_lazy_modules_failed.load();
}

bool VulkanRenderer::RegisterGamePair(u64 key, const GamePairLayout& layout) {
    // Fase 29: chamado pela thread de carga. Os modulos e layouts sao criados SEM o g.mutex (a
    // thread de render o usa em cada draw); o lock so cobre a consulta e a insercao no mapa.
    {
        const TimedLock lock(g.mutex);
        if (!g.active || !g.game_shaders || layout.vs_spirv.size() < 5 || layout.ps_spirv.size() < 5) {
            return false;
        }
        if (g.game_pairs.count(key)) {
            return true;
        }
    }
    State::GamePair pair;
    pair.bindings = layout.bindings;
    // Fase 43: modulos e layouts do cache compartilhado (nao sao destruidos com o par)
    pair.vs = SharedModule(layout.vs_spirv);
    pair.ps = SharedModule(layout.ps_spirv);
    if (!pair.vs || !pair.ps || !SharedLayouts(layout.bindings, &pair.set_layout, &pair.layout)) {
        return false;
    }
    if (g.gpl) {
        // Fase 41: o driver compila os shaders do par agora (thread de pares / aquecimento), nao no draw. Fase 77: tentei deixar
        // estes (os ~3200 pares ja usados) tambem para o primeiro pipeline, como os do pacote AOT, e a imagem ficou PRETA na
        // RX 6600 (causa nao achada); a tela de carregamento fria com GPL fica em ~64 s uma vez (o Preparar ja faz isso).
        const auto start = std::chrono::steady_clock::now();
        pair.vs_lib = CreateShaderLibrary(pair.vs, true, pair.layout);
        pair.fs_lib = CreateShaderLibrary(pair.ps, false, pair.layout);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        const TimedLock lock(g_lib_mutex);
        if (pair.vs_lib && pair.fs_lib) {
            g_gpl_stats.shader_libs += 2;
            g_gpl_stats.shader_lib_ms += ms;
            g_gpl_stats.shader_lib_worst_ms = std::max(g_gpl_stats.shader_lib_worst_ms, ms);
        } else {
            ++g_gpl_stats.lib_failures;
            if (pair.vs_lib) vk.vkDestroyPipeline(g.device, pair.vs_lib, nullptr);
            if (pair.fs_lib) vk.vkDestroyPipeline(g.device, pair.fs_lib, nullptr);
            pair.vs_lib = pair.fs_lib = VK_NULL_HANDLE; // o par usa o pipeline monolitico
        }
    }
    const TimedLock lock(g.mutex);
    g.game_pairs[key] = std::move(pair);
    return true;
}

bool VulkanRenderer::QueueDepthSampleDump(u64 address, DepthSampleSink sink) {
    const TimedLock lock(g.mutex);
    if (!g.active || !g.game_shaders || !g.depth_samples || g.queued_depth_dumps.size() >= 2 * kMaxDrawsPerFrame) return false;
    g.queued_depth_dumps.push_back({g.queue_game.size(), address, sink});
    return true;
}

bool VulkanRenderer::SelftestDepthSamples() {
    // Um triangulo grava Z; o mesmo triangulo atras dele deve retornar zero.
    SpirvBuilder fragment;
    fragment.Op(17, {1});
    fragment.Op(14, {0, 1});
    fragment.OpString(15, {4, 3}, "main", {});
    fragment.Op(16, {3, 7}); // OriginUpperLeft
    fragment.Op(19, {1});
    fragment.Op(33, {2, 1});
    fragment.Op(54, {1, 3, 0, 2});
    fragment.Op(248, {4});
    fragment.Op(253, {});
    fragment.Op(56, {});
    GameDraw draw;
    draw.pair = 0x5a50415353;
    if (!RegisterGamePair(draw.pair, {BuildVertexShader(), fragment.Finish(5), {}})) return false;

    struct Vertex {
        float position[4], color[4], uv[4];
    };
    Vertex vertices[3]{{{-0.8f, -0.8f, 0.25f, 1}}, {{0.8f, -0.8f, 0.25f, 1}}, {{0, 0.8f, 0.25f, 1}}};
    draw.bindings[0] = {vertices, sizeof(Vertex), sizeof(vertices)};
    draw.binding_count = 1;
    draw.vertex_count = 3;
    draw.attribute_count = 3;
    for (u32 i = 0; i < draw.attribute_count; ++i) draw.attributes[i] = {i, GameDraw::kF32x4, 16 * i, 0};
    const float identity_and_tint[20]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1};
    std::memcpy(draw.push, identity_and_tint, sizeof(identity_and_tint));
    draw.has_depth = true;
    draw.depth = {0x800000, 64, 64, GameDraw::kTargetDepth32F};
    draw.depth_control = 0x16; // teste LESS e escrita
    draw.viewport[2] = draw.viewport[3] = 64;
    draw.scissor[2] = draw.scissor[3] = 64;
    draw.clear_depth = true;
    if (!QueueGameDraw(draw)) return false;

    static std::array<u64, 3> results;
    results.fill(~0ull);
    const auto record = +[](u64 index, u64 value) { results[index] = value; };
    if (!QueueDepthSampleDump(0, record)) return false;
    draw.clear_depth = false;
    draw.count_depth_samples = true;
    if (!QueueGameDraw(draw) || !QueueDepthSampleDump(1, record)) return false;
    for (auto& vertex : vertices) vertex.position[2] = 0.75f;
    if (!QueueGameDraw(draw) || !QueueDepthSampleDump(2, record)) return false;

    // Mede a oclusão dos três desenhos mesmo com o cache frio e a compilação em segundo plano.
    WaitFramePipelines(1000.0);
    return DrawFrame() && DrawFrame() && results[1] != ~0ull && results[1] > results[0] && results[2] == results[1];
}

bool VulkanRenderer::QueueGameDraw(const GameDraw& draw) {
    const TimedLock lock(g.mutex);
    if (!g.active || !g.game_shaders || g.queue_game.size() >= kMaxDrawsPerFrame || draw.attribute_count > 16 || draw.binding_count > 8 ||
        draw.buffer_count > 24 || draw.image_count > 16 || draw.sampler_count > 16 || draw.color_count > 8 ||
        (!draw.color_count && !draw.has_depth) || static_cast<u32>(draw.primitive) > DrawCall::kPointList) {
        return false;
    }
    const auto pair = g.game_pairs.find(draw.pair);
    if (pair == g.game_pairs.end()) {
        return false;
    }
    // Fase 28: o draw e montado direto na fila (a estrutura tem ~1,6 KiB; antes era copiada inteira)
    g.queue_game.emplace_back();
    State::QueuedGame& queued = g.queue_game.back();
    struct Rollback {
        bool keep = false;
        ~Rollback() {
            if (!keep) {
                g.queue_game.pop_back();
            }
        }
    } rollback;
    queued.pair = &pair->second;
    queued.pair_key = draw.pair;
    queued.count_depth_samples = draw.count_depth_samples;
    // ---- alvos ----
    for (u32 i = 0; i < draw.color_count; ++i) {
        queued.colors[i] = GetTarget(draw.colors[i], false);
        if (!queued.colors[i]) {
            return false;
        }
    }
    queued.color_count = draw.color_count;
    if (draw.has_depth) {
        queued.depth = GetTarget(draw.depth, true);
        if (!queued.depth) {
            return false;
        }
    }
    queued.clear_depth = draw.clear_depth && queued.depth;
    queued.world_camera = draw.world_camera;
    queued.depth_write = queued.depth && ((draw.depth_control >> 1) & 1) && ((draw.depth_control >> 2) & 1);
    queued.clear_depth_value = draw.clear_depth_value;
    {
        const bool stencil_on = queued.depth && (draw.depth_control & 1);
        const u32 sc = draw.stencil_control;
        const bool back = (draw.depth_control >> 7) & 1;
        auto replace_op = [](u32 ops) { return (ops & 15) == 4 || ((ops >> 4) & 15) == 4 || ((ops >> 8) & 15) == 4; };
        queued.clear_stencil = draw.clear_stencil && queued.depth;
        queued.clear_stencil_value = draw.clear_stencil_value;
        queued.stencil_ref[0] = draw.stencil_ref[0];
        queued.stencil_ref[1] = back ? draw.stencil_ref[1] : draw.stencil_ref[0];
        queued.stencil_op_value[0] = replace_op(sc);
        queued.stencil_op_value[1] = back ? replace_op(sc >> 12) : queued.stencil_op_value[0];
        queued.stencil_write = stencil_on && ((sc & 0xFFF) != 0 || (back && (sc >> 12) != 0)) &&
                               (((draw.stencil_ref[0] >> 16) & 0xFF) != 0 || (back && ((draw.stencil_ref[1] >> 16) & 0xFF) != 0));
    }
    bool pipeline_pending = false;
    queued.pipeline_key = 0;
    queued.pipeline = GetGamePipeline(draw, pair->second, queued.colors, queued.depth, &queued.pipeline_key, &pipeline_pending);
    queued.fixed = MakeFixedState(draw, queued.depth != nullptr);
    if (!queued.pipeline && !pipeline_pending) {
        return false;
    }
    if (queued.pipeline) {
        queued.pipeline_key = 0; // Fase 45: chave so fica nos draws que esperam o pipeline
    }
    // ---- geometria: um trecho do anel por buffer de vertices; indices do jogo, ou gerados ----
    const bool quads = draw.primitive == DrawCall::kQuadList;
    const bool static_indices = draw.index_static_offset != ~0ull && !quads;
    const bool has_indices = draw.index_data || static_indices;
    const u32 source_count = has_indices ? draw.index_count : draw.vertex_count;
    const u32 out_count = quads ? source_count / 4 * 6 : source_count;
    const bool indexed = has_indices || quads;
    const u32 index_size = (has_indices && !quads) ? draw.index_size : 4;
    const u64 index_bytes = indexed && !static_indices ? static_cast<u64>(out_count) * index_size : 0;
    u64 vertex_bytes = 0;
    for (u32 i = 0; i < draw.binding_count; ++i) {
        const bool is_static = draw.bindings[i].static_offset != ~0ull;
        if ((!draw.bindings[i].data && !is_static) || !draw.bindings[i].stride || !draw.bindings[i].bytes) {
            return false;
        }
        if (!is_static && draw.bindings[i].bytes + 16 > RingMaxAllocation(kVertexRingBytes)) {
            ++g.ring_rejected; // Fase 54f: um buffer so maior que 1/16 do anel
            return false;
        }
        vertex_bytes += is_static ? 0 : draw.bindings[i].bytes + 16;
    }
    u64 storage_bytes = 0;
    for (u32 i = 0; i < draw.buffer_count; ++i) {
        storage_bytes += draw.buffers[i].bytes + 256;
    }
    // Fase 54f: metade de cada anel por frame (o frame anterior ainda esta sendo lido pela GPU)
    if (!out_count || index_bytes + 8 > RingMaxAllocation(kIndexRingBytes) ||
        g.frame_vertex_bytes + vertex_bytes > RingFrameBudget(kVertexRingBytes, kWhiteBytes) ||
        g.frame_index_bytes + index_bytes + 8 > RingFrameBudget(kIndexRingBytes, kIndexReserved) ||
        g.frame_storage_bytes + storage_bytes > RingFrameBudget(kStorageRingBytes, kZeroBytes)) {
        ++g.ring_rejected; // nao cabe no que resta dos aneis para este frame
        return false;
    }
    g.frame_vertex_bytes += vertex_bytes;
    g.frame_index_bytes += index_bytes + 8;
    g.frame_storage_bytes += storage_bytes;
    for (u32 i = 0; i < draw.binding_count; ++i) {
        queued.vertex_static[i] = draw.bindings[i].static_offset != ~0ull;
        if (queued.vertex_static[i]) {
            // o vertice base do draw desconta first_vertex (por causa dos buffers do anel); os
            // buffers estaticos, que estao inteiros, compensam avancando o inicio
            queued.vertex_offsets[i] = draw.bindings[i].static_offset +
                                       (draw.bindings[i].per_instance ? 0ull : static_cast<u64>(draw.first_vertex) * draw.bindings[i].stride);
            continue;
        }
        queued.vertex_offsets[i] = RingAllocate(g.vertices, draw.bindings[i].bytes, 4, kWhiteBytes);
        std::memcpy(g.vertices.mapped + queued.vertex_offsets[i], draw.bindings[i].data, draw.bindings[i].bytes);
    }
    queued.binding_count = draw.binding_count;
    queued.indexed = indexed;
    queued.count = out_count;
    queued.instance_count = std::max(1u, draw.instance_count);
    queued.base_vertex = draw.base_vertex - static_cast<s32>(draw.first_vertex);
    queued.index_static = static_indices;
    if (static_indices) {
        queued.index_offset = draw.index_static_offset;
        queued.index_type = index_size == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    } else if (indexed) {
        queued.index_offset = RingAllocate(g.indices, index_bytes, 4, kIndexReserved);
        queued.index_type = index_size == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
        u8* out = g.indices.mapped + queued.index_offset;
        if (!quads) {
            std::memcpy(out, draw.index_data, index_bytes);
        } else {
            u32* out32 = reinterpret_cast<u32*>(out);
            for (u32 q = 0; q < source_count / 4; ++q) {
                static const u32 kCorner[6] = {0, 1, 2, 0, 2, 3};
                for (u32 k = 0; k < 6; ++k) {
                    const u32 i = q * 4 + kCorner[k];
                    out32[q * 6 + k] = !draw.index_data          ? i
                                       : draw.index_size == 2 ? static_cast<const u16*>(draw.index_data)[i]
                                                              : static_cast<const u32*>(draw.index_data)[i];
                }
            }
        }
    }
    g.bytes_uploaded += vertex_bytes + index_bytes;
    // ---- constantes ----
    const u64 alignment = std::max<u64>(16, g.properties.limits.minStorageBufferOffsetAlignment);
    for (u32 i = 0; i < draw.buffer_count; ++i) {
        const GameDraw::Buffer& buffer = draw.buffers[i];
        auto& out = queued.buffers[queued.buffer_count++];
        out.binding = buffer.binding;
        if (!buffer.data || !buffer.bytes || buffer.bytes > kStorageRingBytes / 16) {
            out.offset = 0; // zeros
            out.bytes = kZeroBytes;
            continue;
        }
        out.bytes = (buffer.bytes + 3ull) & ~3ull;
        out.offset = RingAllocate(g.storage, out.bytes, alignment, kZeroBytes);
        std::memcpy(g.storage.mapped + out.offset, buffer.data, buffer.bytes);
        g.bytes_uploaded += buffer.bytes;
    }
    // ---- texturas: alvo de render do jogo, textura enviada, ou branco do tipo que o shader declara ----
    bool textured = false;
    queued.pending_images = 0;
    for (u32 i = 0; i < draw.image_count; ++i) {
        const GameDraw::Image& image = draw.images[i];
        auto& out = queued.images[queued.image_count++];
        out.binding = image.binding;
        out.target = nullptr;
        out.array = false;
        out.texture_key = 0;
        out.source_key = image.texture_key;
        out.view_type = image.view_type;
        out.view = image.view_type >= 1 && image.view_type <= 3 ? g.fallback_views[image.view_type] : g.textures[0].view;
        if (image.target_address) {
            if (const auto target = g.target_by_address.find(image.target_address); target != g.target_by_address.end()) {
                if (image.view_type == 0) {
                    out.target = target->second;
                    out.view = target->second->sample_view ? target->second->sample_view : target->second->view;
                    if (image.opaque_screen_snapshot && !out.target->depth && draw.color_count == 1 &&
                        out.target->game_width == draw.colors[0].width && out.target->game_height == draw.colors[0].height) {
                        if (!out.target->opaque_sample_view) {
                            VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                            view.image = out.target->image;
                            view.viewType = VK_IMAGE_VIEW_TYPE_2D;
                            view.format = out.target->format;
                            view.components.a = VK_COMPONENT_SWIZZLE_ONE;
                            view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                            vk.vkCreateImageView(g.device, &view, nullptr, &out.target->opaque_sample_view);
                        }
                        if (out.target->opaque_sample_view) out.view = out.target->opaque_sample_view;
                    }
                    textured = true;
                } else if (image.view_type == 2 && TargetArrayView(target->second)) {
                    out.target = target->second;
                    out.view = target->second->array_view;
                    out.array = true;
                    textured = true;
                }
            }
        } else if (ResolveTextureView(image.texture_key, image.view_type, &out.view)) {
            textured = true;
        } else if (image.pending && image.texture_key) {
            out.texture_key = image.texture_key; // Fase 45: chega ate o DrawFrame (ou o draw fica de fora)
            ++queued.pending_images;
            textured = true;
        }
    }
    for (u32 i = 0; i < draw.sampler_count; ++i) {
        const GameDraw::Sampler& sm = draw.samplers[i];
        queued.samplers[queued.sampler_count++] = {sm.binding, GetGameSampler(sm.wrap_u, sm.wrap_v, sm.point, sm.compare, sm.border, sm.lod, sm.filter, sm.word0),
                                                   {sm.wrap_u, sm.wrap_v, sm.point ? 1u : 0u, sm.compare, sm.border, sm.lod, sm.filter}};
    }
    std::memcpy(queued.push, draw.push, sizeof(queued.push));
    g.textured_draws += textured;
    queued.viewport = {draw.viewport[0], draw.viewport[1], draw.viewport[2], draw.viewport[3], draw.viewport[4], draw.viewport[5]};
    queued.scissor = {{std::max(0, draw.scissor[0]), std::max(0, draw.scissor[1])},
                      {static_cast<u32>(std::max(0, draw.scissor[2] - std::max(0, draw.scissor[0]))),
                       static_cast<u32>(std::max(0, draw.scissor[3] - std::max(0, draw.scissor[1])))}};
    std::memcpy(queued.blend_constants, draw.blend_constants, sizeof(queued.blend_constants));
    rollback.keep = true;
    ++g.draws_queued;
    ++g.game_draws;
    return true;
}

u64 VulkanRenderer::StaticUpload(const void* data, u64 bytes) {
    const TimedLock lock(g.mutex);
    if (!g.active || !data || !bytes || g.static_reset) {
        return ~0ull;
    }
    const u64 offset = (g.statics.head + 15) & ~15ull;
    if (offset + bytes > g.statics.size) {
        g.static_reset = true; // esvaziado no fim do proximo frame; ate la, tudo vai pelo anel
        return ~0ull;
    }
    std::memcpy(g.statics.mapped + offset, data, bytes);
    g.statics.head = offset + bytes;
    return offset;
}

u32 VulkanRenderer::StaticGeneration() const {
    return g.static_generation.load();
}

u64 VulkanRenderer::StaticBytes() const {
    const TimedLock lock(g.mutex);
    return g.statics.head;
}

u32 VulkanRenderer::RenderTargets() const {
    const TimedLock lock(g.mutex);
    return static_cast<u32>(g.targets.size());
}

void VulkanRenderer::RequestReadback(u64 address, u32 width, u32 height) {
    const TimedLock lock(g.mutex);
    for (u32 i = 0; i < g.readback_count; ++i) {
        if (g.readbacks[i].address == address) {
            if (!g.readbacks[i].pending) {
                g.readbacks[i].width = width;
                g.readbacks[i].height = height;
            }
            return;
        }
    }
    if (g.readback_count < 8) {
        g.readbacks[g.readback_count++] = {address, width, height, 0, false};
    }
}

u32 VulkanRenderer::CollectReadbacks(ReadbackSink sink) {
    const TimedLock lock(g.mutex);
    if (!g.active || !g.readback.mapped) {
        return 0;
    }
    bool any = false;
    for (u32 i = 0; i < g.readback_count; ++i) {
        any |= g.readbacks[i].pending;
    }
    // os bytes so valem depois de o frame que os copiou terminar na GPU
    if (!any || vk.vkWaitForFences(g.device, 1, &g.in_flight, VK_TRUE, 250'000'000ull) != VK_SUCCESS) {
        return 0;
    }
    u32 delivered = 0;
    for (u32 i = 0; i < g.readback_count; ++i) {
        State::Readback& readback = g.readbacks[i];
        if (readback.pending) {
            readback.pending = false;
            sink(readback.address, static_cast<const unsigned char*>(g.readback.mapped) + i * 256ull, readback.width, readback.height,
                 readback.bytes_per_pixel);
            ++delivered;
        }
    }
    return delivered;
}

bool VulkanRenderer::HasRenderTarget(u64 address) const {
    const TimedLock lock(g.mutex);
    return g.target_by_address.count(address) != 0;
}

u32 VulkanRenderer::LastFramePasses() const {
    return g.last_frame_passes.load();
}

u64 VulkanRenderer::FeedbackCopies() const {
    return g.feedback_copies.load();
}

u64 VulkanRenderer::FeedbackDraws() const {
    return g.feedback_draws.load();
}

u64 VulkanRenderer::FeedbackSkipped() const {
    return g.feedback_skipped.load();
}

void VulkanRenderer::PipelineFailures(u64* failures, u64* retries) const {
    const TimedLock lock(g.mutex);
    *failures = g_pipeline_failures;
    *retries = g_pipeline_retries;
}

void VulkanRenderer::RingPeaks(u64* vertex, u64* index, u64* storage) const {
    *vertex = g.peak_vertex_bytes;
    *index = g.peak_index_bytes;
    *storage = g.peak_storage_bytes;
}

u64 VulkanRenderer::RingRejected() const {
    return g.ring_rejected.load();
}

bool VulkanRenderer::LastFrameShowedTarget() const {
    return g.last_frame_showed_target.load();
}

u64 VulkanRenderer::GameDraws() const {
    return g.game_draws.load();
}

u32 VulkanRenderer::GamePairs() const {
    const TimedLock lock(g.mutex);
    return static_cast<u32>(g.game_pairs.size());
}

u32 VulkanRenderer::GamePipelines() const {
    const TimedLock lock(g.mutex);
    return static_cast<u32>(g.game_pipelines.size());
}

bool VulkanRenderer::ValidationActive() const {
    return g.validation;
}

u64 VulkanRenderer::ValidationErrors() const {
    return g_validation_errors.load();
}

u64 VulkanRenderer::ValidationWarnings() const {
    return g_validation_warnings.load();
}

bool VulkanRenderer::QueueDraw(const DrawCall& draw) {
    const TimedLock lock(g.mutex);
    if (!g.active || g.views.empty() || g.queue_draws.size() >= kMaxDrawsPerFrame || !draw.vertex_data || !draw.vertex_count ||
        !draw.stride || draw.primitive > DrawCall::kQuadList) {
        return false;
    }
    const VkPipeline pipeline = GetPipeline(draw);
    if (!pipeline) {
        return false;
    }
    State::Queued queued{};
    queued.pipeline = pipeline;
    queued.has_color = draw.has_color;
    queued.extra_binding = !draw.has_color || draw.uv_format == DrawCall::kUvNone;
    const auto texture = g.textures.find(draw.uv_format == DrawCall::kUvNone ? 0 : draw.texture_key);
    queued.texture = (texture != g.textures.end() ? texture->second : g.textures[0]).set;
    g.textured_draws += texture != g.textures.end() && texture->first != 0;
    if (!UploadGeometry(queued, draw.vertex_data, draw.vertex_count, draw.stride, draw.index_data, draw.index_count, draw.index_size,
                        draw.primitive)) {
        return false;
    }
    // v_clip = v * mvp (vetor-linha, 16 floats em ordem de linha). Lidos como mat4 por coluna no
    // shader, "mvp * v" da exatamente isso. Dois ajustes para o Vulkan: Y do clip cresce para
    // baixo (inverte), e Z vai para 0 (nao ha buffer de profundidade nesta etapa).
    std::memcpy(queued.mvp, draw.mvp, sizeof(queued.mvp));
    for (int row = 0; row < 4; ++row) {
        queued.mvp[row * 4 + 1] = -queued.mvp[row * 4 + 1];
        queued.mvp[row * 4 + 2] = 0.0f;
    }
    const float sx = g.extent.width / std::max(1.0f, draw.target_size[0]);
    const float sy = g.extent.height / std::max(1.0f, draw.target_size[1]);
    queued.viewport = {draw.viewport[0] * sx, draw.viewport[1] * sy, std::max(1.0f, draw.viewport[2] * sx),
                       std::max(1.0f, draw.viewport[3] * sy), 0.0f, 1.0f};
    g.queue_draws.push_back(queued);
    ++g.draws_queued;
    return true;
}

bool VulkanRenderer::HasTexture(u64 key) const {
    const TimedLock lock(g.mutex);
    return g.textures.count(key) != 0;
}

bool VulkanRenderer::UpdateTexture(u64 key, const TextureData& data) {
    const TimedLock lock(g.mutex);
    const auto found = g.textures.find(key);
    if (!g.active || !key || found == g.textures.end() || !data.data) {
        return false;
    }
    State::Texture& texture = found->second;
    if (data.width != texture.width || data.height != texture.height || std::max(1u, data.depth) != texture.depth ||
        data.bytes != texture.bytes || data.bytes > kStagingBytes || std::clamp(data.levels, 1u, 16u) < texture.levels) {
        return false;
    }
    {
        // Fase 39: reescrita no comeco do proximo frame (a barreira espera o frame anterior parar de amostrar)
        VkBufferImageCopy regions[16]{};
        for (u32 level = 0; level < texture.levels; ++level) {
            regions[level].bufferOffset = level == 0 ? 0 : data.level_offsets[level];
            regions[level].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, texture.layers};
            regions[level].imageExtent = {std::max(1u, texture.width >> level), std::max(1u, texture.height >> level),
                                          level == 0 ? texture.depth : 1u};
        }
        if (StageFrameUpload(texture.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, data, texture.levels, texture.layers, regions)) {
            return true;
        }
    }
    ++g_upload_stats.immediate;
    const VkResult before = QueueWaitIdle(); // o frame anterior ainda pode estar amostrando a imagem
    if (before != VK_SUCCESS) {
        std::printf("[GPU HANG] queue already returned %s BEFORE immediate texture reupload 0x%llx%s", ResultName(before),
                    static_cast<unsigned long long>(key), "\n");
    }
    std::memcpy(g.staging.mapped, data.data, data.bytes);
    vk.vkResetCommandBuffer(g.upload_command, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk.vkBeginCommandBuffer(g.upload_command, &begin);
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = texture.image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, texture.levels, 0, texture.layers};
    barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vk.vkCmdPipelineBarrier(g.upload_command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                            &barrier);
    VkBufferImageCopy regions[16]{};
    for (u32 level = 0; level < texture.levels; ++level) {
        regions[level].bufferOffset = level == 0 ? 0 : data.level_offsets[level];
        regions[level].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, texture.layers};
        regions[level].imageExtent = {std::max(1u, texture.width >> level), std::max(1u, texture.height >> level),
                                      level == 0 ? texture.depth : 1u};
    }
    vk.vkCmdCopyBufferToImage(g.upload_command, g.staging.buffer, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, texture.levels, regions);
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vk.vkCmdPipelineBarrier(g.upload_command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
                            &barrier);
    vk.vkEndCommandBuffer(g.upload_command);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &g.upload_command;
    QueueSubmit(1, &submit, VK_NULL_HANDLE);
    CheckImmediateUpload(before == VK_SUCCESS ? QueueWaitIdle() : VK_SUCCESS, "reescrita", key, texture.width, texture.height,
                         texture.depth, texture.layers, texture.levels, static_cast<u32>(data.format), data.bytes, regions);
    return true;
}

bool VulkanRenderer::UploadTexture(u64 key, const TextureData& texture, u64 prepared) {
    std::unique_ptr<State::Texture> objects(reinterpret_cast<State::Texture*>(prepared));
    const TimedLock lock(g.mutex);
    if (!g.active || !key) {
        if (objects) {
            DestroyTextureObjects(*objects);
        }
        return false;
    }
    if (g.textures.count(key)) {
        if (objects) {
            DestroyTextureObjects(*objects);
        }
        return true;
    }
    if (objects) { // Fase 45: imagem e memoria ja criadas na thread que leu a textura
        const HitchClock hitch(HitchClock::kTexture);
        return FinishTexture(key, texture, *objects);
    }
    return CreateTexture(key, texture);
}


// Fase 59: textura de uma rajada que nao coube no staging do frame (128 MiB por frame). Antes ela ia
// pelo envio imediato (copia propria + vkQueueWaitIdle COM o g.mutex): a thread de render parava 20-40 ms
// na entrada de area. Agora ganha um buffer so dela, gravado no frame e destruido depois da fence.
bool UploadThroughTempStaging(u64 key, const TextureData& data, std::unique_ptr<State::Texture> objects) {
    State::TempStaging temp;
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = data.bytes;
    info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    void* mapped = nullptr;
    bool ok = vk.vkCreateBuffer(g.device, &info, nullptr, &temp.buffer) == VK_SUCCESS;
    if (ok) {
        VkMemoryRequirements requirements;
        vk.vkGetBufferMemoryRequirements(g.device, temp.buffer, &requirements);
        VkPhysicalDeviceMemoryProperties memory;
        vk.vkGetPhysicalDeviceMemoryProperties(g.physical, &memory);
        const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        u32 type = ~0u;
        for (u32 i = 0; i < memory.memoryTypeCount && type == ~0u; ++i) {
            if ((requirements.memoryTypeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & wanted) == wanted) {
                type = i;
            }
        }
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = type;
        ok = type != ~0u && vk.vkAllocateMemory(g.device, &allocate, nullptr, &temp.memory) == VK_SUCCESS &&
             vk.vkBindBufferMemory(g.device, temp.buffer, temp.memory, 0) == VK_SUCCESS &&
             vk.vkMapMemory(g.device, temp.memory, 0, data.bytes, 0, &mapped) == VK_SUCCESS;
    }
    if (ok) {
        std::memcpy(mapped, data.data, data.bytes);
    }
    const TimedLock lock(g.mutex);
    auto drop_temp = [&] {
        if (temp.buffer) vk.vkDestroyBuffer(g.device, temp.buffer, nullptr);
        if (temp.memory) vk.vkFreeMemory(g.device, temp.memory, nullptr);
    };
    if (!g.active) {
        drop_temp();
        DestroyTextureObjects(*objects);
        return false;
    }
    if (!ok) {
        drop_temp();
        return FinishTexture(key, data, *objects); // sem memoria para o temporario: o caminho antigo
    }
    if (g.textures.count(key)) {
        drop_temp();
        DestroyTextureObjects(*objects);
        return true;
    }
    VkBufferImageCopy regions[16]{};
    TextureRegions(data, *objects, regions);
    State::PendingUpload pending;
    pending.source = temp.buffer;
    pending.image = objects->image;
    pending.old_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    pending.levels = objects->levels;
    pending.layers = objects->layers;
    pending.region_count = objects->levels;
    for (u32 i = 0; i < objects->levels; ++i) {
        pending.regions[i] = regions[i];
    }
    g.pending_uploads.push_back(pending);
    g.temp_staging.push_back(temp);
    ++g_upload_stats.deferred;
    g_upload_stats.deferred_bytes += data.bytes;
    ++g_temp_staging_count;
    return RegisterTexture(key, data, *objects);
}

// Fase 59: envio feito pela thread que destilou a textura. A vaga no staging do frame e reservada com
// o g.mutex, a copia dos pixels (o que mais custava na thread de render: ~1 ms por textura grande) e
// feita sem ele, e o registro volta a pegar o lock. Os objetos de `prepared` sao consumidos sempre.
bool VulkanRenderer::UploadTextureFromWorker(u64 key, const TextureData& data, u64 prepared) {
    std::unique_ptr<State::Texture> objects(reinterpret_cast<State::Texture*>(prepared));
    u64 base = 0;
    u32 half = 0;
    bool use_temp = false;
    {
        const TimedLock lock(g.mutex);
        if (!g.active || !key || !objects || g.textures.size() >= kMaxTextures) {
            if (objects) {
                DestroyTextureObjects(*objects);
            }
            return false;
        }
        if (g.textures.count(key)) {
            DestroyTextureObjects(*objects);
            return true;
        }
        const HitchClock hitch(HitchClock::kTexture);
        const u64 offset = (g.frame_head + 15) & ~15ull;
        if (!g.frame_staging.mapped) {
            return FinishTexture(key, data, *objects);
        }
        if (offset + data.bytes > kFrameStagingHalf) {
            use_temp = true; // Fase 59: nao coube no staging do frame -> buffer temporario (abaixo, fora do lock)
        }
    }
    if (use_temp) {
        return UploadThroughTempStaging(key, data, std::move(objects));
    }
    {
        const TimedLock lock(g.mutex);
        if (!g.active) {
            DestroyTextureObjects(*objects);
            return false;
        }
        if (g.textures.count(key)) {
            DestroyTextureObjects(*objects);
            return true;
        }
        const u64 offset = (g.frame_head + 15) & ~15ull;
        if (offset + data.bytes > kFrameStagingHalf) { // encheu enquanto o lock estava solto
            return FinishTexture(key, data, *objects);
        }
        half = g.frame_half;
        base = half * kFrameStagingHalf + offset;
        g.frame_head = offset + data.bytes;
        VkBufferImageCopy regions[16]{};
        TextureRegions(data, *objects, regions);
        State::PendingUpload pending;
        pending.image = objects->image;
        pending.old_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        pending.levels = objects->levels;
        pending.layers = objects->layers;
        pending.region_count = objects->levels;
        for (u32 i = 0; i < objects->levels; ++i) {
            pending.regions[i] = regions[i];
            pending.regions[i].bufferOffset += base;
        }
        g.pending_uploads.push_back(pending);
        ++g_upload_stats.deferred;
        g_upload_stats.deferred_bytes += data.bytes;
        g.staging_inflight[half].fetch_add(1, std::memory_order_relaxed);
    }
    std::memcpy(g.frame_staging.mapped + base, data.data, data.bytes);
    g.staging_inflight[half].fetch_sub(1, std::memory_order_release);
    const TimedLock lock(g.mutex);
    if (!g.active) {
        return false;
    }
    if (g.textures.count(key)) {
        return true; // (outra copia da mesma textura chegou antes; esta imagem fica orfa, rarissimo)
    }
    return RegisterTexture(key, data, *objects); // a copia ja esta na fila do frame: em falha a imagem fica orfa
}

u64 VulkanRenderer::PrepareTexture(const TextureData& texture) {
    ++g_prepare_inflight;
    u64 result = 0;
    if (g_prepare_open.load()) {
        auto objects = std::make_unique<State::Texture>();
        if (CreateTextureObjects(texture, *objects)) {
            result = reinterpret_cast<u64>(objects.release());
        }
    }
    --g_prepare_inflight;
    return result;
}

void VulkanRenderer::DiscardPreparedTexture(u64 prepared) {
    if (std::unique_ptr<State::Texture> objects{reinterpret_cast<State::Texture*>(prepared)}; objects && g.device) {
        DestroyTextureObjects(*objects);
    }
}

u32 VulkanRenderer::TexturesCreated() const {
    const TimedLock lock(g.mutex);
    return g.textures.empty() ? 0 : static_cast<u32>(g.textures.size() - 1); // sem contar o branco
}

double VulkanRenderer::LastGpuFrameMs() const {
    return g.last_gpu_ms.load(); // Fase 75: GPU do ultimo quadro terminado (0 = sem timestamps)
}

void VulkanRenderer::LastDrawFrameTimes(double out[7]) const {
    for (int i = 0; i < 7; ++i) {
        out[i] = g.draw_frame_ms[i];
    }
}

// Fase 59: memoria de video do dispositivo (heaps DEVICE_LOCAL) usada por este processo e o
// orcamento que o Windows da a ele. Uso acima do orcamento = o sistema passa a mover alocacoes entre
// a placa e a RAM (paginacao de video), com travadas longas.
bool VulkanRenderer::VideoMemory(u64* used, u64* budget) const {
    *used = *budget = 0;
    if (!g.active || !g.memory_budget) {
        return false;
    }
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget_props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &budget_props};
    vk.vkGetPhysicalDeviceMemoryProperties2(g.physical, &props);
    for (u32 i = 0; i < props.memoryProperties.memoryHeapCount; ++i) {
        if (props.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
            *used += budget_props.heapUsage[i];
            *budget += budget_props.heapBudget[i];
        }
    }
    return true;
}

u64 VulkanRenderer::TexturesEvicted() const {
    return g_textures_evicted;
}

u64 VulkanRenderer::TextureBytes() const {
    return g.texture_bytes;
}

u64 VulkanRenderer::TexturedDraws() const {
    return g.textured_draws.load();
}

u64 VulkanRenderer::DrawsQueued() const {
    return g.draws_queued.load();
}

u64 VulkanRenderer::DrawsRendered() const {
    return g.draws_rendered.load();
}

u32 VulkanRenderer::LastFrameDraws() const {
    return g.last_frame_draws.load();
}

u64 VulkanRenderer::BytesUploaded() const {
    return g.bytes_uploaded.load();
}

u32 VulkanRenderer::PipelinesCreated() const {
    return g.pipelines_created;
}

u32 VulkanRenderer::CheckGameShaderModules(const std::string& directory, u32* total) {
    const TimedLock lock(g.mutex);
    u32 accepted = 0, files = 0;
    std::error_code ec;
    if (g.active) {
        for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
            if (entry.path().extension() != ".spv") {
                continue;
            }
            ++files;
            std::ifstream in(entry.path(), std::ios::binary);
            std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (bytes.size() < 20 || bytes.size() % 4) {
                continue;
            }
            std::vector<u32> words(bytes.size() / 4);
            std::memcpy(words.data(), bytes.data(), bytes.size());
            VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            info.codeSize = bytes.size();
            info.pCode = words.data();
            VkShaderModule module = VK_NULL_HANDLE;
            if (vk.vkCreateShaderModule(g.device, &info, nullptr, &module) == VK_SUCCESS) {
                ++accepted;
                vk.vkDestroyShaderModule(g.device, module, nullptr);
            }
        }
    }
    if (total) {
        *total = files;
    }
    return accepted;
}

void VulkanRenderer::Shutdown() {
    StopPipelineWorker(); // antes do lock: a thread de pipelines pega o g.mutex para entregar o resultado
    SavePipelineCacheFile("saida"); // Fase 70
    g_prepare_open = false; // Fase 45: nenhuma textura nova criada fora do lock depois daqui
    while (g_prepare_inflight.load()) {
        std::this_thread::yield();
    }
    const TimedLock lock(g.mutex);
    DestroyAll();
}

bool VulkanRenderer::Active() const {
    return g.active;
}

const std::string& VulkanRenderer::LastError() const {
    return g.error;
}

void VulkanRenderer::RequestSwapchainRebuild() {
    g.swapchain_dirty.store(true, std::memory_order_relaxed);
}

// Chamado ao fechar a janela (1.8.3): o mesmo salvamento com espera limitada da Fase 70.
void VulkanRenderer::SavePipelineCache() {
    SavePipelineCache("window closed");
}

std::string VulkanRenderer::Describe() const {
    const TimedLock lock(g.mutex);
    if (!g.active) {
        return "Vulkan inactive: " + (g.error.empty() ? std::string("not initialized") : g.error);
    }
    static const char* const kTypes[] = {"outro", "integrada", "discreta", "virtual", "CPU"};
    char text[384];
    std::snprintf(text, sizeof(text),
                  "GPU \"%s\" (%s), Vulkan %u.%u.%u, queue %u; swapchain %ux%u %s, %zu images, mode %s; clear (%.1f, %.1f, %.1f, %.1f)",
                  g.properties.deviceName, g.properties.deviceType <= 4 ? kTypes[g.properties.deviceType] : "?",
                  VK_API_VERSION_MAJOR(g.properties.apiVersion), VK_API_VERSION_MINOR(g.properties.apiVersion),
                  VK_API_VERSION_PATCH(g.properties.apiVersion), g.queue_family, g.extent.width, g.extent.height,
                  g.format.format == VK_FORMAT_B8G8R8A8_UNORM ? "B8G8R8A8_UNORM" : g.format.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT ? "HDR10 (PQ)"
                  : g.format.colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT ? "scRGB (FP16)" : "other format", g.images.size(),
                  g.present_mode == VK_PRESENT_MODE_FIFO_KHR ? "FIFO (VSync)" : g.present_mode == VK_PRESENT_MODE_MAILBOX_KHR ? "MAILBOX (no VSync cap)" : g.present_mode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "IMMEDIATE (no VSync)" : "?", g.clear.float32[0], g.clear.float32[1],
                  g.clear.float32[2], g.clear.float32[3]);
    return text;
}

u64 VulkanRenderer::FramesPresented() const {
    return g.presented.load();
}

void VulkanRenderer::SetPipelineStateFile(const std::string& path) {
    g_pipeline_state_path = path;
}

void VulkanRenderer::SetPipelineCacheFile(const std::string& path) {
    g_vk_cache_path = path; // Fase 70: o arquivo do cache (antes de Initialize)
}

// --prewarm-only (Preparar): grava o cache depois do aquecimento. Com o cache desligado (padrao na AMD) o aquecimento
// ainda vale: o driver guarda os pipelines no cache dele.
void VulkanRenderer::SaveDiskPipelineCache() {
    if (g_vk_cache) {
        SavePipelineCacheFile("prewarm-only");
    }
}

void VulkanRenderer::LoadDiskPipelineCache() {
    if (!g_vk_cache && g.device) {
        CreatePipelineCache();
    }
}


// Fase 70: salva o cache de pipelines agora (saida do jogo pela janela, que nao passa pelo Shutdown).
// Roda numa thread propria com espera de ate 5 s: chamada pela thread da janela, o driver pode estar preso
// num present que depende dessa mesma janela (o fechamento travava). Se nao der tempo, fica o ultimo
// salvamento periodico; o arquivo antigo so e trocado por um novo inteiro.
void VulkanRenderer::SavePipelineCache(const char* reason) {
    if (!g_vk_cache) {
        return;
    }
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread([reason, done] {
        SavePipelineCacheFile(reason);
        *done = true;
    }).detach();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!*done && std::chrono::steady_clock::now() < deadline) {
        Sleep(10);
    }
    if (!*done) {
        std::printf("[PIPELINE-CACHE] exit save did not finish in 5 s: keeping the last saved file\n");
    }
}

void VulkanRenderer::PrewarmProgress(u32* done, u32* total) const {
    *done = g_prewarm_done.load();
    *total = g_prewarm_total.load();
}

// Le o arquivo de estados e manda criar os pipelines dos pares ja registrados. A linha e o vetor da
// chave de GetGamePipeline: par (2), primitiva, mascara de cor, estado de profundidade, cull, clamp,
// tem profundidade, numero de alvos / buffers / atributos, bits de estencil, controle de estencil,
// (formato, blend) por alvo, (stride | por instancia) por buffer, (location, formato, offset, buffer)
// por atributo.
// Fase 48: linhas do arquivo cujo par ainda nao estava registrado na chamada anterior. Os pares do
// pacote AOT so ficam registrados quando a carga completa termina (depois do aquecimento): sem isto
// os pipelines deles (quase todos os das DLCs) nunca eram criados antes do uso, nem na 2a visita.
std::vector<std::vector<u32>> g_prewarm_waiting;
std::mutex g_prewarm_waiting_mutex;
bool JobFromKey(const std::vector<u32>& key, PipelineJob& job);

u32 VulkanRenderer::PrewarmPipelines() {
    if (g_pipeline_state_path.empty()) {
        const std::string dir = render::GameSpirvDirectory().empty() ? "assets/shaders_spv" : render::GameSpirvDirectory();
        g_pipeline_state_path = dir + "/pipeline_states.txt";
    }
    if (!g.active || !g_async_pipelines.load()) {
        return 0;
    }
    LoadPipelineLevels(); // Fase 72
    std::lock_guard waiting_lock(g_prewarm_waiting_mutex);
    std::vector<std::vector<u32>> records;
    records.swap(g_prewarm_waiting);
    static std::unordered_set<u64> predicted_hashes; // Fase 77 (com g_prewarm_waiting_mutex)
    {
        std::lock_guard file_lock(g_pipeline_file_mutex);
        // Fase 71: a base distribuida com o port (refeita a cada versao por tools/pipeline_states.py) e depois o
        // arquivo do jogador. O hash da chave tira os repetidos; o que ja esta na base nao e gravado de novo no do
        // jogador. Linhas # sao comentarios; "# ld-pipeline-states N" com N diferente de 2 = formato de outra
        // versao, arquivo ignorado. LD_PIPE_BASE=0 ignora a base.
        static const bool use_base = [] {
            const char* env = std::getenv("LD_PIPE_BASE");
            return !(env && env[0] == '0');
        }();
        std::vector<std::string> paths;
        if (use_base) {
            paths.push_back((std::filesystem::path(g_pipeline_state_path).parent_path() / "pipeline_states_base.txt").string());
        }
        paths.push_back(g_pipeline_state_path);
        // Fase 77: receitas previstas para pares que ninguem jogou (tools/setup/prever_pipelines.py), so no Preparar
        const std::string predicted_path = (std::filesystem::path(g_pipeline_state_path).parent_path() / "pipeline_states_previstas.txt").string();
        if (g_prewarm_predicted.load()) {
            paths.push_back(predicted_path);
        }
        for (const std::string& path : paths) {
            const bool from_predicted = path == predicted_path;
            std::ifstream in(path);
            std::string line;
            u32 read = 0, added = 0;
            bool first = true;
            while (std::getline(in, line)) {
                if (first && line.rfind("# ld-pipeline-states", 0) == 0) {
                    first = false;
                    if (std::atoi(line.c_str() + 20) != 2) {
                        std::printf("[PIPELINES] %s: unknown state file format (%s), skipped\n", path.c_str(), line.c_str());
                        break;
                    }
                    continue;
                }
                first = false;
                if (line.empty() || line[0] == '#') {
                    continue;
                }
                std::vector<u32> key;
                const char* p = line.c_str();
                char* end = nullptr;
                for (;;) {
                    const unsigned long value = std::strtoul(p, &end, 16);
                    if (end == p) {
                        break;
                    }
                    key.push_back(static_cast<u32>(value));
                    p = end;
                }
                ++read;
                if (key.size() >= 13 && g_pipeline_saved.insert(HashPipelineKey(key)).second) {
                    if (from_predicted) {
                        predicted_hashes.insert(HashPipelineKey(key));
                    }
                    records.push_back(std::move(key));
                    ++added;
                }
            }
            static std::unordered_set<std::string> logged;
            if (read && logged.insert(path).second) {
                std::printf("[PIPELINES] states from %s: %u lines, %u new\n", std::filesystem::path(path).filename().string().c_str(), read, added);
            }
        }
    }
    u32 queued = 0;
    std::vector<PipelineJob> first, rest; // Fase 72: area prioritaria na frente da fila
    std::vector<std::vector<u32>> predicted_keys; // Fase 77: entram na fila aos poucos (RefillPredicted)
    for (const std::vector<u32>& key : records) {
        PipelineJob job;
        if (!JobFromKey(key, job)) {
            continue; // linha de outra versao do formato
        }
        job.prewarm = true;
        job.predicted = predicted_hashes.count(job.hash) != 0;
        {
            std::lock_guard level_lock(g_level_mutex);
            const auto level = g_pipeline_level.find(job.hash);
            job.level = level == g_pipeline_level.end() ? 0 : level->second;
            job.priority = job.level && g_priority_levels.count(job.level);
        }
        {
            const TimedLock lock(g.mutex);
            const auto pair = g.game_pairs.find(job.draw.pair);
            if (pair == g.game_pairs.end()) {
                g_prewarm_waiting.push_back(key); // o par pode chegar depois (pacote AOT)
                continue;
            }
            if (g.game_pipelines.count(job.hash) || !g_pipelines_pending.insert(job.hash).second) {
                continue;
            }
            job.vs = pair->second.vs;
            job.ps = pair->second.ps;
            job.vs_lib = pair->second.vs_lib;
            job.fs_lib = pair->second.fs_lib;
            job.layout = pair->second.layout;
        }
        if (job.predicted) {
            predicted_keys.push_back(key);
            ++g_prewarm_total;
            ++queued;
            continue;
        }
        g_prewarm_priority_total += job.priority;
        (job.priority ? first : rest).push_back(std::move(job));
        ++g_prewarm_total;
        ++queued;
    }
    if (queued) {
        std::lock_guard lock(g_pipeline_mutex);
        EnsurePipelineWorkers();
        for (PipelineJob& job : first) {
            g_pipeline_jobs.push_back(std::move(job));
        }
        for (PipelineJob& job : rest) {
            g_pipeline_jobs.push_back(std::move(job));
        }
    }
    if (!predicted_keys.empty()) {
        {
            std::lock_guard lock(g_predicted_mutex);
            for (std::vector<u32>& key : predicted_keys) {
                g_predicted_backlog.push_back(std::move(key));
            }
        }
        RefillPredicted();
    }
    g_pipeline_cv.notify_all();
    return queued;
}

namespace {
// Fase 77: poe na fila de pipelines ate 1024 receitas previstas por vez (chamado no aquecimento e a cada uma pronta).
// Ordem dos locks: g_predicted_mutex -> g.mutex -> g_pipeline_mutex.
void RefillPredicted() {
    std::vector<PipelineJob> batch;
    {
        std::lock_guard lock(g_predicted_mutex);
        while (!g_predicted_backlog.empty() && g_predicted_in_queue.load() + batch.size() < 1024) {
            const std::vector<u32> key = std::move(g_predicted_backlog.front());
            g_predicted_backlog.pop_front();
            PipelineJob job;
            bool ok = JobFromKey(key, job);
            {
                const TimedLock glock(g.mutex);
                const auto pair = ok ? g.game_pairs.find(job.draw.pair) : g.game_pairs.end();
                ok = pair != g.game_pairs.end();
                if (ok) {
                    job.vs = pair->second.vs;
                    job.ps = pair->second.ps;
                    job.vs_lib = pair->second.vs_lib;
                    job.fs_lib = pair->second.fs_lib;
                    job.layout = pair->second.layout;
                } else if (job.hash) {
                    g_pipelines_pending.erase(job.hash);
                }
            }
            if (!ok) {
                ++g_prewarm_done; // contado no total: sai como feito
                ++g_predicted_failed;
                continue;
            }
            job.prewarm = job.predicted = true;
            batch.push_back(std::move(job));
        }
        g_predicted_in_queue += static_cast<u32>(batch.size());
    }
    if (!batch.empty()) {
        std::lock_guard lock(g_pipeline_mutex);
        for (PipelineJob& job : batch) {
            g_pipeline_jobs.push_back(std::move(job));
        }
    }
    g_pipeline_cv.notify_all();
}
} // namespace

// Fase 72: o jogo comecou a carregar uma area (radar). Anota o primeiro uso dos pipelines por 2 min e passa para a
// frente da fila, na prioridade normal, o que do aquecimento for desta area e ainda nao foi criado.
void VulkanRenderer::SetCurrentLevel(const std::string& name) {
    u32 level = 0;
    {
        std::lock_guard lock(g_level_mutex);
        level = LevelIdLocked(name);
        if (level == g_current_level.load()) {
            return;
        }
        g_current_level = level;
        static bool session_marked = false;
        if (!session_marked) {
            session_marked = true;
            g_level_pending.emplace_back(1, 0); // linha "sessao": a primeira area depois dela e a de entrada
        }
        g_level_pending.emplace_back(0, level); // linha "ultima <area>"
    }
    g_level_note_until = g.frame_serial + 7200;
    u32 moved = 0;
    {
        std::lock_guard lock(g_pipeline_mutex);
        std::stable_partition(g_pipeline_jobs.begin(), g_pipeline_jobs.end(), [&](PipelineJob& job) {
            if (!job.prewarm) {
                return true; // pedidos de frames continuam na frente
            }
            if (job.level == level) {
                if (!job.priority) {
                    job.priority = true;
                    ++moved;
                }
                return true;
            }
            return false;
        });
    }
    std::printf("[PIPELINES] area %s: %u of its prewarm pipelines moved to the front of the queue\n", name.c_str(), moved);
}

void VulkanRenderer::SetPrewarmPredicted(bool enabled) {
    g_prewarm_predicted = enabled;
}

// 1.9.1: resolucao em que o jogo e desenhado (antes de criar qualquer alvo). Por enquanto em 16:9: numa tela de outra
// proporcao, o maior 16:9 que cabe nela (a imagem do jogo continua 16:9).
u32 g_render_out_w = 1920, g_render_out_h = 1080, g_render_scale_pct = 100;

bool GameMenuPaused() {
    return g_game_menu_paused.load(std::memory_order_relaxed);
}

void SetGameMenuPaused(bool paused) {
    g_game_menu_paused = paused;
}

static void UpdateUpscaleMipBias();

void VulkanRenderer::SetTargetUpscaleResolution(u32 width, u32 height) {
    g_upscale_target = (static_cast<u64>(width) << 32) | height;
    UpdateUpscaleMipBias();
    if (width && height) {
        std::printf("[RENDER] target upscale resolution: %ux%u\n", width, height);
    } else {
        std::printf("[RENDER] target upscale resolution: window\n");
    }
}

void VulkanRenderer::GetTargetUpscaleResolution(u32* width, u32* height) const {
    const u64 target = g_upscale_target.load(std::memory_order_relaxed);
    if (width) *width = static_cast<u32>(target >> 32);
    if (height) *height = static_cast<u32>(target);
}

void VulkanRenderer::GetConfiguredRenderResolution(u32* width, u32* height) const {
    const u64 size = g_configured_render_size.load(std::memory_order_relaxed);
    if (width) *width = static_cast<u32>(size >> 32);
    if (height) *height = static_cast<u32>(size);
}

void VulkanRenderer::GetPresentedRenderResolution(u32* width, u32* height) const {
    const u64 size = g_presented_render_size.load(std::memory_order_relaxed);
    if (!size) {
        GetConfiguredRenderResolution(width, height);
        return;
    }
    if (width) *width = static_cast<u32>(size >> 32);
    if (height) *height = static_cast<u32>(size);
}

int VulkanRenderer::SpatialUpscaler() const {
    return g_upscaler.load(std::memory_order_relaxed);
}

int VulkanRenderer::ActiveUpscaler() const {
    return g_active_upscaler.load(std::memory_order_relaxed);
}

int VulkanRenderer::ActiveAntiAliasing() const {
    return g_active_aa.load(std::memory_order_relaxed);
}

static void UpdateUpscaleMipBias() {
    const u32 pct = g_render_scale_pct;
    float ratio = (pct < 100) ? (100.0f / static_cast<float>(std::max(pct, 25u))) : 1.0f;
    const bool ffx_up = g_ffx_wanted.load(std::memory_order_relaxed) != 0 && !g_ffx_native.load(std::memory_order_relaxed);
    const bool xess_up = g_xess_wanted.load(std::memory_order_relaxed) && !g_xess_native.load(std::memory_order_relaxed);
    const bool dlss_up = g_dlss_wanted.load(std::memory_order_relaxed) && !g_dlss_native.load(std::memory_order_relaxed);
    const bool temporal = ffx_up || xess_up || dlss_up;
    const bool any_up = temporal || g_upscaler.load(std::memory_order_relaxed) != 0;
    const u64 target = g_upscale_target.load(std::memory_order_relaxed);
    const u32 target_w = static_cast<u32>(target >> 32), target_h = static_cast<u32>(target);
    const u64 cfg = g_configured_render_size.load(std::memory_order_relaxed);
    const u32 render_w = static_cast<u32>(cfg >> 32), render_h = static_cast<u32>(cfg);
    if (any_up && target_w && target_h && render_w && render_h) {
        const float target_ratio = std::min(static_cast<float>(target_w) / static_cast<float>(render_w),
                                            static_cast<float>(target_h) / static_cast<float>(render_h));
        if (target_ratio > ratio) {
            ratio = target_ratio;
        }
    }
    float bias = 0.0f;
    if (ratio > 1.01f) {
        // Negative mipLodBias per AMD FidelityFX / Intel XeSS / NVIDIA DLSS SDK guidance to prevent blurry mipmaps when upscaling.
        bias = temporal ? std::clamp(-std::log2(ratio) - 0.5f, -2.5f, 0.0f)
                        : std::clamp(-std::log2(ratio), -2.0f, 0.0f);
    }
    const float prev = g_upscale_mip_bias.exchange(bias, std::memory_order_relaxed);
    if (std::fabs(prev - bias) > 0.02f) {
        std::printf("[RENDER] texture mipLodBias: %.2f (scale %u%%, ratio %.2fx)\n", bias, pct, ratio);
        if (g.active) {
            g.samplers_dirty.store(true, std::memory_order_release);
        }
    }
}

void VulkanRenderer::SetUpscaler(int mode, float sharpness) {
    g_upscaler = mode;
    g_fsr_sharpness = sharpness;
    UpdateUpscaleMipBias();
    std::printf("[RENDER] upscaler: %s (sharpness %.2f)\n", mode == 1 ? "AMD FidelityFX FSR 1" : "bilinear", sharpness);
}

void VulkanRenderer::SetUnlockedPresent(bool enabled) {
    g_unlocked_present = enabled;
}

void VulkanRenderer::SetNoVsync(bool enabled) {
    g_no_vsync = enabled;
}

bool VulkanRenderer::NoVsync() const {
    return g_no_vsync.load(std::memory_order_relaxed);
}

void VulkanRenderer::SetRenderScale(u32 percent) {
    g_render_scale_pct = std::clamp(percent, 25u, 400u);
    SetRenderResolution(g_render_out_w, g_render_out_h);
}

void VulkanRenderer::SetFillScreen(bool enabled) {
    g_fill_screen = enabled;
    SetRenderResolution(g_render_out_w, g_render_out_h);
}

void VulkanRenderer::SetRenderResolution(u32 width, u32 height) {
    if (!width || !height) {
        return;
    }
    g_render_out_w = width;
    g_render_out_h = height;
    // --render-scale: interna = saida x porcentagem (acima de 100 = supersampling; abaixo = para o upscaler)
    u32 w = static_cast<u32>(static_cast<u64>(width) * g_render_scale_pct / 100);
    u32 h = static_cast<u32>(static_cast<u64>(height) * g_render_scale_pct / 100);
    g_camera_scale_x = g_camera_scale_y = 1.0f;
    const u64 wide = static_cast<u64>(w) * 9, tall = static_cast<u64>(h) * 16;
    if (g_fill_screen && wide != tall) {
        // r = proporcao da tela / 16:9. Ultrawide (r > 1): o x do recorte encolhe (Hor+). Mais estreita: o y (Vert-).
        const float r = static_cast<float>(wide) / static_cast<float>(tall);
        if (r > 1.0f) {
            g_camera_scale_x = 1.0f / r;
        } else {
            g_camera_scale_y = r;
        }
    } else if (wide > tall) {
        w = (h * 16 + 4) / 9;
    } else {
        h = (w * 9 + 8) / 16;
    }
    g_target_scale_x = std::clamp(static_cast<float>(w) / 1920.0f, 0.25f, 4.0f);
    g_target_scale_y = std::clamp(static_cast<float>(h) / 1080.0f, 0.25f, 4.0f);
    const u32 render_w = static_cast<u32>(std::lround(1920.0f * g_target_scale_x));
    const u32 render_h = static_cast<u32>(std::lround(1080.0f * g_target_scale_y));
    g_configured_render_size.store((static_cast<u64>(render_w) << 32) | render_h, std::memory_order_relaxed);
    UpdateUpscaleMipBias();
    std::printf("[RENDER] configured %ux%u (scale %.3f x %.3f of 1920x1080, camera x %.3f y %.3f)\n", render_w,
                render_h, g_target_scale_x, g_target_scale_y, g_camera_scale_x, g_camera_scale_y);
}

bool NeedsSceneCamera() {
    return (g.native_boot_raster.load(std::memory_order_relaxed) &&
            (g_target_scale_x != 1.0f || g_target_scale_y != 1.0f)) ||
           g_aa_mode.load(std::memory_order_relaxed) == 1 || g_upscaler.load(std::memory_order_relaxed) != 0 ||
           g_ffx_wanted.load(std::memory_order_relaxed) ||
           g_xess_wanted.load(std::memory_order_relaxed) || g_dlss_wanted.load(std::memory_order_relaxed);
}

void NoteSceneCamera(const float matrix[16], u64 depth_address) {
    std::lock_guard lock(g_scene_mutex);
    for (SceneCamera& c : g_scene_cameras) {
        if (c.depth == depth_address && !std::memcmp(c.m, matrix, sizeof(c.m))) {
            ++c.draws;
            return;
        }
    }
    if (g_scene_cameras.size() < 16) {
        SceneCamera c{};
        std::memcpy(c.m, matrix, sizeof(c.m));
        c.depth = depth_address;
        c.draws = 1;
        g_scene_cameras.push_back(c);
    }
}

bool SceneViewProjection(float m[16], float rect[4], float extent[2]) {
    std::lock_guard lock(g_view_mutex);
    if (!g_view_valid || g_view_extent[0] <= 0.0f) return false;
    std::memcpy(m, g_view_proj, sizeof(g_view_proj));
    std::memcpy(rect, g_view_rect, sizeof(g_view_rect));
    std::memcpy(extent, g_view_extent, sizeof(g_view_extent));
    return true;
}

void TemporalJitter(float* x, float* y) {
    const bool paused = GameMenuPaused();
    *x = paused ? 0.0f : g_jitter_x.load(std::memory_order_relaxed);
    *y = paused ? 0.0f : g_jitter_y.load(std::memory_order_relaxed);
}

void SetTemporalUpscaler(int major, bool native) {
    const TimedLock lock(g.mutex);
    if (g_ffx_wanted == major && g_ffx_native == native) return;
    if (major) {
        g_xess_wanted = false;
        g_xess_native = false;
        g_dlss_wanted = false;
        g_dlss_native = false;
    }
    g_ffx_wanted = major;
    g_ffx_native = native;
    g_ffx.failed_context = false;
    g_ffx.reset = true;
    UpdateUpscaleMipBias();
    if (major) {
        std::printf("[RENDER] temporal upscaler: AMD FSR %s%s\n", major == 9 ? "(newest)" : std::to_string(major).c_str(),
                    native ? " (native AA)" : "");
    }
}

void SetXessUpscaler(bool enabled, bool native) {
    const TimedLock lock(g.mutex);
    if (g_xess_wanted == enabled && g_xess_native == native) return;
    if (enabled) {
        g_ffx_wanted = 0;
        g_ffx_native = false;
        g_dlss_wanted = false;
        g_dlss_native = false;
    }
    g_xess_wanted = enabled;
    g_xess_native = native;
    g_xess.failed = false;
    g_xess.reset = true;
    UpdateUpscaleMipBias();
    if (enabled) {
        std::printf("[RENDER] temporal upscaler: Intel XeSS%s\n", native ? " (native AA)" : "");
    }
}

void GetXessUpscaler(bool* enabled, bool* native) {
    if (enabled) *enabled = g_xess_wanted.load(std::memory_order_relaxed);
    if (native) *native = g_xess_native.load(std::memory_order_relaxed);
}

bool XessAvailable() {
    return g_xess_device_ready && g_xess_api.ok;
}

void SetDlssUpscaler(bool enabled, bool native) {
    const TimedLock lock(g.mutex);
    if (g_dlss_wanted == enabled && g_dlss_native == native) return;
    if (enabled) {
        g_ffx_wanted = 0;
        g_ffx_native = false;
        g_xess_wanted = false;
        g_xess_native = false;
    }
    g_dlss_wanted = enabled;
    g_dlss_native = native;
    g_dlss.failed = false;
    g_dlss.reset = true;
    UpdateUpscaleMipBias();
    if (enabled) {
        std::printf("[RENDER] temporal upscaler: NVIDIA %s\n", native ? "DLAA" : "DLSS 4");
    }
}

void GetDlssUpscaler(bool* enabled, bool* native) {
    if (enabled) *enabled = g_dlss_wanted.load(std::memory_order_relaxed);
    if (native) *native = g_dlss_native.load(std::memory_order_relaxed);
}

bool DlssAvailable() {
    return g_dlss_device_ready && g_dlss_api.ok && g_dlss_api.ngx_inited;
}

bool Fsr4Available() {
    const TimedLock lock(g.mutex);
    if (!g.device || !g.physical) {
        return false;
    }
    if (!LoadFfx()) {
        return false;
    }
    for (const auto& v : g_ffx.versions) {
        if (FfxMajor(v.second) >= 4) {
            return true;
        }
    }
    return false;
}

void SetImageColorSettings(const ImageColorSettings& settings) {
    std::lock_guard lock(g_grade_mutex);
    g_grade_cfg = settings;
}

ImageColorSettings GetImageColorSettings() {
    std::lock_guard lock(g_grade_mutex);
    return g_grade_cfg;
}

void SetVideoOutGamma(float gamma) {
    if (!std::isfinite(gamma)) {
        gamma = 1.0f;
    }
    g_videoout_gamma.store(std::clamp(gamma, 0.1f, 2.0f), std::memory_order_relaxed);
}

float GetVideoOutGamma() {
    return g_videoout_gamma.load(std::memory_order_relaxed);
}

void SetHdrSettings(const HdrSettings& settings) {
    g_hdr_peak.store(std::clamp(settings.peak_nits, 400.0f, 10000.0f), std::memory_order_relaxed);
    g_hdr_paper_white.store(std::clamp(settings.paper_white_nits, 80.0f, 500.0f), std::memory_order_relaxed);
    if (g_hdr_wanted.exchange(settings.enabled, std::memory_order_relaxed) != settings.enabled) {
        g.swapchain_dirty.store(true, std::memory_order_relaxed); // formato do swapchain muda no proximo quadro
    }
}

HdrSettings GetHdrSettings() {
    HdrSettings settings;
    settings.enabled = g_hdr_wanted.load(std::memory_order_relaxed);
    settings.peak_nits = g_hdr_peak.load(std::memory_order_relaxed);
    settings.paper_white_nits = g_hdr_paper_white.load(std::memory_order_relaxed);
    return settings;
}

HdrState GetHdrState() {
    return static_cast<HdrState>(g_hdr_state.load(std::memory_order_relaxed));
}

float DisplayPeakNits() {
    return g_display_peak.load(std::memory_order_relaxed);
}

int GetAntiAliasing() {
    return g_aa_mode.load(std::memory_order_relaxed);
}

void GetTemporalUpscaler(int* major, bool* native) {
    *major = g_ffx_wanted.load(std::memory_order_relaxed);
    *native = g_ffx_native.load(std::memory_order_relaxed);
}

int GetAnisotropy() {
    return g_anisotropy.load(std::memory_order_relaxed);
}

void SetAnisotropy(int level) {
    level = level <= 0 ? 0 : level <= 2 ? 2 : level <= 4 ? 4 : level <= 8 ? 8 : 16;
    g_anisotropy = level;
    std::printf("[RENDER] anisotropic filtering: %s\n", level ? (std::to_string(level) + "x").c_str() : "game default");
}

void SetAntiAliasing(int mode) {
    g_aa_mode = mode;
    std::printf("[RENDER] anti-aliasing: %s\n", mode == 1 ? "TAA (16 jitter positions)" : mode == 2 ? "spatial" : "off");
}

bool IsScreenTarget(u32 width, u32 height) {
    return ScreenFamilyTarget(width, height);
}

void CameraAspectScale(float* x, float* y) {
    *x = g_camera_scale_x;
    *y = g_camera_scale_y;
}

void VulkanRenderer::PredictedStats(u32* built, u32* failed) const {
    *built = g_predicted_built.load();
    *failed = g_predicted_failed.load();
}

u32 VulkanRenderer::PrewarmWaiting() const {
    std::lock_guard lock(g_prewarm_waiting_mutex);
    return static_cast<u32>(g_prewarm_waiting.size());
}

std::vector<u64> VulkanRenderer::WaitingPairKeys() const {
    std::lock_guard lock(g_prewarm_waiting_mutex);
    std::unordered_set<u64> uniq;
    uniq.reserve(g_prewarm_waiting.size() / 2 + 16);
    for (const std::vector<u32>& key : g_prewarm_waiting) {
        if (key.size() >= 2) {
            uniq.insert(key[0] | (static_cast<u64>(key[1]) << 32));
        }
    }
    return std::vector<u64>(uniq.begin(), uniq.end());
}

// Fase 77: identidade do cache de pipelines do driver. O da AMD e por caminho do exe (Fase 53) e um driver novo
// joga fora tudo o que estava guardado; com isto diferente do arquivo pipelines_driver.txt a tela de carregamento
// cria de novo todos os pipelines conhecidos, uma vez.
std::string VulkanRenderer::DriverStamp() const {
    if (!g.active) {
        return {};
    }
    wchar_t exe[MAX_PATH * 2] = {};
    const DWORD length = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    char head[96];
    std::snprintf(head, sizeof(head), "%04x %04x %08x ", g.properties.vendorID, g.properties.deviceID, g.properties.driverVersion);
    std::string path;
    if (length) {
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, exe, static_cast<int>(length), nullptr, 0, nullptr, nullptr);
        path.resize(bytes);
        WideCharToMultiByte(CP_UTF8, 0, exe, static_cast<int>(length), path.data(), bytes, nullptr, nullptr);
        for (char& c : path) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    return head + path;
}

// Fase 72: progresso so dos pipelines prioritarios (LD_PREWARM_GATE=area).
void VulkanRenderer::PrewarmPriorityProgress(u32* done, u32* total) const {
    *done = g_prewarm_priority_done.load();
    *total = g_priority_from_session.load() ? g_prewarm_priority_total.load() : 0; // sem sessao anterior: 0 = espera tudo
}

// Linha do arquivo de estados -> job (sem os modulos do par). Falso se for de outra versao do formato.
bool JobFromKey(const std::vector<u32>& key, PipelineJob& job) {
    if (key.size() < 13) {
        return false;
    }
    {
        const u32 colors = key[8], bindings = key[9], attributes = key[10];
        if (colors > 8 || bindings > 8 || attributes > 16 || key.size() != 13 + colors * 2 + bindings + attributes * 4 ||
            key[2] > static_cast<u32>(DrawCall::kPointList)) {
            return false;
        }
        job.hash = HashPipelineKey(key);
        GameDraw& d = job.draw;
        d.pair = key[0] | (static_cast<u64>(key[1]) << 32);
        d.primitive = static_cast<DrawCall::Primitive>(key[2]);
        d.color_mask = key[3];
        d.depth_control = key[4] | key[11];
        d.cull = key[5];
        d.depth_clamp = key[6];
        job.has_depth = key[7] != 0;
        d.has_depth = job.has_depth;
        d.color_count = colors;
        d.binding_count = bindings;
        d.attribute_count = attributes;
        d.stencil_control = key[12];
        size_t at = 13;
        for (u32 i = 0; i < colors; ++i) {
            job.formats[i] = static_cast<VkFormat>(key[at++]);
            d.blend[i] = key[at++];
        }
        for (u32 i = 0; i < bindings; ++i) {
            d.bindings[i].stride = key[at] & 0x7FFFFFFF;
            d.bindings[i].per_instance = (key[at++] >> 31) != 0;
        }
        bool valid = true;
        for (u32 i = 0; i < attributes; ++i) {
            d.attributes[i].location = key[at++];
            valid = valid && key[at] < static_cast<u32>(GameDraw::kFormatCount);
            d.attributes[i].format = static_cast<GameDraw::Format>(key[at++]);
            d.attributes[i].offset = key[at++];
            d.attributes[i].binding = key[at++];
            valid = valid && d.attributes[i].binding < 8;
        }
        job.depth_format = job.has_depth ? TargetVkFormat(GameDraw::kTargetDepth32F) : VK_FORMAT_UNDEFINED;
        return valid;
    }
}

// Fase 53 (medicao): cada linha do arquivo e uma chave de estado (como o pipeline_states.txt). Cria cada
// uma na hora e de novo com so o blend trocado, so a profundidade trocada e so o formato de cor trocado:
// mostra se o driver reaproveita a compilacao dos shaders entre estados (o que decide como prever).
void VulkanRenderer::BenchPipelines(const std::string& path) {
    std::ifstream in(path);
    std::string line;
    int n = 0;
    double sums[6]{};
    const char* salt_env = std::getenv("LD_PIPE_BENCH_SALT"); // outra mascara de cor: estados que o driver nunca viu
    const u32 salt = salt_env ? static_cast<u32>(std::strtoul(salt_env, nullptr, 16)) : 0;
    while (std::getline(in, line)) {
        std::vector<u32> key;
        const char* p = line.c_str();
        char* end = nullptr;
        for (;;) {
            const unsigned long value = std::strtoul(p, &end, 16);
            if (end == p) {
                break;
            }
            key.push_back(static_cast<u32>(value));
            p = end;
        }
        if (key.size() < 13) {
            continue;
        }
        const u32 colors = key[8], bindings = key[9], attributes = key[10];
        if (colors > 8 || bindings > 8 || attributes > 16 || key.size() != 13 + colors * 2 + bindings + attributes * 4) {
            continue;
        }
        GameDraw d{};
        VkFormat formats[8]{};
        d.pair = key[0] | (static_cast<u64>(key[1]) << 32);
        d.primitive = static_cast<DrawCall::Primitive>(key[2]);
        d.color_mask = key[3];
        d.depth_control = (key[4] | key[11]) ^ (salt << 4); // funcao de profundidade: estados que o driver nunca viu
        d.cull = key[5];
        d.depth_clamp = key[6];
        const bool has_depth = key[7] != 0;
        d.has_depth = has_depth;
        d.color_count = colors;
        d.binding_count = bindings;
        d.attribute_count = attributes;
        d.stencil_control = key[12];
        size_t at = 13;
        for (u32 i = 0; i < colors; ++i) {
            formats[i] = static_cast<VkFormat>(key[at++]);
            d.blend[i] = key[at++];
        }
        for (u32 i = 0; i < bindings; ++i) {
            d.bindings[i].stride = key[at] & 0x7FFFFFFF;
            d.bindings[i].per_instance = (key[at++] >> 31) != 0;
        }
        for (u32 i = 0; i < attributes; ++i) {
            d.attributes[i].location = key[at++];
            d.attributes[i].format = static_cast<GameDraw::Format>(key[at++]);
            d.attributes[i].offset = key[at++];
            d.attributes[i].binding = key[at++];
        }
        State::GamePair pair;
        {
            const TimedLock lock(g.mutex);
            const auto found = g.game_pairs.find(d.pair);
            if (found == g.game_pairs.end()) {
                continue;
            }
            pair = found->second;
        }
        const VkFormat depth_format = has_depth ? TargetVkFormat(GameDraw::kTargetDepth32F) : VK_FORMAT_UNDEFINED;
        double ms[6]{};
        if (std::getenv("LD_PIPE_BENCH_EXACT")) { // Fase 77: o mesmo pedido de um frame do jogo (estado exato, sem otimizacao)
            if (!pair.vs || !pair.ps) {
                ResolvePairModules(d.pair, &pair.vs, &pair.ps); // par do pacote carregado sem modulos (Fase 59), como no jogo
            }
            g_pipeline_flags = VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
            const auto start = std::chrono::steady_clock::now();
            const VkPipeline pipeline = BuildGamePipeline(d, pair.vs, pair.ps, pair.layout, formats, depth_format, has_depth);
            const double exact = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            g_pipeline_flags = 0;
            if (pipeline) {
                vk.vkDestroyPipeline(g.device, pipeline, nullptr);
            }
            std::printf("[BENCH-EXACT] pair %016llx: %.2f ms%s\n", static_cast<unsigned long long>(d.pair), exact, pipeline ? "" : " FAILED");
            ++n;
            continue;
        }
        {
            // sem otimizacao, num estado proprio (cull trocado): quanto custa o pipeline "rapido"
            GameDraw v = d;
            v.cull ^= 1;
            g_pipeline_flags = VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
            const auto start = std::chrono::steady_clock::now();
            const VkPipeline pipeline = BuildGamePipeline(v, pair.vs, pair.ps, pair.layout, formats,
                                                          has_depth ? TargetVkFormat(GameDraw::kTargetDepth32F) : VK_FORMAT_UNDEFINED, has_depth);
            ms[5] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            g_pipeline_flags = 0;
            if (pipeline) {
                vk.vkDestroyPipeline(g.device, pipeline, nullptr);
            }
            sums[5] += ms[5];
        }
        for (int variant = 0; variant < 5; ++variant) {
            GameDraw v = d;
            VkFormat f[8];
            std::memcpy(f, formats, sizeof(f));
            static const bool alt = std::getenv("LD_PIPE_BENCH_ALT") != nullptr; // outras trocas (estados nunca vistos)
            if (variant == 1) { // so o blend
                v.blend[0] = alt ? 0x40000000u | (5u << 8) | 4u : (v.blend[0] >> 30) & 1 ? 0 : 0x40000000u | (1u << 8) | 1u;
            } else if (variant == 2) { // so a profundidade
                v.depth_control ^= alt ? 0x20 : 0x4; // funcao / escrita de profundidade
                v.cull = alt ? v.cull ^ 1 : v.cull ? 0 : 2;
            } else if (variant == 3 && colors) { // so o formato do alvo 0
                f[0] = alt ? VK_FORMAT_R8G8B8A8_UNORM : f[0] == VK_FORMAT_R16G16B16A16_SFLOAT ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R16G16B16A16_SFLOAT;
            } else if (variant == 4 && bindings) { // so a leitura de vertices (stride e offsets)
                v.bindings[0].stride += alt ? 32 : 16;
                for (u32 i = 0; i < attributes; ++i) {
                    v.attributes[i].offset += v.attributes[i].binding == 0 ? 4 : 0;
                }
            }
            const auto start = std::chrono::steady_clock::now();
            const VkPipeline pipeline = BuildGamePipeline(v, pair.vs, pair.ps, pair.layout, f, depth_format, has_depth);
            ms[variant] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            if (pipeline) {
                vk.vkDestroyPipeline(g.device, pipeline, nullptr);
            }
            sums[variant] += ms[variant];
        }
        ++n;
        std::printf("[BENCH] pair %016llx: unoptimized %.1f ms | new state %.1f ms | blend only %.1f | depth/cull only %.1f | format only %.1f | vertices only %.1f\n",
                    static_cast<unsigned long long>(d.pair), ms[5], ms[0], ms[1], ms[2], ms[3], ms[4]);
    }
    if (n) {
        std::printf("[BENCH] average of %d: unoptimized %.1f ms | new state %.1f ms | blend only %.1f | depth/cull only %.1f | format only %.1f | vertices only %.1f\n", n,
                    sums[5] / n, sums[0] / n, sums[1] / n, sums[2] / n, sums[3] / n, sums[4] / n);
    }
    std::fflush(stdout);
}

void VulkanRenderer::SetAsyncPipelines(bool enabled) {
    g_async_pipelines = enabled;
}

void VulkanRenderer::SetPipelineBurstWait(double ms) {
    g_burst_wait_ms = ms;
}

void VulkanRenderer::SetFastPipelines(bool enabled) {
    g_fast_first = enabled;
}

void VulkanRenderer::FastPipelineStats(u64* fast, u64* upgraded) const {
    const TimedLock lock(g.mutex);
    *fast = g_fast_built;
    *upgraded = g_upgraded;
}

void VulkanRenderer::SetSyncPipelines(bool enabled, double budget_ms) {
    const TimedLock lock(g.mutex);
    g_sync_pipelines = enabled;
    g_sync_budget_ms = budget_ms;
}

void VulkanRenderer::SetGpl(bool enabled) {
    g_gpl_mode = enabled ? 1 : 0; // Fase 74: escolha explicita (linha de comando / launcher)
}

VulkanRenderer::GplStats VulkanRenderer::GetGplStats() const {
    const TimedLock lock(g_lib_mutex);
    VulkanRenderer::GplStats stats = g_gpl_stats;
    stats.active = g.gpl;
    return stats;
}

VulkanRenderer::UploadStats VulkanRenderer::GetUploadStats() const {
    const TimedLock lock(g.mutex);
    return g_upload_stats;
}

void VulkanRenderer::NoteFrameWait(double ms) {
    g_frame_wait_spent_ms = ms;
}

u64 VulkanRenderer::DrawsLateTexture() const {
    return g_draws_late_texture;
}

VulkanRenderer::SyncPipelineStats VulkanRenderer::GetSyncPipelineStats() const {
    const TimedLock lock(g.mutex);
    return g_sync_stats;
}

u64 VulkanRenderer::AsyncPipelines() const {
    return g_pipelines_async.load();
}

void VulkanRenderer::WaitPreviousFrame() {
    const TimedLock lock(g.mutex);
    if (g.active && vk.vkWaitForFences(g.device, 1, &g.in_flight, VK_TRUE, 250'000'000ull) == VK_TIMEOUT) {
        NoteGpuTimeout();
    }
}

u64 VulkanRenderer::FramesSkipped() const {
    return g.skipped.load();
}

void VulkanRenderer::SetClearColor(float r, float g_, float b, float a) {
    const TimedLock lock(g.mutex);
    g.clear = VkClearColorValue{{r, g_, b, a}};
}

} // namespace render
