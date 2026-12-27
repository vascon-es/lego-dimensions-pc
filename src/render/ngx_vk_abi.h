#pragma once
// Minimal runtime ABI definitions for dynamically loading NVIDIA NGX Core (_nvngx.dll)
// and Vulkan DLSS Super Resolution (nvngx_dlss.dll) via LoadLibraryW without linking a static SDK library.

#include <cstdint>
#include <vulkan/vulkan.h>

struct ID3D11Resource;
struct ID3D12Resource;

namespace ngx {

using Version = int;
constexpr Version kVersionApi = 0x0000015; // NGX 1.5.0

using Result = uint32_t;
constexpr Result kSuccess = 0x1u;

inline bool Succeeded(Result r) {
    return (r & 0xFFF00000u) != 0xBAD00000u && r == kSuccess;
}

enum Feature : int {
    kFeatureSuperSampling = 1,
};

enum PerfQuality : int {
    kPerfQualityMaxPerf = 0,
    kPerfQualityBalanced = 1,
    kPerfQualityMaxQuality = 2,
    kPerfQualityUltraPerformance = 3,
    kPerfQualityUltraQuality = 4,
    kPerfQualityDLAA = 5,
};

enum DlssFeatureFlags : int {
    kDlssFlagNone = 0,
    kDlssFlagIsHDR = 1 << 0,
    kDlssFlagMVLowRes = 1 << 1,
    kDlssFlagMVJittered = 1 << 2,
    kDlssFlagDepthInverted = 1 << 3,
    kDlssFlagAutoExposure = 1 << 6,
};

enum DlssRenderPreset : uint32_t {
    kPresetDefault = 0,
    kPresetE = 5,
    kPresetJ = 10,
    kPresetK = 11,
    kPresetL = 12,
    kPresetM = 13,
};

enum EngineType : int {
    kEngineCustom = 0,
};

enum LoggingLevel : int {
    kLogOff = 0,
    kLogOn = 1,
    kLogVerbose = 2,
};

enum ApplicationIdType : int {
    kAppIdTypeApplicationId = 0,
    kAppIdTypeProjectId = 1,
};

struct Handle {
    unsigned int id;
};

struct PathListInfo {
    wchar_t const* const* path;
    unsigned int length;
};

using AppLogCallback = void(__cdecl*)(const char* message, LoggingLevel level, Feature source);

struct LoggingInfo {
    AppLogCallback logging_callback;
    LoggingLevel minimum_logging_level;
    bool disable_other_logging_sinks;
};

struct FeatureCommonInfo {
    PathListInfo path_list_info;
    void* internal_data;
    LoggingInfo logging_info;
};

struct ProjectIdDescription {
    const char* project_id;
    EngineType engine_type;
    const char* engine_version;
};

struct ApplicationIdentifier {
    ApplicationIdType identifier_type;
    union {
        ProjectIdDescription project_desc;
        unsigned long long application_id;
    } v;
};

struct FeatureDiscoveryInfo {
    Version sdk_version;
    Feature feature_id;
    ApplicationIdentifier identifier;
    const wchar_t* application_data_path;
    const FeatureCommonInfo* feature_info;
};

struct FeatureRequirement {
    int feature_supported;
    unsigned int min_hw_architecture;
    char min_os_version[255];
};

enum ResourceVkType : int {
    kResourceVkImageView = 0,
    kResourceVkBuffer = 1,
};

struct ImageViewInfoVk {
    VkImageView image_view;
    VkImage image;
    VkImageSubresourceRange subresource_range;
    VkFormat format;
    unsigned int width;
    unsigned int height;
};

struct BufferInfoVk {
    VkBuffer buffer;
    unsigned int size_in_bytes;
};

struct ResourceVk {
    union {
        ImageViewInfoVk image_view_info;
        BufferInfoVk buffer_info;
    } resource;
    ResourceVkType type;
    bool read_write;
};

struct Parameter {
    virtual void Set(const char* name, unsigned long long value) = 0;
    virtual void Set(const char* name, float value) = 0;
    virtual void Set(const char* name, double value) = 0;
    virtual void Set(const char* name, unsigned int value) = 0;
    virtual void Set(const char* name, int value) = 0;
    virtual void Set(const char* name, ID3D11Resource* value) = 0;
    virtual void Set(const char* name, ID3D12Resource* value) = 0;
    virtual void Set(const char* name, void* value) = 0;

    virtual Result Get(const char* name, unsigned long long* out) const = 0;
    virtual Result Get(const char* name, float* out) const = 0;
    virtual Result Get(const char* name, double* out) const = 0;
    virtual Result Get(const char* name, unsigned int* out) const = 0;
    virtual Result Get(const char* name, int* out) const = 0;
    virtual Result Get(const char* name, ID3D11Resource** out) const = 0;
    virtual Result Get(const char* name, ID3D12Resource** out) const = 0;
    virtual Result Get(const char* name, void** out) const = 0;

