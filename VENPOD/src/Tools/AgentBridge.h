#pragma once

// =============================================================================
// VENPOD agent bridge (header)
//
// A localhost JSON-lines control/telemetry bridge for agent-driven play and
// measurement. Disabled by default; enable with VENPOD_AGENT_BRIDGE=1
// (optional VENPOD_AGENT_PORT, default 8765; optional VENPOD_AGENT_TOKEN).
//
// The socket + JSON parsing + percentile math run on a small IO thread. The main
// thread does one atomic check per frame (MainThreadTick) and appends a POD
// telemetry record per frame (RecordFrame).
// =============================================================================

#include <cstdint>
#include <memory>

#include <glm/glm.hpp>

namespace VENPOD::Tools {

struct AgentFrameTelemetry {
    uint64_t frame = 0;
    float rawMs = 0.0f;
    float bodyMs = 0.0f;
    float smoothedFps = 0.0f;
    float instantFps = 0.0f;

    // CPU phase timers (same values as the PERF frame log)
    float prepMs = 0.0f;
    float schedPrepMs = 0.0f;
    float inputPrepMs = 0.0f;
    float sparsePrepMs = 0.0f;
    float collisionPrepMs = 0.0f;
    float sparseReqPrepMs = 0.0f;
    float sparseGenPrepMs = 0.0f;
    float sparseClipmapPrepMs = 0.0f;
    float sparseTrimPrepMs = 0.0f;
    float fenceWaitMs = 0.0f;
    float chunkMs = 0.0f;
    float physMs = 0.0f;
    float brushMs = 0.0f;
    float renderMs = 0.0f;
    float presentMs = 0.0f;
    float postGenMs = 0.0f;
    float inputEndMs = 0.0f;
    float postWaitGapMs = 0.0f;
    float prePhysGapMs = 0.0f;
    float preRenderGapMs = 0.0f;
    float postRenderGapMs = 0.0f;

    // Sparse post/stage detail timers
    float sparsePostFeedbackMs = 0.0f;
    float sparseCommandBeginMs = 0.0f;
    float sparseBeginFrameMs = 0.0f;
    float sparseMidSnapshotMs = 0.0f;
    float sparseUploadPlanMs = 0.0f;
    float sparseBrickUploadMs = 0.0f;
    float sparsePublishMs = 0.0f;
    float sparseMidUploadMs = 0.0f;
    float sparseStatsFlushMs = 0.0f;
    float sparseSurfaceExtractMs = 0.0f;
    float sparseSurfacePlanMs = 0.0f;
    float sparseSurfaceSnapshotMs = 0.0f;
    float sparseSurfaceStageMs = 0.0f;
    float sparseSurfaceEmitMs = 0.0f;

    // GPU timings
    uint8_t gpuValid = 0;
    float gpuFrameMs = 0.0f;
    float gpuUploadMs = 0.0f;
    float gpuPreMs = 0.0f;
    float gpuSurfaceMs = 0.0f;
    float gpuRayMs = 0.0f;
    float gpuOverlayMs = 0.0f;
    float gpuUiMs = 0.0f;

    // Camera / world state snapshot
    float camX = 0.0f;
    float camY = 0.0f;
    float camZ = 0.0f;
    float yaw = 0.0f;
    float pitch = 0.0f;
    float speed = 0.0f;
    uint8_t flightMode = 0;
    uint8_t worldInputEnabled = 0;
    uint8_t startupHeld = 0;
    uint8_t paused = 0;

    // Render ownership counters (last-retire values)
    uint32_t parentHeldPixels = 0;
    uint32_t parentHeldPct = 0;
    uint32_t missPct = 0;
    uint32_t unsafeNearMissPct = 0;
    uint32_t terrainPct = 0;
    uint32_t voxelTerrainPct = 0;
    float midVoxelShare = 0.0f;
    float farSvoShare = 0.0f;
    float skyShare = 0.0f;
};

struct AgentBridgeDeps {
    glm::vec3* cameraPos = nullptr;
    float* cameraYaw = nullptr;
    float* cameraPitch = nullptr;
    float* cameraVelocityY = nullptr;
    bool* flightMode = nullptr;
    float* cameraSpeed = nullptr;
    float* dt = nullptr;
    bool* running = nullptr;
    int* pauseRequest = nullptr;  // 0 none, 1 pause, 2 resume
    uint64_t* frameCount = nullptr;
    glm::vec3* lastPhysicsSchedulerCameraWorld = nullptr;
    glm::vec3* lastSparseResidencyCameraWorld = nullptr;
    float* lastSparseResidencyCameraYaw = nullptr;
    float* lastSparseResidencyCameraPitch = nullptr;
    void* inputManager = nullptr;  // Input::InputManager*
};

class AgentBridge {
public:
    AgentBridge();
    ~AgentBridge();

    AgentBridge(const AgentBridge&) = delete;
    AgentBridge& operator=(const AgentBridge&) = delete;

    bool Initialize();
    void Shutdown();
    bool IsEnabled() const;
    uint16_t Port() const;

    void SetDeps(const AgentBridgeDeps& deps);
    void MainThreadTick();
    void RecordFrame(const AgentFrameTelemetry& t, bool worldInputEnabled, bool startupHeld,
                     bool paused, bool worldReady, bool farSvoOn, const char* farSvoState);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

}  // namespace VENPOD::Tools
