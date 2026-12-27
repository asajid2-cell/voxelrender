#include "Tools/AgentBridge.h"

#include "Input/InputManager.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <SDL3/SDL.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;

namespace VENPOD::Tools {
namespace {

constexpr uint64_t kInvalidFrame = ~0ull;
constexpr size_t kRingCapacity = 8192;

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
    return j;
}

}  // namespace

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

    json StateJson() {
        AgentFrameTelemetry t;
        bool has = false;
        bool worldReady = false;
        bool farSvoOn = false;
        std::string farSvoState;
        {
            std::lock_guard<std::mutex> lock(m_dataMutex);
            has = m_hasLast;
            t = m_last;
            worldReady = m_snapWorldReady;
            farSvoOn = m_snapFarSvoOn;
            farSvoState = m_snapFarSvoState;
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

    json BuildPerfRange(uint64_t lo, uint64_t hi, int worstK) {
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
        return BuildPerfRange(lo, hi, cmd.value("worst_k", 5));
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
        if (op == "help") {
            return json{{"ok", true},
                        {"commands", {"state", "camera", "input", "clear_input", "run", "perf",
                                      "pause", "resume", "exit"}}};
        }
        if (op == "camera" || op == "input" || op == "clear_input" || op == "run" ||
            op == "pause" || op == "resume" || op == "exit") {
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
            resp["perf"] = BuildPerfRange(lo, hi, cmd.value("worst_k", 5));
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
            if (m_deps.running) *m_deps.running = false;
            Complete(json{{"ok", true}, {"frame", frame}});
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

    void RecordFrameImpl(const AgentFrameTelemetry& t, bool worldInputEnabled, bool startupHeld,
                         bool paused, bool worldReady, bool farSvoOn, const char* farSvoState) {
        if (!m_enabled) return;
        AgentFrameTelemetry copy = t;
        copy.worldInputEnabled = worldInputEnabled ? 1 : 0;
        copy.startupHeld = startupHeld ? 1 : 0;
        copy.paused = paused ? 1 : 0;
        {
            std::lock_guard<std::mutex> lock(m_dataMutex);
            m_ring[copy.frame % kRingCapacity] = copy;
            m_last = copy;
            m_hasLast = true;
            m_snapWorldReady = worldReady;
            m_snapFarSvoOn = farSvoOn;
            m_snapFarSvoState = farSvoState != nullptr ? farSvoState : "";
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
    spdlog::info("AgentBridge listening on 127.0.0.1:{} (token={})",
                 port, im.m_token.empty() ? "off" : "on");
    return true;
}

void AgentBridge::Shutdown() {
    Impl& im = *m_impl;
    if (!im.m_enabled) return;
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
    }
    WSACleanup();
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

}  // namespace VENPOD::Tools
