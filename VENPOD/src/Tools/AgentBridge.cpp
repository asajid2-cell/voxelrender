#include "Tools/AgentBridge.h"

#include "Input/InputManager.h"
#include "Tools/EffectiveFlags.h"
#include "Tools/ShaderGuard.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <SDL3/SDL.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;

namespace VENPOD::Tools {
namespace {

constexpr uint64_t kInvalidFrame = ~0ull;
constexpr size_t kRingCapacity = 8192;
constexpr uint16_t kGpuSampleLagExpected = 3;        // Window::BUFFER_COUNT (kFrameCount)
constexpr uint16_t kOwnershipSampleLagExpected = 3;  // SparseVoxelGpuResources 3-slot readback
constexpr double kDefaultStallThresholdMs = 2000.0;
constexpr size_t kMaxStallEvents = 64;
constexpr size_t kMaxPerfRowsDefault = 512;

const char* WatchdogPhaseName(uint8_t phase) {
    switch (phase) {
        case kWatchPhaseMainLoop: return "main_loop";
        case kWatchPhasePrep: return "prep";
        case kWatchPhaseClipmapPrep: return "clipmap_prep";
        case kWatchPhaseFenceWait: return "fence_wait";
        case kWatchPhaseGpuTimingRead: return "gpu_timing_read";
        case kWatchPhasePostWait: return "post_wait";
        case kWatchPhasePhysics: return "physics";
        case kWatchPhaseRender: return "render";
        case kWatchPhaseEndFrame: return "end_frame";
        case kWatchPhaseCmdFinalize: return "cmd_finalize";
        case kWatchPhaseSwapBuffers: return "swap_buffers";
        case kWatchPhasePresent: return "present";
        case kWatchPhaseSignalFence: return "signal_fence";
        case kWatchPhasePostGeneration: return "post_generation";
        case kWatchPhaseInputEnd: return "input_end";
        case kWatchPhaseBridgeCommand: return "bridge_command";
        default: return "unknown";
    }
}

double QpcNow() { return static_cast<double>(SDL_GetPerformanceCounter()); }
double QpcToMs(double ticks) {
    const double freq = static_cast<double>(SDL_GetPerformanceFrequency());
    return freq > 0.0 ? ticks * 1000.0 / freq : 0.0;
}

std::string LowerCopy(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return s;
}

SDL_Keycode ParseKeyName(const std::string& raw) {
    if (raw.empty()) {
        return SDLK_UNKNOWN;
    }
    if (raw.size() == 1) {
        char c = raw[0];
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            return static_cast<SDL_Keycode>(c);
        }
    }
    const std::string l = LowerCopy(raw);
    if (l == "space") return SDLK_SPACE;
    if (l == "shift" || l == "lshift" || l == "leftshift" || l == "left shift") return SDLK_LSHIFT;
    if (l == "rshift" || l == "rightshift" || l == "right shift") return SDLK_RSHIFT;
    if (l == "ctrl" || l == "lctrl" || l == "leftctrl" || l == "left ctrl") return SDLK_LCTRL;
    if (l == "esc" || l == "escape") return SDLK_ESCAPE;
    if (l == "up") return SDLK_UP;
    if (l == "down") return SDLK_DOWN;
    if (l == "left") return SDLK_LEFT;
    if (l == "right") return SDLK_RIGHT;
    return SDL_GetKeyFromName(raw.c_str());
}

const char* JsonKeyName(SDL_Keycode key) {
    const char* name = SDL_GetKeyName(key);
    return name != nullptr ? name : "?";
}

double Percentile(std::vector<double>& v, double q) {
    if (v.empty()) {
        return 0.0;
    }
    std::sort(v.begin(), v.end());
    if (v.size() == 1) {
        return v[0];
    }
    const double pos = q * static_cast<double>(v.size() - 1);
    const size_t lo = static_cast<size_t>(std::floor(pos));
    const size_t hi = static_cast<size_t>(std::ceil(pos));
    const double frac = pos - static_cast<double>(lo);
    return v[lo] + (v[hi] - v[lo]) * frac;
}

double Mean(const std::vector<double>& v) {
    if (v.empty()) return 0.0;
    double s = 0.0;
    for (double x : v) s += x;
    return s / static_cast<double>(v.size());
}

json PoseJson(const glm::vec3& p, float yaw, float pitch, bool flight, float speed) {
    json j;
    j["pos"] = {p.x, p.y, p.z};
    j["yaw"] = yaw;
    j["pitch"] = pitch;
    j["flight"] = flight;
    j["speed"] = speed;
    return j;
}

json TelemetryToJson(const AgentFrameTelemetry& t) {
    json j;
    j["frame"] = t.frame;
    j["raw_ms"] = t.rawMs;
    j["body_ms"] = t.bodyMs;
    j["fps_smoothed"] = t.smoothedFps;
    j["fps_instant"] = t.instantFps;
    j["prep_ms"] = t.prepMs;
    j["sched_prep_ms"] = t.schedPrepMs;
    j["input_prep_ms"] = t.inputPrepMs;
    j["sparse_prep_ms"] = t.sparsePrepMs;
    j["collision_prep_ms"] = t.collisionPrepMs;
    j["sparse_req_prep_ms"] = t.sparseReqPrepMs;
    j["sparse_gen_prep_ms"] = t.sparseGenPrepMs;
    j["sparse_clipmap_prep_ms"] = t.sparseClipmapPrepMs;
    j["sparse_trim_prep_ms"] = t.sparseTrimPrepMs;
    j["fence_wait_ms"] = t.fenceWaitMs;
    j["chunk_ms"] = t.chunkMs;
    j["phys_ms"] = t.physMs;
    j["brush_ms"] = t.brushMs;
    j["render_ms"] = t.renderMs;
    j["present_ms"] = t.presentMs;
    j["post_gen_ms"] = t.postGenMs;
    j["input_end_ms"] = t.inputEndMs;
    j["post_wait_gap_ms"] = t.postWaitGapMs;
    j["pre_phys_gap_ms"] = t.prePhysGapMs;
    j["pre_render_gap_ms"] = t.preRenderGapMs;
    j["post_render_gap_ms"] = t.postRenderGapMs;
    j["sparse_post_feedback_ms"] = t.sparsePostFeedbackMs;
    j["sparse_command_begin_ms"] = t.sparseCommandBeginMs;
    j["sparse_begin_frame_ms"] = t.sparseBeginFrameMs;
    j["sparse_mid_snapshot_ms"] = t.sparseMidSnapshotMs;
    j["sparse_upload_plan_ms"] = t.sparseUploadPlanMs;
    j["sparse_brick_upload_ms"] = t.sparseBrickUploadMs;
    j["sparse_publish_ms"] = t.sparsePublishMs;
    j["sparse_mid_upload_ms"] = t.sparseMidUploadMs;
    j["sparse_stats_flush_ms"] = t.sparseStatsFlushMs;
    j["sparse_surface_extract_ms"] = t.sparseSurfaceExtractMs;
    j["sparse_surface_plan_ms"] = t.sparseSurfacePlanMs;
    j["sparse_surface_snapshot_ms"] = t.sparseSurfaceSnapshotMs;
    j["sparse_surface_stage_ms"] = t.sparseSurfaceStageMs;
    j["sparse_surface_emit_ms"] = t.sparseSurfaceEmitMs;
    j["gpu_valid"] = t.gpuValid != 0;
    j["gpu_frame_ms"] = t.gpuFrameMs;
    j["gpu_upload_ms"] = t.gpuUploadMs;
    j["gpu_pre_ms"] = t.gpuPreMs;
    j["gpu_surface_ms"] = t.gpuSurfaceMs;
    j["gpu_ray_ms"] = t.gpuRayMs;
    j["gpu_overlay_ms"] = t.gpuOverlayMs;
    j["gpu_ui_ms"] = t.gpuUiMs;
    j["camera"] = {{"pos", {t.camX, t.camY, t.camZ}}, {"yaw", t.yaw}, {"pitch", t.pitch},
                   {"flight", t.flightMode != 0}, {"speed", t.speed}};
    j["world_input_enabled"] = t.worldInputEnabled != 0;
    j["startup_held"] = t.startupHeld != 0;
    j["paused"] = t.paused != 0;
    j["parent_held_pixels"] = t.parentHeldPixels;
    j["parent_held_pct"] = t.parentHeldPct;
    j["miss_pct"] = t.missPct;
    j["unsafe_near_miss_pct"] = t.unsafeNearMissPct;
    j["terrain_pct"] = t.terrainPct;
    j["voxel_terrain_pct"] = t.voxelTerrainPct;
    j["mid_voxel_share"] = t.midVoxelShare;
    j["far_svo_share"] = t.farSvoShare;
    j["sky_share"] = t.skyShare;
    // --- aligned timing / decomposition (Slice 0 L4) ---
    j["interval_ms"] = t.intervalMs;
    j["tail_ms"] = t.tailMs;
    j["interval_valid"] = t.intervalValid != 0;
    j["end_frame_ms"] = t.endFrameMs;
    j["cmd_finalize_ms"] = t.cmdFinalizeMs;
    j["swap_buffers_ms"] = t.swapBuffersMs;
    j["signal_gen_ms"] = t.signalGenMs;
    j["post_render_ui_ms"] = t.postRenderUiMs;
    j["post_render_log_ms"] = t.postRenderLogMs;
    j["post_render_render_ms"] = t.postRenderRenderMs;
    j["post_render_other_ms"] = t.postRenderOtherMs;
    j["gpu_timing_read_ms"] = t.gpuTimingReadMs;
    j["sparse_clipmap_parent_held_ms"] = t.sparseClipmapParentHeldMs;
    j["sparse_clipmap_parent_held_ran"] = t.sparseClipmapParentHeldRan != 0;
    j["sparse_clipmap_view_probe_ms"] = t.sparseClipmapViewProbeMs;
    j["sparse_clipmap_view_probe_ran"] = t.sparseClipmapViewProbeRan != 0;
    j["sparse_clipmap_other_ms"] = t.sparseClipmapOtherMs;
    j["clip_pump_height_ms"] = t.clipPumpHeightMs;
    j["clip_pump_voxel_ms"] = t.clipPumpVoxelMs;
    j["clip_height_join_ms"] = t.clipHeightJoinMs;
    j["clip_height_worker_max_ms"] = t.clipHeightWorkerMaxMs;
    j["clip_parallel_wall_ms"] = t.clipParallelWallMs;
    j["clip_parallel_bricks"] = t.clipParallelBricks;
    j["clip_parallel_workers"] = t.clipParallelWorkers;
    j["clip_async_pending"] = t.clipAsyncPending;
    j["clip_async_applied"] = t.clipAsyncApplied;
    j["clip_async_worker_ms"] = t.clipAsyncWorkerMs;
    j["gpu_sample_lag_frames"] = t.gpuSampleLagFrames;
    j["ownership_valid"] = t.ownershipValid != 0;
    j["ownership_sample_lag_frames"] = t.ownershipSampleLagFrames;
    j["settled"] = t.settled != 0;
    j["settle"] = {
        {"gen_queued", t.settleGenQueued},
        {"upload_queued", t.settleUploadQueued},
        {"surface_queued", t.settleSurfaceQueued},
        {"resident_bricks", t.settleResidentBricks},
        {"resident_missing_surface", t.settleResidentMissingSurface},
        {"async_exact_pending", t.settleAsyncExactPending},
        {"async_surface_pending", t.settleAsyncSurfacePending},
        {"deferred_downstream", t.settleDeferredDownstream},
        {"mid_missing_voxel", t.settleMidMissingVoxel},
        {"mid_queued_voxel", t.settleMidQueuedVoxel},
        {"mid_missing_tiles", t.settleMidMissingTiles},
        {"mid_queued_tiles", t.settleMidQueuedTiles},
        {"mid_async_pending", t.settleMidAsyncPending},
    };
    j["stall"] = {
        {"flag", t.stallFlag != 0},
        {"watchdog_fired", t.stallWatchdogFired != 0},
        {"phase", t.stallPhase},
        {"phase_name", WatchdogPhaseName(t.stallPhase)},
    };
    return j;
}

}  // namespace

