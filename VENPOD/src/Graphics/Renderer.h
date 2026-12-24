#pragma once

// =============================================================================
// VENPOD Renderer - Main rendering orchestrator
// =============================================================================

#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <filesystem>
#include "RHI/DX12Device.h"
#include "RHI/DX12CommandQueue.h"
#include "RHI/DescriptorHeap.h"
#include "RHI/GPUBuffer.h"
#include "RHI/ShaderCompiler.h"
#include "RHI/DX12ComputePipeline.h"
#include "RHI/DX12GraphicsPipeline.h"
#include "../Core/Window.h"
#include "../Utils/Result.h"
#include <array>

using Microsoft::WRL::ComPtr;

namespace VENPOD::Graphics {

struct PendingBackbufferCapture;

// Renderer configuration
struct RendererConfig {
    uint32_t cbvSrvUavDescriptorCount = 4096;
    uint32_t rtvDescriptorCount = 32;
    uint32_t dsvDescriptorCount = 8;
    std::filesystem::path shaderPath;
    bool debugShaders = false;
    bool backgroundPassEnabled = false;
    float backgroundPassScale = 1.0f;
    bool backgroundPassSurfaceRaymarchFill = false;
    bool backgroundPassClearProbe = false;
    bool backgroundPassForceColor = false;
    bool backgroundPassCompositeDebug = false;
    bool backgroundPassCompositeForceColor = false;
    bool backgroundPassForegroundMask = false;
    bool midPassEnabled = false;
    float midPassScale = 0.5f;
    bool sparseSurfaceDepthPrepass = false;
    bool debugMidUnderlayDepthContract = false;
    bool debugMidMeshNearestOracle = false;
    bool debugMidMeshNearestOracleFaultDepthOffset = false;
    uint32_t debugMidMeshNearestOracleDropReadbackFrame = UINT32_MAX;
    std::filesystem::path debugMidMeshNearestOracleRawDir;
    uint32_t debugMidMeshNearestOracleRawStartFrame = 0;
    uint32_t debugMidMeshNearestOracleRawIntervalFrames = 1;
    uint32_t debugMidMeshNearestOracleRawCount = 0;
    bool debugTerrainEvidence = false;
    bool debugTerrainEvidenceFaultOwnerZero = false;
    bool debugTerrainEvidenceFaultOverlapDepth = false;
    bool debugTerrainEvidenceFaultBackgroundDepth = false;
    bool debugTerrainEvidenceFaultObserverMutation = false;
    uint32_t debugTerrainEvidenceDropReadbackFrame = UINT32_MAX;
    std::filesystem::path debugTerrainEvidenceRawDir;
    uint32_t debugTerrainEvidenceRawStartFrame = 0;
    uint32_t debugTerrainEvidenceRawIntervalFrames = 1;
    uint32_t debugTerrainEvidenceRawCount = 0;
    bool debugRaymarchBackgroundCandidate = false;
    bool debugRaymarchBackgroundEquivalence = false;
    bool debugRaymarchBackgroundEquivalenceFaultColor = false;
    uint32_t debugRaymarchPreCompositeFaultMode = 0;
    uint32_t debugRaymarchPreCompositeFaultFrame = UINT32_MAX;
    uint32_t debugRaymarchPreCompositeFaultX = 0;
    uint32_t debugRaymarchPreCompositeFaultY = 0;
    bool debugRaymarchFinalEquivalenceFaultColor = false;
    bool debugRaymarchFinalEquivalenceFaultDepth = false;
};

class Renderer {
public:
    struct CameraParams;

    Renderer() = default;
    ~Renderer() = default;

    // Non-copyable
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    Result<void> Initialize(
        DX12Device& device,
        DX12CommandQueue& commandQueue,
        VENPOD::Window& window,
        const RendererConfig& config
    );

    void Shutdown();