    virtual void Reset() = 0;
};

using ProgressCallback = void(__cdecl*)(float current_progress, bool& out_should_cancel);

using PfnRequiredExtensions = Result(__cdecl*)(unsigned int* out_inst_count, const char*** out_inst_exts,
                                               unsigned int* out_dev_count, const char*** out_dev_exts);
using PfnGetFeatureInstanceExtensions = Result(__cdecl*)(const FeatureDiscoveryInfo* info, uint32_t* out_count,
                                                         VkExtensionProperties** out_props);
using PfnGetFeatureDeviceExtensions = Result(__cdecl*)(VkInstance instance, VkPhysicalDevice pd,
                                                       const FeatureDiscoveryInfo* info, uint32_t* out_count,
                                                       VkExtensionProperties** out_props);
using PfnGetFeatureRequirements = Result(__cdecl*)(VkInstance instance, VkPhysicalDevice pd,
                                                   const FeatureDiscoveryInfo* info, FeatureRequirement* out_req);
using PfnInitProjectIdExt = Result(__cdecl*)(const char* project_id, EngineType engine_type, const char* engine_ver,
                                             const wchar_t* data_path, VkInstance instance, VkPhysicalDevice pd,
                                             VkDevice device, PFN_vkGetInstanceProcAddr gipa,
                                             PFN_vkGetDeviceProcAddr gdpa, Version sdk_ver,
                                             const FeatureCommonInfo* feature_info);
using PfnInitProjectId = Result(__cdecl*)(const char* project_id, EngineType engine_type, const char* engine_ver,
                                          const wchar_t* data_path, VkInstance instance, VkPhysicalDevice pd,
                                          VkDevice device, Version sdk_ver, const FeatureCommonInfo* feature_info);
using PfnInitExt2 = Result(__cdecl*)(unsigned long long app_id, const wchar_t* data_path, VkInstance instance,
                                     VkPhysicalDevice pd, VkDevice device, PFN_vkGetInstanceProcAddr gipa,
                                     PFN_vkGetDeviceProcAddr gdpa, Version sdk_ver,
                                     const FeatureCommonInfo* feature_info);
using PfnShutdown1 = Result(__cdecl*)(VkDevice device);
using PfnShutdown = Result(__cdecl*)();
using PfnGetCapabilityParameters = Result(__cdecl*)(Parameter** out_params);
using PfnAllocateParameters = Result(__cdecl*)(Parameter** out_params);
using PfnDestroyParameters = Result(__cdecl*)(Parameter* params);
using PfnCreateFeature1 = Result(__cdecl*)(VkDevice device, VkCommandBuffer cmd, Feature feature,
                                           Parameter* params, Handle** out_handle);
using PfnCreateFeature = Result(__cdecl*)(VkCommandBuffer cmd, Feature feature, Parameter* params, Handle** out_handle);
using PfnReleaseFeature = Result(__cdecl*)(Handle* handle);
using PfnEvaluateFeature = Result(__cdecl*)(VkCommandBuffer cmd, const Handle* handle, Parameter* params,
                                            ProgressCallback callback);

// Parameter names (NVIDIA NGX public specification)
constexpr const char* kParamSuperSamplingAvailable = "SuperSampling.Available";
constexpr const char* kParamWidth = "Width";
constexpr const char* kParamHeight = "Height";
constexpr const char* kParamOutWidth = "OutWidth";
constexpr const char* kParamOutHeight = "OutHeight";
constexpr const char* kParamPerfQualityValue = "PerfQualityValue";
constexpr const char* kParamCreationNodeMask = "CreationNodeMask";
constexpr const char* kParamVisibilityNodeMask = "VisibilityNodeMask";
constexpr const char* kParamDlssFeatureCreateFlags = "DLSS.Feature.Create.Flags";
constexpr const char* kParamDlssEnableOutputSubrects = "DLSS.Enable.Output.Subrects";
constexpr const char* kParamColor = "Color";
constexpr const char* kParamOutput = "Output";
constexpr const char* kParamDepth = "Depth";
constexpr const char* kParamMotionVectors = "MotionVectors";
constexpr const char* kParamMVScaleX = "MV.Scale.X";
constexpr const char* kParamMVScaleY = "MV.Scale.Y";
constexpr const char* kParamJitterOffsetX = "Jitter.Offset.X";
constexpr const char* kParamJitterOffsetY = "Jitter.Offset.Y";
constexpr const char* kParamReset = "Reset";
constexpr const char* kParamDlssPreExposure = "DLSS.Pre.Exposure";
constexpr const char* kParamDlssExposureScale = "DLSS.Exposure.Scale";
constexpr const char* kParamDlssRenderSubrectWidth = "DLSS.Render.Subrect.Dimensions.Width";
constexpr const char* kParamDlssRenderSubrectHeight = "DLSS.Render.Subrect.Dimensions.Height";
constexpr const char* kParamDlssBiasMask = "DLSS.Input.Bias.Current.Color.Mask";
constexpr const char* kParamPresetDLAA = "DLSS.Hint.Render.Preset.DLAA";
constexpr const char* kParamPresetUltraQuality = "DLSS.Hint.Render.Preset.UltraQuality";
constexpr const char* kParamPresetQuality = "DLSS.Hint.Render.Preset.Quality";
constexpr const char* kParamPresetBalanced = "DLSS.Hint.Render.Preset.Balanced";
constexpr const char* kParamPresetPerformance = "DLSS.Hint.Render.Preset.Performance";
constexpr const char* kParamPresetUltraPerformance = "DLSS.Hint.Render.Preset.UltraPerformance";

} // namespace ngx