std::vector<AgentFrameTelemetry> CollectFromRing(const std::vector<AgentFrameTelemetry>& ring,
                                                 uint64_t lo, uint64_t hi) {
    std::vector<AgentFrameTelemetry> out;
    out.reserve(256);
    for (const auto& r : ring) {
        if (r.frame == kInvalidFrame) continue;
        if (r.frame < lo || r.frame > hi) continue;
        out.push_back(r);
    }
    std::sort(out.begin(), out.end(),
              [](const AgentFrameTelemetry& a, const AgentFrameTelemetry& b) {
                  return a.frame < b.frame;
              });
    return out;
}

json BuildPerfRangeFrom(const std::vector<AgentFrameTelemetry>& recs,
                        uint64_t reqLo, uint64_t reqHi,
                        int worstK, int spikeK, bool includeRows, int maxRows,
                        size_t ringCapacity) {
    if (recs.empty()) {
        json err;
        err["ok"] = false;
        err["error"] = "no telemetry records in frame range";
        err["range"] = {{"first_frame", reqLo}, {"last_frame", reqHi}};
        return err;
    }
    size_t validIntervals = 0, gpuValidCount = 0, ownershipValidCount = 0;
    for (const auto& r : recs) {
        if (r.intervalValid) ++validIntervals;
        if (r.gpuValid) ++gpuValidCount;
        if (r.ownershipValid) ++ownershipValidCount;
    }
    json out;
    out["ok"] = true;
    const uint64_t requestedSpan = reqHi >= reqLo ? (reqHi - reqLo + 1ull) : 0ull;
    const bool clipped =
        (ringCapacity > 0 && requestedSpan > static_cast<uint64_t>(ringCapacity)) ||
        (ringCapacity > 0 && recs.size() >= ringCapacity && reqLo < recs.front().frame);
    out["window"] = {
        {"first_frame", recs.front().frame},
        {"last_frame", recs.back().frame},
        {"frames", recs.size()},
        {"requested_first_frame", reqLo},
        {"requested_last_frame", reqHi},
        {"ring_capacity", ringCapacity},
        {"clipped", clipped},
        {"valid_interval_frames", validIntervals},
        {"gpu_valid_frames", gpuValidCount},
        {"ownership_valid_frames", ownershipValidCount},
        {"pending_frames", recs.size() - validIntervals},
    };

    auto metricAll = [&](const char* name, float AgentFrameTelemetry::* member) {
        std::vector<double> v;
        v.reserve(recs.size());
        for (const auto& r : recs) v.push_back(static_cast<double>(r.*member));
        json o;
        o["samples"] = v.size();
        o["mean"] = Mean(v);
        o["p50"] = Percentile(v, 0.50);
        o["p95"] = Percentile(v, 0.95);
        o["p99"] = Percentile(v, 0.99);
        o["max"] = *std::max_element(v.begin(), v.end());
        o["min"] = *std::min_element(v.begin(), v.end());
        out[name] = o;
    };
    auto metricWhere = [&](const char* name, float AgentFrameTelemetry::* member,
                           int filter) {
        // filter: 0 = intervalValid, 1 = gpuValid, 2 = ownershipValid
        std::vector<double> v;
        v.reserve(recs.size());
        for (const auto& r : recs) {
            const bool ok = (filter == 0) ? (r.intervalValid != 0)
                          : (filter == 1) ? (r.gpuValid != 0)
                                          : (r.ownershipValid != 0);
            if (ok) v.push_back(static_cast<double>(r.*member));
        }
        json o;
        o["samples"] = v.size();
        if (v.empty()) {
            o["mean"] = 0.0; o["p50"] = 0.0; o["p95"] = 0.0; o["p99"] = 0.0;
            o["max"] = 0.0; o["min"] = 0.0;
        } else {
            o["mean"] = Mean(v);
            o["p50"] = Percentile(v, 0.50);
            o["p95"] = Percentile(v, 0.95);
            o["p99"] = Percentile(v, 0.99);
            o["max"] = *std::max_element(v.begin(), v.end());
            o["min"] = *std::min_element(v.begin(), v.end());
        }
        out[name] = o;
    };
    auto metricU32Where = [&](const char* name, uint32_t AgentFrameTelemetry::* member) {
        std::vector<double> v;
        v.reserve(recs.size());
        for (const auto& r : recs) {
            if (r.ownershipValid) v.push_back(static_cast<double>(r.*member));
        }
        json o;
        o["samples"] = v.size();
        if (v.empty()) {
            o["mean"] = 0.0; o["p50"] = 0.0; o["p95"] = 0.0; o["p99"] = 0.0;
            o["max"] = 0.0; o["min"] = 0.0;
        } else {
            o["mean"] = Mean(v);
            o["p50"] = Percentile(v, 0.50);
            o["p95"] = Percentile(v, 0.95);
            o["p99"] = Percentile(v, 0.99);
            o["max"] = *std::max_element(v.begin(), v.end());
            o["min"] = *std::min_element(v.begin(), v.end());
        }
        out[name] = o;
    };

    metricWhere("frame_interval_ms", &AgentFrameTelemetry::intervalMs, 0);
    metricWhere("interval_ms", &AgentFrameTelemetry::intervalMs, 0);
    metricAll("raw_interval_ms_legacy", &AgentFrameTelemetry::rawMs);
    metricAll("body_ms", &AgentFrameTelemetry::bodyMs);
    metricAll("tail_ms", &AgentFrameTelemetry::tailMs);
    metricAll("fps_smoothed", &AgentFrameTelemetry::smoothedFps);
    metricAll("fps_instant", &AgentFrameTelemetry::instantFps);
    metricAll("prep_ms", &AgentFrameTelemetry::prepMs);
    metricAll("sched_prep_ms", &AgentFrameTelemetry::schedPrepMs);
    metricAll("input_prep_ms", &AgentFrameTelemetry::inputPrepMs);
    metricAll("sparse_prep_ms", &AgentFrameTelemetry::sparsePrepMs);
    metricAll("collision_prep_ms", &AgentFrameTelemetry::collisionPrepMs);
    metricAll("sparse_req_prep_ms", &AgentFrameTelemetry::sparseReqPrepMs);
    metricAll("sparse_gen_prep_ms", &AgentFrameTelemetry::sparseGenPrepMs);
    metricAll("sparse_clipmap_prep_ms", &AgentFrameTelemetry::sparseClipmapPrepMs);
    metricAll("sparse_trim_prep_ms", &AgentFrameTelemetry::sparseTrimPrepMs);
    metricAll("fence_wait_ms", &AgentFrameTelemetry::fenceWaitMs);
    metricAll("chunk_ms", &AgentFrameTelemetry::chunkMs);
    metricAll("phys_ms", &AgentFrameTelemetry::physMs);
    metricAll("brush_ms", &AgentFrameTelemetry::brushMs);
    metricAll("render_ms", &AgentFrameTelemetry::renderMs);
    metricAll("present_ms", &AgentFrameTelemetry::presentMs);
    metricAll("post_gen_ms", &AgentFrameTelemetry::postGenMs);
    metricAll("input_end_ms", &AgentFrameTelemetry::inputEndMs);
    metricAll("post_wait_gap_ms", &AgentFrameTelemetry::postWaitGapMs);
    metricAll("pre_phys_gap_ms", &AgentFrameTelemetry::prePhysGapMs);
    metricAll("pre_render_gap_ms", &AgentFrameTelemetry::preRenderGapMs);
    metricAll("post_render_gap_ms", &AgentFrameTelemetry::postRenderGapMs);
    metricAll("sparse_post_feedback_ms", &AgentFrameTelemetry::sparsePostFeedbackMs);
    metricAll("sparse_command_begin_ms", &AgentFrameTelemetry::sparseCommandBeginMs);
    metricAll("sparse_begin_frame_ms", &AgentFrameTelemetry::sparseBeginFrameMs);
    metricAll("sparse_mid_snapshot_ms", &AgentFrameTelemetry::sparseMidSnapshotMs);
    metricAll("sparse_upload_plan_ms", &AgentFrameTelemetry::sparseUploadPlanMs);
    metricAll("sparse_brick_upload_ms", &AgentFrameTelemetry::sparseBrickUploadMs);
    metricAll("sparse_publish_ms", &AgentFrameTelemetry::sparsePublishMs);
    metricAll("sparse_mid_upload_ms", &AgentFrameTelemetry::sparseMidUploadMs);
    metricAll("sparse_stats_flush_ms", &AgentFrameTelemetry::sparseStatsFlushMs);
    metricAll("sparse_surface_extract_ms", &AgentFrameTelemetry::sparseSurfaceExtractMs);
    metricAll("sparse_surface_plan_ms", &AgentFrameTelemetry::sparseSurfacePlanMs);
    metricAll("sparse_surface_snapshot_ms", &AgentFrameTelemetry::sparseSurfaceSnapshotMs);
    metricAll("sparse_surface_stage_ms", &AgentFrameTelemetry::sparseSurfaceStageMs);
    metricAll("sparse_surface_emit_ms", &AgentFrameTelemetry::sparseSurfaceEmitMs);
    metricAll("end_frame_ms", &AgentFrameTelemetry::endFrameMs);
    metricAll("cmd_finalize_ms", &AgentFrameTelemetry::cmdFinalizeMs);
    metricAll("swap_buffers_ms", &AgentFrameTelemetry::swapBuffersMs);
    metricAll("signal_gen_ms", &AgentFrameTelemetry::signalGenMs);
    metricAll("post_render_ui_ms", &AgentFrameTelemetry::postRenderUiMs);
    metricAll("post_render_log_ms", &AgentFrameTelemetry::postRenderLogMs);
    metricAll("post_render_render_ms", &AgentFrameTelemetry::postRenderRenderMs);
    metricAll("post_render_other_ms", &AgentFrameTelemetry::postRenderOtherMs);
    metricAll("gpu_timing_read_ms", &AgentFrameTelemetry::gpuTimingReadMs);
    metricAll("sparse_clipmap_parent_held_ms", &AgentFrameTelemetry::sparseClipmapParentHeldMs);
    metricAll("sparse_clipmap_view_probe_ms", &AgentFrameTelemetry::sparseClipmapViewProbeMs);
    metricAll("sparse_clipmap_other_ms", &AgentFrameTelemetry::sparseClipmapOtherMs);
    metricAll("clip_pump_height_ms", &AgentFrameTelemetry::clipPumpHeightMs);
    metricAll("clip_pump_voxel_ms", &AgentFrameTelemetry::clipPumpVoxelMs);
    metricAll("clip_height_join_ms", &AgentFrameTelemetry::clipHeightJoinMs);
    metricAll("clip_height_worker_max_ms", &AgentFrameTelemetry::clipHeightWorkerMaxMs);
    metricAll("clip_parallel_wall_ms", &AgentFrameTelemetry::clipParallelWallMs);
    metricAll("clip_async_worker_ms", &AgentFrameTelemetry::clipAsyncWorkerMs);

    metricWhere("gpu_frame_ms", &AgentFrameTelemetry::gpuFrameMs, 1);
    metricWhere("gpu_upload_ms", &AgentFrameTelemetry::gpuUploadMs, 1);
    metricWhere("gpu_pre_ms", &AgentFrameTelemetry::gpuPreMs, 1);
    metricWhere("gpu_surface_ms", &AgentFrameTelemetry::gpuSurfaceMs, 1);
    metricWhere("gpu_ray_ms", &AgentFrameTelemetry::gpuRayMs, 1);
    metricWhere("gpu_overlay_ms", &AgentFrameTelemetry::gpuOverlayMs, 1);
    metricWhere("gpu_ui_ms", &AgentFrameTelemetry::gpuUiMs, 1);

    // Over-budget counts on the aligned interval.
    size_t over16 = 0, over25 = 0, over33 = 0, over50 = 0, over100 = 0, over2000 = 0;
    size_t evaluated = 0;
    for (const auto& r : recs) {
        if (!r.intervalValid) continue;
        ++evaluated;
        const float ms = r.intervalMs;
        if (ms > 16.7f) ++over16;
        if (ms > 25.0f) ++over25;
        if (ms > 33.3f) ++over33;
        if (ms > 50.0f) ++over50;
        if (ms > 100.0f) ++over100;
        if (ms > 2000.0f) ++over2000;
    }
    out["over_budget"] = {{"over_16_7ms", over16},
                          {"over_25ms", over25},
                          {"over_33_3ms", over33},
                          {"over_50ms", over50},
                          {"over_100ms", over100},
                          {"over_2000ms", over2000},
                          {"evaluated_frames", evaluated}};

    metricU32Where("parent_held_pixels", &AgentFrameTelemetry::parentHeldPixels);
    metricU32Where("parent_held_pct", &AgentFrameTelemetry::parentHeldPct);
    metricU32Where("miss_pct", &AgentFrameTelemetry::missPct);
    metricU32Where("unsafe_near_miss_pct", &AgentFrameTelemetry::unsafeNearMissPct);
    metricU32Where("terrain_pct", &AgentFrameTelemetry::terrainPct);
    metricU32Where("voxel_terrain_pct", &AgentFrameTelemetry::voxelTerrainPct);

    // Worst frames on the aligned interval (fallback: raw legacy ordering).
    std::vector<const AgentFrameTelemetry*> candidates;
    for (const auto& r : recs) if (r.intervalValid) candidates.push_back(&r);
    const char* basis = "interval_ms";
    if (candidates.empty()) {
        basis = "raw_ms_legacy";
        for (const auto& r : recs) candidates.push_back(&r);
    }
    if (basis[0] == 'i') {
        std::sort(candidates.begin(), candidates.end(),
                  [](const AgentFrameTelemetry* a, const AgentFrameTelemetry* b) {
                      return a->intervalMs > b->intervalMs;
                  });
    } else {
        std::sort(candidates.begin(), candidates.end(),
                  [](const AgentFrameTelemetry* a, const AgentFrameTelemetry* b) {
                      return a->rawMs > b->rawMs;
                  });
    }
    out["worst_frames_basis"] = basis;
    out["worst_frames_examined"] = candidates.size();
    json worst = json::array();
    const int k = std::clamp(worstK, 0, 32);
    for (int i = 0; i < k && i < static_cast<int>(candidates.size()); ++i) {
        worst.push_back(TelemetryToJson(*candidates[static_cast<size_t>(i)]));
    }
    out["worst_frames"] = worst;

    // Dedicated >33.3 ms spike traces (full CPU breakdown per spike frame).
    std::vector<const AgentFrameTelemetry*> spikes;
    for (const auto& r : recs) {
        if (r.intervalValid && r.intervalMs > 33.3f) spikes.push_back(&r);
    }
    std::sort(spikes.begin(), spikes.end(),
              [](const AgentFrameTelemetry* a, const AgentFrameTelemetry* b) {
                  return a->intervalMs > b->intervalMs;
              });
    out["spike_frames_total"] = spikes.size();
    json spikeArr = json::array();
    const int sk = std::clamp(spikeK, 0, 64);
    for (int i = 0; i < sk && i < static_cast<int>(spikes.size()); ++i) {
        spikeArr.push_back(TelemetryToJson(*spikes[static_cast<size_t>(i)]));
    }
    out["spike_frames"] = spikeArr;

    if (includeRows) {
        const int lim = std::clamp(maxRows, 1, 4096);
        json rows = json::array();
        for (int i = 0; i < lim && i < static_cast<int>(recs.size()); ++i) {
            rows.push_back(TelemetryToJson(recs[static_cast<size_t>(i)]));
        }
        out["rows"] = rows;
        out["rows_truncated"] = recs.size() > static_cast<size_t>(lim);
    }

    // Camera travel over the window (unchanged semantics).
    json motion;
    const auto& a = recs.front();
    const auto& b = recs.back();
    motion["start_pos"] = {a.camX, a.camY, a.camZ};
    motion["end_pos"] = {b.camX, b.camY, b.camZ};
    const float dx = b.camX - a.camX;
    const float dy = b.camY - a.camY;
    const float dz = b.camZ - a.camZ;
    motion["delta"] = {dx, dy, dz};
    motion["horizontal_distance"] = std::sqrt(dx * dx + dz * dz);
    out["motion"] = motion;
    return out;
}