    // Begin/End frame for rendering
    void BeginFrame(ID3D12GraphicsCommandList* cmdList, uint32_t frameIndex);
    void EndFrame(ID3D12GraphicsCommandList* cmdList, uint32_t frameIndex);
    void RetireMidMeshNearestOracle(uint32_t frameIndex);
    void RetireAllMidMeshNearestOracleReadbacks();
    void QueueTerrainEvidenceReadback(
        ID3D12GraphicsCommandList* cmdList,
        uint32_t frameNumber,
        const CameraParams& camera);
    void RenderQueuedTerrainEvidenceObservers(
        ID3D12GraphicsCommandList* cmdList);
    void RetireTerrainEvidence(uint32_t frameIndex);
    void RetireAllTerrainEvidenceReadbacks();

    // Render the fullscreen pass
    void RenderFullscreen(ID3D12GraphicsCommandList* cmdList);

    struct BackgroundPassInfo {
        bool active = false;
        uint32_t fullWidth = 0;
        uint32_t fullHeight = 0;
        uint32_t backgroundWidth = 0;
        uint32_t backgroundHeight = 0;
        float scale = 1.0f;
        bool surfaceRaymarchFill = false;
        bool clearProbe = false;
        bool forceColor = false;
        bool compositeDebug = false;
        bool compositeForceColor = false;
        bool foregroundMask = false;
    };

    BackgroundPassInfo GetBackgroundPassInfo() const;
    bool QueueBackgroundPassCapture(
        ID3D12GraphicsCommandList* cmdList,
        uint32_t frameNumber,
        const std::filesystem::path& outputPath,
        PendingBackbufferCapture& outCapture);

    // Camera parameters for rendering
    struct CameraParams {
        float posX, posY, posZ;
        float forwardX, forwardY, forwardZ;
        float rightX, rightY, rightZ;
        float upX, upY, upZ;
        float fov;
        float aspectRatio;
        float raymarchMaxDistance = 2500.0f;
        uint32_t raymarchMaxSteps = 2048;
        float farFieldQuality = 1.0f;
        float renderQuality = 1.0f;
        uint32_t frameIndex = 0;
        bool renderOwnershipStatsEnabled = false;
        bool backgroundPassSurfaceRaymarchFill = false;
        float midFieldStartDistance = 480.0f;
        float midFieldEndDistance = 4200.0f;
        float midFieldCellSize = 16.0f;
        float midFieldFarHandoffDistance = 2786.4f;
        float midFieldHeightCoverage = 0.0f;
        float midFieldVoxelCoverage = 0.0f;
        float midFieldVoxelInterestCoverage = 0.0f;
        float midFieldVoxelWorstRingCoverage = 0.0f;
        uint32_t midFieldResidentHeightTiles = 0;
        uint32_t midFieldResidentVoxelBricks = 0;
        float surfaceRasterMinDistance = 0.0f;
        float surfaceRasterMaxDistance = 0.0f;
        float publicSurfaceRasterMaxDistance = 0.0f;
        bool surfaceRasterUseXzClip = true;
        bool terrainOwnershipContractActive = false;
        float exactNearDistance = 0.0f;
        float farSvoStepQualityGate = 0.92f;
        // L3 motion guard: nearest missing-visible-height-tile distance this frame
        // (0 = guard off / startup). Shader reads it via surfaceRasterParams.y to
        // suppress the bare far-water fallback beyond the streamed mid region.
        float midStreamSafeDistance = 0.0f;
        uint32_t worldSeed = 12345u;
        uint32_t debugMode = 0;
    };

    // Brush preview parameters for rendering
    struct BrushPreview {
        float posX, posY, posZ;
        float radius;
        uint32_t material;
        uint32_t shape;
        bool hasValidPosition;
    };

    struct CharacterPreview {
        float feetX, feetY, feetZ;
        bool visible;
    };

    struct SparseFarField {
        DescriptorHandle nodeSRV;
        DescriptorHandle pageSRV;
        DescriptorHandle pageIndexSRV;
        uint32_t nodeCount = 0;
        uint32_t pageCount = 0;
        uint32_t pageIndexCount = 0;
        int32_t pageRadius = 0;
        float pageSize = 0.0f;
        float rootMinY = 0.0f;
        uint32_t seed = 12345u;
        float uploadCoverageRatio = 0.0f;
        float pageCoverageRatio = 0.0f;
        bool ready = false;
        bool enabled = false;
    };

