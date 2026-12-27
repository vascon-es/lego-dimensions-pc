#include "runtime/perf_profiler.h"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <vector>

namespace runtime::perf_profiler {
namespace {

constexpr int kHistoryCapacity = 300;
constexpr int kAvgWindow = 60;

struct State {
    std::mutex mutex;
    std::array<FrameSample, kHistoryCapacity> ring{};
    u64 written = 0;
    u64 total_frames = 0;
    u64 frames_over_16 = 0;
    u64 frames_over_25 = 0;
    u64 frames_over_50 = 0;
    FrameSample worst{};
    double hitch_peak[kHitchKinds]{};
    u32 dump_seq = 0;
};

State& GetState() {
    static State s;
    return s;
}

double Percentile(std::vector<double>& sorted, double p) {
    if (sorted.empty()) {
        return 0.0;
    }
    const double idx = std::clamp(p, 0.0, 1.0) * static_cast<double>(sorted.size() - 1);
    const size_t lo = static_cast<size_t>(idx);
    const size_t hi = std::min(lo + 1, sorted.size() - 1);
    const double frac = idx - static_cast<double>(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

void ClassifyBottleneck(const Snapshot& snap, Bottleneck* out_kind, const char** out_label) {
    const FrameSample& a = snap.avg;
    const double total = std::max(0.1, a.total_ms);
    const double wait_gpu = a.end_ms[1] + a.draw_frame[2];
    const double wait_present = a.draw_frame[3] + a.draw_frame[6];
    const double vk_record = a.draw_frame[4];

    // Sum true stutter causes (exclude normal per-frame DMA copies at index 5).
    double avg_hitch = 0.0;
    for (int k = 0; k < kHitchKinds; ++k) {
        if (k == 5) continue;
        avg_hitch += a.hitch_kind[k];
    }

    // Check if the frame rate is cleanly riding an active FPS cap (30 / 60 FPS) with headroom to spare.
    if (a.fps_cap > 0) {
        const double target_ms = 1000.0 / static_cast<double>(a.fps_cap);
        if (a.total_ms <= target_ms + 1.5 && a.gpu_ms < target_ms - 1.0 && a.submit_ms < target_ms * 0.75 &&
            vk_record < target_ms * 0.75) {
            *out_kind = Bottleneck::kFpsCap;
            *out_label = a.fps_cap == 30 ? "FPS CAP (30)" : "FPS CAP (60)";
            return;
        }
    }
    // Check if the frame rate is heavily capped by VSync / Present with plenty of GPU headroom.
    if (wait_present > total * 0.35 && a.gpu_ms < total * 0.72 && a.submit_ms < total * 0.55) {
        *out_kind = Bottleneck::kVsyncPresent;
        *out_label = "VSYNC / PRESENT";
        return;
    }
    // Only flag STUTTER / HITCH when real stutters occur (high p99 spike or >4ms average stutter overhead),
    // never on smooth high-FPS frames where normal small waits happen to exceed a tiny fraction of total_ms.
    if ((snap.p99_ms > 20.0 && snap.p99_ms > total * 1.8) || (avg_hitch > 4.0 && avg_hitch > total * 0.35)) {
        *out_kind = Bottleneck::kHitchStutter;
        *out_label = "STUTTER / HITCH";
        return;
    }
    // Compare primary execution stages: GPU vs GNM Submit vs VK Record vs Game CPU.
    const double gpu_score = std::max(a.gpu_ms, wait_gpu);
    if (gpu_score >= total * 0.72 && gpu_score >= a.submit_ms && gpu_score >= a.game_ms && gpu_score >= vk_record) {
        *out_kind = Bottleneck::kGpu;
        *out_label = "GPU BOUND";
        return;
    }
    if (a.submit_ms >= a.game_ms && a.submit_ms >= vk_record && a.submit_ms >= gpu_score * 0.85 && a.submit_ms >= total * 0.25) {
        *out_kind = Bottleneck::kGnmSubmit;
        *out_label = "CPU: GNM SUBMIT";
        return;
    }
    if (vk_record >= a.game_ms && vk_record >= a.submit_ms && vk_record >= gpu_score * 0.85 && vk_record >= total * 0.25) {
        *out_kind = Bottleneck::kVkRecord;
        *out_label = "CPU: VK RECORD";
        return;
    }
    if (a.game_ms >= a.submit_ms && a.game_ms >= vk_record && a.game_ms >= total * 0.35) {
        *out_kind = Bottleneck::kGameCpu;
        *out_label = "CPU: GAME LOGIC";
        return;
    }
    if (gpu_score >= a.submit_ms && gpu_score >= a.game_ms && gpu_score > 1.0) {
        *out_kind = Bottleneck::kGpu;
        *out_label = "GPU BOUND";
        return;
    }
    *out_kind = Bottleneck::kBalanced;
    *out_label = "BALANCED";
}

Snapshot BuildSnapshotLocked(const State& s) {
    Snapshot out{};
    out.total_frames = s.total_frames;
    out.frames_over_16 = s.frames_over_16;
    out.frames_over_25 = s.frames_over_25;
    out.frames_over_50 = s.frames_over_50;
    out.worst = s.worst;
    for (int k = 0; k < kHitchKinds; ++k) {
        out.hitch_peak[k] = s.hitch_peak[k];
    }

    const int count = static_cast<int>(std::min<u64>(s.written, kHistoryCapacity));
    if (count <= 0) {
        return out;
    }

    // Rolling averages over the last `kAvgWindow` frames (or fewer if just started/reset).
    const int avg_n = std::min(count, kAvgWindow);
    FrameSample sum{};
    double draws_sum = 0.0, passes_sum = 0.0, pm4_sum = 0.0, pending_sum = 0.0;
    double tex_sync_sum = 0.0, tex_async_sum = 0.0, pipes_sum = 0.0, ring_sum = 0.0;
    for (int i = 0; i < avg_n; ++i) {
        const u64 seq = s.written - 1 - static_cast<u64>(i);
        const FrameSample& f = s.ring[seq % kHistoryCapacity];
        sum.total_ms += f.total_ms;
        sum.game_ms += f.game_ms;
        sum.submit_ms += f.submit_ms;
        for (int j = 0; j < 4; ++j) sum.submit_lap[j] += f.submit_lap[j];
        for (int j = 0; j < 5; ++j) sum.submit_sub[j] += f.submit_sub[j];
        sum.render_wait_ms += f.render_wait_ms;
        for (int j = 0; j < 5; ++j) sum.end_ms[j] += f.end_ms[j];
        for (int j = 0; j < 7; ++j) sum.draw_frame[j] += f.draw_frame[j];
        sum.gpu_ms += f.gpu_ms;
        for (int j = 0; j < 4; ++j) sum.gpu_sub[j] += f.gpu_sub[j];
        for (int j = 0; j < kHitchKinds; ++j) sum.hitch_kind[j] += f.hitch_kind[j];
        for (int j = 0; j < 4; ++j) sum.worker_ms[j] += f.worker_ms[j];
        draws_sum += f.draws;
        passes_sum += f.passes;
        pm4_sum += f.pm4_packets;
        pending_sum += f.pending_tex_draws;
        tex_sync_sum += f.new_tex_sync;
        tex_async_sum += f.new_tex_async;
        pipes_sum += f.new_pipes;
        ring_sum += static_cast<double>(f.ring_bytes);
        sum.fps_cap = f.fps_cap;
        sum.threaded = f.threaded;
    }
    const double inv = 1.0 / static_cast<double>(avg_n);
    out.avg.total_ms = sum.total_ms * inv;
    out.avg.game_ms = sum.game_ms * inv;
    out.avg.submit_ms = sum.submit_ms * inv;
    for (int j = 0; j < 4; ++j) out.avg.submit_lap[j] = sum.submit_lap[j] * inv;
    for (int j = 0; j < 5; ++j) out.avg.submit_sub[j] = sum.submit_sub[j] * inv;
    out.avg.render_wait_ms = sum.render_wait_ms * inv;
    for (int j = 0; j < 5; ++j) out.avg.end_ms[j] = sum.end_ms[j] * inv;
    for (int j = 0; j < 7; ++j) out.avg.draw_frame[j] = sum.draw_frame[j] * inv;
    out.avg.gpu_ms = sum.gpu_ms * inv;
    for (int j = 0; j < 4; ++j) out.avg.gpu_sub[j] = sum.gpu_sub[j] * inv;
    for (int j = 0; j < kHitchKinds; ++j) out.avg.hitch_kind[j] = sum.hitch_kind[j] * inv;
    for (int j = 0; j < 4; ++j) out.avg.worker_ms[j] = sum.worker_ms[j] * inv;
    out.avg.draws = static_cast<u32>(draws_sum * inv + 0.5);
    out.avg.passes = static_cast<u32>(passes_sum * inv + 0.5);
    out.avg.pm4_packets = static_cast<u32>(pm4_sum * inv + 0.5);
    out.avg.pending_tex_draws = static_cast<u32>(pending_sum * inv + 0.5);
    out.avg.new_tex_sync = static_cast<u32>(tex_sync_sum * inv + 0.5);
    out.avg.new_tex_async = static_cast<u32>(tex_async_sum * inv + 0.5);
    out.avg.new_pipes = static_cast<u32>(pipes_sum * inv + 0.5);
    out.avg.ring_bytes = static_cast<u64>(ring_sum * inv + 0.5);
    out.avg.fps_cap = sum.fps_cap;
    out.avg.threaded = sum.threaded;

    // Percentiles and 1% low across the full 300-frame history buffer.
    std::vector<double> times;
    times.reserve(static_cast<size_t>(count));
    double max_hist = 0.0;
    for (int i = 0; i < count; ++i) {
        const u64 seq = s.written - static_cast<u64>(count) + static_cast<u64>(i);
        const double ms = s.ring[seq % kHistoryCapacity].total_ms;
        times.push_back(ms);
        max_hist = std::max(max_hist, ms);
    }
    std::sort(times.begin(), times.end());
    out.avg_ms = out.avg.total_ms;
    out.fps = out.avg_ms > 0.01 ? 1000.0 / out.avg_ms : 0.0;
    out.p50_ms = Percentile(times, 0.50);
    out.p95_ms = Percentile(times, 0.95);
    out.p99_ms = Percentile(times, 0.99);
    out.low1_fps = out.p99_ms > 0.01 ? 1000.0 / out.p99_ms : 0.0;
    out.max_ms = std::max(s.worst.total_ms, max_hist);

    // Graph history (oldest -> newest, up to kGraphFrames).
    const int graph_n = std::min(count, kGraphFrames);
    out.graph_count = static_cast<u32>(graph_n);
    for (int i = 0; i < graph_n; ++i) {
        const u64 seq = s.written - static_cast<u64>(graph_n) + static_cast<u64>(i);
        const FrameSample& f = s.ring[seq % kHistoryCapacity];
        const double end_work = f.draw_frame[4] + f.end_ms[3] + f.draw_frame[5];
        const double end_wait = f.threaded ? f.render_wait_ms
                                           : std::max(0.0, f.total_ms - f.game_ms - f.submit_ms - end_work);
        // When Game CPU and GNM Submit run in parallel on separate threads, clamp the stacked game segment
        // to the non-overlapped portion so the bar height matches actual total_ms.
        const double bar_game = (f.game_ms + f.submit_ms + end_wait > f.total_ms + 0.05)
                                    ? std::max(0.0, f.total_ms - f.submit_ms - end_wait)
                                    : f.game_ms;
        out.graph[i] = {
            static_cast<float>(f.total_ms),
            static_cast<float>(bar_game),
            static_cast<float>(f.submit_ms),
            static_cast<float>(f.threaded ? 0.0 : end_work),
            static_cast<float>(end_wait),
            static_cast<float>(f.gpu_ms),
        };
    }

    ClassifyBottleneck(out, &out.bottleneck, &out.bottleneck_label);
    return out;
}

} // namespace

void PushFrame(const FrameSample& sample) {
    State& s = GetState();
    std::lock_guard lock(s.mutex);
    s.ring[s.written % kHistoryCapacity] = sample;
    ++s.written;
    ++s.total_frames;
    const double thresh1 = sample.fps_cap == 60 ? 18.5 : (sample.fps_cap == 30 ? 36.0 : 16.7);
    const double thresh2 = sample.fps_cap == 30 ? 42.0 : 25.0;
    if (sample.total_ms > thresh1) ++s.frames_over_16;
    if (sample.total_ms > thresh2) ++s.frames_over_25;
    if (sample.total_ms > 50.0) ++s.frames_over_50;
    if (sample.total_ms >= s.worst.total_ms) {
        s.worst = sample;
    }
    for (int k = 0; k < kHitchKinds; ++k) {
        if (sample.hitch_kind[k] > s.hitch_peak[k]) {
            s.hitch_peak[k] = sample.hitch_kind[k];
        }
    }
}

Snapshot GetSnapshot() {
    State& s = GetState();
    std::lock_guard lock(s.mutex);
    return BuildSnapshotLocked(s);
}

void Reset() {
    State& s = GetState();
    std::lock_guard lock(s.mutex);
    s.written = 0;
    s.total_frames = 0;
    s.frames_over_16 = 0;
    s.frames_over_25 = 0;
    s.frames_over_50 = 0;
    s.worst = FrameSample{};
    for (double& v : s.hitch_peak) {
        v = 0.0;
    }
}

bool SaveReport(std::string* out_display_path) {
    Snapshot snap;
    std::vector<FrameSample> history;
    u32 seq = 0;
    {
        State& s = GetState();
        std::lock_guard lock(s.mutex);
        snap = BuildSnapshotLocked(s);
        const int count = static_cast<int>(std::min<u64>(s.written, kHistoryCapacity));
        history.reserve(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i) {
            const u64 idx = s.written - static_cast<u64>(count) + static_cast<u64>(i);
            history.push_back(s.ring[idx % kHistoryCapacity]);
        }
        seq = ++s.dump_seq;
    }

    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const std::filesystem::path dir = std::filesystem::path(exe).parent_path() / "logs";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char fname[64];
    std::snprintf(fname, sizeof(fname), "perf_profile_%02u.txt", seq);
    const std::filesystem::path path = dir / fname;

    FILE* f = _wfopen(path.c_str(), L"w");
    if (!f) {
        return false;
    }

    const FrameSample& a = snap.avg;
    const FrameSample& w = snap.worst;
    const char* t1_lbl = a.fps_cap == 60 ? ">18.5ms" : (a.fps_cap == 30 ? ">36ms" : ">16.7ms");
    const char* t2_lbl = a.fps_cap == 30 ? ">42ms" : ">25ms";
    std::fprintf(f, "=== LEGO Dimensions PC - Performance Profiler Report #%u ===\n", seq);
    std::fprintf(f, "Frames since reset: %llu (%s: %llu, %s: %llu, >50ms: %llu)\n",
                 static_cast<unsigned long long>(snap.total_frames), t1_lbl, static_cast<unsigned long long>(snap.frames_over_16),
                 t2_lbl, static_cast<unsigned long long>(snap.frames_over_25), static_cast<unsigned long long>(snap.frames_over_50));
    std::fprintf(f, "FPS: %.1f | AVG: %.2f ms | P50: %.2f ms | P95: %.2f ms | P99: %.2f ms (1%% Low: %.1f FPS) | MAX: %.2f ms\n",
                 snap.fps, snap.avg_ms, snap.p50_ms, snap.p95_ms, snap.p99_ms, snap.low1_fps, snap.max_ms);
    std::fprintf(f, "Bottleneck diagnosis: %s | RenderThread: %s\n\n", snap.bottleneck_label, a.threaded ? "ON" : "OFF");

    auto write_breakdown = [&](const char* title, const FrameSample& s) {
        const double end_total = s.end_ms[0] + s.end_ms[1] + s.end_ms[2] + s.end_ms[3] + s.end_ms[4];
        const double submit_other = std::max(0.0, s.submit_ms - (s.submit_lap[0] + s.submit_lap[1] + s.submit_lap[2] + s.submit_lap[3]));
        std::fprintf(f, "--- %s (total %.2f ms, draws=%u, passes=%u, pm4=%u, pending_tex=%u, ring=%.2f MB) ---\n",
                     title, s.total_ms, s.draws, s.passes, s.pm4_packets, s.pending_tex_draws, s.ring_bytes / (1024.0 * 1024.0));
        std::fprintf(f, "  Game CPU           : %6.2f ms\n", s.game_ms);
        std::fprintf(f, "  GNM Submit         : %6.2f ms (state %.2f, pair %.2f, geom %.2f, const %.2f, tex %.2f, queue %.2f, other %.2f)\n",
                     s.submit_ms, s.submit_lap[0], s.submit_lap[1], s.submit_sub[2], s.submit_sub[3], s.submit_sub[4], s.submit_lap[3], submit_other);
        std::fprintf(f, "  Render Thread Wait : %6.2f ms\n", s.render_wait_ms);
        std::fprintf(f, "  Frame End (total)  : %6.2f ms (readback %.2f, wait_prev %.2f, wait_tex %.2f, upload_tex %.2f, DrawFrame %.2f)\n",
                     end_total, s.end_ms[0], s.end_ms[1], s.end_ms[2], s.end_ms[3], s.end_ms[4]);
        std::fprintf(f, "    DrawFrame detail : wait_pipe %.2f, lock %.2f, fence %.2f, acquire %.2f, vk_record %.2f, vk_submit %.2f, vk_present %.2f\n",
                     s.draw_frame[0], s.draw_frame[1], s.draw_frame[2], s.draw_frame[3], s.draw_frame[4], s.draw_frame[5], s.draw_frame[6]);
        std::fprintf(f, "  GPU Hardware Total : %6.2f ms (uploads %.2f, scene %.2f, upscale/post %.2f, present/UI %.2f)\n",
                     s.gpu_ms, s.gpu_sub[0], s.gpu_sub[1], s.gpu_sub[2], s.gpu_sub[3]);
        std::fprintf(f, "  Hitch categories   :");
        bool any = false;
        for (int k = 0; k < kHitchKinds; ++k) {
            if (s.hitch_kind[k] >= 0.05) {
                std::fprintf(f, " %s=%.2f", kHitchKindNames[k], s.hitch_kind[k]);
                any = true;
            }
        }
        if (!any) std::fprintf(f, " (none)");
        std::fprintf(f, "\n  Workers (ms)       : detile=%.2f, tex=%.2f, pipe=%.2f, lock=%.2f\n\n",
                     s.worker_ms[0], s.worker_ms[1], s.worker_ms[2], s.worker_ms[3]);
    };

    write_breakdown("60-FRAME ROLLING AVERAGE", a);
    write_breakdown("WORST FRAME SINCE RESET", w);

    // Top 10 slowest frames in the 300-frame ring buffer.
    std::vector<FrameSample> slowest = history;
    std::sort(slowest.begin(), slowest.end(), [](const FrameSample& x, const FrameSample& y) { return x.total_ms > y.total_ms; });
    std::fprintf(f, "--- TOP 10 SLOWEST FRAMES (last %zu frames) ---\n", history.size());
    for (size_t i = 0; i < std::min<size_t>(10, slowest.size()); ++i) {
        const FrameSample& s = slowest[i];
        std::fprintf(f, "#%2zu frame=%llu total=%6.2f | game=%5.2f submit=%5.2f (geom=%4.2f const=%4.2f tex=%4.2f q=%4.2f) "
                        "rt_wait=%5.2f rec=%5.2f fence=%5.2f pres=%5.2f | gpu=%5.2f (scn=%4.2f ups=%4.2f) | draws=%u passes=%u\n",
                     i + 1, static_cast<unsigned long long>(s.frame_index), s.total_ms, s.game_ms, s.submit_ms, s.submit_sub[2],
                     s.submit_sub[3], s.submit_sub[4], s.submit_lap[3], s.render_wait_ms, s.draw_frame[4], s.end_ms[1] + s.draw_frame[2],
                     s.draw_frame[6], s.gpu_ms, s.gpu_sub[1], s.gpu_sub[2], s.draws, s.passes);
    }

    // Full CSV of recent frames for offline plotting / spreadsheet analysis.
    std::fprintf(f, "\n--- CSV (last %zu frames) ---\n", history.size());
    std::fprintf(f, "frame,total_ms,game_ms,submit_ms,sub_state,sub_pair,sub_geom,sub_const,sub_tex,sub_queue,"
                    "rt_wait,end_readback,end_wait_prev,end_wait_tex,end_upload_tex,df_pipe,df_lock,df_fence,df_acquire,df_record,df_submit,df_present,"
                    "gpu_ms,gpu_upload,gpu_scene,gpu_upscale,gpu_present,draws,passes,pm4_packets,pending_tex\n");
    for (const FrameSample& s : history) {
        std::fprintf(f, "%llu,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%u,%u,%u,%u\n",
                     static_cast<unsigned long long>(s.frame_index), s.total_ms, s.game_ms, s.submit_ms,
                     s.submit_lap[0], s.submit_lap[1], s.submit_sub[2], s.submit_sub[3], s.submit_sub[4], s.submit_lap[3],
                     s.render_wait_ms, s.end_ms[0], s.end_ms[1], s.end_ms[2], s.end_ms[3],
                     s.draw_frame[0], s.draw_frame[1], s.draw_frame[2], s.draw_frame[3], s.draw_frame[4], s.draw_frame[5], s.draw_frame[6],
                     s.gpu_ms, s.gpu_sub[0], s.gpu_sub[1], s.gpu_sub[2], s.gpu_sub[3],
                     s.draws, s.passes, s.pm4_packets, s.pending_tex_draws);
    }

    std::fclose(f);
    std::printf("[PROFILER] saved report -> %ls\n", path.c_str());
    std::fflush(stdout);
    if (out_display_path) {
        *out_display_path = std::string("logs/") + fname;
    }
    return true;
}

} // namespace runtime::perf_profiler