struct AgentBridge::Impl {
    bool m_enabled = false;
    uint16_t m_port = 47820;
    std::string m_token;
    std::atomic<bool> m_stop{false};
    std::thread m_ioThread;
    SOCKET m_listenSocket = INVALID_SOCKET;

    AgentBridgeDeps m_deps;

    // ---- command mailbox (IO thread -> main thread) -------------------------
    std::mutex m_cmdMutex;
    std::condition_variable m_cmdCv;
    bool m_cmdPending = false;
    bool m_cmdDone = false;
    json m_cmd;
    json m_cmdResponse;
    std::atomic<bool> m_hasPending{false};

    // ---- shared telemetry (written each frame by main thread) --------------
    mutable std::mutex m_dataMutex;
    std::vector<AgentFrameTelemetry> m_ring;
    bool m_hasLast = false;
    AgentFrameTelemetry m_last;
    bool m_snapWorldReady = false;
    bool m_snapFarSvoOn = false;
    std::string m_snapFarSvoState;
    std::atomic<bool> m_runActiveAtomic{false};

    // ---- aligned patches / settle / provenance ----
    AgentOwnershipSample m_lastOwnership;
    uint32_t m_settledStreak = 0;
    std::string m_shaderGuardJson;   // guarded by m_dataMutex
    json m_envRawJson = json::object();  // built once at Initialize (no secrets)
    std::string m_exitReportPath;

    // ---- exit timing ----
    uint64_t m_exitRequestedQpc = 0;
    uint64_t m_exitRequestedFrame = 0;
    bool m_exitRequested = false;
    double m_bridgeShutdownMs = 0.0;
    double m_portClosedMs = 0.0;
    bool m_portSocketClosed = false;
    bool m_wsacleanupDone = false;

    // ---- stall watchdog ----
    bool m_watchEnabled = false;
    double m_stallThresholdMs = kDefaultStallThresholdMs;
    bool m_debugStallCommands = false;
    std::thread m_watchThread;
    std::atomic<bool> m_watchStop{false};
    std::atomic<uint64_t> m_watchFrame{kInvalidFrame};
    std::atomic<uint64_t> m_watchFrameStartQpc{0};
    std::atomic<uint8_t> m_watchPhase{static_cast<uint8_t>(kWatchPhaseMainLoop)};
    std::atomic<bool> m_watchFired{false};
    std::atomic<uint64_t> m_watchGpuWait{0};
    std::atomic<float> m_watchCamX{0.0f};
    std::atomic<float> m_watchCamY{0.0f};
    std::atomic<float> m_watchCamZ{0.0f};
    std::atomic<float> m_watchYaw{0.0f};
    std::atomic<float> m_watchPitch{0.0f};
    std::mutex m_stallMutex;
    json m_stallEvents = json::array();
    uint32_t m_stallCount = 0;
    std::mutex m_stallLogMutex;
    std::string m_stallLogPath;      // resolved lazily on first event

    // ---- injected input (main thread only) ---------------------------------
    bool m_injectActive = false;
    uint64_t m_injectUntilFrame = kInvalidFrame;
    float m_inputDx = 0.0f;
    float m_inputDy = 0.0f;

    // ---- run state machine (main thread only) ------------------------------
    enum class RunPhase { Idle, SettleWait, Driving };
    struct RunConfig {
        int frames = 0;
        int settleFrames = 30;
        int readyTimeoutFrames = 1800;
        float fixedDtMs = 16.6667f;
        float speed = 50.0f;
        bool speedSpecified = false;
        bool flightSpecified = false;
        bool flight = false;
        std::vector<SDL_Keycode> keys;
        float mouseDx = 0.0f;
        float mouseDy = 0.0f;
    };
    RunPhase m_runPhase = RunPhase::Idle;
    RunConfig m_runCfg;
    float m_prevSpeed = 50.0f;
    int m_runReadyWaited = 0;
    int m_runSettleFramesDone = 0;
    int m_runDriveFramesDone = 0;
    uint64_t m_runDriveStartFrame = 0;
    glm::vec3 m_runStartPos{0.0f};
    float m_runStartYaw = 0.0f;
    float m_runStartPitch = 0.0f;
    uint64_t m_runIdCounter = 0;

    bool m_fixedDtActive = false;
    float m_fixedDtSeconds = 1.0f / 60.0f;

    // ---- helpers ------------------------------------------------------------
    Input::InputManager* InputMgr() const {
        return static_cast<Input::InputManager*>(m_deps.inputManager);
    }

    void ClearInjected() {
        if (Input::InputManager* im = InputMgr()) {
            im->ClearInjectedKeys();
            im->SetInjectedMouseDelta(glm::vec2(0.0f));
        }
        m_injectActive = false;
        m_injectUntilFrame = kInvalidFrame;
    }

    void Complete(json resp) {
        {
            std::lock_guard<std::mutex> lock(m_cmdMutex);
            m_cmdResponse = std::move(resp);
            m_cmdDone = true;
        }
        m_cmdCv.notify_all();
    }

    json ApplyPose(const json& cmd, bool& changed, std::string& err) {
        changed = false;
        const json* src = &cmd;
        if (cmd.contains("camera") && cmd["camera"].is_object()) {
            src = &cmd["camera"];
        }
        if (m_deps.cameraPos == nullptr) {
            err = "camera state unavailable";
            return json{{"ok", false}, {"error", err}};
        }
        auto readF = [&](const char* key, float& out) -> bool {
            if (src->contains(key) && (*src)[key].is_number()) {
                out = (*src)[key].get<float>();
                return true;
            }
            return false;
        };
        glm::vec3 pos = *m_deps.cameraPos;
        float x = pos.x, y = pos.y, z = pos.z;
        bool hasX = readF("x", x);
        bool hasY = readF("y", y);
        bool hasZ = readF("z", z);
        if (hasX || hasY || hasZ) {
            if (src != &cmd) {
                // Allow a partial camera object too.
            }
            *m_deps.cameraPos = glm::vec3(x, y, z);
            if (m_deps.lastPhysicsSchedulerCameraWorld) {
                *m_deps.lastPhysicsSchedulerCameraWorld = *m_deps.cameraPos;
            }
            if (m_deps.lastSparseResidencyCameraWorld) {
                *m_deps.lastSparseResidencyCameraWorld = *m_deps.cameraPos;
            }
            if (m_deps.cameraVelocityY) *m_deps.cameraVelocityY = 0.0f;
            changed = true;
        }
        float yaw = m_deps.cameraYaw ? *m_deps.cameraYaw : 0.0f;
        float pitch = m_deps.cameraPitch ? *m_deps.cameraPitch : 0.0f;
        if (readF("yaw", yaw) && m_deps.cameraYaw) {
            *m_deps.cameraYaw = yaw;
            if (m_deps.lastSparseResidencyCameraYaw) *m_deps.lastSparseResidencyCameraYaw = yaw;
            changed = true;
        }
        if (readF("pitch", pitch) && m_deps.cameraPitch) {
            *m_deps.cameraPitch = pitch;
            if (m_deps.lastSparseResidencyCameraPitch) *m_deps.lastSparseResidencyCameraPitch = pitch;
            changed = true;
        }
        if (src->contains("flight") && (*src)["flight"].is_boolean() && m_deps.flightMode) {
            *m_deps.flightMode = (*src)["flight"].get<bool>();
            changed = true;
        }
        float speed = 0.0f;
        if (readF("speed", speed) && m_deps.cameraSpeed) {
            if (speed > 0.0f && speed < 10000.0f) {
                *m_deps.cameraSpeed = speed;
                changed = true;
            }
        }
        if (m_deps.lastSparseResidencyCameraWorld) {
            *m_deps.lastSparseResidencyCameraWorld = *m_deps.cameraPos;
        }
        if (m_deps.lastPhysicsSchedulerCameraWorld) {
            *m_deps.lastPhysicsSchedulerCameraWorld = *m_deps.cameraPos;
        }
        return json{{"ok", true}};
    }