    struct SparseNearField {
        DescriptorHandle brickPoolSRV;
        DescriptorHandle pageTableSRV;
        DescriptorHandle occupancySRV;
        DescriptorHandle pageGenerationSRV;
        DescriptorHandle midClipmapMetadataSRV;
        DescriptorHandle midClipmapLookupSRV;
        DescriptorHandle midClipmapSamplesSRV;
        DescriptorHandle midVoxelClipmapMetadataSRV;
        DescriptorHandle midVoxelClipmapLookupSRV;
        DescriptorHandle midVoxelClipmapSamplesSRV;
        DescriptorHandle surfaceFacesSRV;
        DescriptorHandle surfaceRangesSRV;
        DescriptorHandle renderOwnershipUAV;
        uint32_t maxBrickPages = 0;
        uint32_t pageTableCapacity = 0;
        uint32_t midClipmapTileCount = 0;
        uint32_t midClipmapTileSampleSide = 0;
        uint32_t midVoxelClipmapBrickCount = 0;
        uint32_t surfaceFaceCount = 0;
        uint32_t surfaceRangeCount = 0;
        uint32_t surfaceRangeTableCapacity = 0;
        uint32_t surfaceSerial = 0;
        uint32_t bindingMask = 0x3FFu;
        float ownershipCenterX = 0.0f;
        float ownershipCenterY = 0.0f;
        float ownershipCenterZ = 0.0f;
        float ownershipRadius = 0.0f;
        bool enabled = false;
        bool sparseOnly = false;
        bool surfaceAuthoritative = false;
        bool surfaceRaymarchFill = true;
        bool midClipmapEnabled = false;
        bool surfaceEnabled = false;
        bool voxelTerrainOnly = false;
        bool walkingMidVoxelDda = false;
    };

    // Render voxels with raymarch shader (binds voxel resources)
    void RenderVoxels(
        ID3D12GraphicsCommandList* cmdList,
        const DescriptorHandle& voxelGridSRV,
        const DescriptorHandle& chunkValidMaskSRV,
        const DescriptorHandle& materialPaletteSRV,
        uint32_t gridSizeX,
        uint32_t gridSizeY,
        uint32_t gridSizeZ,
        const CameraParams& camera,
        float regionOriginX,
        float regionOriginY,
        float regionOriginZ,
        const BrushPreview* brushPreview = nullptr,
        const CharacterPreview* characterPreview = nullptr,
        const SparseFarField* sparseFarField = nullptr,
        const SparseNearField* sparseNearField = nullptr
    );

    // P2 editable-SVDAG pass: a separate fullscreen raymarch over the DAG, composited
    // behind the near mesh via stencil==0 ownership (mirrors the fullscreen pass state)
    // + alpha blend. Drawn AFTER RenderVoxels and BEFORE overlays; gated by the caller.
    void RenderDagRaymarch(
        ID3D12GraphicsCommandList* cmdList,
        const DescriptorHandle& dagNodeSRV,
        const DescriptorHandle& dagChildPtrSRV,
        const DescriptorHandle& dagPageSRV,
        const DescriptorHandle& dagPageIndexSRV,
        const CameraParams& camera,
        uint32_t dagPageCount,
        uint32_t dagNodeCount,
        float pageSize,
        int32_t pageRadius,
        float rootMinY
    );

