#pragma once

// =============================================================================
// VENPOD agent bridge (header)
//
// A localhost JSON-lines control/telemetry bridge for agent-driven play and
// measurement. Disabled by default; enable with VENPOD_AGENT_BRIDGE=1
// (optional VENPOD_AGENT_PORT, default 47820; optional VENPOD_AGENT_TOKEN).
//
// The socket + JSON parsing + percentile math run on a small IO thread. A stall
// watchdog thread (VENPOD_STALL_WATCHDOG_MS, default 2000, 0 disables) polls the
// QPC frame start. The main thread does one atomic check per frame
// (MainThreadTick), records a POD telemetry row per frame (RecordFrame) and
// patches frame-id-aligned samples (interval / GPU / ownership) into the row of
// the frame they describe.
// =============================================================================

#include <cstdint>
#include <memory>
#include <string>

#include <glm/glm.hpp>

namespace VENPOD::Tools {

// Stall-watchdog phase ids (main thread stores; watchdog thread reads).
enum AgentWatchdogPhase : uint8_t {
    kWatchPhaseMainLoop = 0,
    kWatchPhasePrep,
    kWatchPhaseClipmapPrep,
    kWatchPhaseFenceWait,
    kWatchPhaseGpuTimingRead,
    kWatchPhasePostWait,
    kWatchPhasePhysics,
    kWatchPhaseRender,
    kWatchPhaseEndFrame,
    kWatchPhaseCmdFinalize,
    kWatchPhaseSwapBuffers,
    kWatchPhasePresent,
    kWatchPhaseSignalFence,
    kWatchPhasePostGeneration,
    kWatchPhaseInputEnd,
    kWatchPhaseBridgeCommand,
    kWatchPhaseCount
};

// Frame-id-aligned GPU sample, patched into the row of its production frame.
struct AgentGpuSample {
    uint8_t valid = 0;
    float frameMs = 0.0f;
    float uploadMs = 0.0f;
    float preMs = 0.0f;
    float surfaceMs = 0.0f;
    float rayMs = 0.0f;
    float overlayMs = 0.0f;
    float uiMs = 0.0f;
    uint64_t observedAtFrame = 0;  // frame that read/retired this sample (diagnostic)
};

// Frame-id-aligned ownership sample, patched into the row of its production frame.
struct AgentOwnershipSample {
    uint8_t valid = 0;
    uint32_t parentHeldPixels = 0;
    uint32_t parentHeldPct = 0;
    uint32_t missPct = 0;
    uint32_t unsafeNearMissPct = 0;
    uint32_t terrainPct = 0;
    uint32_t voxelTerrainPct = 0;
    float midVoxelShare = 0.0f;
    float farSvoShare = 0.0f;
    float skyShare = 0.0f;
    uint64_t observedAtFrame = 0;
};

struct AgentFrameTelemetry {
    uint64_t frame = 0;
    float rawMs = 0.0f;          // legacy: interval ending at this frame's start (= prev frame duration)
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

    // --- Slice 0 L4: aligned timing + decomposition (additive) ---
    float intervalMs = 0.0f;     // aligned start(F)->start(F+1); patched at F+1; 0 until valid
    float tailMs = 0.0f;         // intervalMs - bodyMs (loop tail + post-body logging)
    uint8_t intervalValid = 0;

    float endFrameMs = 0.0f;
    float cmdFinalizeMs = 0.0f;
    float swapBuffersMs = 0.0f;
    float signalGenMs = 0.0f;
    float postRenderUiMs = 0.0f;      // perfGapStart(28915) -> perfLoggingStart(29953)
    float postRenderLogMs = 0.0f;     // perfLoggingStart(29953) -> after logging (31719)
    float postRenderRenderMs = 0.0f;  // after logging -> perfEndFrameStart(31824)
    float postRenderOtherMs = 0.0f;   // residual: gap - (ui+log+render+endFrame+cmdFinalize+swap)
    float gpuTimingReadMs = 0.0f;

    float sparseClipmapParentHeldMs = 0.0f;
    uint8_t sparseClipmapParentHeldRan = 0;
    float sparseClipmapViewProbeMs = 0.0f;
    uint8_t sparseClipmapViewProbeRan = 0;
    float sparseClipmapOtherMs = 0.0f;  // residual inside sparse_clipmap_prep_ms