    json BuildEffectiveFlagsJson() {
        json eff = json::object();
        eff["env_raw"] = m_envRawJson;
        json resolved = json::object();
        json conflicts = json::array();
        for (const auto& e : EffectiveFlags::Instance().Snapshot()) {
            json o;
            o["type"] = e.type;
            o["raw_env"] = e.rawEnv;
            o["env_set"] = e.envSet;
            o["parsed_ok"] = e.parsedOk;
            o["default"] = e.defaultValue;
            o["resolved"] = e.resolved;
            o["effective"] = e.effective.empty() ? e.resolved : e.effective;
            o["reads"] = e.reads;
            if (e.defaultsSeen.size() > 1) {
                o["conflicting_defaults"] = e.defaultsSeen;
                conflicts.push_back(e.name);
            }
            resolved[e.name] = o;
        }
        eff["resolved"] = resolved;
        eff["conflicts"] = conflicts;
        return eff;
    }

    json StateJson() {
        AgentFrameTelemetry t;
        bool has = false;
        bool worldReady = false;
        bool farSvoOn = false;
        std::string farSvoState;
        uint32_t settledStreak = 0;
        AgentOwnershipSample latestOwnership;
        std::string shaderGuardJson;
        {
            std::lock_guard<std::mutex> lock(m_dataMutex);
            has = m_hasLast;
            t = m_last;
            worldReady = m_snapWorldReady;
            farSvoOn = m_snapFarSvoOn;
            farSvoState = m_snapFarSvoState;
            settledStreak = m_settledStreak;
            latestOwnership = m_lastOwnership;
            shaderGuardJson = m_shaderGuardJson;
        }
        json stallEvents;
        uint32_t stallCount = 0;
        {
            std::lock_guard<std::mutex> lock(m_stallMutex);
            stallEvents = m_stallEvents;
            stallCount = m_stallCount;
        }
        json j;
        j["ok"] = true;
        j["frame"] = has ? t.frame : 0ull;
        j["has_telemetry"] = has;
        j["camera"] = {{"pos", {t.camX, t.camY, t.camZ}}, {"yaw", t.yaw}, {"pitch", t.pitch},
                       {"flight", t.flightMode != 0}, {"speed", t.speed}};
        j["paused"] = t.paused != 0;
        j["world_input_enabled"] = t.worldInputEnabled != 0;
        j["startup_held"] = t.startupHeld != 0;
        j["world_ready"] = worldReady;
        j["far_svo"] = farSvoOn;
        j["far_svo_state"] = farSvoState;
        j["run_active"] = m_runActiveAtomic.load();
        j["bridge"] = {{"port", m_port}, {"token_required", !m_token.empty()}};
        j["bridge"]["exit_report_path"] = m_exitReportPath;

        j["settle"] = {
            {"settled", t.settled != 0},
            {"settled_frames", settledStreak},
            {"world_ready", worldReady},
            {"startup_held", t.startupHeld != 0},
            {"paused", t.paused != 0},
            {"world_input_enabled", t.worldInputEnabled != 0},
            {"far_svo_state", farSvoState},
            {"counters", {
                {"gen_queued", t.settleGenQueued},
                {"upload_queued", t.settleUploadQueued},
                {"surface_queued", t.settleSurfaceQueued},
                {"resident_bricks", t.settleResidentBricks},
                {"resident_missing_surface", t.settleResidentMissingSurface},
                {"async_exact_pending", t.settleAsyncExactPending},
                {"async_surface_pending", t.settleAsyncSurfacePending},
                {"deferred_downstream", t.settleDeferredDownstream},
                {"mid_missing_voxel", t.settleMidMissingVoxel},
                {"mid_queued_voxel", t.settleMidQueuedVoxel},
                {"mid_missing_tiles", t.settleMidMissingTiles},
                {"mid_queued_tiles", t.settleMidQueuedTiles},
                {"mid_async_pending", t.settleMidAsyncPending},
            }},
        };
        j["effective_flags"] = BuildEffectiveFlagsJson();
        if (!shaderGuardJson.empty()) {
            try {
                j["shaders"] = json::parse(shaderGuardJson);
            } catch (...) {
                j["shaders"] = json{{"error", "unparseable shader guard json"}};
            }
        } else {
            j["shaders"] = nullptr;
        }
        j["stall_watchdog"] = {
            {"enabled", m_watchEnabled},
            {"threshold_ms", m_stallThresholdMs},
            {"stall_count", stallCount},
            {"events", stallEvents},
        };
        j["timing"] = {
            {"interval_patch_lag_frames", 1},
            {"gpu_sample_lag_frames_expected", kGpuSampleLagExpected},
            {"ownership_sample_lag_frames_expected", kOwnershipSampleLagExpected},
        };
        j["ownership_latest"] = {
            {"valid", latestOwnership.valid != 0},
            {"parent_held_pixels", latestOwnership.parentHeldPixels},
            {"parent_held_pct", latestOwnership.parentHeldPct},
            {"miss_pct", latestOwnership.missPct},
            {"unsafe_near_miss_pct", latestOwnership.unsafeNearMissPct},
            {"terrain_pct", latestOwnership.terrainPct},
            {"voxel_terrain_pct", latestOwnership.voxelTerrainPct},
            {"mid_voxel_share", latestOwnership.midVoxelShare},
            {"far_svo_share", latestOwnership.farSvoShare},
            {"sky_share", latestOwnership.skyShare},
        };
        return j;
    }

    std::vector<AgentFrameTelemetry> CollectRange(uint64_t lo, uint64_t hi) {
        std::vector<AgentFrameTelemetry> out;
        std::lock_guard<std::mutex> lock(m_dataMutex);
        out.reserve(256);
        for (const auto& r : m_ring) {
            if (r.frame == kInvalidFrame) continue;
            if (r.frame < lo || r.frame > hi) continue;
            out.push_back(r);
        }
        std::sort(out.begin(), out.end(),
                  [](const AgentFrameTelemetry& a, const AgentFrameTelemetry& b) {
                      return a.frame < b.frame;
                  });
        return out;
    }

    json BuildPerfRange(uint64_t lo, uint64_t hi, int worstK, int spikeK = 24,
                        bool includeRows = false, int maxRows = static_cast<int>(kMaxPerfRowsDefault)) {
        std::vector<AgentFrameTelemetry> recs = CollectRange(lo, hi);
        return BuildPerfRangeFrom(recs, lo, hi, worstK, spikeK, includeRows, maxRows,
                                  kRingCapacity);
    }

    json BuildPerfRangeLegacyUnused(uint64_t lo, uint64_t hi, int worstK) {
        std::vector<AgentFrameTelemetry> recs = CollectRange(lo, hi);
        if (recs.empty()) {
            return json{{"ok", false},
                        {"error", "no telemetry records in frame range"},
                        {"range", {{"first_frame", lo}, {"last_frame", hi}}}};
        }
        json out;
        out["ok"] = true;
        out["window"] = {{"first_frame", recs.front().frame},
                         {"last_frame", recs.back().frame},
                         {"frames", recs.size()}};

        auto metric = [&](const char* name, float AgentFrameTelemetry::* member) {
            std::vector<double> v;
            v.reserve(recs.size());
            for (const auto& r : recs) v.push_back(static_cast<double>(r.*member));
            json o;
            o["mean"] = Mean(v);
            o["p50"] = Percentile(v, 0.50);
            o["p95"] = Percentile(v, 0.95);
            o["p99"] = Percentile(v, 0.99);
            o["max"] = *std::max_element(v.begin(), v.end());
            o["min"] = *std::min_element(v.begin(), v.end());
            out[name] = o;
        };

        metric("frame_interval_ms", &AgentFrameTelemetry::rawMs);
        metric("body_ms", &AgentFrameTelemetry::bodyMs);
        metric("fps_smoothed", &AgentFrameTelemetry::smoothedFps);
        metric("fps_instant", &AgentFrameTelemetry::instantFps);
        metric("prep_ms", &AgentFrameTelemetry::prepMs);
        metric("sched_prep_ms", &AgentFrameTelemetry::schedPrepMs);
        metric("input_prep_ms", &AgentFrameTelemetry::inputPrepMs);
        metric("sparse_prep_ms", &AgentFrameTelemetry::sparsePrepMs);
        metric("collision_prep_ms", &AgentFrameTelemetry::collisionPrepMs);
        metric("sparse_req_prep_ms", &AgentFrameTelemetry::sparseReqPrepMs);
        metric("sparse_gen_prep_ms", &AgentFrameTelemetry::sparseGenPrepMs);
        metric("sparse_clipmap_prep_ms", &AgentFrameTelemetry::sparseClipmapPrepMs);
        metric("sparse_trim_prep_ms", &AgentFrameTelemetry::sparseTrimPrepMs);
        metric("fence_wait_ms", &AgentFrameTelemetry::fenceWaitMs);
        metric("chunk_ms", &AgentFrameTelemetry::chunkMs);
        metric("phys_ms", &AgentFrameTelemetry::physMs);
        metric("brush_ms", &AgentFrameTelemetry::brushMs);
        metric("render_ms", &AgentFrameTelemetry::renderMs);
        metric("present_ms", &AgentFrameTelemetry::presentMs);
        metric("post_gen_ms", &AgentFrameTelemetry::postGenMs);
        metric("input_end_ms", &AgentFrameTelemetry::inputEndMs);
        metric("post_wait_gap_ms", &AgentFrameTelemetry::postWaitGapMs);
        metric("pre_phys_gap_ms", &AgentFrameTelemetry::prePhysGapMs);
        metric("pre_render_gap_ms", &AgentFrameTelemetry::preRenderGapMs);
        metric("post_render_gap_ms", &AgentFrameTelemetry::postRenderGapMs);
        metric("sparse_post_feedback_ms", &AgentFrameTelemetry::sparsePostFeedbackMs);
        metric("sparse_command_begin_ms", &AgentFrameTelemetry::sparseCommandBeginMs);
        metric("sparse_begin_frame_ms", &AgentFrameTelemetry::sparseBeginFrameMs);
        metric("sparse_mid_snapshot_ms", &AgentFrameTelemetry::sparseMidSnapshotMs);
        metric("sparse_upload_plan_ms", &AgentFrameTelemetry::sparseUploadPlanMs);
        metric("sparse_brick_upload_ms", &AgentFrameTelemetry::sparseBrickUploadMs);
        metric("sparse_publish_ms", &AgentFrameTelemetry::sparsePublishMs);
        metric("sparse_mid_upload_ms", &AgentFrameTelemetry::sparseMidUploadMs);
        metric("sparse_stats_flush_ms", &AgentFrameTelemetry::sparseStatsFlushMs);
        metric("sparse_surface_extract_ms", &AgentFrameTelemetry::sparseSurfaceExtractMs);
        metric("sparse_surface_plan_ms", &AgentFrameTelemetry::sparseSurfacePlanMs);
        metric("sparse_surface_snapshot_ms", &AgentFrameTelemetry::sparseSurfaceSnapshotMs);
        metric("sparse_surface_stage_ms", &AgentFrameTelemetry::sparseSurfaceStageMs);
        metric("sparse_surface_emit_ms", &AgentFrameTelemetry::sparseSurfaceEmitMs);
        metric("gpu_frame_ms", &AgentFrameTelemetry::gpuFrameMs);
        metric("gpu_upload_ms", &AgentFrameTelemetry::gpuUploadMs);
        metric("gpu_pre_ms", &AgentFrameTelemetry::gpuPreMs);
        metric("gpu_surface_ms", &AgentFrameTelemetry::gpuSurfaceMs);
        metric("gpu_ray_ms", &AgentFrameTelemetry::gpuRayMs);
        metric("gpu_overlay_ms", &AgentFrameTelemetry::gpuOverlayMs);
        metric("gpu_ui_ms", &AgentFrameTelemetry::gpuUiMs);

        // Over-budget frame counts.
        size_t over16 = 0, over25 = 0, over33 = 0, over50 = 0, over100 = 0;
        for (const auto& r : recs) {
            if (r.rawMs > 16.7f) ++over16;
            if (r.rawMs > 25.0f) ++over25;
            if (r.rawMs > 33.3f) ++over33;
            if (r.rawMs > 50.0f) ++over50;
            if (r.rawMs > 100.0f) ++over100;
        }
        out["over_budget"] = {{"over_16_7ms", over16},
                              {"over_25ms", over25},
                              {"over_33_3ms", over33},
                              {"over_50ms", over50},
                              {"over_100ms", over100}};

        auto metricU32 = [&](const char* name, uint32_t AgentFrameTelemetry::* member) {
            std::vector<double> v;
            v.reserve(recs.size());
            for (const auto& r : recs) v.push_back(static_cast<double>(r.*member));
            json o;
            o["mean"] = Mean(v);
            o["p50"] = Percentile(v, 0.50);
            o["p95"] = Percentile(v, 0.95);
            o["max"] = *std::max_element(v.begin(), v.end());
            out[name] = o;
        };
        metricU32("parent_held_pixels", &AgentFrameTelemetry::parentHeldPixels);
        metricU32("parent_held_pct", &AgentFrameTelemetry::parentHeldPct);
        metricU32("miss_pct", &AgentFrameTelemetry::missPct);
        metricU32("unsafe_near_miss_pct", &AgentFrameTelemetry::unsafeNearMissPct);
        metricU32("terrain_pct", &AgentFrameTelemetry::terrainPct);
        metricU32("voxel_terrain_pct", &AgentFrameTelemetry::voxelTerrainPct);

        // Worst frames by frame interval.
        std::vector<AgentFrameTelemetry> sorted = recs;
        std::sort(sorted.begin(), sorted.end(),
                  [](const AgentFrameTelemetry& a, const AgentFrameTelemetry& b) {
                      return a.rawMs > b.rawMs;
                  });
        json worst = json::array();
        const int k = std::clamp(worstK, 0, 32);
        for (int i = 0; i < k && i < static_cast<int>(sorted.size()); ++i) {
            worst.push_back(TelemetryToJson(sorted[static_cast<size_t>(i)]));
        }
        out["worst_frames"] = worst;

        // Camera travel over the window.
        json motion;
        const auto& a = recs.front();
        const auto& b = recs.back();
        motion["start_pos"] = {a.camX, a.camY, a.camZ};
        motion["end_pos"] = {b.camX, b.camY, b.camZ};
        const float dx = b.camX - a.camX;
        const float dy = b.camY - a.camY;
        const float dz = b.camZ - a.camZ;
        motion["delta"] = {dx, dy, dz};
        motion["horizontal_distance"] = std::sqrt(dx * dx + dz * dz);
        out["motion"] = motion;
        return out;
    }