    void RenderSparseSurfaceFaces(
        ID3D12GraphicsCommandList* cmdList,
        const DescriptorHandle& surfaceFacesSRV,
        const DescriptorHandle& materialPaletteSRV,
        uint32_t surfaceFaceCount,
        const CameraParams& camera,
        ID3D12Resource* indirectDrawArgs = nullptr,
        uint32_t indirectDrawCommandCount = 0,
        ID3D12Resource* indirectDrawCount = nullptr,
        const D3D12_VERTEX_BUFFER_VIEW* surfaceVertexIdView = nullptr,
        const D3D12_INDEX_BUFFER_VIEW* surfaceIndexView = nullptr,
        uint32_t surfaceVertexIdCapacityFaces = 0,
        uint32_t surfaceRecordCount = 0,
        uint32_t surfaceUploadedSerial = 0,
        const DescriptorHandle* surfaceRecordsSRV = nullptr,
        const DescriptorHandle* surfaceClustersSRV = nullptr,
        const DescriptorHandle* renderOwnershipUAV = nullptr,
        const DescriptorHandle* sparseBrickPoolSRV = nullptr,
        const DescriptorHandle* sparsePageTableSRV = nullptr,
        const DescriptorHandle* sparseOccupancySRV = nullptr,
        const DescriptorHandle* sparsePageGenerationSRV = nullptr,
        uint32_t sparseMaxBrickPages = 0,
        uint32_t sparsePageTableCapacity = 0,
        uint32_t surfaceDebugPassKind = 0
    );

    void RenderOverlays(
        ID3D12GraphicsCommandList* cmdList,
        const DescriptorHandle& materialPaletteSRV,
        const CameraParams& camera,
        const BrushPreview* brushPreview = nullptr,
        const CharacterPreview* characterPreview = nullptr
    );

    // Render crosshair at screen center
    void RenderCrosshair(ID3D12GraphicsCommandList* cmdList);

    // Handle window resize
    Result<void> OnResize(uint32_t width, uint32_t height);

    // Accessors
    DescriptorHeapManager& GetHeapManager() { return m_heapManager; }
    ShaderCompiler& GetShaderCompiler() { return m_shaderCompiler; }
    DX12GraphicsPipeline& GetFullscreenPipeline() { return m_fullscreenPipeline; }
    ID3D12DescriptorHeap* GetShaderVisibleHeap() const { return m_heapManager.GetShaderVisibleCbvSrvUavHeap(); }
    ID3D12Device* GetDevice() const { return m_device->GetDevice(); }

private:
    Result<void> CreateFullscreenPipeline(ID3D12Device* device);
    Result<void> CreateShallowTerrainRepairPipeline(
        ID3D12Device* device,
        GraphicsPipelineDesc fullscreenDesc);
    // Builds the "mid-only" raymarch overlay PSO. It reuses the fullscreen
    // raymarch pipeline's root signature / depth-stencil / RTV description
    // (passed in as fullscreenDesc) and only swaps the pixel shader for the
    // RAYMARCH_MID_ONLY=1 variant plus alpha-over blending.
    Result<void> CreateMidPassPipeline(ID3D12Device* device, GraphicsPipelineDesc fullscreenDesc);
    Result<void> CreateDagRaymarchPipeline(ID3D12Device* device);
    Result<void> CreateSparseSurfacePipeline(ID3D12Device* device);
    Result<void> CreateOverlayPipeline(ID3D12Device* device);
    Result<void> CreateBackgroundCompositePipeline(ID3D12Device* device);
    Result<void> CreateBackgroundTemporalPipeline(ID3D12Device* device);
    Result<void> CreateSparseSurfaceDrawCommandSignature(ID3D12Device* device);
    Result<void> CreateRTVsForSwapchain();
    Result<void> CreateDepthBuffer();
    Result<void> CreateMidMeshNearestOracleResources();
    void DestroyMidMeshNearestOracleResources();
    void QueueMidMeshNearestOracleReadback(
        ID3D12GraphicsCommandList* cmdList,
        uint32_t frameNumber);
    Result<void> CreateTerrainEvidenceResources();
    void DestroyTerrainEvidenceResources();
    Result<void> CreateBackgroundPassResources();
    void DestroyBackgroundPassResources();
    Result<void> CreateMidPassResources();
    void DestroyMidPassResources();
    Result<void> CreateMidCompositePipeline(ID3D12Device* device);
    bool UseBackgroundPassSplit() const;
    void SetMainRenderTarget(ID3D12GraphicsCommandList* cmdList);
    void SetViewportAndScissor(ID3D12GraphicsCommandList* cmdList, uint32_t width, uint32_t height);