    // Clipmap pump internals (cheap fields from SparseClipmapCacheStats)
    float clipPumpHeightMs = 0.0f;
    float clipPumpVoxelMs = 0.0f;
    float clipHeightJoinMs = 0.0f;
    float clipHeightWorkerMaxMs = 0.0f;
    float clipParallelWallMs = 0.0f;
    uint32_t clipParallelBricks = 0;
    uint32_t clipParallelWorkers = 0;
    uint32_t clipAsyncPending = 0;
    uint32_t clipAsyncApplied = 0;
    float clipAsyncWorkerMs = 0.0f;

    // GPU timings (aligned to this row once PatchGpuSample lands)
    uint8_t gpuValid = 0;
    uint16_t gpuSampleLagFrames = 0;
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

    // Ownership counters (aligned to this row once PatchOwnershipSample lands)
    uint8_t ownershipValid = 0;
    uint16_t ownershipSampleLagFrames = 0;
    uint32_t parentHeldPixels = 0;
    uint32_t parentHeldPct = 0;
    uint32_t missPct = 0;
    uint32_t unsafeNearMissPct = 0;
    uint32_t terrainPct = 0;
    uint32_t voxelTerrainPct = 0;
    float midVoxelShare = 0.0f;
    float farSvoShare = 0.0f;
    float skyShare = 0.0f;

    // Settled-state snapshot + counters
    uint8_t settled = 0;
    uint32_t settleGenQueued = 0;
    uint32_t settleUploadQueued = 0;
    uint32_t settleSurfaceQueued = 0;
    uint32_t settleResidentBricks = 0;
    uint32_t settleResidentMissingSurface = 0;
    uint32_t settleAsyncExactPending = 0;
    uint32_t settleAsyncSurfacePending = 0;
    uint32_t settleDeferredDownstream = 0;
    uint32_t settleMidMissingVoxel = 0;
    uint32_t settleMidQueuedVoxel = 0;
    uint32_t settleMidMissingTiles = 0;
    uint32_t settleMidQueuedTiles = 0;
    uint32_t settleMidAsyncPending = 0;

    // Stall watchdog
    uint8_t stallFlag = 0;           // intervalMs >= watchdog threshold
    uint8_t stallWatchdogFired = 0;  // watchdog observed the stall while in-frame
    uint8_t stallPhase = 0;          // AgentWatchdogPhase at first detection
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

    // Optional watchdog diagnostics (all called from the watchdog thread; must be
    // safe to call from a non-render thread).
    uint32_t (*deviceRemovedReason)(void* ctx) = nullptr;  // HRESULT as uint32; 0 = S_OK
    uint64_t (*fenceCompleted)(void* ctx) = nullptr;       // GetLastCompletedFenceValue
    void* gpuContext = nullptr;    // ctx for deviceRemovedReason
    void* fenceContext = nullptr;  // ctx for fenceCompleted
};

struct AgentExitReport {
    uint64_t exitRequestedFrame = 0;
    uint64_t loopExitFrame = 0;
    int exitCode = 0;
    double exitCmdToLoopExitMs = 0.0;
    double workerShutdownMs = 0.0;
    double bridgeShutdownMs = 0.0;   // filled by AgentBridge::Shutdown
    double teardownMs = 0.0;         // loop exit -> end of teardown
    double totalExitMs = 0.0;        // exit command -> WriteExitReport
    uint32_t surfaceWorkersStopped = 0;
    uint32_t clipmapWorkersStopped = 0;
    bool workersJoined = false;
    bool portSocketClosed = false;   // filled by AgentBridge::Shutdown
    bool wsacleanupDone = false;     // filled by AgentBridge::Shutdown
    std::string note;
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

    // Frame-id-aligned patches (main thread only).
    void PatchFrameInterval(uint64_t frame, float intervalMs, float tailMs);
    void PatchGpuSample(uint64_t sourceFrame, const AgentGpuSample& sample);
    void PatchOwnershipSample(uint64_t sourceFrame, const AgentOwnershipSample& sample);

    // Stall watchdog (main thread; calls are cheap relaxed atomic stores).
    void WatchdogBeginFrame(uint64_t frame, uint64_t qpcTicks);
    void WatchdogPhase(uint8_t phase);
    void WatchdogGpuWait(uint64_t fenceValue);
    void WatchdogClear();

    // Start-up provenance.
    void SetShaderGuardRoot(const std::string& shaderRoot);

    // Clean-exit report (call after Shutdown()/teardown; writes JSON file).
    bool WriteExitReport(const AgentExitReport& report);
    uint64_t ExitRequestedQpc() const;
    uint64_t ExitRequestedFrame() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

}  // namespace VENPOD::Tools