    json BuildPerf(const json& cmd) {
        uint64_t lastFrame = 0;
        bool has = false;
        {
            std::lock_guard<std::mutex> lock(m_dataMutex);
            has = m_hasLast;
            lastFrame = m_last.frame;
        }
        if (!has) {
            return json{{"ok", false}, {"error", "no telemetry yet"}};
        }
        uint64_t lo = 0;
        uint64_t hi = lastFrame;
        if (cmd.contains("since_frame") && cmd["since_frame"].is_number_unsigned()) {
            lo = cmd["since_frame"].get<uint64_t>();
            if (cmd.contains("until_frame") && cmd["until_frame"].is_number_unsigned()) {
                hi = cmd["until_frame"].get<uint64_t>();
            }
        } else if (cmd.contains("last_n") && cmd["last_n"].is_number_integer()) {
            const int64_t n = std::max<int64_t>(1, cmd["last_n"].get<int64_t>());
            lo = lastFrame >= static_cast<uint64_t>(n - 1) ? lastFrame - static_cast<uint64_t>(n - 1) : 0;
        } else {
            lo = lastFrame >= 119 ? lastFrame - 119 : 0;
        }
        if (hi < lo) std::swap(lo, hi);
        const int worstK = cmd.value("worst_k", 5);
        const int spikeK = cmd.value("spike_k", 24);
        const bool includeRows = cmd.value("include_rows", false);
        const int maxRows = cmd.value("max_rows", static_cast<int>(kMaxPerfRowsDefault));
        return BuildPerfRange(lo, hi, worstK, spikeK, includeRows, maxRows);
    }

    json HandleLine(const std::string& line) {
        json cmd;
        try {
            cmd = json::parse(line);
        } catch (...) {
            return json{{"ok", false}, {"error", "invalid json"}};
        }
        if (!cmd.is_object()) {
            return json{{"ok", false}, {"error", "command must be a json object"}};
        }
        if (!m_token.empty() && cmd.value("token", std::string()) != m_token) {
            return json{{"ok", false}, {"error", "unauthorized"}};
        }
        const std::string op = cmd.value("cmd", cmd.value("op", std::string()));
        if (op == "state" || op == "status") {
            return StateJson();
        }
        if (op == "perf") {
            return BuildPerf(cmd);
        }
        if (op == "selftest") {
            return RunSelfTest();
        }
        if (op == "help") {
            return json{{"ok", true},
                        {"commands", {"state", "camera", "input", "clear_input", "run", "perf",
                                      "selftest", "debug_stall", "pause", "resume", "exit"}}};
        }
        if (op == "camera" || op == "input" || op == "clear_input" || op == "run" ||
            op == "pause" || op == "resume" || op == "exit" || op == "debug_stall") {
            return SubmitToMain(cmd, op == "run" ? 1800 : 30);
        }
        return json{{"ok", false}, {"error", "unknown cmd '" + op + "'"}};
    }

    json SubmitToMain(const json& cmd, int timeoutSecs) {
        {
            std::lock_guard<std::mutex> lock(m_cmdMutex);
            m_cmd = cmd;
            m_cmdPending = true;
            m_cmdDone = false;
            m_hasPending.store(true);
        }
        json resp;
        {
            std::unique_lock<std::mutex> lock(m_cmdMutex);
            m_cmdCv.wait_for(lock, std::chrono::seconds(timeoutSecs),
                             [this] { return m_cmdDone || m_stop.load(); });
            if (!m_cmdDone) {
                return json{{"ok", false}, {"error", "main thread command timeout"}};
            }
            resp = m_cmdResponse;
            m_cmdDone = false;
        }
        const std::string op = cmd.value("cmd", cmd.value("op", std::string()));
        if (op == "run" && resp.value("ok", false) && resp.contains("start_frame") &&
            resp.contains("end_frame")) {
            const uint64_t lo = resp["start_frame"].get<uint64_t>();
            const uint64_t hi = resp["end_frame"].get<uint64_t>();
            resp["perf"] = BuildPerfRange(lo, hi, cmd.value("worst_k", 5),
                                          cmd.value("spike_k", 24), false, 0);
        }
        return resp;
    }

    void HandleMainCommand(const json& cmd) {
        const std::string op = cmd.value("cmd", cmd.value("op", std::string()));
        const uint64_t frame = m_deps.frameCount ? *m_deps.frameCount : 0ull;
        if (op == "camera") {
            bool changed = false;
            std::string err;
            json resp = ApplyPose(cmd, changed, err);
            resp["frame"] = frame;
            Complete(resp);
            return;
        }
        if (op == "clear_input") {
            if (m_runPhase != RunPhase::Idle) {
                Complete(json{{"ok", false}, {"error", "run active"}});
                return;
            }
            ClearInjected();
            Complete(json{{"ok", true}, {"frame", frame}});
            return;
        }
        if (op == "input") {
            if (m_runPhase != RunPhase::Idle) {
                Complete(json{{"ok", false}, {"error", "run active"}});
                return;
            }
            json resp;
            resp["ok"] = true;
            if (cmd.contains("keys") && cmd["keys"].is_array()) {
                Input::InputManager* im = InputMgr();
                if (im) im->ClearInjectedKeys();
                for (const auto& k : cmd["keys"]) {
                    if (!k.is_string()) continue;
                    const SDL_Keycode key = ParseKeyName(k.get<std::string>());
                    if (key == SDLK_UNKNOWN) {
                        resp["ok"] = false;
                        resp["error"] = "unknown key name: " + k.get<std::string>();
                        Complete(resp);
                        return;
                    }
                    if (im) im->SetInjectedKey(key, true);
                }
            }
            m_inputDx = cmd.value("dx", 0.0f);
            m_inputDy = cmd.value("dy", 0.0f);
            const int frames = cmd.value("frames", 0);
            m_injectUntilFrame =
                frames > 0 ? frame + static_cast<uint64_t>(frames) : kInvalidFrame;
            m_injectActive = true;
            if (Input::InputManager* im = InputMgr()) {
                im->SetInjectedMouseDelta(glm::vec2(m_inputDx, m_inputDy));
            }
            resp["frame"] = frame;
            resp["until_frame"] = m_injectUntilFrame == kInvalidFrame ? -1 : static_cast<int64_t>(m_injectUntilFrame);
            Complete(resp);
            return;
        }
        if (op == "pause" || op == "resume") {
            if (m_deps.pauseRequest) {
                *m_deps.pauseRequest = (op == "pause") ? 1 : 2;
            }
            Complete(json{{"ok", true}, {"frame", frame}, {"request", op}});
            return;
        }
        if (op == "exit") {
            const uint64_t nowQpc = SDL_GetPerformanceCounter();
            if (!m_exitRequested) {
                m_exitRequested = true;
                m_exitRequestedQpc = nowQpc;
                m_exitRequestedFrame = frame;
            }
            if (m_deps.running) *m_deps.running = false;
            json resp;
            resp["ok"] = true;
            resp["frame"] = frame;
            resp["exit_requested_frame"] = m_exitRequestedFrame;
            resp["exit_report_path"] = m_exitReportPath;
            resp["note"] = "loop stops after the in-flight frame completes";
            Complete(resp);
            return;
        }
        if (op == "debug_stall") {
            if (!m_debugStallCommands) {
                Complete(json{{"ok", false},
                              {"error", "debug_stall disabled (set VENPOD_AGENT_DEBUG=1)"}});
                return;
            }
            const int ms = std::clamp(cmd.value("ms", 0), 0, 10000);
            WatchdogPhaseImpl(static_cast<uint8_t>(kWatchPhaseBridgeCommand));
            Sleep(static_cast<DWORD>(ms));
            Complete(json{{"ok", true}, {"frame", frame}, {"slept_ms", ms}});
            return;
        }
        if (op == "run") {
            HandleRunCommand(cmd);
            return;
        }
        Complete(json{{"ok", false}, {"error", "unknown cmd"}});
    }