    // References to core systems (not owned)
    DX12Device* m_device = nullptr;
    DX12CommandQueue* m_commandQueue = nullptr;
    VENPOD::Window* m_window = nullptr;

    // Owned resources
    DescriptorHeapManager m_heapManager;
    ShaderCompiler m_shaderCompiler;
    DescriptorHandle m_imguiReservedSrv;

    // Fullscreen rendering pipeline
    DX12GraphicsPipeline m_fullscreenPipeline;
    DX12GraphicsPipeline m_backgroundOnlyPipeline;
    DX12GraphicsPipeline m_backgroundOnlyEvidencePipeline;
    DX12GraphicsPipeline m_shallowTerrainRepairPipeline;
    DX12ComputePipeline m_exactTerrainRepairDepthPipeline;
    DX12GraphicsPipeline m_midPassPipeline;
    DX12GraphicsPipeline m_dagRaymarchPipeline;
    DX12GraphicsPipeline m_sparseSurfacePipeline;
    DX12GraphicsPipeline m_sparseSurfaceDepthPrepassPipeline;
    DX12GraphicsPipeline m_sparseSurfaceUnderlayPipeline;
    DX12GraphicsPipeline m_sparseSurfaceUnderlayDepthPrepassPipeline;
    DX12GraphicsPipeline m_sparseSurfaceUnderlayMrtPipeline;
    DX12GraphicsPipeline m_sparseSurfaceMidNearestOraclePipeline;
    DX12GraphicsPipeline m_sparseSurfaceTerrainWinnerPipeline;
    DX12GraphicsPipeline m_sparseSurfaceTerrainUnderlayWinnerPipeline;
    DX12GraphicsPipeline m_sparseSurfaceTerrainAttemptPipeline;
    DX12GraphicsPipeline m_overlayPipeline;
    DX12GraphicsPipeline m_backgroundCompositePipeline;
    DX12GraphicsPipeline m_backgroundEvidenceAttemptPipeline;
    DX12GraphicsPipeline m_midCompositePipeline;
    ComPtr<ID3D12CommandSignature> m_sparseSurfaceDrawSignature;
    CompiledShader m_fullscreenVS;
    CompiledShader m_fullscreenPS;
    CompiledShader m_backgroundOnlyPS;
    CompiledShader m_backgroundOnlyEvidencePS;
    CompiledShader m_shallowTerrainRepairPS;
    CompiledShader m_exactTerrainRepairDepthCS;
    CompiledShader m_midPassPS;
    CompiledShader m_dagRaymarchPS;
    CompiledShader m_sparseSurfaceVS;
    CompiledShader m_sparseSurfacePS;
    CompiledShader m_sparseSurfaceMrtPS;
    CompiledShader m_sparseSurfaceNearestOraclePS;
    CompiledShader m_sparseSurfaceTerrainWinnerPS;
    CompiledShader m_sparseSurfaceTerrainAttemptPS;
    CompiledShader m_sparseSurfaceEarlyDepthPS;
    CompiledShader m_sparseSurfaceDepthPrepassPS;
    CompiledShader m_overlayPS;
    CompiledShader m_backgroundCompositePS;
    CompiledShader m_backgroundEvidenceAttemptPS;
    CompiledShader m_midCompositePS;
    std::array<UploadBuffer, VENPOD::Window::BUFFER_COUNT> m_frameConstantUploads;
    std::array<
        UploadBuffer,
        VENPOD::Window::BUFFER_COUNT> m_exactTerrainRepairConstantUploads;
    std::array<UploadBuffer, VENPOD::Window::BUFFER_COUNT> m_sparseSurfaceConstantUploads;
    std::array<UploadBuffer, VENPOD::Window::BUFFER_COUNT> m_overlayConstantUploads;
    std::array<UploadBuffer, VENPOD::Window::BUFFER_COUNT> m_dagConstantUploads;
    GPUBuffer m_dummyRenderOwnershipUAV;
    GPUBuffer m_terrainAttemptMask;
    GPUBuffer m_terrainAttemptMinDepthD24;
    GPUBuffer m_terrainAttemptMaxDepthD24;
    static constexpr uint32_t kTerrainSparseOwnerCount = 2u;
    std::array<GPUBuffer, kTerrainSparseOwnerCount>
        m_terrainAttemptOwnerMinDepthD24;
    std::array<GPUBuffer, kTerrainSparseOwnerCount>
        m_terrainAttemptOwnerMaxDepthD24;

