#pragma once

#include <string>

#include "common/types.h"

namespace runtime::perf_profiler {

constexpr int kHitchKinds = 11;
constexpr int kGraphFrames = 180;

inline constexpr const char* kHitchKindNames[kHitchKinds] = {
    "Pipelines", "Textures", "Pairs",   "Detile",     "Extract", "DMA",
    "Geometry",  "Targets",  "Pack",    "LiveShader", "Lock",
};

struct FrameSample {
    u64 frame_index = 0;
    double total_ms = 0.0;
    double game_ms = 0.0;
    double submit_ms = 0.0;
    double submit_lap[4]{};   // 0=state, 1=pair, 2=resources, 3=queue
    double submit_sub[5]{};   // 0=find_pair, 1=snapshot, 2=geometry, 3=constants, 4=textures
    double render_wait_ms = 0.0;
    double end_ms[5]{};       // 0=readback, 1=wait_prev, 2=wait_tex, 3=upload_tex, 4=draw_frame
    double draw_frame[7]{};   // 0=wait_pipe, 1=lock, 2=fence, 3=acquire, 4=vk_record, 5=vk_submit, 6=vk_present
    double gpu_ms = 0.0;
    double gpu_sub[4]{};      // 0=uploads, 1=game_scene, 2=upscale_post, 3=present_ui
    double hitch_kind[kHitchKinds]{};
    double worker_ms[4]{};    // 0=detile, 1=texture, 2=pipeline, 3=lock
    u32 draws = 0;
    u32 passes = 0;
    u32 pm4_packets = 0;
    u32 pending_tex_draws = 0;
    u32 new_tex_sync = 0;
    u32 new_tex_async = 0;
    u32 new_pipes = 0;
    u64 ring_bytes = 0;
    u32 fps_cap = 0;          // 0 = unlocked, 30 / 60 = active frame cap
    bool threaded = false;
};

struct GraphBar {
    float total_ms = 0.0f;
    float game_ms = 0.0f;
    float submit_ms = 0.0f;
    float record_ms = 0.0f;
    float wait_ms = 0.0f;
    float gpu_ms = 0.0f;
};

enum class Bottleneck : u32 {
    kBalanced = 0,
    kGpu,
    kVsyncPresent,
    kFpsCap,
    kGnmSubmit,
    kVkRecord,
    kGameCpu,
    kHitchStutter,
};

struct Snapshot {
    u64 total_frames = 0;
    u64 frames_over_16 = 0;
    u64 frames_over_25 = 0;
    u64 frames_over_50 = 0;
    double fps = 0.0;
    double avg_ms = 0.0;
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
    double low1_fps = 0.0;
    double max_ms = 0.0;
    FrameSample avg{};
    FrameSample worst{};
    double hitch_peak[kHitchKinds]{};
    Bottleneck bottleneck = Bottleneck::kBalanced;
    const char* bottleneck_label = "BALANCED";
    GraphBar graph[kGraphFrames]{};
    u32 graph_count = 0;
};

void PushFrame(const FrameSample& sample);
Snapshot GetSnapshot();
void Reset();
bool SaveReport(std::string* out_display_path = nullptr);

} // namespace runtime::perf_profiler