    void HandleRunCommand(const json& cmd) {
        if (m_runPhase != RunPhase::Idle) {
            Complete(json{{"ok", false}, {"error", "run already active"}});
            return;
        }
        RunConfig cfg;
        cfg.frames = cmd.value("frames", 0);
        if (cfg.frames <= 0 || cfg.frames > 100000) {
            Complete(json{{"ok", false}, {"error", "frames must be 1..100000"}});
            return;
        }
        cfg.settleFrames = std::max(0, cmd.value("settle_frames", 30));
        cfg.readyTimeoutFrames = std::max(1, cmd.value("ready_timeout_frames", 1800));
        cfg.fixedDtMs = std::clamp(cmd.value("fixed_dt_ms", 16.6667f), 0.1f, 1000.0f);
        cfg.mouseDx = cmd.value("mouse_dx", 0.0f);
        cfg.mouseDy = cmd.value("mouse_dy", 0.0f);
        if (cmd.contains("keys") && cmd["keys"].is_array()) {
            for (const auto& k : cmd["keys"]) {
                if (!k.is_string()) continue;
                const SDL_Keycode key = ParseKeyName(k.get<std::string>());
                if (key == SDLK_UNKNOWN) {
                    Complete(json{{"ok", false},
                                  {"error", "unknown key name: " + k.get<std::string>()}});
                    return;
                }
                cfg.keys.push_back(key);
            }
        }
        m_prevSpeed = m_deps.cameraSpeed ? *m_deps.cameraSpeed : 50.0f;
        if (cmd.contains("speed") && cmd["speed"].is_number()) {
            cfg.speed = cmd["speed"].get<float>();
            if (cfg.speed <= 0.0f || cfg.speed > 10000.0f) {
                Complete(json{{"ok", false}, {"error", "speed must be in (0, 10000]"}});
                return;
            }
            cfg.speedSpecified = true;
            if (m_deps.cameraSpeed) *m_deps.cameraSpeed = cfg.speed;
        }
        if (cmd.contains("flight") && cmd["flight"].is_boolean()) {
            cfg.flightSpecified = true;
            cfg.flight = cmd["flight"].get<bool>();
            if (m_deps.flightMode) *m_deps.flightMode = cfg.flight;
        }
        bool changed = false;
        std::string err;
        const json poseResult = ApplyPose(cmd, changed, err);
        if (!poseResult.value("ok", true)) {
            Complete(poseResult);
            return;
        }
        // Auto-resume if the pause menu is open; a run drives from an unpaused state.
        if (m_deps.pauseRequest) *m_deps.pauseRequest = 2;
        ClearInjected();
        m_runCfg = std::move(cfg);
        m_fixedDtSeconds = m_runCfg.fixedDtMs * 0.001f;
        m_fixedDtActive = true;
        m_runPhase = RunPhase::SettleWait;
        m_runActiveAtomic.store(true);
        m_runReadyWaited = 0;
        m_runSettleFramesDone = 0;
        m_runDriveFramesDone = 0;
        m_runDriveStartFrame = 0;
    }

    void ClearRunState() {
        m_runPhase = RunPhase::Idle;
        m_runActiveAtomic.store(false);
        m_fixedDtActive = false;
        ClearInjected();
        if (m_deps.cameraSpeed && m_runCfg.speedSpecified) {
            *m_deps.cameraSpeed = m_prevSpeed;
        }
    }

    void FailRun(const std::string& msg) {
        json resp;
        resp["ok"] = false;
        resp["error"] = msg;
        ClearRunState();
        Complete(resp);
    }

    void FinishRun() {
        json resp;
        resp["ok"] = true;
        resp["run_id"] = ++m_runIdCounter;
        resp["start_frame"] = m_runDriveStartFrame;
        resp["end_frame"] = m_runDriveStartFrame + static_cast<uint64_t>(m_runCfg.frames) - 1ull;
        resp["frames"] = m_runCfg.frames;
        resp["settle_frames"] = m_runCfg.settleFrames;
        resp["fixed_dt_ms"] = m_runCfg.fixedDtMs;
        resp["mouse_dx"] = m_runCfg.mouseDx;
        resp["mouse_dy"] = m_runCfg.mouseDy;
        json keys = json::array();
        for (SDL_Keycode k : m_runCfg.keys) keys.push_back(JsonKeyName(k));
        resp["keys"] = keys;
        const bool flight = m_deps.flightMode ? *m_deps.flightMode : false;
        const float speed = m_deps.cameraSpeed ? *m_deps.cameraSpeed : 0.0f;
        const glm::vec3 endPos = m_deps.cameraPos ? *m_deps.cameraPos : glm::vec3(0.0f);
        const float endYaw = m_deps.cameraYaw ? *m_deps.cameraYaw : 0.0f;
        const float endPitch = m_deps.cameraPitch ? *m_deps.cameraPitch : 0.0f;
        resp["start"] = PoseJson(m_runStartPos, m_runStartYaw, m_runStartPitch, flight, speed);
        resp["end"] = PoseJson(endPos, endYaw, endPitch, flight, speed);
        const glm::vec3 d = endPos - m_runStartPos;
        resp["displacement"] = {{"x", d.x}, {"y", d.y}, {"z", d.z},
                                {"horizontal", std::sqrt(d.x * d.x + d.z * d.z)}};
        ClearRunState();
        Complete(resp);
    }

    void TickRun() {
        if (m_runPhase == RunPhase::Idle) {
            return;
        }
        bool has = false;
        AgentFrameTelemetry last;
        bool worldReady = false;
        {
            std::lock_guard<std::mutex> lock(m_dataMutex);
            has = m_hasLast;
            last = m_last;
            worldReady = m_snapWorldReady;
        }
        Input::InputManager* im = InputMgr();
        const uint64_t frame = m_deps.frameCount ? *m_deps.frameCount : 0ull;

        if (m_runPhase == RunPhase::SettleWait) {
            ++m_runReadyWaited;
            const bool ready = has && last.worldInputEnabled != 0 && last.startupHeld == 0 &&
                               last.paused == 0 && worldReady;
            if (!ready) {
                if (m_runReadyWaited > m_runCfg.readyTimeoutFrames) {
                    FailRun("world not ready for input within ready_timeout_frames");
                }
                return;
            }
            ++m_runSettleFramesDone;
            if (m_runSettleFramesDone < m_runCfg.settleFrames) {
                return;
            }
            m_runPhase = RunPhase::Driving;
            m_runDriveStartFrame = frame;
            m_runDriveFramesDone = 0;
            m_runStartPos = m_deps.cameraPos ? *m_deps.cameraPos : glm::vec3(0.0f);
            m_runStartYaw = m_deps.cameraYaw ? *m_deps.cameraYaw : 0.0f;
            m_runStartPitch = m_deps.cameraPitch ? *m_deps.cameraPitch : 0.0f;
            if (im) {
                im->ClearInjectedKeys();
                for (SDL_Keycode k : m_runCfg.keys) {
                    im->SetInjectedKey(k, true);
                }
            }
            // Fall through: apply the first drive frame on this frame.
        }

        if (m_runDriveFramesDone >= m_runCfg.frames) {
            FinishRun();
            return;
        }
        if (im) {
            im->SetInjectedMouseDelta(glm::vec2(m_runCfg.mouseDx, m_runCfg.mouseDy));
        }
        ++m_runDriveFramesDone;
    }

    void MainThreadTick() {
        if (!m_enabled) {
            return;
        }
        if (m_deps.dt && m_fixedDtActive) {
            *m_deps.dt = m_fixedDtSeconds;
        }
        if (m_hasPending.exchange(false)) {
            json cmd;
            {
                std::lock_guard<std::mutex> lock(m_cmdMutex);
                if (m_cmdPending) {
                    cmd = m_cmd;
                    m_cmdPending = false;
                }
            }
            if (!cmd.is_null()) {
                HandleMainCommand(cmd);
            }
        }
        TickRun();

        if (m_runPhase == RunPhase::Idle && m_injectActive) {
            const uint64_t frame = m_deps.frameCount ? *m_deps.frameCount : 0ull;
            if (m_injectUntilFrame != kInvalidFrame && frame >= m_injectUntilFrame) {
                ClearInjected();
            } else if (Input::InputManager* im = InputMgr()) {
                im->SetInjectedMouseDelta(glm::vec2(m_inputDx, m_inputDy));
            }
        }
        if (m_deps.dt && m_fixedDtActive) {
            *m_deps.dt = m_fixedDtSeconds;
        }
    }

    void PatchFrameIntervalImpl(uint64_t frame, float intervalMs, float tailMs) {
        if (!m_enabled || frame == kInvalidFrame) return;
        std::lock_guard<std::mutex> lock(m_dataMutex);
        auto& r = m_ring[frame % kRingCapacity];
        if (r.frame != frame) return;  // overwritten by wrap / never recorded
        r.intervalMs = intervalMs;
        r.tailMs = tailMs;
        r.intervalValid = 1;
        if (m_stallThresholdMs > 0.0 && static_cast<double>(intervalMs) >= m_stallThresholdMs) {
            r.stallFlag = 1;
        }
        if (m_last.frame == frame) m_last = r;
    }

    void PatchGpuSampleImpl(uint64_t sourceFrame, const AgentGpuSample& s) {
        if (!m_enabled || sourceFrame == kInvalidFrame || s.valid == 0) return;
        std::lock_guard<std::mutex> lock(m_dataMutex);
        auto& r = m_ring[sourceFrame % kRingCapacity];
        if (r.frame != sourceFrame) return;
        r.gpuValid = 1;
        r.gpuSampleLagFrames = static_cast<uint16_t>(std::min<uint64_t>(
            s.observedAtFrame >= sourceFrame ? s.observedAtFrame - sourceFrame : 0ull,
            65535ull));
        r.gpuFrameMs = s.frameMs;
        r.gpuUploadMs = s.uploadMs;
        r.gpuPreMs = s.preMs;
        r.gpuSurfaceMs = s.surfaceMs;
        r.gpuRayMs = s.rayMs;
        r.gpuOverlayMs = s.overlayMs;
        r.gpuUiMs = s.uiMs;
        if (m_last.frame == sourceFrame) m_last = r;
    }

    void PatchOwnershipSampleImpl(uint64_t sourceFrame, const AgentOwnershipSample& s) {
        if (!m_enabled || sourceFrame == kInvalidFrame || s.valid == 0) return;
        {
            std::lock_guard<std::mutex> lock(m_dataMutex);
            auto& r = m_ring[sourceFrame % kRingCapacity];
            if (r.frame == sourceFrame) {
                r.ownershipValid = 1;
                r.ownershipSampleLagFrames = static_cast<uint16_t>(std::min<uint64_t>(
                    s.observedAtFrame >= sourceFrame ? s.observedAtFrame - sourceFrame : 0ull,
                    65535ull));
                r.parentHeldPixels = s.parentHeldPixels;
                r.parentHeldPct = s.parentHeldPct;
                r.missPct = s.missPct;
                r.unsafeNearMissPct = s.unsafeNearMissPct;
                r.terrainPct = s.terrainPct;
                r.voxelTerrainPct = s.voxelTerrainPct;
                r.midVoxelShare = s.midVoxelShare;
                r.farSvoShare = s.farSvoShare;
                r.skyShare = s.skyShare;
                if (m_last.frame == sourceFrame) m_last = r;
            }
            m_lastOwnership = s;
        }
    }

    void WatchdogBeginFrameImpl(uint64_t frame, uint64_t qpcTicks) {
        if (!m_watchEnabled) return;
        m_watchFrameStartQpc.store(qpcTicks, std::memory_order_relaxed);
        m_watchFrame.store(frame, std::memory_order_relaxed);
        m_watchPhase.store(static_cast<uint8_t>(kWatchPhaseMainLoop),
                           std::memory_order_relaxed);
        m_watchFired.store(false, std::memory_order_relaxed);
        if (m_deps.cameraPos) {
            m_watchCamX.store(m_deps.cameraPos->x, std::memory_order_relaxed);
            m_watchCamY.store(m_deps.cameraPos->y, std::memory_order_relaxed);
            m_watchCamZ.store(m_deps.cameraPos->z, std::memory_order_relaxed);
        }
        if (m_deps.cameraYaw) m_watchYaw.store(*m_deps.cameraYaw, std::memory_order_relaxed);
        if (m_deps.cameraPitch) m_watchPitch.store(*m_deps.cameraPitch, std::memory_order_relaxed);
    }
    void WatchdogPhaseImpl(uint8_t phase) {
        if (m_watchEnabled) m_watchPhase.store(phase, std::memory_order_relaxed);
    }
    void WatchdogGpuWaitImpl(uint64_t fenceValue) {
        if (m_watchEnabled) m_watchGpuWait.store(fenceValue, std::memory_order_relaxed);
    }
    void WatchdogClearImpl() {
        if (m_watchEnabled) {
            m_watchFrame.store(kInvalidFrame, std::memory_order_relaxed);
            m_watchFired.store(false, std::memory_order_relaxed);
        }
    }

    std::string ResolveStallLogPath() {
        if (!m_stallLogPath.empty()) return m_stallLogPath;
        const char* env = std::getenv("VENPOD_STALL_LOG");
        if (env && env[0] != '\0' && std::string(env) != "0") {
            m_stallLogPath = env;
        } else {
            char modulePath[MAX_PATH] = {};
            const DWORD n = GetModuleFileNameA(nullptr, modulePath, MAX_PATH);
            std::string dir = n > 0 ? std::string(modulePath, n) : std::string(".");
            const size_t slash = dir.find_last_of("\\/");
            dir = slash == std::string::npos ? std::string(".") : dir.substr(0, slash);
            m_stallLogPath = dir + "\\venpod_stall_events.log";
        }
        return m_stallLogPath;
    }