    struct TerrainSparseObservation {
        D3D12_GPU_VIRTUAL_ADDRESS constantsGpuAddress = 0;
        DescriptorHandle surfaceFacesSRV;
        DescriptorHandle materialPaletteSRV;
        DescriptorHandle surfaceRecordsSRV;
        DescriptorHandle surfaceClustersSRV;
        DescriptorHandle sparseBrickPoolSRV;
        DescriptorHandle sparsePageTableSRV;
        DescriptorHandle sparseOccupancySRV;
        DescriptorHandle sparsePageGenerationSRV;
        ID3D12Resource* indirectDrawArgs = nullptr;
        uint32_t indirectDrawCommandCount = 0;
        ID3D12Resource* indirectDrawCount = nullptr;
        D3D12_VERTEX_BUFFER_VIEW vertexView = {};
        D3D12_INDEX_BUFFER_VIEW indexView = {};
        uint32_t drawableFaceCount = 0;
        uint32_t ownerId = 0;
    };
    std::vector<TerrainSparseObservation> m_terrainSparseObservations;
    uint32_t m_terrainObserverDrawsThisFrame = 0;

    uint32_t m_currentFrameIndex = 0;
    uint32_t m_sparseSurfaceConstantUploadCursor = 0;
    static constexpr uint64_t kFrameConstantUploadBytes = 512;
    static constexpr uint32_t kSparseSurfaceConstantUploadSlots = 64;
    static constexpr uint64_t kSparseSurfaceConstantUploadBytes =
        kFrameConstantUploadBytes * kSparseSurfaceConstantUploadSlots;

    // RTV handles for swapchain buffers
    DescriptorHandle m_rtvHandles[VENPOD::Window::BUFFER_COUNT];
    DescriptorHandle m_dsvHandle;
    ComPtr<ID3D12Resource> m_depthBuffer;
    DescriptorHandle m_midMeshNearestOracleDsv;
    DescriptorHandle m_midMeshNearestOracleRtv;
    DescriptorHandle m_midMeshProductionDepthRtv;
    ComPtr<ID3D12Resource> m_midMeshNearestOracleDepth;
    ComPtr<ID3D12Resource> m_midMeshNearestOracleOutput;
    ComPtr<ID3D12Resource> m_midMeshProductionDepthOutput;
    ComPtr<ID3D12Resource> m_midMeshProductionBeforeOracleOutput;
    struct MidMeshNearestOracleReadbackSlot {
        ComPtr<ID3D12Resource> oracle;
        ComPtr<ID3D12Resource> production;
        ComPtr<ID3D12Resource> productionBeforeOracle;
        uint32_t frame = 0;
        bool pending = false;
        bool rawRequested = false;
    };
    std::array<
        MidMeshNearestOracleReadbackSlot,
        VENPOD::Window::BUFFER_COUNT> m_midMeshNearestOracleReadbacks;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT
        m_midMeshNearestOracleReadbackFootprint = {};
    uint64_t m_midMeshNearestOracleReadbackBytes = 0;
    uint32_t m_midMeshNearestOracleRawQueued = 0;
    DescriptorHandle m_terrainEvidenceOwnerRtv;
    DescriptorHandle m_terrainEvidenceDepthRtv;
    DescriptorHandle m_terrainEvidenceDsv;
    ComPtr<ID3D12Resource> m_terrainEvidenceOwner;
    ComPtr<ID3D12Resource> m_terrainEvidenceDepth;
    ComPtr<ID3D12Resource> m_terrainEvidenceDepthStencil;
    ComPtr<ID3D12Resource> m_terrainMainColorBefore;
    ComPtr<ID3D12Resource> m_terrainMainColorAfter;
    ComPtr<ID3D12Resource> m_terrainMainDepthBefore;
    ComPtr<ID3D12Resource> m_terrainMainDepthAfter;
    struct TerrainEvidenceReadbackSlot {
        ComPtr<ID3D12Resource> owner;
        ComPtr<ID3D12Resource> depth;
        ComPtr<ID3D12Resource> exactRepairDistance;
        ComPtr<ID3D12Resource> exactHeightProbes;
        ComPtr<ID3D12Resource> attempt;
        ComPtr<ID3D12Resource> minDepthD24;
        ComPtr<ID3D12Resource> maxDepthD24;
        std::array<
            ComPtr<ID3D12Resource>,
            kTerrainSparseOwnerCount> ownerMinDepthD24;
        std::array<
            ComPtr<ID3D12Resource>,
            kTerrainSparseOwnerCount> ownerMaxDepthD24;
        ComPtr<ID3D12Resource> mainColorBefore;
        ComPtr<ID3D12Resource> mainColorAfter;
        ComPtr<ID3D12Resource> mainDepthBefore;
        ComPtr<ID3D12Resource> mainDepthAfter;
        ComPtr<ID3D12Resource> backgroundMonolith;
        ComPtr<ID3D12Resource> backgroundCandidate;
        ComPtr<ID3D12Resource> finalMonolithColor;
        ComPtr<ID3D12Resource> finalCandidateColor;
        ComPtr<ID3D12Resource> finalMonolithDepth;
        ComPtr<ID3D12Resource> finalCandidateDepth;
        uint32_t frame = 0;
        bool pending = false;
        bool rawRequested = false;
        uint32_t observerDraws = 0;
        CameraParams camera = {};
    };
    std::array<
        TerrainEvidenceReadbackSlot,
        VENPOD::Window::BUFFER_COUNT> m_terrainEvidenceReadbacks;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT
        m_terrainEvidenceReadbackFootprint = {};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT
        m_terrainEvidenceDepthReadbackFootprint = {};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT
        m_terrainMainColorReadbackFootprint = {};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT
        m_terrainMainDepthReadbackFootprint = {};
    uint64_t m_terrainEvidenceReadbackBytes = 0;
    uint64_t m_terrainEvidenceDepthReadbackBytes = 0;
    uint64_t m_terrainMainColorReadbackBytes = 0;
    uint64_t m_terrainMainDepthReadbackBytes = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT
        m_backgroundEquivalenceReadbackFootprint = {};
    uint64_t m_backgroundEquivalenceReadbackBytes = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT
        m_backgroundFinalColorReadbackFootprint = {};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT
        m_backgroundFinalDepthReadbackFootprint = {};
    uint64_t m_backgroundFinalColorReadbackBytes = 0;
    uint64_t m_backgroundFinalDepthReadbackBytes = 0;
    uint64_t m_terrainAttemptReadbackBytes = 0;
    uint64_t m_exactTerrainHeightProbeBytes = 0;
    uint32_t m_terrainEvidenceRawQueued = 0;
    DescriptorHandle m_backgroundPassRtv;
    DescriptorHandle m_backgroundPassDsv;
    DescriptorHandle m_backgroundPassStagingSrv;
    DescriptorHandle m_backgroundPassSrv;
    DescriptorHandle m_backgroundEquivalenceCandidateStagingSrv;
    DescriptorHandle m_backgroundEquivalenceCandidateSrv;
    DescriptorHandle m_backgroundEvidenceOwnerRtv;
    DescriptorHandle m_backgroundEvidenceDepthRtv;
    DescriptorHandle m_backgroundEvidenceOwnerStagingSrv;
    DescriptorHandle m_backgroundEvidenceOwnerSrv;
    DescriptorHandle m_backgroundEvidenceDepthStagingSrv;
    DescriptorHandle m_backgroundEvidenceDepthSrv;
    DescriptorHandle m_exactTerrainRepairDistanceStagingSrv;
    DescriptorHandle m_exactTerrainRepairDistanceSrv;
    DescriptorHandle m_exactTerrainRepairDistanceStagingUav;
    DescriptorHandle m_exactTerrainRepairDistanceUav;
    DescriptorHandle m_backgroundFinalCandidateRtv;
    DescriptorHandle m_backgroundFinalCandidateDsv;
    ComPtr<ID3D12Resource> m_backgroundPassColor;
    ComPtr<ID3D12Resource> m_backgroundPassDepth;
    ComPtr<ID3D12Resource> m_backgroundEquivalenceMonolith;
    ComPtr<ID3D12Resource> m_backgroundEquivalenceCandidate;
    ComPtr<ID3D12Resource> m_backgroundEquivalenceFaultUpload;
    ComPtr<ID3D12Resource> m_backgroundFinalMonolithColor;
    ComPtr<ID3D12Resource> m_backgroundFinalCandidateColor;
    ComPtr<ID3D12Resource> m_backgroundFinalMonolithDepth;
    ComPtr<ID3D12Resource> m_backgroundFinalCandidateDepth;
    ComPtr<ID3D12Resource> m_backgroundEvidenceOwner;
    ComPtr<ID3D12Resource> m_backgroundEvidenceDepth;
    ComPtr<ID3D12Resource> m_exactTerrainRepairDistance;
    GPUBuffer m_exactTerrainHeightProbes;
    D3D12_RESOURCE_STATES m_backgroundPassColorState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_STATES m_backgroundEvidenceState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_STATES m_exactTerrainRepairDistanceState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    uint32_t m_backgroundPassWidth = 0;
    uint32_t m_backgroundPassHeight = 0;
    bool m_backgroundPassSurfaceRaymarchFillLastFrame = false;
    // Temporal accumulation history for the background pass (TAA lane, env
    // VENPOD_BG_TEMPORAL, default off). Increment 1: history buffer + per-frame
    // copy of the fresh background (plumbing only — the reprojected blend pass
    // replaces the copy in increment 2).
    ComPtr<ID3D12Resource> m_backgroundPassHistory;
    D3D12_RESOURCE_STATES m_backgroundPassHistoryState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    DescriptorHandle m_backgroundPassHistoryStagingSrv;
    DescriptorHandle m_backgroundPassHistorySrv;
    bool m_backgroundTemporalEnabled = false;
    // Increment 2: reprojected history blend pass over the fresh background.
    DX12GraphicsPipeline m_backgroundTemporalPipeline;
    CompiledShader m_backgroundTemporalPS;
    float m_backgroundTemporalBlend = 0.85f;
    // Previous frame's camera basis (pos+fov, fwd+aspect, right, up — same
    // packing as the frame constants) for the reprojection root constants.
    float m_backgroundPrevCamera[16] = {};
    bool m_backgroundPrevCameraValid = false;
    bool m_backgroundHistoryValid = false;