    void AppendStallLogLine(const std::string& line) {
        std::lock_guard<std::mutex> lock(m_stallLogMutex);
        std::ofstream f(ResolveStallLogPath(), std::ios::app);
        if (f) {
            f << line << "\n";
            f.flush();
        }
    }

    void FireStall(uint64_t frame, double elapsedMs, uint8_t phase) {
        uint32_t deviceReason = 0;
        if (m_deps.deviceRemovedReason && m_deps.gpuContext) {
            deviceReason = m_deps.deviceRemovedReason(m_deps.gpuContext);
        }
        uint64_t completedFence = 0;
        if (m_deps.fenceCompleted && m_deps.fenceContext) {
            completedFence = m_deps.fenceCompleted(m_deps.fenceContext);
        }
        const uint64_t waitFence = m_watchGpuWait.load(std::memory_order_relaxed);
        SYSTEMTIME st{};
        GetLocalTime(&st);
        char wall[40];
        std::snprintf(wall, sizeof(wall), "%04u-%02u-%02uT%02u:%02u:%02u.%03u",
                      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                      st.wMilliseconds);
        json ev = {
            {"frame", frame},
            {"detected_ms", elapsedMs},
            {"phase", phase},
            {"phase_name", WatchdogPhaseName(phase)},
            {"wall", wall},
            {"qpc_start", m_watchFrameStartQpc.load(std::memory_order_relaxed)},
            {"gpu_wait_fence", waitFence},
            {"completed_fence", completedFence},
            {"device_removed_reason", deviceReason},
            {"device_removed", deviceReason != 0u},
            {"camera", {
                {"pos", {m_watchCamX.load(std::memory_order_relaxed),
                         m_watchCamY.load(std::memory_order_relaxed),
                         m_watchCamZ.load(std::memory_order_relaxed)}},
                {"yaw", m_watchYaw.load(std::memory_order_relaxed)},
                {"pitch", m_watchPitch.load(std::memory_order_relaxed)},
            }},
        };
        {
            std::lock_guard<std::mutex> lock(m_dataMutex);
            auto& r = m_ring[frame % kRingCapacity];
            if (r.frame == frame) {
                r.stallWatchdogFired = 1;
                r.stallPhase = phase;
                if (m_last.frame == frame) m_last = r;
            }
        }
        {
            std::lock_guard<std::mutex> lock(m_stallMutex);
            if (m_stallEvents.size() >= kMaxStallEvents) {
                m_stallEvents.erase(m_stallEvents.begin());
            }
            m_stallEvents.push_back(ev);
            ++m_stallCount;
        }
        const std::string line = ev.dump();
        AppendStallLogLine(line);
        spdlog::warn("STALL_WATCHDOG {}", line);
    }

    void WatchLoop() {
        while (!m_watchStop.load(std::memory_order_relaxed)) {
            Sleep(50);
            if (m_watchStop.load(std::memory_order_relaxed)) break;
            const uint64_t frame = m_watchFrame.load(std::memory_order_relaxed);
            if (frame == kInvalidFrame) continue;
            if (m_watchFired.load(std::memory_order_relaxed)) continue;
            const uint64_t start = m_watchFrameStartQpc.load(std::memory_order_relaxed);
            if (start == 0) continue;
            const double elapsedMs = QpcToMs(QpcNow() - static_cast<double>(start));
            if (elapsedMs >= m_stallThresholdMs) {
                bool expected = false;
                if (m_watchFired.compare_exchange_strong(expected, true,
                                                         std::memory_order_relaxed)) {
                    FireStall(frame, elapsedMs, m_watchPhase.load(std::memory_order_relaxed));
                }
            }
        }
    }

    json RunSelfTest() {
        json checks = json::array();
        auto add = [&](const char* name, bool pass, const std::string& detail) {
            checks.push_back({{"name", name}, {"pass", pass}, {"detail", detail}});
        };
        // Synthetic 200-frame window: base=1000, body=10ms, interval=8ms except spikes
        // at 1123 (40ms) and 1150 (35ms); last row pending; raw_ms(N)=interval_ms(N-1).
        std::vector<AgentFrameTelemetry> recs;
        const uint64_t base = 1000;
        const int n = 200;
        for (int i = 0; i < n; ++i) {
            AgentFrameTelemetry r;
            r.frame = base + static_cast<uint64_t>(i);
            r.bodyMs = 10.0f;
            r.intervalMs = (i == 123) ? 40.0f : ((i == 150) ? 35.0f : 8.0f);
            r.intervalValid = (i != n - 1) ? 1 : 0;
            r.rawMs = (i > 0)
                ? ((i - 1 == 123) ? 40.0f : ((i - 1 == 150) ? 35.0f : 8.0f))
                : 0.0f;
            r.tailMs = r.intervalMs - r.bodyMs;
            r.prepMs = 3.0f;
            r.sparseClipmapPrepMs = 4.0f;
            r.camX = static_cast<float>(i);
            if (i < n - 3) {
                r.gpuValid = 1;
                r.gpuFrameMs = 11.0f;
                r.gpuRayMs = 6.0f;
                r.gpuSampleLagFrames = 3;
            }
            if (i < n - 3) {
                r.ownershipValid = 1;
                r.parentHeldPixels = 1000u + static_cast<uint32_t>(i);
                r.parentHeldPct = 5u;
                r.ownershipSampleLagFrames = 3;
            }
            recs.push_back(r);
        }
        const json perf = BuildPerfRangeFrom(recs, base, base + n - 1, 5, 24, false, 0, 8192);
        add("window_frames", perf["window"]["frames"] == n, perf["window"].dump());
        add("window_pending_1", perf["window"]["pending_frames"] == 1,
            perf["window"].dump());
        add("window_valid_intervals", perf["window"]["valid_interval_frames"] == n - 1,
            perf["window"].dump());
        add("window_not_clipped", perf["window"]["clipped"] == false, "");
        add("interval_p50",
            std::fabs(perf["frame_interval_ms"]["p50"].get<double>() - 8.0) < 1e-6,
            perf["frame_interval_ms"].dump());
        add("interval_max",
            std::fabs(perf["frame_interval_ms"]["max"].get<double>() - 40.0) < 1e-6,
            perf["frame_interval_ms"].dump());
        add("over_33_3", perf["over_budget"]["over_33_3ms"] == 2,
            perf["over_budget"].dump());
        add("worst_is_1123",
            perf["worst_frames"][0]["frame"] == base + 123 &&
                std::fabs(perf["worst_frames"][0]["interval_ms"].get<double>() - 40.0) < 1e-6,
            perf["worst_frames"][0].dump().substr(0, 120));
        add("worst_basis_aligned", perf["worst_frames_basis"] == "interval_ms", "");
        add("spike_total_2", perf["spike_frames_total"] == 2, "");
        add("spike_frames_order",
            perf["spike_frames"].size() == 2 &&
                perf["spike_frames"][0]["frame"] == base + 123 &&
                perf["spike_frames"][1]["frame"] == base + 150,
            "");
        add("spike_has_breakdown",
            perf["spike_frames"][0].contains("sparse_clipmap_prep_ms") &&
                perf["spike_frames"][0].contains("post_render_gap_ms"),
            "");
        add("gpu_samples", perf["gpu_frame_ms"]["samples"] == n - 3,
            perf["gpu_frame_ms"].dump());
        add("gpu_mean",
            std::fabs(perf["gpu_frame_ms"]["mean"].get<double>() - 11.0) < 1e-6, "");
        add("ownership_samples", perf["parent_held_pixels"]["samples"] == n - 3,
            perf["parent_held_pixels"].dump());
        add("ownership_mean",
            std::fabs(perf["parent_held_pixels"]["mean"].get<double>() -
                      (1000.0 + (n - 4) * 0.5)) < 1e-3,
            perf["parent_held_pixels"].dump());
        bool rawInvariant = true;
        for (int i = 1; i < n; ++i) {
            if (std::fabs(recs[i].rawMs - recs[i - 1].intervalMs) > 1e-6f) rawInvariant = false;
        }
        add("raw_equals_prev_interval", rawInvariant, "");
        // Ring wrap: 100 rows written into a 32-slot ring.
        std::vector<AgentFrameTelemetry> smallRing(32);
        for (auto& r : smallRing) r.frame = kInvalidFrame;
        for (uint64_t f = 0; f < 100; ++f) {
            AgentFrameTelemetry r;
            r.frame = f;
            r.intervalMs = 8.0f;
            r.intervalValid = 1;
            smallRing[f % 32] = r;
        }
        const auto wrapped = CollectFromRing(smallRing, 0, 99);
        add("ring_wrap_count", wrapped.size() == 32, std::to_string(wrapped.size()));
        add("ring_wrap_first_last",
            wrapped.front().frame == 68 && wrapped.back().frame == 99, "");
        const json wrappedPerf = BuildPerfRangeFrom(wrapped, 0, 99, 5, 24, false, 0, 32);
        add("ring_wrap_clipped", wrappedPerf["window"]["clipped"] == true,
            wrappedPerf["window"].dump());
        const json withRows = BuildPerfRangeFrom(recs, base, base + n - 1, 5, 0, true, 17, 8192);
        add("include_rows_cap",
            withRows["rows"].size() == 17 && withRows["rows_truncated"] == true, "");
        add("fnv64_empty", ShaderGuard::Fnv1a("", 0) == 0xcbf29ce484222325ull, "");
        add("fnv64_a", ShaderGuard::Fnv1a("a", 1) == 0xaf63dc4c8601ec8cull, "");
        bool allPass = true;
        for (const auto& c : checks) if (!c["pass"].get<bool>()) allPass = false;
        return json{{"ok", allPass}, {"checks", checks}};
    }

    void RecordFrameImpl(const AgentFrameTelemetry& t, bool worldInputEnabled, bool startupHeld,
                         bool paused, bool worldReady, bool farSvoOn, const char* farSvoState) {
        if (!m_enabled) return;
        AgentFrameTelemetry copy = t;
        copy.worldInputEnabled = worldInputEnabled ? 1 : 0;
        copy.startupHeld = startupHeld ? 1 : 0;
        copy.paused = paused ? 1 : 0;
        // Lagged samples are never supplied at record time; they are patched later
        // into the row of the frame that produced them.
        copy.gpuValid = 0;
        copy.gpuSampleLagFrames = 0;
        copy.ownershipValid = 0;
        copy.ownershipSampleLagFrames = 0;
        copy.parentHeldPixels = 0;
        copy.parentHeldPct = 0;
        copy.missPct = 0;
        copy.unsafeNearMissPct = 0;
        copy.terrainPct = 0;
        copy.voxelTerrainPct = 0;
        copy.midVoxelShare = 0.0f;
        copy.farSvoShare = 0.0f;
        copy.skyShare = 0.0f;
        copy.intervalValid = 0;
        copy.intervalMs = 0.0f;
        copy.tailMs = 0.0f;
        {
            std::lock_guard<std::mutex> lock(m_dataMutex);
            m_ring[copy.frame % kRingCapacity] = copy;
            m_last = copy;
            m_hasLast = true;
            m_snapWorldReady = worldReady;
            m_snapFarSvoOn = farSvoOn;
            m_snapFarSvoState = farSvoState != nullptr ? farSvoState : "";
            m_settledStreak = copy.settled ? (m_settledStreak + 1u) : 0u;
        }
    }