    // Low-resolution "mid" raymarch pass: rendered into a smaller color target
    // (alpha = mid coverage) then bilinear-upscale composited over the main RT,
    // mirroring the background pass split.
    DescriptorHandle m_midPassRtv;
    DescriptorHandle m_midPassStagingSrv;
    DescriptorHandle m_midPassSrv;
    DescriptorHandle m_midEvidenceOwnerRtv;
    DescriptorHandle m_midEvidenceDepthRtv;
    DescriptorHandle m_midEvidenceOwnerStagingSrv;
    DescriptorHandle m_midEvidenceOwnerSrv;
    DescriptorHandle m_midEvidenceDepthStagingSrv;
    DescriptorHandle m_midEvidenceDepthSrv;
    ComPtr<ID3D12Resource> m_midPassColor;
    ComPtr<ID3D12Resource> m_midEvidenceOwner;
    ComPtr<ID3D12Resource> m_midEvidenceDepth;
    D3D12_RESOURCE_STATES m_midPassColorState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_STATES m_midEvidenceState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    uint32_t m_midPassWidth = 0;
    uint32_t m_midPassHeight = 0;

    // Configuration
    RendererConfig m_config;
    uint32_t m_width = 0;
    uint32_t m_height = 0;
};

} // namespace VENPOD::Graphics