    // ---- IO thread ---------------------------------------------------------
    void IoLoop() {
        while (!m_stop.load()) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(m_listenSocket, &rfds);
            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 200000;
            const int n = select(0, &rfds, nullptr, nullptr, &tv);
            if (m_stop.load()) break;
            if (n <= 0) continue;
            if (!FD_ISSET(m_listenSocket, &rfds)) continue;
            SOCKET client = accept(m_listenSocket, nullptr, nullptr);
            if (client == INVALID_SOCKET) continue;
            HandleClient(client);
            closesocket(client);
        }
    }

    void HandleClient(SOCKET client) {
        std::string buf;
        while (!m_stop.load()) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(client, &rfds);
            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 200000;
            const int n = select(0, &rfds, nullptr, nullptr, &tv);
            if (m_stop.load()) break;
            if (n == SOCKET_ERROR) break;
            if (n == 0) continue;
            char tmp[8192];
            const int r = recv(client, tmp, sizeof(tmp), 0);
            if (r <= 0) break;
            buf.append(tmp, static_cast<size_t>(r));
            size_t pos = std::string::npos;
            while ((pos = buf.find('\n')) != std::string::npos) {
                std::string line = buf.substr(0, pos);
                buf.erase(0, pos + 1);
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ' ||
                                         line.back() == '\t')) {
                    line.pop_back();
                }
                if (line.empty()) continue;
                json resp = HandleLine(line);
                std::string out = resp.dump();
                out.push_back('\n');
                const char* p = out.data();
                size_t left = out.size();
                bool sendFailed = false;
                while (left > 0) {
                    const int sent = send(client, p, static_cast<int>(left), 0);
                    if (sent <= 0) {
                        sendFailed = true;
                        break;
                    }
                    p += sent;
                    left -= static_cast<size_t>(sent);
                }
                if (sendFailed) break;
            }
        }
    }
};

AgentBridge::AgentBridge() : m_impl(std::make_unique<Impl>()) {}
AgentBridge::~AgentBridge() { Shutdown(); }

bool AgentBridge::Initialize() {
    Impl& im = *m_impl;
    if (im.m_enabled) return true;
    const char* env = std::getenv("VENPOD_AGENT_BRIDGE");
    if (env == nullptr || env[0] == '\0' || std::string(env) == "0") {
        return false;
    }
    unsigned long port = 47820ul;
    if (const char* p = std::getenv("VENPOD_AGENT_PORT"); p != nullptr && p[0] != '\0') {
        port = std::strtoul(p, nullptr, 10);
        if (port == 0 || port > 65535ul) port = 47820ul;
    }
    if (const char* tok = std::getenv("VENPOD_AGENT_TOKEN"); tok != nullptr) {
        im.m_token = tok;
    }
    im.m_debugStallCommands = false;
    if (const char* dbg = std::getenv("VENPOD_AGENT_DEBUG"); dbg && dbg[0] != '\0' &&
        std::string(dbg) != "0") {
        im.m_debugStallCommands = true;
    }
    im.m_stallThresholdMs = kDefaultStallThresholdMs;
    if (const char* msEnv = std::getenv("VENPOD_STALL_WATCHDOG_MS"); msEnv && msEnv[0] != '\0') {
        char* end = nullptr;
        const double v = std::strtod(msEnv, &end);
        if (end != msEnv && std::isfinite(v)) {
            im.m_stallThresholdMs = v;   // 0 disables
        }
    }
    im.m_watchEnabled = im.m_stallThresholdMs > 0.0;
    // Raw process env snapshot (sorted object; where credential-looking names are skipped).
    {
        std::map<std::string, std::string> sortedEnv;
        LPWCH envBlock = GetEnvironmentStringsW();
        if (envBlock != nullptr) {
            for (LPWCH e = envBlock; *e; e += wcslen(e) + 1) {
                const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, e, -1, nullptr, 0, nullptr, nullptr);
                if (utf8Len <= 1) continue;
                std::string entry(static_cast<size_t>(utf8Len - 1), '\0');
                WideCharToMultiByte(CP_UTF8, 0, e, -1, entry.data(), utf8Len, nullptr, nullptr);
                entry.resize(static_cast<size_t>(utf8Len - 1));
                if (entry.rfind("VENPOD_", 0) != 0) continue;
                const size_t eq = entry.find('=');
                if (eq == std::string::npos) continue;
                const std::string name = entry.substr(0, eq);
                if (name.find("TOKEN") != std::string::npos ||
                    name.find("SECRET") != std::string::npos ||
                    name.find("PASSWORD") != std::string::npos ||
                    name.find("KEY") != std::string::npos) {
                    continue;
                }
                sortedEnv[name] = entry.substr(eq + 1);
            }
            FreeEnvironmentStringsW(envBlock);
        }
        json envJson = json::object();
        for (const auto& kv : sortedEnv) envJson[kv.first] = kv.second;
        im.m_envRawJson = envJson;
    }
    if (const char* rp = std::getenv("VENPOD_AGENT_EXIT_REPORT"); rp && rp[0] != '\0') {
        im.m_exitReportPath = rp;
    } else {
        char modulePath[MAX_PATH] = {};
        const DWORD n = GetModuleFileNameA(nullptr, modulePath, MAX_PATH);
        std::string dir = n > 0 ? std::string(modulePath, n) : std::string(".");
        const size_t slash = dir.find_last_of("\\/");
        dir = slash == std::string::npos ? std::string(".") : dir.substr(0, slash);
        im.m_exitReportPath = dir + "\\venpod_bridge_exit.json";
    }
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        spdlog::warn("AgentBridge: WSAStartup failed");
        return false;
    }
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        spdlog::warn("AgentBridge: socket() failed");
        WSACleanup();
        return false;
    }
    BOOL reuse = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
        listen(s, 4) == SOCKET_ERROR) {
        spdlog::warn("AgentBridge: failed to bind/listen on 127.0.0.1:{} (err={})",
                     port, WSAGetLastError());
        closesocket(s);
        WSACleanup();
        return false;
    }
    im.m_port = static_cast<uint16_t>(port);
    im.m_listenSocket = s;
    im.m_ring.assign(kRingCapacity, AgentFrameTelemetry{});
    for (auto& r : im.m_ring) r.frame = kInvalidFrame;
    im.m_hasLast = false;
    im.m_stop.store(false);
    im.m_enabled = true;
    im.m_ioThread = std::thread([implPtr = m_impl.get()]() { implPtr->IoLoop(); });
    if (im.m_watchEnabled) {
        im.m_watchThread = std::thread([implPtr = m_impl.get()]() { implPtr->WatchLoop(); });
    }
    spdlog::info("AgentBridge listening on 127.0.0.1:{} (token={})",
                 port, im.m_token.empty() ? "off" : "on");
    spdlog::info("AgentBridge align=l4 interval_lag=1 gpu_lag_expected=3 ownership_lag_expected=3 stall_watchdog_ms={:.0f}",
                 im.m_stallThresholdMs);
    spdlog::info("EFFECTIVE_FLAGS {}", im.BuildEffectiveFlagsJson().dump());
    return true;
}

void AgentBridge::Shutdown() {
    Impl& im = *m_impl;
    if (!im.m_enabled) return;
    const uint64_t t0 = SDL_GetPerformanceCounter();
    im.m_watchStop.store(true);
    if (im.m_watchThread.joinable()) {
        im.m_watchThread.join();
    }
    im.m_stop.store(true);
    {
        std::lock_guard<std::mutex> lock(im.m_cmdMutex);
        im.m_cmdDone = true;
        im.m_cmdResponse = json{{"ok", false}, {"error", "bridge shutting down"}};
    }
    im.m_cmdCv.notify_all();
    if (im.m_ioThread.joinable()) {
        im.m_ioThread.join();
    }
    if (im.m_listenSocket != INVALID_SOCKET) {
        closesocket(im.m_listenSocket);
        im.m_listenSocket = INVALID_SOCKET;
        im.m_portSocketClosed = true;
    }
    WSACleanup();
    im.m_wsacleanupDone = true;
    const uint64_t t1 = SDL_GetPerformanceCounter();
    im.m_bridgeShutdownMs = QpcToMs(QpcNow() - static_cast<double>(t0));
    if (im.m_exitRequested) {
        im.m_portClosedMs = QpcToMs(static_cast<double>(t1 - im.m_exitRequestedQpc));
    }
    im.m_enabled = false;
}

bool AgentBridge::IsEnabled() const { return m_impl->m_enabled; }
uint16_t AgentBridge::Port() const { return m_impl->m_port; }
void AgentBridge::SetDeps(const AgentBridgeDeps& deps) { m_impl->m_deps = deps; }
void AgentBridge::MainThreadTick() { m_impl->MainThreadTick(); }

void AgentBridge::RecordFrame(const AgentFrameTelemetry& t, bool worldInputEnabled,
                              bool startupHeld, bool paused, bool worldReady, bool farSvoOn,
                              const char* farSvoState) {
    m_impl->RecordFrameImpl(t, worldInputEnabled, startupHeld, paused, worldReady, farSvoOn,
                            farSvoState);
}

void AgentBridge::PatchFrameInterval(uint64_t frame, float intervalMs, float tailMs) {
    m_impl->PatchFrameIntervalImpl(frame, intervalMs, tailMs);
}
void AgentBridge::PatchGpuSample(uint64_t sourceFrame, const AgentGpuSample& sample) {
    m_impl->PatchGpuSampleImpl(sourceFrame, sample);
}
void AgentBridge::PatchOwnershipSample(uint64_t sourceFrame, const AgentOwnershipSample& sample) {
    m_impl->PatchOwnershipSampleImpl(sourceFrame, sample);
}
void AgentBridge::WatchdogBeginFrame(uint64_t frame, uint64_t qpcTicks) {
    m_impl->WatchdogBeginFrameImpl(frame, qpcTicks);
}
void AgentBridge::WatchdogPhase(uint8_t phase) { m_impl->WatchdogPhaseImpl(phase); }
void AgentBridge::WatchdogGpuWait(uint64_t fenceValue) {
    m_impl->WatchdogGpuWaitImpl(fenceValue);
}
void AgentBridge::WatchdogClear() { m_impl->WatchdogClearImpl(); }
void AgentBridge::SetShaderGuardRoot(const std::string& shaderRoot) {
    const std::string guardJson = ShaderGuard::SnapshotJson(shaderRoot);
    {
        std::lock_guard<std::mutex> lock(m_impl->m_dataMutex);
        m_impl->m_shaderGuardJson = guardJson;
    }
    spdlog::info("SHADER_GUARD {}", guardJson);
}
bool AgentBridge::WriteExitReport(const AgentExitReport& report) {
    Impl& im = *m_impl;
    json j;
    j["schema"] = "venpod_exit_report_v1";
    j["exit_requested_frame"] = report.exitRequestedFrame;
    j["loop_exit_frame"] = report.loopExitFrame;
    j["exit_code"] = report.exitCode;
    j["exit_cmd_to_loop_exit_ms"] = report.exitCmdToLoopExitMs;
    j["worker_shutdown_ms"] = report.workerShutdownMs;
    j["bridge_shutdown_ms"] = im.m_bridgeShutdownMs;
    j["bridge_shutdown_ms_caller"] = report.bridgeShutdownMs;
    j["port_closed_ms_after_exit_cmd"] = im.m_portClosedMs;
    j["teardown_ms"] = report.teardownMs;
    j["total_exit_ms"] = report.totalExitMs;
    j["surface_workers_stopped"] = report.surfaceWorkersStopped;
    j["clipmap_workers_stopped"] = report.clipmapWorkersStopped;
    j["workers_joined"] = report.workersJoined;
    j["port_socket_closed"] = im.m_portSocketClosed;
    j["wsacleanup_done"] = im.m_wsacleanupDone;
    j["port"] = im.m_port;
    j["stall_count"] = im.m_stallCount;
    j["note"] = report.note;
    j["ok"] = im.m_portSocketClosed && im.m_wsacleanupDone && report.workersJoined;
    const std::string path = im.m_exitReportPath.empty()
        ? std::string("venpod_bridge_exit.json") : im.m_exitReportPath;
    std::ofstream f(path, std::ios::trunc);
    if (!f) return false;
    f << j.dump(1, '\t') << "\n";
    f.flush();
    return static_cast<bool>(f);
}
uint64_t AgentBridge::ExitRequestedQpc() const { return m_impl->m_exitRequestedQpc; }
uint64_t AgentBridge::ExitRequestedFrame() const { return m_impl->m_exitRequestedFrame; }

}  // namespace VENPOD::Tools
