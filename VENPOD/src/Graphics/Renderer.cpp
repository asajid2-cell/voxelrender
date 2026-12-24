#include "Renderer.h"
#include "Graphics/BackbufferCapture.h"
#include "RHI/d3dx12.h"
#include "Simulation/SparseTerrainGenerator.h"
#include "Simulation/TerrainCoverageOracle.h"
#include <spdlog/spdlog.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <type_traits>

namespace VENPOD::Graphics {

namespace {

constexpr UINT kSparseSurfaceMidStencilRef = 1u;
constexpr UINT kSparseSurfaceExactStencilRef = 1u;
constexpr uint32_t kTerrainOracleGridWidth = 128u;
constexpr uint32_t kTerrainOracleGridHeight = 72u;
constexpr float kTerrainOracleDepthTolerance = 0.02f;
constexpr uint32_t kTerrainHeightProbeCount = 256u;

struct TerrainOracleBinaryHeader {
    char magic[4] = {'V', 'N', 'T', 'O'};
    uint32_t version = 1u;
    uint32_t recordCount = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t frame = 0u;
    uint32_t worldSeed = 0u;
    uint32_t gridWidth = kTerrainOracleGridWidth;
    uint32_t gridHeight = kTerrainOracleGridHeight;
};
static_assert(sizeof(TerrainOracleBinaryHeader) == 36u);

struct TerrainOracleBinaryRecord {
    uint32_t x = 0u;
    uint32_t y = 0u;
    uint32_t status = 0u;
    uint32_t kind = 0u;
    float distance = 0.0f;
    uint32_t visitedColumns = 0u;
};
static_assert(sizeof(TerrainOracleBinaryRecord) == 24u);

struct TerrainHeightProbeRecord {
    uint32_t seed = 0u;
    int32_t worldX = 0;
    int32_t worldZ = 0;
    float height = 0.0f;
};
static_assert(sizeof(TerrainHeightProbeRecord) == 16u);

uint32_t MixTerrainHeightProbe(uint32_t value) {
    value ^= value >> 16u;
    value *= 0x7feb352du;
    value ^= value >> 15u;
    value *= 0x846ca68bu;
    value ^= value >> 16u;
    return value;
}

std::pair<int32_t, int32_t> TerrainHeightProbeCoordinate(
    const Renderer::CameraParams& camera,
    uint32_t probeIndex)
{
    constexpr int32_t radii[] = {64, 2048, 9000, 32768};
    const uint32_t band = std::min(probeIndex / 64u, 3u);
    const int32_t radius = radii[band];
    const uint32_t span =
        static_cast<uint32_t>(radius * 2 + 1);
    const uint32_t hashX = MixTerrainHeightProbe(
        camera.worldSeed ^
        ((probeIndex * 2u) * 0x9e3779b9u));
    const uint32_t hashZ = MixTerrainHeightProbe(
        camera.worldSeed ^
        ((probeIndex * 2u + 1u) * 0x9e3779b9u));
    const int32_t baseX =
        static_cast<int32_t>(std::floor(camera.posX));
    const int32_t baseZ =
        static_cast<int32_t>(std::floor(camera.posZ));
    return {
        baseX + static_cast<int32_t>(hashX % span) - radius,
        baseZ + static_cast<int32_t>(hashZ % span) - radius,
    };
}

Simulation::TerrainOracleRay BuildTerrainOracleRay(
    const Renderer::CameraParams& camera,
    uint32_t x,
    uint32_t y,
    uint32_t width,
    uint32_t height)
{
    const double ndcX =
        ((static_cast<double>(x) + 0.5) /
            static_cast<double>(std::max(width, 1u))) *
            2.0 -
        1.0;
    const double ndcY =
        1.0 -
        ((static_cast<double>(y) + 0.5) /
            static_cast<double>(std::max(height, 1u))) *
            2.0;
    const double tanHalfFov =
        std::tan(static_cast<double>(camera.fov) * 0.5);
    double directionX =
        static_cast<double>(camera.forwardX) +
        static_cast<double>(camera.rightX) * ndcX *
            tanHalfFov * static_cast<double>(camera.aspectRatio) +
        static_cast<double>(camera.upX) * ndcY * tanHalfFov;
    double directionY =
        static_cast<double>(camera.forwardY) +
        static_cast<double>(camera.rightY) * ndcX *
            tanHalfFov * static_cast<double>(camera.aspectRatio) +
        static_cast<double>(camera.upY) * ndcY * tanHalfFov;
    double directionZ =
        static_cast<double>(camera.forwardZ) +
        static_cast<double>(camera.rightZ) * ndcX *
            tanHalfFov * static_cast<double>(camera.aspectRatio) +
        static_cast<double>(camera.upZ) * ndcY * tanHalfFov;
    const double length = std::sqrt(
        directionX * directionX +
        directionY * directionY +
        directionZ * directionZ);
    if (std::isfinite(length) && length > 0.0) {
        directionX /= length;
        directionY /= length;
        directionZ /= length;
    }
    return {
        camera.posX,
        camera.posY,
        camera.posZ,
        directionX,
        directionY,
        directionZ,
    };
}

// Must match SharedTypes.hlsli FrameConstants exactly. Keeping the CPU mirror
// in one place avoids the renderer and sparse-surface paths drifting as the
// sparse backend adds ownership metadata.
struct FrameConstantsCpu {
    float cameraPosition[4];      // xyz = pos, w = fov
    float cameraForward[4];       // xyz = forward, w = aspectRatio
    float cameraRight[4];         // xyz = right, w = unused
    float cameraUp[4];            // xyz = up, w = unused
    float sunDirection[4];        // xyz = direction, w = intensity
    uint32_t gridSizeX;
    uint32_t gridSizeY;
    uint32_t gridSizeZ;
    float voxelScale;
    float viewportWidth;
    float viewportHeight;
    uint32_t frameIndex;
    uint32_t debugMode;
    float regionOrigin[4];        // xyz = world origin, w = unused
    float brushPosition[4];       // xyz = position, w = radius
    float brushParams[4];         // x = material, y = shape, z = hasValidPosition, w = unused
    float characterPosition[4];   // xyz = feet position, w = visible flag
    float farFieldParams[4];      // x = enabled, y = page count, z = node count, w = page size
    float renderBudgetParams[4];  // x = dense max dist, y = dense max steps, z = far quality, w = quality
    float farFieldGridParams[4];  // x = page radius, y = index side, z = root min Y, w = ownership stats flag
    float sparseNearParams[4];    // x = enabled, y = pages, z = table capacity, w = flags
    float midFieldParams[4];      // x = enabled, y = start dist, z = end dist, w = min cell size
    float surfaceParams[4];       // x = enabled, y = faces, z = ranges, w = range table capacity
    float nearOwnershipParams[4]; // xyz = sparse near owner center, w = owner radius
    float backgroundOwnershipParams[4]; // x = mid start, y = far handoff, z = mid end, w = valid
    float midResidencyParams[4];  // x/y = height/voxel coverage, z/w = resident height/voxel counts
    float farOwnershipParams[4];  // x = ready, y = upload coverage, z = page coverage, w = effective quality
    float exactNearParams[4];     // x = exact sparse voxel distance, y = world seed bits, z/w = mid voxel handoff coverage/worst ring
    float surfaceRasterParams[4]; // x = public exact sparse surface draw/resolve distance, y = mid safe distance, z = far SVO step quality gate
};

static_assert(sizeof(FrameConstantsCpu) == 368);
static_assert(std::is_standard_layout_v<FrameConstantsCpu>);
static_assert(offsetof(FrameConstantsCpu, cameraPosition) == 0u);
static_assert(offsetof(FrameConstantsCpu, cameraForward) == 16u);
static_assert(offsetof(FrameConstantsCpu, cameraRight) == 32u);
static_assert(offsetof(FrameConstantsCpu, cameraUp) == 48u);
static_assert(offsetof(FrameConstantsCpu, sunDirection) == 64u);
static_assert(offsetof(FrameConstantsCpu, gridSizeX) == 80u);
static_assert(offsetof(FrameConstantsCpu, gridSizeY) == 84u);
static_assert(offsetof(FrameConstantsCpu, gridSizeZ) == 88u);
static_assert(offsetof(FrameConstantsCpu, voxelScale) == 92u);
static_assert(offsetof(FrameConstantsCpu, viewportWidth) == 96u);
static_assert(offsetof(FrameConstantsCpu, viewportHeight) == 100u);
static_assert(offsetof(FrameConstantsCpu, frameIndex) == 104u);
static_assert(offsetof(FrameConstantsCpu, debugMode) == 108u);
static_assert(offsetof(FrameConstantsCpu, regionOrigin) == 112u);
static_assert(offsetof(FrameConstantsCpu, brushPosition) == 128u);
static_assert(offsetof(FrameConstantsCpu, brushParams) == 144u);
static_assert(offsetof(FrameConstantsCpu, characterPosition) == 160u);
static_assert(offsetof(FrameConstantsCpu, farFieldParams) == 176u);
static_assert(offsetof(FrameConstantsCpu, renderBudgetParams) == 192u);
static_assert(offsetof(FrameConstantsCpu, farFieldGridParams) == 208u);
static_assert(offsetof(FrameConstantsCpu, sparseNearParams) == 224u);
static_assert(offsetof(FrameConstantsCpu, midFieldParams) == 240u);
static_assert(offsetof(FrameConstantsCpu, surfaceParams) == 256u);
static_assert(offsetof(FrameConstantsCpu, nearOwnershipParams) == 272u);
static_assert(offsetof(FrameConstantsCpu, backgroundOwnershipParams) == 288u);
static_assert(offsetof(FrameConstantsCpu, midResidencyParams) == 304u);
static_assert(offsetof(FrameConstantsCpu, farOwnershipParams) == 320u);
static_assert(offsetof(FrameConstantsCpu, exactNearParams) == 336u);
static_assert(offsetof(FrameConstantsCpu, surfaceRasterParams) == 352u);

float FiniteOr(float value, float fallback) {
    return std::isfinite(value) ? value : fallback;
}

float ClampFinite(float value, float minValue, float maxValue, float fallback) {
    return std::clamp(FiniteOr(value, fallback), minValue, maxValue);
}

float NonNegativeFiniteOr(float value, float fallback) {
    return std::max(0.0f, FiniteOr(value, fallback));
}

float FloatBitsFromUint32(uint32_t value) {
    float bits = 0.0f;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

void LogTerrainEvidenceDeviceDiagnostics(ID3D12Device* device) {
    static bool logged = false;
    if (logged || !device) {
        return;
    }
    logged = true;

    const HRESULT removedReason = device->GetDeviceRemovedReason();
    spdlog::error(
        "TERRAIN_EVIDENCE_DEVICE removedReason=0x{:08X}",
        static_cast<uint32_t>(removedReason));

    ComPtr<ID3D12InfoQueue> infoQueue;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&infoQueue)))) {
        const UINT64 messageCount =
            infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter();
        const UINT64 firstMessage =
            messageCount > 32u ? messageCount - 32u : 0u;
        for (UINT64 index = firstMessage; index < messageCount; ++index) {
            SIZE_T messageBytes = 0u;
            if (FAILED(infoQueue->GetMessage(index, nullptr, &messageBytes)) ||
                messageBytes == 0u) {
                continue;
            }
            std::vector<std::byte> storage(messageBytes);
            auto* message =
                reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (SUCCEEDED(
                    infoQueue->GetMessage(
                        index,
                        message,
                        &messageBytes))) {
                spdlog::error(
                    "TERRAIN_EVIDENCE_D3D12_MESSAGE id={} severity={} text={}",
                    static_cast<uint32_t>(message->ID),
                    static_cast<uint32_t>(message->Severity),
                    message->pDescription ? message->pDescription : "");
            }
        }
    }

    ComPtr<ID3D12DeviceRemovedExtendedData1> dred;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dred)))) {
        return;
    }
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 breadcrumbs = {};
    if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput1(&breadcrumbs))) {
        uint32_t nodeIndex = 0u;
        for (const D3D12_AUTO_BREADCRUMB_NODE1* node =
                 breadcrumbs.pHeadAutoBreadcrumbNode;
             node && nodeIndex < 32u;
             node = node->pNext, ++nodeIndex) {
            const uint32_t completed =
                node->pLastBreadcrumbValue
                    ? *node->pLastBreadcrumbValue
                    : 0u;
            const uint32_t operationIndex =
                node->BreadcrumbCount > 0u
                    ? std::min(completed, node->BreadcrumbCount - 1u)
                    : 0u;
            const uint32_t operation =
                node->pCommandHistory && node->BreadcrumbCount > 0u
                    ? static_cast<uint32_t>(
                        node->pCommandHistory[operationIndex])
                    : UINT32_MAX;
            spdlog::error(
                "TERRAIN_EVIDENCE_DRED_BREADCRUMB node={} queue={} list={} "
                "completed={}/{} operation={}",
                nodeIndex,
                node->pCommandQueueDebugNameA
                    ? node->pCommandQueueDebugNameA
                    : "",
                node->pCommandListDebugNameA
                    ? node->pCommandListDebugNameA
                    : "",
                completed,
                node->BreadcrumbCount,
                operation);
        }
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT1 pageFault = {};
    if (SUCCEEDED(dred->GetPageFaultAllocationOutput1(&pageFault))) {
        spdlog::error(
            "TERRAIN_EVIDENCE_DRED_PAGE_FAULT va=0x{:016X} "
            "existingAllocations={} recentlyFreedAllocations={}",
            pageFault.PageFaultVA,
            pageFault.pHeadExistingAllocationNode ? 1u : 0u,
            pageFault.pHeadRecentFreedAllocationNode ? 1u : 0u);
    }
}

void LogTerrainEvidenceValidationSummary(ID3D12Device* device) {
    if (!device) {
        spdlog::error(
            "TERRAIN_EVIDENCE_D3D12_STATUS available=0 "
            "removedReason=0xFFFFFFFF messages=0 corruptions=0 "
            "errors=1 warnings=0");
        return;
    }

    const HRESULT removedReason = device->GetDeviceRemovedReason();
    ComPtr<ID3D12InfoQueue> infoQueue;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&infoQueue)))) {
        spdlog::error(
            "TERRAIN_EVIDENCE_D3D12_STATUS available=0 "
            "removedReason=0x{:08X} messages=0 corruptions=0 "
            "errors=1 warnings=0",
            static_cast<uint32_t>(removedReason));
        return;
    }

    const UINT64 messageCount =
        infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter();
    uint64_t corruptionCount = 0u;
    uint64_t errorCount = 0u;
    uint64_t warningCount = 0u;
    for (UINT64 index = 0u; index < messageCount; ++index) {
        SIZE_T messageBytes = 0u;
        if (FAILED(infoQueue->GetMessage(index, nullptr, &messageBytes)) ||
            messageBytes == 0u) {
            ++errorCount;
            continue;
        }
        std::vector<std::byte> storage(messageBytes);
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
        if (FAILED(
                infoQueue->GetMessage(
                    index,
                    message,
                    &messageBytes))) {
            ++errorCount;
            continue;
        }
        switch (message->Severity) {
        case D3D12_MESSAGE_SEVERITY_CORRUPTION:
            ++corruptionCount;
            break;
        case D3D12_MESSAGE_SEVERITY_ERROR:
            ++errorCount;
            break;
        case D3D12_MESSAGE_SEVERITY_WARNING:
            ++warningCount;
            break;
        default:
            break;
        }
        if (message->Severity <= D3D12_MESSAGE_SEVERITY_WARNING) {
            if (message->Severity == D3D12_MESSAGE_SEVERITY_WARNING) {
                spdlog::warn(
                    "TERRAIN_EVIDENCE_D3D12_MESSAGE id={} severity={} text={}",
                    static_cast<uint32_t>(message->ID),
                    static_cast<uint32_t>(message->Severity),
                    message->pDescription ? message->pDescription : "");
            } else {
                spdlog::error(
                    "TERRAIN_EVIDENCE_D3D12_MESSAGE id={} severity={} text={}",
                    static_cast<uint32_t>(message->ID),
                    static_cast<uint32_t>(message->Severity),
                    message->pDescription ? message->pDescription : "");
            }
        }
    }

    spdlog::info(
        "TERRAIN_EVIDENCE_D3D12_STATUS available=1 "
        "removedReason=0x{:08X} messages={} corruptions={} "
        "errors={} warnings={}",
        static_cast<uint32_t>(removedReason),
        messageCount,
        corruptionCount,
        errorCount,
        warningCount);
}

float VectorLength(float x, float y, float z) {
    return std::sqrt((x * x) + (y * y) + (z * z));
}

const Renderer::BrushPreview* SelectPublicBrushPreview(
    const Renderer::BrushPreview* brushPreview,
    const Renderer::CameraParams& camera)
{
    if (!brushPreview || !brushPreview->hasValidPosition) {
        return nullptr;
    }

    constexpr float kMinBrushPreviewDistance = 16.0f;
    constexpr float kBrushPreviewDistanceScale = 6.0f;
    constexpr float kMaxBrushPreviewAngularRadius = 0.16f;
    constexpr float kMaxBrushPreviewScreenHalfHeight = 0.22f;

    const float radius = brushPreview->radius;
    if (!std::isfinite(radius) || radius <= 0.0f) {
        return nullptr;
    }

    const float toBrushX = brushPreview->posX - camera.posX;
    const float toBrushY = brushPreview->posY - camera.posY;
    const float toBrushZ = brushPreview->posZ - camera.posZ;
    const float distToCenter = VectorLength(toBrushX, toBrushY, toBrushZ);
    if (!std::isfinite(distToCenter) || distToCenter <= 0.001f) {
        return nullptr;
    }

    const float minDistance = std::max(radius * kBrushPreviewDistanceScale, kMinBrushPreviewDistance);
    if (distToCenter < minDistance) {
        return nullptr;
    }

    const float forwardLength = VectorLength(camera.forwardX, camera.forwardY, camera.forwardZ);
    if (!std::isfinite(forwardLength) || forwardLength <= 0.001f) {
        return nullptr;
    }

    const float invDist = 1.0f / distToCenter;
    const float invForwardLength = 1.0f / forwardLength;
    const float forwardDot =
        ((toBrushX * invDist) * (camera.forwardX * invForwardLength)) +
        ((toBrushY * invDist) * (camera.forwardY * invForwardLength)) +
        ((toBrushZ * invDist) * (camera.forwardZ * invForwardLength));
    if (!std::isfinite(forwardDot) || forwardDot <= 0.05f) {
        return nullptr;
    }

    const float radiusOverDistance = std::clamp(radius / distToCenter, 0.0f, 1.0f);
    const float angularRadius = std::asin(radiusOverDistance);
    if (!std::isfinite(angularRadius) || angularRadius > kMaxBrushPreviewAngularRadius) {
        return nullptr;
    }

    const float tanHalfFov = std::tan(std::clamp(camera.fov, 0.1f, 3.0f) * 0.5f);
    const float screenHalfHeight = std::tan(angularRadius) / std::max(tanHalfFov, 0.001f);
    if (!std::isfinite(screenHalfHeight) || screenHalfHeight > kMaxBrushPreviewScreenHalfHeight) {
        return nullptr;
    }

    return brushPreview;
}

void LogSuppressedBrushPreview(
    const Renderer::BrushPreview* brushPreview,
    const Renderer::CameraParams& camera,
    const char* passName)
{
    if (!brushPreview || !brushPreview->hasValidPosition || (camera.frameIndex % 30u) != 0u) {
        return;
    }

    const float toBrushX = brushPreview->posX - camera.posX;
    const float toBrushY = brushPreview->posY - camera.posY;
    const float toBrushZ = brushPreview->posZ - camera.posZ;
    const float distToCenter = VectorLength(toBrushX, toBrushY, toBrushZ);
    const float radiusOverDistance =
        (std::isfinite(distToCenter) && distToCenter > 0.001f)
            ? std::clamp(brushPreview->radius / distToCenter, 0.0f, 1.0f)
            : 1.0f;
    const float angularRadius = std::asin(radiusOverDistance);
    const float tanHalfFov = std::tan(std::clamp(camera.fov, 0.1f, 3.0f) * 0.5f);
    const float screenHalfHeight = std::tan(angularRadius) / std::max(tanHalfFov, 0.001f);
    spdlog::warn(
        "BRUSH_PREVIEW_SUPPRESSED pass={} frame={} radius={:.2f} dist={:.2f} angularRad={:.3f} screenHalfHeight={:.3f}",
        passName,
        camera.frameIndex,
        brushPreview->radius,
        distToCenter,
        angularRadius,
        screenHalfHeight);
}

}

Result<void> Renderer::Initialize(
    DX12Device& device,
    DX12CommandQueue& commandQueue,
    VENPOD::Window& window,
    const RendererConfig& config)
{
    m_device = &device;
    m_commandQueue = &commandQueue;
    m_window = &window;
    m_config = config;
    m_width = window.GetWidth();
    m_height = window.GetHeight();

    // Initialize descriptor heap manager
    auto result = m_heapManager.Initialize(
        device.GetDevice(),
        config.cbvSrvUavDescriptorCount,
        config.rtvDescriptorCount,
        config.dsvDescriptorCount
    );
    if (!result) {
        return Error("Failed to initialize descriptor heap manager: {}", result.error());
    }
    m_imguiReservedSrv = m_heapManager.AllocateShaderVisibleCbvSrvUav();
    if (!m_imguiReservedSrv.IsValid()) {
        return Error("Failed to reserve shader-visible descriptor 0 for ImGui");
    }
    if (m_imguiReservedSrv.heapIndex != 0) {
        spdlog::warn(
            "Reserved shader-visible descriptor {} for ImGui; expected index 0",
            m_imguiReservedSrv.heapIndex);
    } else {
        spdlog::info("Reserved shader-visible descriptor 0 for ImGui");
    }

    // Initialize shader compiler
    result = m_shaderCompiler.Initialize();
    if (!result) {
        return Error("Failed to initialize shader compiler: {}", result.error());
    }

    // Set shader include path
    m_shaderCompiler.SetIncludePath(config.shaderPath);

    // Create RTVs for swapchain
    result = CreateRTVsForSwapchain();
    if (!result) {
        return Error("Failed to create RTVs: {}", result.error());
    }
    result = CreateDepthBuffer();
    if (!result) {
        return Error("Failed to create depth buffer: {}", result.error());
    }
    result = CreateMidMeshNearestOracleResources();
    if (!result) {
        return Error(
            "Failed to create mid-mesh nearest oracle resources: {}",
            result.error());
    }
    result = CreateTerrainEvidenceResources();
    if (!result) {
        return Error(
            "Failed to create terrain evidence resources: {}",
            result.error());
    }
    if (UseBackgroundPassSplit()) {
        result = CreateBackgroundPassResources();
        if (!result) {
            return Error("Failed to create background pass resources: {}", result.error());
        }
    }
    if (m_config.midPassEnabled) {
        result = CreateMidPassResources();
        if (!result) {
            return Error("Failed to create mid pass resources: {}", result.error());
        }
    }

    for (uint32_t i = 0; i < VENPOD::Window::BUFFER_COUNT; ++i) {
        char name[64] = {};
        std::snprintf(name, sizeof(name), "RaymarchFrameConstants_%u", i);
        result = m_frameConstantUploads[i].Initialize(
            device.GetDevice(),
            kFrameConstantUploadBytes,
            name);
        if (!result) {
            return Error("Failed to create raymarch frame constants upload buffer: {}", result.error());
        }
        std::snprintf(
            name,
            sizeof(name),
            "ExactTerrainRepairFrameConstants_%u",
            i);
        result = m_exactTerrainRepairConstantUploads[i].Initialize(
            device.GetDevice(),
            kFrameConstantUploadBytes,
            name);
        if (!result) {
            return Error(
                "Failed to create exact terrain repair frame constants "
                "upload buffer: {}",
                result.error());
        }
        std::snprintf(name, sizeof(name), "SparseSurfaceFrameConstants_%u", i);
        result = m_sparseSurfaceConstantUploads[i].Initialize(
            device.GetDevice(),
            kSparseSurfaceConstantUploadBytes,
            name);
        if (!result) {
            return Error("Failed to create sparse surface frame constants upload buffer: {}", result.error());
        }
        std::snprintf(name, sizeof(name), "OverlayFrameConstants_%u", i);
        result = m_overlayConstantUploads[i].Initialize(
            device.GetDevice(),
            kFrameConstantUploadBytes,
            name);
        if (!result) {
            return Error("Failed to create overlay frame constants upload buffer: {}", result.error());
        }
        std::snprintf(name, sizeof(name), "DagFrameConstants_%u", i);
        result = m_dagConstantUploads[i].Initialize(
            device.GetDevice(),
            kFrameConstantUploadBytes,
            name);
        if (!result) {
            return Error("Failed to create DAG frame constants upload buffer: {}", result.error());
        }
    }
    result = m_dummyRenderOwnershipUAV.Initialize(
        device.GetDevice(),
        sizeof(uint32_t) * 21u,
        BufferUsage::StructuredBuffer | BufferUsage::UnorderedAccess,
        sizeof(uint32_t),
        "DummyRenderOwnershipUAV");
    if (!result) {
        return Error("Failed to create dummy render ownership UAV buffer: {}", result.error());
    }
    result = m_dummyRenderOwnershipUAV.CreateUAV(device.GetDevice(), m_heapManager);
    if (!result) {
        return Error("Failed to create dummy render ownership UAV: {}", result.error());
    }

    // Create fullscreen pipeline
    result = CreateFullscreenPipeline(device.GetDevice());
    if (!result) {
        return Error("Failed to create fullscreen pipeline: {}", result.error());
    }
    // P2 editable-SVDAG raymarch pipeline (separate pass; off the uber-shader).
    result = CreateDagRaymarchPipeline(device.GetDevice());
    if (!result) {
        return Error("Failed to create DAG raymarch pipeline: {}", result.error());
    }
    result = CreateSparseSurfacePipeline(device.GetDevice());
    if (!result) {
        return Error("Failed to create sparse surface pipeline: {}", result.error());
    }
    result = CreateOverlayPipeline(device.GetDevice());
    if (!result) {
        return Error("Failed to create overlay pipeline: {}", result.error());
    }
    if (UseBackgroundPassSplit()) {
        result = CreateBackgroundCompositePipeline(device.GetDevice());
        if (!result) {
            return Error("Failed to create background composite pipeline: {}", result.error());
        }
        result = CreateBackgroundTemporalPipeline(device.GetDevice());
        if (!result) {
            return Error("Failed to create background temporal pipeline: {}", result.error());
        }
    }
    if (m_config.midPassEnabled) {
        result = CreateMidCompositePipeline(device.GetDevice());
        if (!result) {
            return Error("Failed to create mid composite pipeline: {}", result.error());
        }
    }
    result = CreateSparseSurfaceDrawCommandSignature(device.GetDevice());
    if (!result) {
        return Error("Failed to create sparse surface draw command signature: {}", result.error());
    }
    spdlog::info("Renderer initialized ({}x{})", m_width, m_height);
    return {};
}

void Renderer::Shutdown() {
    for (auto& upload : m_frameConstantUploads) {
        upload.Shutdown();
    }
    for (auto& upload : m_exactTerrainRepairConstantUploads) {
        upload.Shutdown();
    }
    for (auto& upload : m_sparseSurfaceConstantUploads) {
        upload.Shutdown();
    }
    for (auto& upload : m_overlayConstantUploads) {
        upload.Shutdown();
    }
    m_dummyRenderOwnershipUAV.Shutdown();
    DestroyBackgroundPassResources();
    DestroyMidPassResources();
    DestroyMidMeshNearestOracleResources();
    DestroyTerrainEvidenceResources();

    // Free RTV handles
    for (auto& handle : m_rtvHandles) {
        if (handle.IsValid()) {
            m_heapManager.FreeRtv(handle);
        }
    }
    if (m_dsvHandle.IsValid()) {
        m_heapManager.FreeDsv(m_dsvHandle);
    }
    m_depthBuffer.Reset();

    m_fullscreenPipeline.Shutdown();
    m_backgroundOnlyPipeline.Shutdown();
    m_backgroundOnlyEvidencePipeline.Shutdown();
    m_shallowTerrainRepairPipeline.Shutdown();
    m_exactTerrainRepairDepthPipeline.Shutdown();
    m_sparseSurfacePipeline.Shutdown();
    m_sparseSurfaceDepthPrepassPipeline.Shutdown();
    m_sparseSurfaceUnderlayPipeline.Shutdown();
    m_sparseSurfaceUnderlayDepthPrepassPipeline.Shutdown();
    m_sparseSurfaceUnderlayMrtPipeline.Shutdown();
    m_sparseSurfaceMidNearestOraclePipeline.Shutdown();
    m_sparseSurfaceTerrainWinnerPipeline.Shutdown();
    m_sparseSurfaceTerrainUnderlayWinnerPipeline.Shutdown();
    m_sparseSurfaceTerrainAttemptPipeline.Shutdown();
    m_overlayPipeline.Shutdown();
    m_backgroundCompositePipeline.Shutdown();
    m_backgroundEvidenceAttemptPipeline.Shutdown();
    m_midCompositePipeline.Shutdown();
    m_sparseSurfaceDrawSignature.Reset();
    m_shaderCompiler.Shutdown();
    if (m_imguiReservedSrv.IsValid()) {
        m_heapManager.FreeShaderVisibleCbvSrvUav(m_imguiReservedSrv);
    }
    m_heapManager.Shutdown();

    m_device = nullptr;
    m_commandQueue = nullptr;
    m_window = nullptr;
}

bool Renderer::UseBackgroundPassSplit() const {
    return m_config.backgroundPassEnabled &&
        std::isfinite(m_config.backgroundPassScale) &&
        m_config.backgroundPassScale > 0.0f &&
        m_config.backgroundPassScale < 0.999f;
}

Renderer::BackgroundPassInfo Renderer::GetBackgroundPassInfo() const {
    BackgroundPassInfo info = {};
    info.active = UseBackgroundPassSplit() && m_backgroundPassColor.Get() != nullptr;
    info.fullWidth = m_width;
    info.fullHeight = m_height;
    info.backgroundWidth = info.active ? m_backgroundPassWidth : m_width;
    info.backgroundHeight = info.active ? m_backgroundPassHeight : m_height;
    info.scale = m_config.backgroundPassScale;
    info.surfaceRaymarchFill = m_backgroundPassSurfaceRaymarchFillLastFrame;
    info.clearProbe = m_config.backgroundPassClearProbe;
    info.forceColor = m_config.backgroundPassForceColor;
    info.compositeDebug = m_config.backgroundPassCompositeDebug;
    info.compositeForceColor = m_config.backgroundPassCompositeForceColor;
    info.foregroundMask = m_config.backgroundPassForegroundMask;
    return info;
}

bool Renderer::QueueBackgroundPassCapture(
    ID3D12GraphicsCommandList* cmdList,
    uint32_t frameNumber,
    const std::filesystem::path& outputPath,
    PendingBackbufferCapture& outCapture)
{
    if (!cmdList || !m_device || !UseBackgroundPassSplit() || !m_backgroundPassColor.Get()) {
        return false;
    }
    return QueueTextureCapture(
        m_device->GetDevice(),
        cmdList,
        m_backgroundPassColor.Get(),
        m_backgroundPassColorState,
        m_backgroundPassColorState,
        frameNumber,
        outputPath,
        "background_pass_frame",
        outCapture);
}

void Renderer::SetViewportAndScissor(
    ID3D12GraphicsCommandList* cmdList,
    uint32_t width,
    uint32_t height)
{
    if (!cmdList) {
        return;
    }
    const uint32_t safeWidth = std::max(1u, width);
    const uint32_t safeHeight = std::max(1u, height);
    D3D12_VIEWPORT viewport = {};
    viewport.Width = static_cast<float>(safeWidth);
    viewport.Height = static_cast<float>(safeHeight);
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;
    cmdList->RSSetViewports(1, &viewport);

    D3D12_RECT scissor = {};
    scissor.right = static_cast<LONG>(safeWidth);
    scissor.bottom = static_cast<LONG>(safeHeight);
    cmdList->RSSetScissorRects(1, &scissor);
}

void Renderer::SetMainRenderTarget(ID3D12GraphicsCommandList* cmdList) {
    if (!cmdList || !m_window) {
        return;
    }
    const uint32_t frameIndex = m_currentFrameIndex % VENPOD::Window::BUFFER_COUNT;
    if (!m_rtvHandles[frameIndex].IsValid()) {
        return;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = m_rtvHandles[frameIndex].cpu;
    D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = m_dsvHandle.cpu;
    cmdList->OMSetRenderTargets(1, &rtvHandle, FALSE, m_dsvHandle.IsValid() ? &dsvHandle : nullptr);
    SetViewportAndScissor(cmdList, m_width, m_height);
}

void Renderer::BeginFrame(ID3D12GraphicsCommandList* cmdList, uint32_t frameIndex) {
    if (!cmdList || !m_window) return;
    m_currentFrameIndex = frameIndex % VENPOD::Window::BUFFER_COUNT;
    m_sparseSurfaceConstantUploadCursor = 0;
    m_terrainSparseObservations.clear();
    m_terrainObserverDrawsThisFrame = 0u;

    // Get current back buffer
    ID3D12Resource* backBuffer = m_window->GetBackBuffer(frameIndex);
    if (!backBuffer) return;

    // Transition to render target
    D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(
        backBuffer,
        D3D12_RESOURCE_STATE_PRESENT,
        D3D12_RESOURCE_STATE_RENDER_TARGET
    );
    cmdList->ResourceBarrier(1, &barrier);

    // Set render target
    SetMainRenderTarget(cmdList);

    // Clear render target
    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = m_rtvHandles[frameIndex].cpu;
    const float clearColor[] = { 0.42f, 0.55f, 0.74f, 1.0f };
    cmdList->ClearRenderTargetView(rtvHandle, clearColor, 0, nullptr);
    if (m_dsvHandle.IsValid()) {
        cmdList->ClearDepthStencilView(
            m_dsvHandle.cpu,
            D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
            1.0f,
            0,
            0,
            nullptr);
    }
    if (m_config.debugTerrainEvidence &&
        m_terrainEvidenceOwnerRtv.IsValid() &&
        m_terrainEvidenceDepthRtv.IsValid()) {
        constexpr float ownerClear[4] = {
            0.0f,
            0.0f,
            0.0f,
            0.0f
        };
        constexpr float depthClear[4] = {
            1.0f,
            1.0f,
            1.0f,
            1.0f
        };
        cmdList->ClearRenderTargetView(
            m_terrainEvidenceOwnerRtv.cpu,
            ownerClear,
            0,
            nullptr);
        cmdList->ClearRenderTargetView(
            m_terrainEvidenceDepthRtv.cpu,
            depthClear,
            0,
            nullptr);
        if (m_terrainEvidenceDsv.IsValid()) {
            cmdList->ClearDepthStencilView(
                m_terrainEvidenceDsv.cpu,
                D3D12_CLEAR_FLAG_DEPTH |
                    D3D12_CLEAR_FLAG_STENCIL,
                1.0f,
                0u,
                0u,
                nullptr);
        }
        ID3D12DescriptorHeap* evidenceHeaps[] = {
            m_heapManager.GetShaderVisibleCbvSrvUavHeap()
        };
        cmdList->SetDescriptorHeaps(1u, evidenceHeaps);
        m_terrainAttemptMask.TransitionTo(
            cmdList,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_terrainAttemptMinDepthD24.TransitionTo(
            cmdList,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_terrainAttemptMaxDepthD24.TransitionTo(
            cmdList,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        for (uint32_t ownerIndex = 0u;
             ownerIndex < kTerrainSparseOwnerCount;
             ++ownerIndex) {
            m_terrainAttemptOwnerMinDepthD24[ownerIndex].TransitionTo(
                cmdList,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            m_terrainAttemptOwnerMaxDepthD24[ownerIndex].TransitionTo(
                cmdList,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        constexpr UINT zeroClear[4] = {0u, 0u, 0u, 0u};
        constexpr UINT maxClear[4] = {
            UINT32_MAX,
            UINT32_MAX,
            UINT32_MAX,
            UINT32_MAX
        };
        cmdList->ClearUnorderedAccessViewUint(
            m_terrainAttemptMask.GetShaderVisibleUAV().gpu,
            m_terrainAttemptMask.GetStagingUAV().cpu,
            m_terrainAttemptMask.GetResource(),
            zeroClear,
            0u,
            nullptr);
        cmdList->ClearUnorderedAccessViewUint(
            m_terrainAttemptMinDepthD24.GetShaderVisibleUAV().gpu,
            m_terrainAttemptMinDepthD24.GetStagingUAV().cpu,
            m_terrainAttemptMinDepthD24.GetResource(),
            maxClear,
            0u,
            nullptr);
        cmdList->ClearUnorderedAccessViewUint(
            m_terrainAttemptMaxDepthD24.GetShaderVisibleUAV().gpu,
            m_terrainAttemptMaxDepthD24.GetStagingUAV().cpu,
            m_terrainAttemptMaxDepthD24.GetResource(),
            zeroClear,
            0u,
            nullptr);
        for (uint32_t ownerIndex = 0u;
             ownerIndex < kTerrainSparseOwnerCount;
             ++ownerIndex) {
            cmdList->ClearUnorderedAccessViewUint(
                m_terrainAttemptOwnerMinDepthD24[ownerIndex].
                    GetShaderVisibleUAV().gpu,
                m_terrainAttemptOwnerMinDepthD24[ownerIndex].
                    GetStagingUAV().cpu,
                m_terrainAttemptOwnerMinDepthD24[ownerIndex].
                    GetResource(),
                maxClear,
                0u,
                nullptr);
            cmdList->ClearUnorderedAccessViewUint(
                m_terrainAttemptOwnerMaxDepthD24[ownerIndex].
                    GetShaderVisibleUAV().gpu,
                m_terrainAttemptOwnerMaxDepthD24[ownerIndex].
                    GetStagingUAV().cpu,
                m_terrainAttemptOwnerMaxDepthD24[ownerIndex].
                    GetResource(),
                zeroClear,
                0u,
                nullptr);
        }
        D3D12_RESOURCE_BARRIER uavBarriers[
            3u + kTerrainSparseOwnerCount * 2u] = {};
        ID3D12Resource* uavResources[] = {
            m_terrainAttemptMask.GetResource(),
            m_terrainAttemptMinDepthD24.GetResource(),
            m_terrainAttemptMaxDepthD24.GetResource(),
            m_terrainAttemptOwnerMinDepthD24[0].GetResource(),
            m_terrainAttemptOwnerMaxDepthD24[0].GetResource(),
            m_terrainAttemptOwnerMinDepthD24[1].GetResource(),
            m_terrainAttemptOwnerMaxDepthD24[1].GetResource()
        };
        for (uint32_t index = 0u;
             index < std::size(uavResources);
             ++index) {
            uavBarriers[index].Type =
                D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavBarriers[index].UAV.pResource =
                uavResources[index];
        }
        cmdList->ResourceBarrier(
            static_cast<UINT>(std::size(uavBarriers)),
            uavBarriers);
    }
    if (m_config.backgroundPassForegroundMask &&
        UseBackgroundPassSplit() &&
        m_backgroundPassDsv.IsValid()) {
        cmdList->ClearDepthStencilView(
            m_backgroundPassDsv.cpu,
            D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
            1.0f,
            0,
            0,
            nullptr);
    }

    // Set descriptor heaps
    ID3D12DescriptorHeap* heaps[] = { m_heapManager.GetShaderVisibleCbvSrvUavHeap() };
    cmdList->SetDescriptorHeaps(1, heaps);
}

void Renderer::EndFrame(ID3D12GraphicsCommandList* cmdList, uint32_t frameIndex) {
    if (!cmdList || !m_window) return;

    // Get current back buffer
    ID3D12Resource* backBuffer = m_window->GetBackBuffer(frameIndex);
    if (!backBuffer) return;

    // Transition to present
    D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(
        backBuffer,
        D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_STATE_PRESENT
    );
    cmdList->ResourceBarrier(1, &barrier);
}

void Renderer::RenderFullscreen(ID3D12GraphicsCommandList* cmdList) {
    if (!cmdList) return;

    // Bind fullscreen pipeline (sets root signature, PSO, and topology)
    m_fullscreenPipeline.Bind(cmdList);

    // Draw fullscreen triangle (3 vertices, no vertex buffer needed)
    cmdList->DrawInstanced(3, 1, 0, 0);
}

void Renderer::RenderVoxels(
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
    const BrushPreview* brushPreview,
    const CharacterPreview* characterPreview,
    const SparseFarField* sparseFarField,
    const SparseNearField* sparseNearField)
{
    if (!cmdList) return;
    if (m_config.debugTerrainEvidence) {
        spdlog::info(
            "TERRAIN_EVIDENCE_STAGE render-voxels-enter slot={}",
            m_currentFrameIndex);
    }

    // Set descriptor heaps (required before using shader-visible descriptors)
    ID3D12DescriptorHeap* heaps[] = { m_heapManager.GetShaderVisibleCbvSrvUavHeap() };
    cmdList->SetDescriptorHeaps(1, heaps);

    const bool useBackgroundPassSplit =
        UseBackgroundPassSplit() &&
        m_backgroundPassColor.Get() &&
        m_backgroundPassDepth.Get() &&
        m_backgroundPassRtv.IsValid() &&
        m_backgroundPassDsv.IsValid() &&
        m_backgroundPassSrv.IsValid() &&
        m_backgroundCompositePipeline.GetPSO() != nullptr &&
        m_backgroundCompositePipeline.GetRootSignature() != nullptr &&
        m_backgroundPassWidth > 0 &&
        m_backgroundPassHeight > 0;
    const bool terrainEvidenceActive =
        m_config.debugTerrainEvidence &&
        m_terrainEvidenceOwnerRtv.IsValid() &&
        m_terrainEvidenceDepthRtv.IsValid();
    const bool backgroundEvidenceActive =
        terrainEvidenceActive &&
        m_backgroundEvidenceOwner &&
        m_backgroundEvidenceDepth &&
        m_backgroundEvidenceOwnerRtv.IsValid() &&
        m_backgroundEvidenceDepthRtv.IsValid() &&
        m_backgroundEvidenceOwnerSrv.IsValid() &&
        m_backgroundEvidenceDepthSrv.IsValid();
    const bool forceBackgroundPassColor =
        useBackgroundPassSplit && m_config.backgroundPassForceColor;
    const bool backgroundPassSurfaceRaymarchFillThisFrame =
        useBackgroundPassSplit &&
        (m_config.backgroundPassSurfaceRaymarchFill || camera.backgroundPassSurfaceRaymarchFill);
    const bool backgroundPassForegroundMaskThisFrame =
        useBackgroundPassSplit &&
        m_config.backgroundPassForegroundMask &&
        m_sparseSurfaceDepthPrepassPipeline.GetPSO() != nullptr;
    m_backgroundPassSurfaceRaymarchFillLastFrame = backgroundPassSurfaceRaymarchFillThisFrame;
    if (useBackgroundPassSplit) {
        if (m_backgroundPassColorState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundPassColor.Get(),
                m_backgroundPassColorState,
                D3D12_RESOURCE_STATE_RENDER_TARGET);
            cmdList->ResourceBarrier(1, &barrier);
            m_backgroundPassColorState = D3D12_RESOURCE_STATE_RENDER_TARGET;
        }
        if (backgroundEvidenceActive &&
            m_backgroundEvidenceState !=
                D3D12_RESOURCE_STATE_RENDER_TARGET) {
            D3D12_RESOURCE_BARRIER evidenceBarriers[] = {
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_backgroundEvidenceOwner.Get(),
                    m_backgroundEvidenceState,
                    D3D12_RESOURCE_STATE_RENDER_TARGET),
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_backgroundEvidenceDepth.Get(),
                    m_backgroundEvidenceState,
                    D3D12_RESOURCE_STATE_RENDER_TARGET)
            };
            cmdList->ResourceBarrier(2u, evidenceBarriers);
            m_backgroundEvidenceState =
                D3D12_RESOURCE_STATE_RENDER_TARGET;
        }

        D3D12_CPU_DESCRIPTOR_HANDLE backgroundRtv = m_backgroundPassRtv.cpu;
        D3D12_CPU_DESCRIPTOR_HANDLE backgroundDsv = m_backgroundPassDsv.cpu;
        cmdList->OMSetRenderTargets(
            1u,
            &backgroundRtv,
            FALSE,
            &backgroundDsv);
        SetViewportAndScissor(cmdList, m_backgroundPassWidth, m_backgroundPassHeight);
        const float defaultClearColor[] = { 0.42f, 0.55f, 0.74f, 1.0f };
        const float probeClearColor[] = { 1.0f, 0.0f, 1.0f, 1.0f };
        const float forceClearColor[] = { 0.0f, 0.95f, 0.28f, 1.0f };
        const float* clearColor = forceBackgroundPassColor
            ? forceClearColor
            : (m_config.backgroundPassClearProbe ? probeClearColor : defaultClearColor);
        cmdList->ClearRenderTargetView(backgroundRtv, clearColor, 0, nullptr);
        if (backgroundEvidenceActive) {
            constexpr float ownerClear[4] = {
                0.0f, 0.0f, 0.0f, 0.0f
            };
            constexpr float depthClear[4] = {
                1.0f, 1.0f, 1.0f, 1.0f
            };
            cmdList->ClearRenderTargetView(
                m_backgroundEvidenceOwnerRtv.cpu,
                ownerClear,
                0,
                nullptr);
            cmdList->ClearRenderTargetView(
                m_backgroundEvidenceDepthRtv.cpu,
                depthClear,
                0,
                nullptr);
        }
        if (backgroundPassForegroundMaskThisFrame) {
            cmdList->ClearDepthStencilView(
                backgroundDsv,
                D3D12_CLEAR_FLAG_DEPTH,
                1.0f,
                0,
                0,
                nullptr);
        } else {
            cmdList->ClearDepthStencilView(
                backgroundDsv,
                D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
                1.0f,
                0,
                0,
                nullptr);
        }
    }
    if (m_config.debugTerrainEvidence) {
        spdlog::info(
            "TERRAIN_EVIDENCE_STAGE background-target-ready slot={} split={}",
            m_currentFrameIndex,
            useBackgroundPassSplit ? 1u : 0u);
    }

    const bool backgroundOnlyCandidateActive =
        m_config.debugRaymarchBackgroundCandidate &&
        useBackgroundPassSplit &&
        !backgroundPassSurfaceRaymarchFillThisFrame &&
        sparseNearField &&
        sparseNearField->enabled &&
        sparseNearField->surfaceAuthoritative &&
        sparseNearField->brickPoolSRV.IsValid() &&
        sparseNearField->pageTableSRV.IsValid() &&
        sparseNearField->occupancySRV.IsValid() &&
        sparseNearField->pageGenerationSRV.IsValid() &&
        sparseNearField->maxBrickPages > 0 &&
        sparseNearField->pageTableCapacity > 0 &&
        m_backgroundOnlyPipeline.GetPSO() != nullptr &&
        m_backgroundOnlyPipeline.GetRootSignature() != nullptr &&
        (!backgroundEvidenceActive ||
         (m_backgroundOnlyEvidencePipeline.GetPSO() != nullptr &&
          m_backgroundOnlyEvidencePipeline.GetRootSignature() != nullptr));
    const bool backgroundEquivalenceActive =
        backgroundOnlyCandidateActive &&
        m_config.debugRaymarchBackgroundEquivalence &&
        m_backgroundEquivalenceMonolith &&
        m_backgroundEquivalenceCandidate &&
        !m_backgroundTemporalEnabled;

    // Bind the diagnostic specialization only under the exact shader branch it
    // implements. The default and every other runtime state keep the monolith.
    if (m_config.debugTerrainEvidence) {
        spdlog::info(
            "TERRAIN_EVIDENCE_STAGE fullscreen-bind-start slot={} pipeline={} "
            "candidateRequested={} split={} surfaceFill={} surfaceAuthoritative={}",
            m_currentFrameIndex,
            backgroundOnlyCandidateActive && !backgroundEquivalenceActive
                ? "BackgroundOnlyPipeline"
                : "FullscreenPipeline",
            m_config.debugRaymarchBackgroundCandidate ? 1u : 0u,
            useBackgroundPassSplit ? 1u : 0u,
            backgroundPassSurfaceRaymarchFillThisFrame ? 1u : 0u,
            sparseNearField && sparseNearField->surfaceAuthoritative ? 1u : 0u);
    }
    if (backgroundOnlyCandidateActive && !backgroundEquivalenceActive) {
        if (backgroundEvidenceActive) {
            m_backgroundOnlyEvidencePipeline.Bind(cmdList);
        } else {
            m_backgroundOnlyPipeline.Bind(cmdList);
        }
    } else {
        m_fullscreenPipeline.Bind(cmdList);
    }
    cmdList->OMSetStencilRef(0);
    if (m_config.debugTerrainEvidence) {
        spdlog::info(
            "TERRAIN_EVIDENCE_STAGE fullscreen-bind-done slot={}",
            m_currentFrameIndex);
    }

    FrameConstantsCpu constants = {};

    const float cameraPosX = FiniteOr(camera.posX, 0.0f);
    const float cameraPosY = FiniteOr(camera.posY, 0.0f);
    const float cameraPosZ = FiniteOr(camera.posZ, 0.0f);

    // Fill in camera data
    constants.cameraPosition[0] = cameraPosX;
    constants.cameraPosition[1] = cameraPosY;
    constants.cameraPosition[2] = cameraPosZ;
    constants.cameraPosition[3] = ClampFinite(camera.fov, 1.0f, 175.0f, 75.0f);

    constants.cameraForward[0] = FiniteOr(camera.forwardX, 0.0f);
    constants.cameraForward[1] = FiniteOr(camera.forwardY, 0.0f);
    constants.cameraForward[2] = FiniteOr(camera.forwardZ, 1.0f);
    constants.cameraForward[3] = std::max(0.001f, FiniteOr(camera.aspectRatio, 1.0f));

    constants.cameraRight[0] = FiniteOr(camera.rightX, 1.0f);
    constants.cameraRight[1] = FiniteOr(camera.rightY, 0.0f);
    constants.cameraRight[2] = FiniteOr(camera.rightZ, 0.0f);
    constants.cameraRight[3] = 0.0f;

    constants.cameraUp[0] = FiniteOr(camera.upX, 0.0f);
    constants.cameraUp[1] = FiniteOr(camera.upY, 1.0f);
    constants.cameraUp[2] = FiniteOr(camera.upZ, 0.0f);
    constants.cameraUp[3] = 0.0f;

    // Sun direction (default lighting)
    constants.sunDirection[0] = 0.5f;
    constants.sunDirection[1] = 1.0f;
    constants.sunDirection[2] = 0.3f;
    constants.sunDirection[3] = 1.0f;

    // Fill in grid dimensions
    constants.gridSizeX = gridSizeX;
    constants.gridSizeY = gridSizeY;
    constants.gridSizeZ = gridSizeZ;
    constants.voxelScale = 1.0f;
    constants.viewportWidth = static_cast<float>(useBackgroundPassSplit ? m_backgroundPassWidth : m_width);
    constants.viewportHeight = static_cast<float>(useBackgroundPassSplit ? m_backgroundPassHeight : m_height);
    constants.frameIndex = camera.frameIndex;
    constants.debugMode = camera.debugMode;

    // CRITICAL FIX: Fill in region origin for infinite world
    // Shader MUST subtract this from world coords to sample correct buffer location
    constants.regionOrigin[0] = FiniteOr(regionOriginX, 0.0f);
    constants.regionOrigin[1] = FiniteOr(regionOriginY, 0.0f);
    constants.regionOrigin[2] = FiniteOr(regionOriginZ, 0.0f);
    constants.regionOrigin[3] = 0.0f;  // unused

    // Fill in brush preview data only when its projection is small enough to
    // be an edit affordance rather than a scene-covering dome.
    const BrushPreview* visibleBrushPreview = SelectPublicBrushPreview(brushPreview, camera);
    if (!visibleBrushPreview) {
        LogSuppressedBrushPreview(brushPreview, camera, "raymarch");
    }
    if (visibleBrushPreview) {
        constants.brushPosition[0] = visibleBrushPreview->posX;
        constants.brushPosition[1] = visibleBrushPreview->posY;
        constants.brushPosition[2] = visibleBrushPreview->posZ;
        constants.brushPosition[3] = visibleBrushPreview->radius;
        constants.brushParams[0] = static_cast<float>(visibleBrushPreview->material);
        constants.brushParams[1] = static_cast<float>(visibleBrushPreview->shape);
        constants.brushParams[2] = 1.0f;  // hasValidPosition = true
        constants.brushParams[3] = 0.0f;
    } else {
        constants.brushPosition[0] = 0.0f;
        constants.brushPosition[1] = 0.0f;
        constants.brushPosition[2] = 0.0f;
        constants.brushPosition[3] = 0.0f;
        constants.brushParams[0] = 0.0f;
        constants.brushParams[1] = 0.0f;
        constants.brushParams[2] = 0.0f;  // hasValidPosition = false
        constants.brushParams[3] = 0.0f;
    }

    if (characterPreview && characterPreview->visible) {
        constants.characterPosition[0] = characterPreview->feetX;
        constants.characterPosition[1] = characterPreview->feetY;
        constants.characterPosition[2] = characterPreview->feetZ;
        constants.characterPosition[3] = 1.0f;
    } else {
        constants.characterPosition[0] = 0.0f;
        constants.characterPosition[1] = 0.0f;
        constants.characterPosition[2] = 0.0f;
        constants.characterPosition[3] = 0.0f;
    }

    const bool farFieldEnabled =
        sparseFarField &&
        sparseFarField->enabled &&
        sparseFarField->nodeSRV.IsValid() &&
        sparseFarField->pageSRV.IsValid() &&
        sparseFarField->pageIndexSRV.IsValid() &&
        sparseFarField->nodeCount > 0 &&
        sparseFarField->pageCount > 0 &&
        sparseFarField->pageIndexCount > 0 &&
        sparseFarField->pageRadius > 0;
    constants.farFieldParams[0] = farFieldEnabled ? 1.0f : 0.0f;
    constants.farFieldParams[1] = farFieldEnabled ? static_cast<float>(sparseFarField->pageCount) : 0.0f;
    constants.farFieldParams[2] = farFieldEnabled ? static_cast<float>(sparseFarField->nodeCount) : 0.0f;
    constants.farFieldParams[3] = farFieldEnabled ? NonNegativeFiniteOr(sparseFarField->pageSize, 0.0f) : 0.0f;

    const float raymarchMaxDistance = FiniteOr(camera.raymarchMaxDistance, 2500.0f);
    constants.renderBudgetParams[0] = raymarchMaxDistance > 0.0f ? raymarchMaxDistance : 2500.0f;
    constants.renderBudgetParams[1] = static_cast<float>(camera.raymarchMaxSteps > 0 ? camera.raymarchMaxSteps : 2048);
    // Far height/clipmap fallback is independent from the experimental far-SVO
    // buffers. Do not zero this when far-SVO is disabled, or the renderer loses
    // all non-SVO horizon continuity and reports most pixels as misses.
    constants.renderBudgetParams[2] = ClampFinite(camera.farFieldQuality, 0.0f, 1.0f, 1.0f);
    constants.renderBudgetParams[3] = ClampFinite(camera.renderQuality, 0.0f, 1.0f, 1.0f);
    constants.farFieldGridParams[0] = farFieldEnabled ? static_cast<float>(sparseFarField->pageRadius) : 0.0f;
    constants.farFieldGridParams[1] = farFieldEnabled ? static_cast<float>(sparseFarField->pageRadius * 2 + 1) : 0.0f;
    constants.farFieldGridParams[2] = farFieldEnabled ? FiniteOr(sparseFarField->rootMinY, 0.0f) : 0.0f;
    const bool renderOwnershipEnabled =
        camera.renderOwnershipStatsEnabled &&
        sparseNearField &&
        sparseNearField->renderOwnershipUAV.IsValid();
    constants.farFieldGridParams[3] = renderOwnershipEnabled ? 1.0f : 0.0f;
    const float farUploadCoverage = farFieldEnabled
        ? ClampFinite(sparseFarField->uploadCoverageRatio, 0.0f, 1.0f, 0.0f)
        : 0.0f;
    const float farPageCoverage = farFieldEnabled
        ? ClampFinite(sparseFarField->pageCoverageRatio, 0.0f, 1.0f, 0.0f)
        : 0.0f;
    const bool farReady =
        farFieldEnabled &&
        sparseFarField->ready &&
        farUploadCoverage >= 0.999f &&
        farPageCoverage > 0.0f;
    constants.farOwnershipParams[0] = farReady ? 1.0f : 0.0f;
    constants.farOwnershipParams[1] = farUploadCoverage;
    constants.farOwnershipParams[2] = farPageCoverage;
    constants.farOwnershipParams[3] = ClampFinite(camera.farFieldQuality, 0.0f, 1.0f, 1.0f);
    constants.exactNearParams[0] = NonNegativeFiniteOr(camera.exactNearDistance, 0.0f);
    constants.exactNearParams[1] = FloatBitsFromUint32(camera.worldSeed);
    constants.exactNearParams[2] = ClampFinite(camera.midFieldVoxelInterestCoverage, 0.0f, 1.0f, 0.0f);
    constants.exactNearParams[3] = ClampFinite(camera.midFieldVoxelWorstRingCoverage, 0.0f, 1.0f, 0.0f);
    constants.surfaceRasterParams[0] = NonNegativeFiniteOr(camera.surfaceRasterMaxDistance, 0.0f);
    // y = L3 motion guard: streamed-mid safe distance (0 = off). See CameraParams.
    constants.surfaceRasterParams[1] = NonNegativeFiniteOr(camera.midStreamSafeDistance, 0.0f);
    constants.surfaceRasterParams[2] = FiniteOr(camera.farSvoStepQualityGate, 0.92f);
    constants.surfaceRasterParams[3] = 0.0f;

    const bool sparseNearEnabled =
        sparseNearField &&
        sparseNearField->enabled &&
        sparseNearField->brickPoolSRV.IsValid() &&
        sparseNearField->pageTableSRV.IsValid() &&
        sparseNearField->occupancySRV.IsValid() &&
        sparseNearField->pageGenerationSRV.IsValid() &&
        sparseNearField->maxBrickPages > 0 &&
        sparseNearField->pageTableCapacity > 0;
    constants.sparseNearParams[0] = sparseNearEnabled ? 1.0f : 0.0f;
    constants.sparseNearParams[1] = sparseNearEnabled ? static_cast<float>(sparseNearField->maxBrickPages) : 0.0f;
    constants.sparseNearParams[2] = sparseNearEnabled ? static_cast<float>(sparseNearField->pageTableCapacity) : 0.0f;
    uint32_t sparseNearFlags = 0u;
    if (sparseNearEnabled && sparseNearField->sparseOnly) {
        sparseNearFlags |= 1u;
    }
    if (sparseNearEnabled && sparseNearField->surfaceAuthoritative) {
        sparseNearFlags |= 2u;
    }
    if (sparseNearEnabled &&
        sparseNearField->midClipmapEnabled &&
        sparseNearField->midVoxelClipmapBrickCount > 0) {
        sparseNearFlags |= 4u;
    }
    if (sparseNearEnabled && sparseNearField->surfaceRaymarchFill) {
        sparseNearFlags |= 8u;
    }
    if (sparseNearField && sparseNearField->voxelTerrainOnly) {
        sparseNearFlags |= 16u;
    }
    if (sparseNearEnabled && sparseNearField->walkingMidVoxelDda) {
        sparseNearFlags |= 32u;
    }
    if (useBackgroundPassSplit && !backgroundPassSurfaceRaymarchFillThisFrame) {
        sparseNearFlags &= ~8u;
    }
    constants.sparseNearParams[3] = static_cast<float>(sparseNearFlags);
    const float safeMidStartDistance = NonNegativeFiniteOr(camera.midFieldStartDistance, 480.0f);
    const float safeMidEndDistance =
        std::max(safeMidStartDistance + 1.0f, FiniteOr(camera.midFieldEndDistance, safeMidStartDistance + 1.0f));
    const float safeMidCellSize = std::max(4.0f, FiniteOr(camera.midFieldCellSize, 16.0f));
    const bool midClipmapEnabled =
        sparseNearEnabled &&
        sparseNearField->midClipmapEnabled &&
        sparseNearField->midClipmapMetadataSRV.IsValid() &&
        sparseNearField->midClipmapLookupSRV.IsValid() &&
        sparseNearField->midClipmapSamplesSRV.IsValid() &&
        sparseNearField->midVoxelClipmapMetadataSRV.IsValid() &&
        sparseNearField->midVoxelClipmapLookupSRV.IsValid() &&
        sparseNearField->midVoxelClipmapSamplesSRV.IsValid() &&
        sparseNearField->midClipmapTileCount > 0 &&
        sparseNearField->midClipmapTileSampleSide > 0 &&
        safeMidEndDistance > safeMidStartDistance;
    const bool surfaceEnabled =
        sparseNearEnabled &&
        sparseNearField->surfaceEnabled &&
        sparseNearField->surfaceFacesSRV.IsValid() &&
        sparseNearField->surfaceRangesSRV.IsValid() &&
        sparseNearField->surfaceRangeCount > 0;
    constants.midFieldParams[0] = midClipmapEnabled ? 1.0f : 0.0f;
    constants.midFieldParams[1] = midClipmapEnabled ? safeMidStartDistance : 0.0f;
    constants.midFieldParams[2] = midClipmapEnabled ? safeMidEndDistance : 0.0f;
    constants.midFieldParams[3] = midClipmapEnabled ? safeMidCellSize : 0.0f;
    constants.surfaceParams[0] = surfaceEnabled ? 1.0f : 0.0f;
    constants.surfaceParams[1] = surfaceEnabled ? static_cast<float>(sparseNearField->surfaceFaceCount) : 0.0f;
    constants.surfaceParams[2] = surfaceEnabled ? static_cast<float>(sparseNearField->surfaceRangeCount) : 0.0f;
    constants.surfaceParams[3] = surfaceEnabled ? static_cast<float>(sparseNearField->surfaceRangeTableCapacity) : 0.0f;
    constants.nearOwnershipParams[0] =
        sparseNearEnabled ? FiniteOr(sparseNearField->ownershipCenterX, cameraPosX) : cameraPosX;
    constants.nearOwnershipParams[1] =
        sparseNearEnabled ? FiniteOr(sparseNearField->ownershipCenterY, cameraPosY) : cameraPosY;
    constants.nearOwnershipParams[2] =
        sparseNearEnabled ? FiniteOr(sparseNearField->ownershipCenterZ, cameraPosZ) : cameraPosZ;
    constants.nearOwnershipParams[3] =
        sparseNearEnabled ? NonNegativeFiniteOr(sparseNearField->ownershipRadius, 0.0f) : 0.0f;
    const float fallbackFarHandoffDistance =
        safeMidStartDistance + (safeMidEndDistance - safeMidStartDistance) * 0.62f;
    const float requestedFarHandoffDistance = FiniteOr(camera.midFieldFarHandoffDistance, fallbackFarHandoffDistance);
    const float farHandoffDistance = requestedFarHandoffDistance > 0.0f
        ? std::clamp(requestedFarHandoffDistance, safeMidStartDistance, safeMidEndDistance)
        : fallbackFarHandoffDistance;
    constants.backgroundOwnershipParams[0] = midClipmapEnabled ? safeMidStartDistance : 0.0f;
    constants.backgroundOwnershipParams[1] = midClipmapEnabled ? farHandoffDistance : 0.0f;
    constants.backgroundOwnershipParams[2] = midClipmapEnabled ? safeMidEndDistance : 0.0f;
    constants.backgroundOwnershipParams[3] = midClipmapEnabled ? 1.0f : 0.0f;
    constants.midResidencyParams[0] =
        midClipmapEnabled ? ClampFinite(camera.midFieldHeightCoverage, 0.0f, 1.0f, 0.0f) : 0.0f;
    // World-consistency latch: shader gates (FarSpawnLandBand, the far-SVO
    // horizon deferral) key on voxel coverage >= 0.5 only to hide the
    // pre-residency startup flash. A transient mid-flight coverage dip (fast
    // high-altitude flight) must NOT flip those gates off - doing so re-renders
    // the entire far field as the unreshaped flooded basin (navy discs / blue
    // lakes) until streaming catches up. Once coverage has been good this
    // session, hold the published signal at the gate threshold; the live
    // 0.04-usability checks keep their behavior via the unlatched lower range
    // and the still-live resident counts in z/w.
    {
        const float liveVoxelCoverage =
            midClipmapEnabled ? ClampFinite(camera.midFieldVoxelCoverage, 0.0f, 1.0f, 0.0f) : 0.0f;
        // TANDEM fix (altitude flooded-world bug): the spawn-land reshape gate
        // (FarSpawnLandBand) keys on this latched signal. The latch used to arm
        // ONLY on voxel coverage >= 0.5, but when the camera starts/flies at
        // altitude the mid-voxel bricks stay sparse and voxel coverage never
        // reaches 0.5 -> the latch never arms -> the reshape stays OFF -> the far
        // water/deterministic-water layers render the UN-reshaped flooded basin
        // (ground-truth: a ground walk is a clean continent, a fly-from-altitude
        // is flooded). HEIGHT coverage is reliably ~1.0 at altitude and is the
        // correct "world is defined" signal for an analytic reshape, so arm on
        // either. The render is held until ~frame 120 so no startup flash.
        const float liveHeightCoverage =
            midClipmapEnabled ? ClampFinite(camera.midFieldHeightCoverage, 0.0f, 1.0f, 0.0f) : 0.0f;
        static bool s_midResidencyEverGood = false;
        if (liveVoxelCoverage >= 0.5f || liveHeightCoverage >= 0.5f) {
            s_midResidencyEverGood = true;
        }
        constants.midResidencyParams[1] = (s_midResidencyEverGood && midClipmapEnabled)
            ? std::max(liveVoxelCoverage, 0.51f)
            : liveVoxelCoverage;
    }
    constants.midResidencyParams[2] = midClipmapEnabled ? static_cast<float>(camera.midFieldResidentHeightTiles) : 0.0f;
    constants.midResidencyParams[3] = midClipmapEnabled ? static_cast<float>(camera.midFieldResidentVoxelBricks) : 0.0f;

    static_assert(sizeof(constants) <= kFrameConstantUploadBytes);
    UploadBuffer& frameConstantsUpload = m_frameConstantUploads[m_currentFrameIndex];
    if (void* mapped = frameConstantsUpload.GetMappedData()) {
        std::memcpy(mapped, &constants, sizeof(constants));
    }
    const uint32_t sparseBindingMask = sparseNearField ? sparseNearField->bindingMask : 0u;
    auto bindFullscreenResources = [&](bool productionOwnership) {
        cmdList->SetGraphicsRootConstantBufferView(
            0,
            frameConstantsUpload.GetGPUVirtualAddress());
        cmdList->SetGraphicsRootDescriptorTable(1, voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(2, materialPaletteSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(3, farFieldEnabled ? sparseFarField->nodeSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(4, farFieldEnabled ? sparseFarField->pageSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(5, farFieldEnabled ? sparseFarField->pageIndexSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(6, chunkValidMaskSRV.IsValid() ? chunkValidMaskSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(7, (sparseNearEnabled && (sparseBindingMask & (1u << 0))) ? sparseNearField->brickPoolSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(8, (sparseNearEnabled && (sparseBindingMask & (1u << 1))) ? sparseNearField->pageTableSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(9, (sparseNearEnabled && (sparseBindingMask & (1u << 2))) ? sparseNearField->occupancySRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(10, (sparseNearEnabled && (sparseBindingMask & (1u << 3))) ? sparseNearField->pageGenerationSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(11, (midClipmapEnabled && (sparseBindingMask & (1u << 4))) ? sparseNearField->midClipmapMetadataSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(12, (midClipmapEnabled && (sparseBindingMask & (1u << 5))) ? sparseNearField->midClipmapLookupSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(13, (midClipmapEnabled && (sparseBindingMask & (1u << 6))) ? sparseNearField->midClipmapSamplesSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(14, (midClipmapEnabled && (sparseBindingMask & (1u << 7))) ? sparseNearField->midVoxelClipmapMetadataSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(15, (midClipmapEnabled && (sparseBindingMask & (1u << 8))) ? sparseNearField->midVoxelClipmapLookupSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(16, (midClipmapEnabled && (sparseBindingMask & (1u << 9))) ? sparseNearField->midVoxelClipmapSamplesSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(17, (surfaceEnabled && (sparseBindingMask & (1u << 10))) ? sparseNearField->surfaceFacesSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(18, (surfaceEnabled && (sparseBindingMask & (1u << 11))) ? sparseNearField->surfaceRangesSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            19,
            productionOwnership && renderOwnershipEnabled
                ? sparseNearField->renderOwnershipUAV.gpu
                : m_dummyRenderOwnershipUAV.GetShaderVisibleUAV().gpu);
    };
    auto dispatchExactTerrainRepairDepth = [&]() {
        if (!UseBackgroundPassSplit() ||
            !m_exactTerrainRepairDepthPipeline.IsValid() ||
            !m_exactTerrainRepairDistance ||
            !m_exactTerrainRepairDistanceSrv.IsValid() ||
            !m_exactTerrainRepairDistanceUav.IsValid() ||
            !m_exactTerrainRepairDistanceStagingUav.IsValid() ||
            !m_exactTerrainHeightProbes.GetResource() ||
            !m_exactTerrainHeightProbes.HasUAV()) {
            return;
        }
        ID3D12DescriptorHeap* exactRepairHeaps[] = {
            m_heapManager.GetShaderVisibleCbvSrvUavHeap()
        };
        cmdList->SetDescriptorHeaps(1u, exactRepairHeaps);
        if (m_exactTerrainRepairDistanceState !=
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            auto toUav = CD3DX12_RESOURCE_BARRIER::Transition(
                m_exactTerrainRepairDistance.Get(),
                m_exactTerrainRepairDistanceState,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            cmdList->ResourceBarrier(1u, &toUav);
            m_exactTerrainRepairDistanceState =
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        const float clearDistance[4] = {
            1.0e20f,
            1.0e20f,
            1.0e20f,
            1.0e20f
        };
        cmdList->ClearUnorderedAccessViewFloat(
            m_exactTerrainRepairDistanceUav.gpu,
            m_exactTerrainRepairDistanceStagingUav.cpu,
            m_exactTerrainRepairDistance.Get(),
            clearDistance,
            0u,
            nullptr);
        m_exactTerrainHeightProbes.TransitionTo(
            cmdList,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        FrameConstantsCpu exactRepairConstants = constants;
        exactRepairConstants.viewportWidth =
            static_cast<float>(m_width);
        exactRepairConstants.viewportHeight =
            static_cast<float>(m_height);
        const double exactRepairTanHalfFov = std::tan(
            static_cast<double>(
                exactRepairConstants.cameraPosition[3]) *
            0.5);
        uint64_t exactRepairTanHalfFovBits = 0u;
        std::memcpy(
            &exactRepairTanHalfFovBits,
            &exactRepairTanHalfFov,
            sizeof(exactRepairTanHalfFovBits));
        exactRepairConstants.exactNearParams[2] =
            FloatBitsFromUint32(static_cast<uint32_t>(
                exactRepairTanHalfFovBits));
        exactRepairConstants.exactNearParams[3] =
            FloatBitsFromUint32(static_cast<uint32_t>(
                exactRepairTanHalfFovBits >> 32u));
        UploadBuffer& exactRepairConstantsUpload =
            m_exactTerrainRepairConstantUploads[m_currentFrameIndex];
        if (void* mapped =
                exactRepairConstantsUpload.GetMappedData()) {
            std::memcpy(
                mapped,
                &exactRepairConstants,
                sizeof(exactRepairConstants));
        }
        m_exactTerrainRepairDepthPipeline.Bind(cmdList);
        m_exactTerrainRepairDepthPipeline.SetRootConstantBufferView(
            cmdList,
            0u,
            exactRepairConstantsUpload.GetGPUVirtualAddress());
        m_exactTerrainRepairDepthPipeline.SetRootDescriptorTable(
            cmdList,
            1u,
            m_exactTerrainRepairDistanceUav.gpu);
        m_exactTerrainRepairDepthPipeline.SetRootDescriptorTable(
            cmdList,
            2u,
            m_exactTerrainHeightProbes.GetShaderVisibleUAV().gpu);
        m_exactTerrainRepairDepthPipeline.Dispatch(
            cmdList,
            std::max(m_width, kTerrainHeightProbeCount),
            1u,
            1u);
        D3D12_RESOURCE_BARRIER exactRepairUav = {};
        exactRepairUav.Type =
            D3D12_RESOURCE_BARRIER_TYPE_UAV;
        exactRepairUav.UAV.pResource =
            m_exactTerrainRepairDistance.Get();
        cmdList->ResourceBarrier(1u, &exactRepairUav);
        auto toPixel = CD3DX12_RESOURCE_BARRIER::Transition(
            m_exactTerrainRepairDistance.Get(),
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cmdList->ResourceBarrier(1u, &toPixel);
        m_exactTerrainRepairDistanceState =
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (m_config.debugTerrainEvidence) {
            spdlog::info(
                "TERRAIN_EVIDENCE_STAGE exact-repair-depth-done "
                "slot={} width={} height={}",
                m_currentFrameIndex,
                m_width,
                m_height);
        }
    };
    auto drawShallowTerrainRepair =
        [&](D3D12_CPU_DESCRIPTOR_HANDLE colorRtv,
            D3D12_CPU_DESCRIPTOR_HANDLE dsv) {
            if (!UseBackgroundPassSplit() ||
                m_shallowTerrainRepairPipeline.GetPSO() == nullptr ||
                m_shallowTerrainRepairPipeline.GetRootSignature() == nullptr) {
                return;
            }
            if (terrainEvidenceActive) {
                D3D12_CPU_DESCRIPTOR_HANDLE targets[] = {
                    colorRtv,
                    m_terrainEvidenceOwnerRtv.cpu,
                    m_terrainEvidenceDepthRtv.cpu
                };
                cmdList->OMSetRenderTargets(
                    3u,
                    targets,
                    FALSE,
                    &dsv);
            } else {
                cmdList->OMSetRenderTargets(
                    1u,
                    &colorRtv,
                    FALSE,
                    &dsv);
            }
            SetViewportAndScissor(cmdList, m_width, m_height);
            ID3D12DescriptorHeap* repairHeaps[] = {
                m_heapManager.GetShaderVisibleCbvSrvUavHeap()
            };
            cmdList->SetDescriptorHeaps(1u, repairHeaps);
            m_shallowTerrainRepairPipeline.Bind(cmdList);
            cmdList->OMSetStencilRef(0u);
            bindFullscreenResources(false);
            cmdList->SetGraphicsRootDescriptorTable(
                20u,
                m_exactTerrainRepairDistanceSrv.gpu);
            if (terrainEvidenceActive) {
                cmdList->SetGraphicsRoot32BitConstant(
                    21u,
                    m_width,
                    0u);
                cmdList->SetGraphicsRootDescriptorTable(
                    22u,
                    m_terrainAttemptMask.GetShaderVisibleUAV().gpu);
                cmdList->SetGraphicsRootDescriptorTable(
                    23u,
                    m_terrainAttemptMinDepthD24.
                        GetShaderVisibleUAV().gpu);
                cmdList->SetGraphicsRootDescriptorTable(
                    24u,
                    m_terrainAttemptMaxDepthD24.
                        GetShaderVisibleUAV().gpu);
            }
            cmdList->DrawInstanced(3u, 1u, 0u, 0u);
            if (terrainEvidenceActive) {
                D3D12_RESOURCE_BARRIER barriers[3] = {};
                ID3D12Resource* resources[] = {
                    m_terrainAttemptMask.GetResource(),
                    m_terrainAttemptMinDepthD24.GetResource(),
                    m_terrainAttemptMaxDepthD24.GetResource()
                };
                for (uint32_t index = 0u; index < 3u; ++index) {
                    barriers[index].Type =
                        D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    barriers[index].UAV.pResource = resources[index];
                }
                cmdList->ResourceBarrier(3u, barriers);
            }
            if (m_config.debugTerrainEvidence) {
                spdlog::info(
                    "TERRAIN_EVIDENCE_STAGE shallow-repair-done slot={}",
                    m_currentFrameIndex);
            }
        };
    bindFullscreenResources(true);
    if (m_config.debugTerrainEvidence) {
        spdlog::info(
            "TERRAIN_EVIDENCE_STAGE fullscreen-descriptors-done slot={}",
            m_currentFrameIndex);
    }

    // Draw fullscreen triangle. The force-color probe intentionally leaves the
    // lower-resolution target at a known clear color to test RTV/SRV/composite
    // plumbing without touching PS_Raymarch.
    if (!forceBackgroundPassColor) {
        if (backgroundOnlyCandidateActive &&
            !backgroundEquivalenceActive &&
            backgroundEvidenceActive) {
            D3D12_CPU_DESCRIPTOR_HANDLE backgroundTargets[] = {
                m_backgroundPassRtv.cpu,
                m_backgroundEvidenceOwnerRtv.cpu,
                m_backgroundEvidenceDepthRtv.cpu
            };
            cmdList->OMSetRenderTargets(
                3u,
                backgroundTargets,
                FALSE,
                &m_backgroundPassDsv.cpu);
        }
        if (m_config.debugTerrainEvidence) {
            spdlog::info(
                "TERRAIN_EVIDENCE_STAGE fullscreen-draw-start slot={}",
                m_currentFrameIndex);
        }
        cmdList->DrawInstanced(3, 1, 0, 0);
        if (m_config.debugTerrainEvidence) {
            spdlog::info(
                "TERRAIN_EVIDENCE_STAGE fullscreen-draw-done slot={}",
                m_currentFrameIndex);
        }
    }

    if (backgroundEquivalenceActive && !forceBackgroundPassColor) {
        D3D12_RESOURCE_BARRIER captureMonolith[] = {
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundPassColor.Get(),
                D3D12_RESOURCE_STATE_RENDER_TARGET,
                D3D12_RESOURCE_STATE_COPY_SOURCE)
        };
        cmdList->ResourceBarrier(1u, captureMonolith);
        cmdList->CopyResource(
            m_backgroundEquivalenceMonolith.Get(),
            m_backgroundPassColor.Get());
        D3D12_RESOURCE_BARRIER rerender[] = {
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundPassColor.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_RENDER_TARGET),
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundEquivalenceMonolith.Get(),
                D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_COPY_SOURCE)
        };
        cmdList->ResourceBarrier(2u, rerender);
        D3D12_CPU_DESCRIPTOR_HANDLE backgroundRtv =
            m_backgroundPassRtv.cpu;
        const float equivalenceClear[] = {0.42f, 0.55f, 0.74f, 1.0f};
        cmdList->ClearRenderTargetView(
            backgroundRtv,
            equivalenceClear,
            0u,
            nullptr);
        if (m_config.debugTerrainEvidence) {
            spdlog::info(
                "TERRAIN_EVIDENCE_STAGE fullscreen-bind-start slot={} "
                "pipeline=BackgroundOnlyPipeline candidateRequested=1 "
                "split=1 surfaceFill=0 surfaceAuthoritative=1",
                m_currentFrameIndex);
        }
        m_backgroundOnlyPipeline.Bind(cmdList);
        cmdList->OMSetStencilRef(0u);
        bindFullscreenResources(false);
        cmdList->OMSetRenderTargets(
            1u,
            &backgroundRtv,
            FALSE,
            &m_backgroundPassDsv.cpu);
        cmdList->DrawInstanced(3u, 1u, 0u, 0u);
        D3D12_RESOURCE_BARRIER captureCandidate[] = {
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundPassColor.Get(),
                D3D12_RESOURCE_STATE_RENDER_TARGET,
                D3D12_RESOURCE_STATE_COPY_SOURCE)
        };
        cmdList->ResourceBarrier(1u, captureCandidate);
        cmdList->CopyResource(
            m_backgroundEquivalenceCandidate.Get(),
            m_backgroundPassColor.Get());
        D3D12_RESOURCE_BARRIER candidateCaptured[] = {
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundPassColor.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE,
                backgroundEvidenceActive
                    ? D3D12_RESOURCE_STATE_RENDER_TARGET
                    : D3D12_RESOURCE_STATE_COPY_DEST),
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundEquivalenceCandidate.Get(),
                D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_COPY_SOURCE)
        };
        cmdList->ResourceBarrier(2u, candidateCaptured);
        if (backgroundEvidenceActive) {
            cmdList->ClearRenderTargetView(
                backgroundRtv,
                equivalenceClear,
                0u,
                nullptr);
            m_backgroundOnlyEvidencePipeline.Bind(cmdList);
            cmdList->OMSetStencilRef(0u);
            bindFullscreenResources(false);
            D3D12_CPU_DESCRIPTOR_HANDLE backgroundTargets[] = {
                m_backgroundPassRtv.cpu,
                m_backgroundEvidenceOwnerRtv.cpu,
                m_backgroundEvidenceDepthRtv.cpu
            };
            cmdList->OMSetRenderTargets(
                3u,
                backgroundTargets,
                FALSE,
                &m_backgroundPassDsv.cpu);
            cmdList->DrawInstanced(3u, 1u, 0u, 0u);
            D3D12_RESOURCE_BARRIER evidenceColorForRestore =
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_backgroundPassColor.Get(),
                    D3D12_RESOURCE_STATE_RENDER_TARGET,
                    D3D12_RESOURCE_STATE_COPY_DEST);
            cmdList->ResourceBarrier(1u, &evidenceColorForRestore);
        }
        cmdList->CopyResource(
            m_backgroundPassColor.Get(),
            m_backgroundEquivalenceMonolith.Get());
        const bool preCompositeColorFault =
            m_config.debugRaymarchPreCompositeFaultMode == 1u &&
            camera.frameIndex ==
                m_config.debugRaymarchPreCompositeFaultFrame;
        if (preCompositeColorFault) {
            const uint32_t faultX =
                m_config.debugRaymarchPreCompositeFaultX;
            const uint32_t faultY =
                m_config.debugRaymarchPreCompositeFaultY;
            if (faultX < m_backgroundPassWidth &&
                faultY < m_backgroundPassHeight &&
                m_backgroundEquivalenceFaultUpload) {
                D3D12_RESOURCE_BARRIER toFaultCopy =
                    CD3DX12_RESOURCE_BARRIER::Transition(
                        m_backgroundEquivalenceCandidate.Get(),
                        D3D12_RESOURCE_STATE_COPY_SOURCE,
                        D3D12_RESOURCE_STATE_COPY_DEST);
                cmdList->ResourceBarrier(1u, &toFaultCopy);
                D3D12_TEXTURE_COPY_LOCATION faultDestination = {};
                faultDestination.pResource =
                    m_backgroundEquivalenceCandidate.Get();
                faultDestination.Type =
                    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_TEXTURE_COPY_LOCATION faultSource = {};
                faultSource.pResource =
                    m_backgroundEquivalenceFaultUpload.Get();
                faultSource.Type =
                    D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                faultSource.PlacedFootprint.Footprint.Format =
                    DXGI_FORMAT_R8G8B8A8_UNORM;
                faultSource.PlacedFootprint.Footprint.Width = 1u;
                faultSource.PlacedFootprint.Footprint.Height = 1u;
                faultSource.PlacedFootprint.Footprint.Depth = 1u;
                faultSource.PlacedFootprint.Footprint.RowPitch =
                    D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
                const D3D12_BOX faultBox{
                    0u, 0u, 0u, 1u, 1u, 1u
                };
                cmdList->CopyTextureRegion(
                    &faultDestination,
                    faultX,
                    faultY,
                    0u,
                    &faultSource,
                    &faultBox);
                D3D12_RESOURCE_BARRIER fromFaultCopy =
                    CD3DX12_RESOURCE_BARRIER::Transition(
                        m_backgroundEquivalenceCandidate.Get(),
                        D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_COPY_SOURCE);
                cmdList->ResourceBarrier(1u, &fromFaultCopy);
                spdlog::info(
                    "RAYMARCH_BACKGROUND_PRECOMPOSITE_FAULT "
                    "frame={} mode=color x={} y={} resource=candidate",
                    camera.frameIndex,
                    faultX,
                    faultY);
            } else {
                spdlog::error(
                    "RAYMARCH_BACKGROUND_PRECOMPOSITE_FAULT_REJECTED "
                    "frame={} mode=color x={} y={} width={} height={} "
                    "upload={}",
                    camera.frameIndex,
                    faultX,
                    faultY,
                    m_backgroundPassWidth,
                    m_backgroundPassHeight,
                    m_backgroundEquivalenceFaultUpload ? 1u : 0u);
            }
        }
        D3D12_RESOURCE_BARRIER restoreRenderTarget =
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundPassColor.Get(),
                D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_RESOURCE_BARRIER candidateForComposite =
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundEquivalenceCandidate.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        D3D12_RESOURCE_BARRIER equivalenceRestoreBarriers[] = {
            restoreRenderTarget,
            candidateForComposite
        };
        cmdList->ResourceBarrier(2u, equivalenceRestoreBarriers);
        if (m_config.debugTerrainEvidence) {
            spdlog::info(
                "RAYMARCH_BACKGROUND_EQUIVALENCE_CAPTURE slot={} width={} "
                "height={} faultColor={}",
                m_currentFrameIndex,
                m_backgroundPassWidth,
                m_backgroundPassHeight,
                m_config.debugRaymarchBackgroundEquivalenceFaultColor ? 1u : 0u);
        }
    }

    if (useBackgroundPassSplit) {
        if (m_config.debugTerrainEvidence) {
            spdlog::info(
                "TERRAIN_EVIDENCE_STAGE background-composite-start slot={}",
                m_currentFrameIndex);
        }
        // TAA lane increment 2 (env VENPOD_BG_TEMPORAL, default off): while the
        // low-res background is still the bound render target, alpha-blend last
        // frame's accumulated background over it, reprojected through the
        // previous camera basis (rotation-exact; background treated as distant).
        // The history copy below then snapshots the blended result, closing the
        // accumulation loop. Skipped until one frame of history exists.
        if (m_backgroundTemporalEnabled &&
            m_backgroundPassHistory.Get() &&
            m_backgroundTemporalPipeline.GetPSO() != nullptr &&
            m_backgroundHistoryValid &&
            m_backgroundPrevCameraValid &&
            !forceBackgroundPassColor) {
            D3D12_CPU_DESCRIPTOR_HANDLE backgroundRtv =
                m_backgroundPassRtv.cpu;
            D3D12_CPU_DESCRIPTOR_HANDLE backgroundDsv =
                m_backgroundPassDsv.cpu;
            cmdList->OMSetRenderTargets(
                1u,
                &backgroundRtv,
                FALSE,
                &backgroundDsv);
            m_backgroundTemporalPipeline.Bind(cmdList);
            float temporalConstants[36];
            std::memcpy(temporalConstants + 0, constants.cameraPosition, 4 * sizeof(float));
            std::memcpy(temporalConstants + 4, constants.cameraForward, 4 * sizeof(float));
            std::memcpy(temporalConstants + 8, constants.cameraRight, 4 * sizeof(float));
            std::memcpy(temporalConstants + 12, constants.cameraUp, 4 * sizeof(float));
            std::memcpy(temporalConstants + 16, m_backgroundPrevCamera, 16 * sizeof(float));
            temporalConstants[32] = m_backgroundTemporalBlend;
            temporalConstants[33] = 0.0f;
            temporalConstants[34] = 0.0f;
            temporalConstants[35] = 0.0f;
            cmdList->SetGraphicsRootDescriptorTable(0, m_backgroundPassHistorySrv.gpu);
            cmdList->SetGraphicsRoot32BitConstants(1, 36, temporalConstants, 0);
            cmdList->DrawInstanced(3, 1, 0, 0);
        }

        D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(
            m_backgroundPassColor.Get(),
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cmdList->ResourceBarrier(1, &barrier);
        m_backgroundPassColorState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (backgroundEvidenceActive) {
            D3D12_RESOURCE_BARRIER evidenceBarriers[] = {
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_backgroundEvidenceOwner.Get(),
                    D3D12_RESOURCE_STATE_RENDER_TARGET,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_backgroundEvidenceDepth.Get(),
                    D3D12_RESOURCE_STATE_RENDER_TARGET,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
            };
            cmdList->ResourceBarrier(2u, evidenceBarriers);
            m_backgroundEvidenceState =
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }

        // Snapshot the (blended) background into the history buffer for next
        // frame's reprojection.
        if (m_backgroundTemporalEnabled && m_backgroundPassHistory.Get()) {
            D3D12_RESOURCE_BARRIER toCopy[2];
            toCopy[0] = CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundPassHistory.Get(),
                m_backgroundPassHistoryState,
                D3D12_RESOURCE_STATE_COPY_DEST);
            toCopy[1] = CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundPassColor.Get(),
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COPY_SOURCE);
            cmdList->ResourceBarrier(2, toCopy);
            cmdList->CopyResource(m_backgroundPassHistory.Get(), m_backgroundPassColor.Get());
            D3D12_RESOURCE_BARRIER toRead[2];
            toRead[0] = CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundPassHistory.Get(),
                D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            toRead[1] = CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundPassColor.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            cmdList->ResourceBarrier(2, toRead);
            m_backgroundPassHistoryState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            m_backgroundHistoryValid = true;
        }

        // Cache this frame's camera basis (same packing the shader consumed)
        // for next frame's reprojection.
        if (m_backgroundTemporalEnabled) {
            std::memcpy(m_backgroundPrevCamera + 0, constants.cameraPosition, 4 * sizeof(float));
            std::memcpy(m_backgroundPrevCamera + 4, constants.cameraForward, 4 * sizeof(float));
            std::memcpy(m_backgroundPrevCamera + 8, constants.cameraRight, 4 * sizeof(float));
            std::memcpy(m_backgroundPrevCamera + 12, constants.cameraUp, 4 * sizeof(float));
            m_backgroundPrevCameraValid = true;
        }

        if (backgroundEquivalenceActive) {
            ID3D12Resource* backBuffer =
                m_window
                    ? m_window->GetBackBuffer(m_currentFrameIndex)
                    : nullptr;
            if (backBuffer && m_depthBuffer) {
                D3D12_RESOURCE_BARRIER snapshotBarriers[] = {
                    CD3DX12_RESOURCE_BARRIER::Transition(
                        backBuffer,
                        D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_COPY_SOURCE),
                    CD3DX12_RESOURCE_BARRIER::Transition(
                        m_depthBuffer.Get(),
                        D3D12_RESOURCE_STATE_DEPTH_WRITE,
                        D3D12_RESOURCE_STATE_COPY_SOURCE)
                };
                cmdList->ResourceBarrier(2u, snapshotBarriers);
                cmdList->CopyResource(
                    m_backgroundFinalCandidateColor.Get(),
                    backBuffer);
                cmdList->CopyResource(
                    m_backgroundFinalCandidateDepth.Get(),
                    m_depthBuffer.Get());
                D3D12_RESOURCE_BARRIER candidateReady[] = {
                    CD3DX12_RESOURCE_BARRIER::Transition(
                        backBuffer,
                        D3D12_RESOURCE_STATE_COPY_SOURCE,
                        D3D12_RESOURCE_STATE_RENDER_TARGET),
                    CD3DX12_RESOURCE_BARRIER::Transition(
                        m_depthBuffer.Get(),
                        D3D12_RESOURCE_STATE_COPY_SOURCE,
                        D3D12_RESOURCE_STATE_DEPTH_WRITE),
                    CD3DX12_RESOURCE_BARRIER::Transition(
                        m_backgroundFinalCandidateColor.Get(),
                        D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_RENDER_TARGET),
                    CD3DX12_RESOURCE_BARRIER::Transition(
                        m_backgroundFinalCandidateDepth.Get(),
                        D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_DEPTH_WRITE)
                };
                cmdList->ResourceBarrier(4u, candidateReady);
            }
        }

        if (terrainEvidenceActive &&
            backgroundEvidenceActive &&
            m_backgroundEvidenceAttemptPipeline.GetPSO() != nullptr &&
            m_backgroundEvidenceAttemptPipeline.GetRootSignature() !=
                nullptr) {
            cmdList->OMSetRenderTargets(0u, nullptr, FALSE, nullptr);
            SetViewportAndScissor(cmdList, m_width, m_height);
            ID3D12DescriptorHeap* attemptHeaps[] = {
                m_heapManager.GetShaderVisibleCbvSrvUavHeap()
            };
            cmdList->SetDescriptorHeaps(1u, attemptHeaps);
            m_backgroundEvidenceAttemptPipeline.Bind(cmdList);
            cmdList->SetGraphicsRoot32BitConstant(
                0u,
                m_width,
                0u);
            cmdList->SetGraphicsRootDescriptorTable(
                1u,
                m_backgroundEvidenceOwnerSrv.gpu);
            cmdList->SetGraphicsRootDescriptorTable(
                2u,
                m_backgroundEvidenceDepthSrv.gpu);
            cmdList->SetGraphicsRootDescriptorTable(
                3u,
                m_terrainAttemptMask.GetShaderVisibleUAV().gpu);
            cmdList->SetGraphicsRootDescriptorTable(
                4u,
                m_terrainAttemptMinDepthD24.
                    GetShaderVisibleUAV().gpu);
            cmdList->SetGraphicsRootDescriptorTable(
                5u,
                m_terrainAttemptMaxDepthD24.
                    GetShaderVisibleUAV().gpu);
            cmdList->DrawInstanced(3u, 1u, 0u, 0u);

            D3D12_RESOURCE_BARRIER attemptBarriers[3] = {};
            ID3D12Resource* attemptResources[] = {
                m_terrainAttemptMask.GetResource(),
                m_terrainAttemptMinDepthD24.GetResource(),
                m_terrainAttemptMaxDepthD24.GetResource()
            };
            for (uint32_t index = 0u; index < 3u; ++index) {
                attemptBarriers[index].Type =
                    D3D12_RESOURCE_BARRIER_TYPE_UAV;
                attemptBarriers[index].UAV.pResource =
                    attemptResources[index];
            }
            cmdList->ResourceBarrier(3u, attemptBarriers);
        }

        if (terrainEvidenceActive && backgroundEvidenceActive) {
            D3D12_CPU_DESCRIPTOR_HANDLE mainTargets[] = {
                m_rtvHandles[m_currentFrameIndex].cpu,
                m_terrainEvidenceOwnerRtv.cpu,
                m_terrainEvidenceDepthRtv.cpu
            };
            cmdList->OMSetRenderTargets(
                3u,
                mainTargets,
                FALSE,
                &m_dsvHandle.cpu);
            SetViewportAndScissor(cmdList, m_width, m_height);
        } else {
            SetMainRenderTarget(cmdList);
        }
        m_backgroundCompositePipeline.Bind(cmdList);
        ID3D12DescriptorHeap* compositeHeaps[] = { m_heapManager.GetShaderVisibleCbvSrvUavHeap() };
        cmdList->SetDescriptorHeaps(1, compositeHeaps);
        cmdList->OMSetStencilRef(0);
        cmdList->SetGraphicsRootDescriptorTable(0, m_backgroundPassSrv.gpu);
        if (terrainEvidenceActive && backgroundEvidenceActive) {
            cmdList->SetGraphicsRootDescriptorTable(
                1,
                m_backgroundEvidenceOwnerSrv.gpu);
            cmdList->SetGraphicsRootDescriptorTable(
                2,
                m_backgroundEvidenceDepthSrv.gpu);
        }
        cmdList->DrawInstanced(3, 1, 0, 0);
        if (m_config.debugTerrainEvidence) {
            spdlog::info(
                "TERRAIN_EVIDENCE_STAGE background-composite-done slot={}",
                m_currentFrameIndex);
        }
    }

    // Mid-only raymarch overlay. The full raymarch pass has now drawn (and, in
    // the background-pass-split case, composited) to the MAIN render target.
    // This second pipeline re-shades the same fullscreen triangle with the
    // RAYMARCH_MID_ONLY variant (alpha=1 on a mid-terrain hit, alpha=0 on a
    // miss) and alpha-over blends it on top, so mid terrain gets the heavy
    // analytic-gradient shading while the full pass keeps near/far/sky.
    const bool useMidPassSplit =
        m_config.midPassEnabled &&
        m_midPassPipeline.GetPSO() != nullptr &&
        m_midCompositePipeline.GetPSO() != nullptr &&
        m_midCompositePipeline.GetRootSignature() != nullptr &&
        m_midPassColor.Get() != nullptr &&
        m_midPassRtv.IsValid() &&
        m_midPassSrv.IsValid() &&
        m_midPassWidth > 0 &&
        m_midPassHeight > 0;
    const bool midEvidenceActive =
        terrainEvidenceActive &&
        m_midEvidenceOwner &&
        m_midEvidenceDepth &&
        m_midEvidenceOwnerRtv.IsValid() &&
        m_midEvidenceDepthRtv.IsValid() &&
        m_midEvidenceOwnerSrv.IsValid() &&
        m_midEvidenceDepthSrv.IsValid();
    if (useMidPassSplit) {
        if (m_config.debugTerrainEvidence) {
            spdlog::info(
                "TERRAIN_EVIDENCE_STAGE mid-pass-split-start slot={}",
                m_currentFrameIndex);
        }
        // (i) Render the mid-only raymarch into the LOW-RES color target. The
        // target encodes mid coverage in alpha (1 = mid hit, 0 = miss). It has
        // no depth/stencil (the mid PSO disables both); ownership against the
        // near surface is enforced at composite time via the main-RT stencil.
        if (m_midPassColorState != D3D12_RESOURCE_STATE_RENDER_TARGET) {
            D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(
                m_midPassColor.Get(),
                m_midPassColorState,
                D3D12_RESOURCE_STATE_RENDER_TARGET);
            cmdList->ResourceBarrier(1, &barrier);
            m_midPassColorState = D3D12_RESOURCE_STATE_RENDER_TARGET;
        }
        if (midEvidenceActive &&
            m_midEvidenceState !=
                D3D12_RESOURCE_STATE_RENDER_TARGET) {
            D3D12_RESOURCE_BARRIER evidenceBarriers[] = {
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_midEvidenceOwner.Get(),
                    m_midEvidenceState,
                    D3D12_RESOURCE_STATE_RENDER_TARGET),
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_midEvidenceDepth.Get(),
                    m_midEvidenceState,
                    D3D12_RESOURCE_STATE_RENDER_TARGET)
            };
            cmdList->ResourceBarrier(2u, evidenceBarriers);
            m_midEvidenceState =
                D3D12_RESOURCE_STATE_RENDER_TARGET;
        }

        D3D12_CPU_DESCRIPTOR_HANDLE midRtv = m_midPassRtv.cpu;
        cmdList->OMSetRenderTargets(
            1u,
            &midRtv,
            FALSE,
            nullptr);
        SetViewportAndScissor(cmdList, m_midPassWidth, m_midPassHeight);
        const float midClearColor[] = { 0.0f, 0.0f, 0.0f, 0.0f };
        cmdList->ClearRenderTargetView(midRtv, midClearColor, 0, nullptr);
        if (midEvidenceActive) {
            constexpr float ownerClear[4] = {
                0.0f, 0.0f, 0.0f, 0.0f
            };
            constexpr float depthClear[4] = {
                1.0f, 1.0f, 1.0f, 1.0f
            };
            cmdList->ClearRenderTargetView(
                m_midEvidenceOwnerRtv.cpu,
                ownerClear,
                0,
                nullptr);
            cmdList->ClearRenderTargetView(
                m_midEvidenceDepthRtv.cpu,
                depthClear,
                0,
                nullptr);
        }

        m_midPassPipeline.Bind(cmdList);
        ID3D12DescriptorHeap* midHeaps[] = { m_heapManager.GetShaderVisibleCbvSrvUavHeap() };
        cmdList->SetDescriptorHeaps(1, midHeaps);
        cmdList->OMSetStencilRef(0);

        // Re-set the exact same root bindings used by the fullscreen draw above.
        // The mid pipeline shares the fullscreen root signature layout.
        cmdList->SetGraphicsRootConstantBufferView(0, frameConstantsUpload.GetGPUVirtualAddress());
        cmdList->SetGraphicsRootDescriptorTable(1, voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(2, materialPaletteSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(3, farFieldEnabled ? sparseFarField->nodeSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(4, farFieldEnabled ? sparseFarField->pageSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(5, farFieldEnabled ? sparseFarField->pageIndexSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(6, chunkValidMaskSRV.IsValid() ? chunkValidMaskSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(7, (sparseNearEnabled && (sparseBindingMask & (1u << 0))) ? sparseNearField->brickPoolSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(8, (sparseNearEnabled && (sparseBindingMask & (1u << 1))) ? sparseNearField->pageTableSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(9, (sparseNearEnabled && (sparseBindingMask & (1u << 2))) ? sparseNearField->occupancySRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(10, (sparseNearEnabled && (sparseBindingMask & (1u << 3))) ? sparseNearField->pageGenerationSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(11, (midClipmapEnabled && (sparseBindingMask & (1u << 4))) ? sparseNearField->midClipmapMetadataSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(12, (midClipmapEnabled && (sparseBindingMask & (1u << 5))) ? sparseNearField->midClipmapLookupSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(13, (midClipmapEnabled && (sparseBindingMask & (1u << 6))) ? sparseNearField->midClipmapSamplesSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(14, (midClipmapEnabled && (sparseBindingMask & (1u << 7))) ? sparseNearField->midVoxelClipmapMetadataSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(15, (midClipmapEnabled && (sparseBindingMask & (1u << 8))) ? sparseNearField->midVoxelClipmapLookupSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(16, (midClipmapEnabled && (sparseBindingMask & (1u << 9))) ? sparseNearField->midVoxelClipmapSamplesSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(17, (surfaceEnabled && (sparseBindingMask & (1u << 10))) ? sparseNearField->surfaceFacesSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(18, (surfaceEnabled && (sparseBindingMask & (1u << 11))) ? sparseNearField->surfaceRangesSRV.gpu : voxelGridSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            19,
            renderOwnershipEnabled
                ? sparseNearField->renderOwnershipUAV.gpu
                : m_dummyRenderOwnershipUAV.GetShaderVisibleUAV().gpu);

        cmdList->DrawInstanced(3, 1, 0, 0);

        // (ii) Upscale-composite the low-res mid target over the MAIN render
        // target with bilinear filtering and alpha-over blending. The composite
        // PSO's stencil EQUAL ref 0 test restricts writes to pixels the surface
        // raster did not own, mirroring the background composite.
        D3D12_RESOURCE_BARRIER midBarrier = CD3DX12_RESOURCE_BARRIER::Transition(
            m_midPassColor.Get(),
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cmdList->ResourceBarrier(1, &midBarrier);
        m_midPassColorState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (midEvidenceActive) {
            D3D12_RESOURCE_BARRIER evidenceBarriers[] = {
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_midEvidenceOwner.Get(),
                    D3D12_RESOURCE_STATE_RENDER_TARGET,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_midEvidenceDepth.Get(),
                    D3D12_RESOURCE_STATE_RENDER_TARGET,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
            };
            cmdList->ResourceBarrier(2u, evidenceBarriers);
            m_midEvidenceState =
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }

        SetMainRenderTarget(cmdList);
        m_midCompositePipeline.Bind(cmdList);
        ID3D12DescriptorHeap* midCompositeHeaps[] = { m_heapManager.GetShaderVisibleCbvSrvUavHeap() };
        cmdList->SetDescriptorHeaps(1, midCompositeHeaps);
        cmdList->OMSetStencilRef(0);
        cmdList->SetGraphicsRootDescriptorTable(0, m_midPassSrv.gpu);
        cmdList->DrawInstanced(3, 1, 0, 0);
        if (m_config.debugTerrainEvidence) {
            spdlog::info(
                "TERRAIN_EVIDENCE_STAGE mid-pass-split-done slot={}",
                m_currentFrameIndex);
        }
    }
    dispatchExactTerrainRepairDepth();
    drawShallowTerrainRepair(
        m_rtvHandles[m_currentFrameIndex].cpu,
        m_dsvHandle.cpu);
    if (backgroundEquivalenceActive) {
        ID3D12Resource* backBuffer =
            m_window
                ? m_window->GetBackBuffer(m_currentFrameIndex)
                : nullptr;
        if (backBuffer && m_depthBuffer) {
            D3D12_RESOURCE_BARRIER productionForCopy[] = {
                CD3DX12_RESOURCE_BARRIER::Transition(
                    backBuffer,
                    D3D12_RESOURCE_STATE_RENDER_TARGET,
                    D3D12_RESOURCE_STATE_COPY_SOURCE),
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_depthBuffer.Get(),
                    D3D12_RESOURCE_STATE_DEPTH_WRITE,
                    D3D12_RESOURCE_STATE_COPY_SOURCE)
            };
            cmdList->ResourceBarrier(2u, productionForCopy);
            cmdList->CopyResource(
                m_backgroundFinalMonolithColor.Get(),
                backBuffer);
            cmdList->CopyResource(
                m_backgroundFinalMonolithDepth.Get(),
                m_depthBuffer.Get());
            D3D12_RESOURCE_BARRIER restoreProduction[] = {
                CD3DX12_RESOURCE_BARRIER::Transition(
                    backBuffer,
                    D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_RENDER_TARGET),
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_depthBuffer.Get(),
                    D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_DEPTH_WRITE),
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_backgroundFinalMonolithColor.Get(),
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    D3D12_RESOURCE_STATE_COPY_SOURCE),
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_backgroundFinalMonolithDepth.Get(),
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    D3D12_RESOURCE_STATE_COPY_SOURCE)
            };
            cmdList->ResourceBarrier(4u, restoreProduction);

            if (m_config.debugRaymarchPreCompositeFaultMode == 2u &&
                camera.frameIndex ==
                    m_config.debugRaymarchPreCompositeFaultFrame) {
                if (m_backgroundPassColor &&
                    m_backgroundPassRtv.IsValid() &&
                    m_backgroundEquivalenceCandidate) {
                    D3D12_RESOURCE_BARRIER sentinelForClear =
                        CD3DX12_RESOURCE_BARRIER::Transition(
                            m_backgroundPassColor.Get(),
                            m_backgroundPassColorState,
                            D3D12_RESOURCE_STATE_RENDER_TARGET);
                    cmdList->ResourceBarrier(1u, &sentinelForClear);
                    constexpr float wrongCopySentinel[4] = {
                        0.42f, 0.55f, 0.74f, 1.0f
                    };
                    cmdList->ClearRenderTargetView(
                        m_backgroundPassRtv.cpu,
                        wrongCopySentinel,
                        0u,
                        nullptr);
                    D3D12_RESOURCE_BARRIER wrongCopyBarriers[] = {
                        CD3DX12_RESOURCE_BARRIER::Transition(
                            m_backgroundEquivalenceCandidate.Get(),
                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                            D3D12_RESOURCE_STATE_COPY_DEST),
                        CD3DX12_RESOURCE_BARRIER::Transition(
                            m_backgroundPassColor.Get(),
                            D3D12_RESOURCE_STATE_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_COPY_SOURCE)
                    };
                    cmdList->ResourceBarrier(2u, wrongCopyBarriers);
                    cmdList->CopyResource(
                        m_backgroundEquivalenceCandidate.Get(),
                        m_backgroundPassColor.Get());
                    D3D12_RESOURCE_BARRIER wrongCopyRestore[] = {
                        CD3DX12_RESOURCE_BARRIER::Transition(
                            m_backgroundEquivalenceCandidate.Get(),
                            D3D12_RESOURCE_STATE_COPY_DEST,
                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                        CD3DX12_RESOURCE_BARRIER::Transition(
                            m_backgroundPassColor.Get(),
                            D3D12_RESOURCE_STATE_COPY_SOURCE,
                            m_backgroundPassColorState)
                    };
                    cmdList->ResourceBarrier(2u, wrongCopyRestore);
                    spdlog::info(
                        "RAYMARCH_BACKGROUND_PRECOMPOSITE_FAULT "
                        "frame={} mode=wrong-copy x={} y={} "
                        "resource=background-pass-sentinel-copy",
                        camera.frameIndex,
                        m_config.debugRaymarchPreCompositeFaultX,
                        m_config.debugRaymarchPreCompositeFaultY);
                } else {
                    spdlog::error(
                        "RAYMARCH_BACKGROUND_PRECOMPOSITE_FAULT_REJECTED "
                        "frame={} mode=wrong-copy backgroundPass={} "
                        "backgroundRtv={} candidate={}",
                        camera.frameIndex,
                        m_backgroundPassColor ? 1u : 0u,
                        m_backgroundPassRtv.IsValid() ? 1u : 0u,
                        m_backgroundEquivalenceCandidate ? 1u : 0u);
                }
            }

            D3D12_CPU_DESCRIPTOR_HANDLE candidateRtv =
                m_backgroundFinalCandidateRtv.cpu;
            D3D12_CPU_DESCRIPTOR_HANDLE candidateDsv =
                m_backgroundFinalCandidateDsv.cpu;
            if (terrainEvidenceActive && backgroundEvidenceActive) {
                D3D12_CPU_DESCRIPTOR_HANDLE candidateTargets[] = {
                    candidateRtv,
                    m_terrainEvidenceOwnerRtv.cpu,
                    m_terrainEvidenceDepthRtv.cpu
                };
                cmdList->OMSetRenderTargets(
                    3u,
                    candidateTargets,
                    FALSE,
                    &candidateDsv);
            } else {
                cmdList->OMSetRenderTargets(
                    1u,
                    &candidateRtv,
                    FALSE,
                    &candidateDsv);
            }
            SetViewportAndScissor(cmdList, m_width, m_height);
            ID3D12DescriptorHeap* finalHeaps[] = {
                m_heapManager.GetShaderVisibleCbvSrvUavHeap()
            };
            cmdList->SetDescriptorHeaps(1u, finalHeaps);
            m_backgroundCompositePipeline.Bind(cmdList);
            cmdList->OMSetStencilRef(0u);
            cmdList->SetGraphicsRootDescriptorTable(
                0u,
                m_backgroundEquivalenceCandidateSrv.gpu);
            if (terrainEvidenceActive && backgroundEvidenceActive) {
                cmdList->SetGraphicsRootDescriptorTable(
                    1u,
                    m_backgroundEvidenceOwnerSrv.gpu);
                cmdList->SetGraphicsRootDescriptorTable(
                    2u,
                    m_backgroundEvidenceDepthSrv.gpu);
            }
            cmdList->DrawInstanced(3u, 1u, 0u, 0u);
            if (useMidPassSplit) {
                m_midCompositePipeline.Bind(cmdList);
                cmdList->OMSetStencilRef(0u);
                cmdList->SetGraphicsRootDescriptorTable(
                    0u,
                    m_midPassSrv.gpu);
                cmdList->DrawInstanced(3u, 1u, 0u, 0u);
            }
            drawShallowTerrainRepair(
                candidateRtv,
                candidateDsv);
            if (m_config.debugRaymarchFinalEquivalenceFaultColor) {
                D3D12_RESOURCE_BARRIER toFaultCopy =
                    CD3DX12_RESOURCE_BARRIER::Transition(
                        m_backgroundFinalCandidateColor.Get(),
                        D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_COPY_DEST);
                cmdList->ResourceBarrier(1u, &toFaultCopy);
                D3D12_TEXTURE_COPY_LOCATION faultDestination = {};
                faultDestination.pResource =
                    m_backgroundFinalCandidateColor.Get();
                faultDestination.Type =
                    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_TEXTURE_COPY_LOCATION faultSource = {};
                faultSource.pResource =
                    m_backgroundEquivalenceFaultUpload.Get();
                faultSource.Type =
                    D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                faultSource.PlacedFootprint.Footprint.Format =
                    DXGI_FORMAT_R8G8B8A8_UNORM;
                faultSource.PlacedFootprint.Footprint.Width = 1u;
                faultSource.PlacedFootprint.Footprint.Height = 1u;
                faultSource.PlacedFootprint.Footprint.Depth = 1u;
                faultSource.PlacedFootprint.Footprint.RowPitch =
                    D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
                const D3D12_BOX faultBox{
                    0u, 0u, 0u, 1u, 1u, 1u
                };
                cmdList->CopyTextureRegion(
                    &faultDestination,
                    0u,
                    0u,
                    0u,
                    &faultSource,
                    &faultBox);
                D3D12_RESOURCE_BARRIER fromFaultCopy =
                    CD3DX12_RESOURCE_BARRIER::Transition(
                        m_backgroundFinalCandidateColor.Get(),
                        D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_RENDER_TARGET);
                cmdList->ResourceBarrier(1u, &fromFaultCopy);
            }
            if (m_config.debugRaymarchFinalEquivalenceFaultDepth) {
                const D3D12_RECT faultRect{0, 0, 1, 1};
                cmdList->ClearDepthStencilView(
                    m_backgroundFinalCandidateDsv.cpu,
                    D3D12_CLEAR_FLAG_DEPTH,
                    0.5f,
                    0u,
                    1u,
                    &faultRect);
            }
            D3D12_RESOURCE_BARRIER candidateForCopy[] = {
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_backgroundFinalCandidateColor.Get(),
                    D3D12_RESOURCE_STATE_RENDER_TARGET,
                    D3D12_RESOURCE_STATE_COPY_SOURCE),
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_backgroundFinalCandidateDepth.Get(),
                    D3D12_RESOURCE_STATE_DEPTH_WRITE,
                    D3D12_RESOURCE_STATE_COPY_SOURCE),
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_backgroundEquivalenceCandidate.Get(),
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_COPY_SOURCE)
            };
            cmdList->ResourceBarrier(3u, candidateForCopy);
            SetMainRenderTarget(cmdList);
            spdlog::info(
                "RAYMARCH_BACKGROUND_FINAL_EQUIVALENCE_CAPTURE "
                "slot={} width={} height={} midComposite={} "
                "faultColor={} faultDepth={}",
                m_currentFrameIndex,
                m_width,
                m_height,
                useMidPassSplit ? 1u : 0u,
                m_config.debugRaymarchFinalEquivalenceFaultColor ? 1u : 0u,
                m_config.debugRaymarchFinalEquivalenceFaultDepth ? 1u : 0u);
        }
    }
    if (m_config.debugTerrainEvidence) {
        spdlog::info(
            "TERRAIN_EVIDENCE_STAGE render-voxels-exit slot={}",
            m_currentFrameIndex);
    }
}

void Renderer::RenderSparseSurfaceFaces(
    ID3D12GraphicsCommandList* cmdList,
    const DescriptorHandle& surfaceFacesSRV,
    const DescriptorHandle& materialPaletteSRV,
    uint32_t surfaceFaceCount,
    const CameraParams& camera,
    ID3D12Resource* indirectDrawArgs,
    uint32_t indirectDrawCommandCount,
    ID3D12Resource* indirectDrawCount,
    const D3D12_VERTEX_BUFFER_VIEW* surfaceVertexIdView,
    const D3D12_INDEX_BUFFER_VIEW* surfaceIndexView,
    uint32_t surfaceVertexIdCapacityFaces,
    uint32_t surfaceRecordCount,
    uint32_t surfaceUploadedSerial,
    const DescriptorHandle* surfaceRecordsSRV,
    const DescriptorHandle* surfaceClustersSRV,
    const DescriptorHandle* renderOwnershipUAV,
    const DescriptorHandle* sparseBrickPoolSRV,
    const DescriptorHandle* sparsePageTableSRV,
    const DescriptorHandle* sparseOccupancySRV,
    const DescriptorHandle* sparsePageGenerationSRV,
    uint32_t sparseMaxBrickPages,
    uint32_t sparsePageTableCapacity,
    uint32_t surfaceDebugPassKind)
{
    if (!cmdList || surfaceFaceCount == 0 || !surfaceFacesSRV.IsValid() || !materialPaletteSRV.IsValid()) {
        return;
    }
    if (!surfaceVertexIdView ||
        !surfaceIndexView ||
        surfaceVertexIdView->BufferLocation == 0u ||
        surfaceIndexView->BufferLocation == 0u ||
        surfaceVertexIdCapacityFaces == 0u) {
        return;
    }
    const uint32_t drawableFaceCount = std::min(surfaceFaceCount, surfaceVertexIdCapacityFaces);
    if (drawableFaceCount == 0u) {
        return;
    }
    const bool drawBackgroundForegroundMask =
        m_config.backgroundPassForegroundMask &&
        UseBackgroundPassSplit() &&
        m_backgroundPassDepth.Get() != nullptr &&
        m_backgroundPassDsv.IsValid() &&
        m_backgroundPassWidth > 0u &&
        m_backgroundPassHeight > 0u &&
        m_sparseSurfaceDepthPrepassPipeline.GetPSO() != nullptr;

    ID3D12DescriptorHeap* heaps[] = { m_heapManager.GetShaderVisibleCbvSrvUavHeap() };
    cmdList->SetDescriptorHeaps(1, heaps);
    const bool underlaySurfacePass =
        surfaceDebugPassKind == 2u &&
        m_sparseSurfaceUnderlayPipeline.GetPSO() != nullptr;
    const bool debugMidMeshNearestOracle =
        underlaySurfacePass &&
        m_config.debugMidMeshNearestOracle &&
        m_sparseSurfaceUnderlayMrtPipeline.GetPSO() != nullptr &&
        m_sparseSurfaceMidNearestOraclePipeline.GetPSO() != nullptr &&
        m_midMeshNearestOracleDepth &&
        m_midMeshNearestOracleOutput &&
        m_midMeshProductionDepthOutput &&
        m_midMeshProductionBeforeOracleOutput &&
        m_midMeshNearestOracleDsv.IsValid() &&
        m_midMeshNearestOracleRtv.IsValid() &&
        m_midMeshProductionDepthRtv.IsValid();
    DX12GraphicsPipeline* shadedPipeline =
        debugMidMeshNearestOracle
            ? &m_sparseSurfaceUnderlayMrtPipeline
            : (underlaySurfacePass
                ? &m_sparseSurfaceUnderlayPipeline
                : &m_sparseSurfacePipeline);
    DX12GraphicsPipeline* depthPrepassPipeline =
        underlaySurfacePass
            ? &m_sparseSurfaceUnderlayDepthPrepassPipeline
            : &m_sparseSurfaceDepthPrepassPipeline;
    const bool debugMidUnderlayDepthContract =
        underlaySurfacePass &&
        m_config.debugMidUnderlayDepthContract &&
        m_config.sparseSurfaceDepthPrepass &&
        depthPrepassPipeline->GetPSO() != nullptr;
    const UINT surfaceStencilRef =
        underlaySurfacePass ? kSparseSurfaceMidStencilRef : kSparseSurfaceExactStencilRef;

    shadedPipeline->Bind(cmdList);
    cmdList->OMSetStencilRef(surfaceStencilRef);
    cmdList->IASetVertexBuffers(0, 1, surfaceVertexIdView);
    cmdList->IASetIndexBuffer(surfaceIndexView);

    FrameConstantsCpu constants = {};

    constants.cameraPosition[0] = camera.posX;
    constants.cameraPosition[1] = camera.posY;
    constants.cameraPosition[2] = camera.posZ;
    constants.cameraPosition[3] = camera.fov;
    constants.cameraForward[0] = camera.forwardX;
    constants.cameraForward[1] = camera.forwardY;
    constants.cameraForward[2] = camera.forwardZ;
    constants.cameraForward[3] = camera.aspectRatio;
    constants.cameraRight[0] = camera.rightX;
    constants.cameraRight[1] = camera.rightY;
    constants.cameraRight[2] = camera.rightZ;
    constants.cameraUp[0] = camera.upX;
    constants.cameraUp[1] = camera.upY;
    constants.cameraUp[2] = camera.upZ;
    constants.sunDirection[0] = 0.5f;
    constants.sunDirection[1] = 1.0f;
    constants.sunDirection[2] = 0.3f;
    constants.sunDirection[3] = 1.0f;
    constants.viewportWidth = static_cast<float>(m_width);
    constants.viewportHeight = static_cast<float>(m_height);
    constants.renderBudgetParams[0] = camera.raymarchMaxDistance;
    constants.renderBudgetParams[1] = static_cast<float>(camera.raymarchMaxSteps);
    constants.renderBudgetParams[2] = camera.farFieldQuality;
    constants.renderBudgetParams[3] = camera.renderQuality;
    constants.frameIndex = camera.frameIndex;
    constants.debugMode = camera.debugMode;
    constants.farFieldGridParams[3] =
        (camera.renderOwnershipStatsEnabled && renderOwnershipUAV && renderOwnershipUAV->IsValid())
            ? 1.0f
            : 0.0f;
    constants.surfaceParams[0] = 1.0f;
    constants.surfaceParams[1] = static_cast<float>(drawableFaceCount);
    constants.surfaceParams[2] = static_cast<float>(surfaceRecordCount);
    constants.surfaceParams[3] = static_cast<float>(surfaceUploadedSerial);
    const float safeMidStartDistance = NonNegativeFiniteOr(camera.midFieldStartDistance, 0.0f);
    const float safeMidEndDistance =
        std::max(safeMidStartDistance + 1.0f, FiniteOr(camera.midFieldEndDistance, safeMidStartDistance + 1.0f));
    const float safeMidCellSize = std::max(4.0f, FiniteOr(camera.midFieldCellSize, 16.0f));
    const bool midClipmapEnabled = safeMidStartDistance > 0.0f && safeMidEndDistance > safeMidStartDistance;
    constants.midFieldParams[0] = midClipmapEnabled ? 1.0f : 0.0f;
    constants.midFieldParams[1] = midClipmapEnabled ? safeMidStartDistance : 0.0f;
    constants.midFieldParams[2] = midClipmapEnabled ? safeMidEndDistance : 0.0f;
    constants.midFieldParams[3] = midClipmapEnabled ? safeMidCellSize : 0.0f;
    constants.exactNearParams[0] = NonNegativeFiniteOr(camera.exactNearDistance, 0.0f);
    constants.exactNearParams[2] = NonNegativeFiniteOr(
        camera.publicSurfaceRasterMaxDistance,
        camera.surfaceRasterMaxDistance);
    constants.exactNearParams[3] = camera.terrainOwnershipContractActive ? 1.0f : 0.0f;
    constants.nearOwnershipParams[0] = camera.surfaceRasterUseXzClip ? 1.0f : 0.0f;
    constants.nearOwnershipParams[3] = camera.surfaceRasterMaxDistance;
    constants.surfaceRasterParams[0] = NonNegativeFiniteOr(camera.surfaceRasterMaxDistance, 0.0f);
    constants.surfaceRasterParams[1] = NonNegativeFiniteOr(camera.surfaceRasterMinDistance, 0.0f);
    constants.surfaceRasterParams[2] = FiniteOr(camera.farSvoStepQualityGate, 0.92f);
    constants.surfaceRasterParams[3] = static_cast<float>(surfaceDebugPassKind);
    const bool sparseMaterialLookupEnabled =
        sparseBrickPoolSRV && sparseBrickPoolSRV->IsValid() &&
        sparsePageTableSRV && sparsePageTableSRV->IsValid() &&
        sparseOccupancySRV && sparseOccupancySRV->IsValid() &&
        sparsePageGenerationSRV && sparsePageGenerationSRV->IsValid() &&
        sparseMaxBrickPages > 0u &&
        sparsePageTableCapacity > 0u;
    constants.sparseNearParams[0] = sparseMaterialLookupEnabled ? 1.0f : 0.0f;
    constants.sparseNearParams[1] = sparseMaterialLookupEnabled ? static_cast<float>(sparseMaxBrickPages) : 0.0f;
    constants.sparseNearParams[2] = sparseMaterialLookupEnabled ? static_cast<float>(sparsePageTableCapacity) : 0.0f;

    static_assert(sizeof(constants) <= kFrameConstantUploadBytes);
    UploadBuffer& frameConstantsUpload = m_sparseSurfaceConstantUploads[m_currentFrameIndex];
    if (m_sparseSurfaceConstantUploadCursor >= kSparseSurfaceConstantUploadSlots) {
        static bool s_loggedSparseSurfaceConstantOverflow = false;
        if (!s_loggedSparseSurfaceConstantOverflow) {
            s_loggedSparseSurfaceConstantOverflow = true;
            spdlog::error(
                "Sparse surface constants upload slots exhausted; dropping draw after {} slots",
                kSparseSurfaceConstantUploadSlots);
        }
        return;
    }
    const uint64_t constantsOffset =
        kFrameConstantUploadBytes * static_cast<uint64_t>(m_sparseSurfaceConstantUploadCursor++);
    if (void* mapped = frameConstantsUpload.GetMappedData()) {
        std::memcpy(static_cast<uint8_t*>(mapped) + constantsOffset, &constants, sizeof(constants));
    }
    const D3D12_GPU_VIRTUAL_ADDRESS constantsGpuAddress =
        frameConstantsUpload.GetGPUVirtualAddress() + constantsOffset;

    cmdList->SetGraphicsRootConstantBufferView(0, constantsGpuAddress);
    cmdList->SetGraphicsRootDescriptorTable(1, surfaceFacesSRV.gpu);
    cmdList->SetGraphicsRootDescriptorTable(2, materialPaletteSRV.gpu);
    cmdList->SetGraphicsRootDescriptorTable(
        3,
        (camera.renderOwnershipStatsEnabled && renderOwnershipUAV && renderOwnershipUAV->IsValid())
            ? renderOwnershipUAV->gpu
            : m_dummyRenderOwnershipUAV.GetShaderVisibleUAV().gpu);
    cmdList->SetGraphicsRootDescriptorTable(
        4,
        (surfaceRecordsSRV && surfaceRecordsSRV->IsValid())
            ? surfaceRecordsSRV->gpu
            : surfaceFacesSRV.gpu);
    cmdList->SetGraphicsRootDescriptorTable(
        5,
        (surfaceClustersSRV && surfaceClustersSRV->IsValid())
            ? surfaceClustersSRV->gpu
            : surfaceFacesSRV.gpu);
    cmdList->SetGraphicsRootDescriptorTable(
        6,
        (sparseMaterialLookupEnabled && sparseBrickPoolSRV)
            ? sparseBrickPoolSRV->gpu
            : surfaceFacesSRV.gpu);
    cmdList->SetGraphicsRootDescriptorTable(
        7,
        (sparseMaterialLookupEnabled && sparsePageTableSRV)
            ? sparsePageTableSRV->gpu
            : surfaceFacesSRV.gpu);
    cmdList->SetGraphicsRootDescriptorTable(
        8,
        (sparseMaterialLookupEnabled && sparseOccupancySRV)
            ? sparseOccupancySRV->gpu
            : surfaceFacesSRV.gpu);
    cmdList->SetGraphicsRootDescriptorTable(
        9,
        (sparseMaterialLookupEnabled && sparsePageGenerationSRV)
            ? sparsePageGenerationSRV->gpu
            : surfaceFacesSRV.gpu);

    auto drawSurfaceStreams = [&]() {
        if (indirectDrawArgs && indirectDrawCommandCount > 0 && m_sparseSurfaceDrawSignature) {
            cmdList->ExecuteIndirect(
                m_sparseSurfaceDrawSignature.Get(),
                indirectDrawCommandCount,
                indirectDrawArgs,
                0,
                indirectDrawCount,
                0);
        } else {
            cmdList->DrawIndexedInstanced(drawableFaceCount * 6u, 1u, 0u, 0, 0u);
        }
    };
    auto bindSurfaceDescriptors = [&]() {
        cmdList->SetGraphicsRootConstantBufferView(0, constantsGpuAddress);
        cmdList->SetGraphicsRootDescriptorTable(1, surfaceFacesSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(2, materialPaletteSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            3,
            (camera.renderOwnershipStatsEnabled && renderOwnershipUAV && renderOwnershipUAV->IsValid())
                ? renderOwnershipUAV->gpu
                : m_dummyRenderOwnershipUAV.GetShaderVisibleUAV().gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            4,
            (surfaceRecordsSRV && surfaceRecordsSRV->IsValid())
                ? surfaceRecordsSRV->gpu
                : surfaceFacesSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            5,
            (surfaceClustersSRV && surfaceClustersSRV->IsValid())
                ? surfaceClustersSRV->gpu
                : surfaceFacesSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            6,
            (sparseMaterialLookupEnabled && sparseBrickPoolSRV)
                ? sparseBrickPoolSRV->gpu
                : surfaceFacesSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            7,
            (sparseMaterialLookupEnabled && sparsePageTableSRV)
                ? sparsePageTableSRV->gpu
                : surfaceFacesSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            8,
            (sparseMaterialLookupEnabled && sparseOccupancySRV)
                ? sparseOccupancySRV->gpu
                : surfaceFacesSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            9,
            (sparseMaterialLookupEnabled && sparsePageGenerationSRV)
                ? sparsePageGenerationSRV->gpu
            : surfaceFacesSRV.gpu);
    };

    if (debugMidMeshNearestOracle) {
        auto mainDepthToCopy = CD3DX12_RESOURCE_BARRIER::Transition(
            m_depthBuffer.Get(),
            D3D12_RESOURCE_STATE_DEPTH_WRITE,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        auto oracleDepthToCopy = CD3DX12_RESOURCE_BARRIER::Transition(
            m_midMeshNearestOracleDepth.Get(),
            D3D12_RESOURCE_STATE_DEPTH_WRITE,
            D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_RESOURCE_BARRIER copyBarriers[] = {
            mainDepthToCopy,
            oracleDepthToCopy
        };
        cmdList->ResourceBarrier(2u, copyBarriers);
        cmdList->CopyResource(
            m_midMeshNearestOracleDepth.Get(),
            m_depthBuffer.Get());
        auto mainDepthRestore = CD3DX12_RESOURCE_BARRIER::Transition(
            m_depthBuffer.Get(),
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_DEPTH_WRITE);
        auto oracleDepthRestore = CD3DX12_RESOURCE_BARRIER::Transition(
            m_midMeshNearestOracleDepth.Get(),
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_DEPTH_WRITE);
        D3D12_RESOURCE_BARRIER restoreBarriers[] = {
            mainDepthRestore,
            oracleDepthRestore
        };
        cmdList->ResourceBarrier(2u, restoreBarriers);

    }

    if ((!underlaySurfacePass || debugMidUnderlayDepthContract) &&
        m_config.sparseSurfaceDepthPrepass &&
        depthPrepassPipeline->GetPSO() != nullptr &&
        m_dsvHandle.IsValid()) {
        D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = m_dsvHandle.cpu;
        cmdList->OMSetRenderTargets(0, nullptr, FALSE, &dsvHandle);
        depthPrepassPipeline->Bind(cmdList);
        // The debug mid-underlay contract prepass writes nearest fallback depth
        // only where exact left stencil unowned. The default path remains exact-only.
        cmdList->OMSetStencilRef(surfaceStencilRef);
        bindSurfaceDescriptors();
        drawSurfaceStreams();

        SetMainRenderTarget(cmdList);
        shadedPipeline->Bind(cmdList);
        cmdList->OMSetStencilRef(surfaceStencilRef);
        bindSurfaceDescriptors();
    }
    if (debugMidMeshNearestOracle) {
        constexpr float clearDepthOutput[4] = {
            1.0f,
            1.0f,
            1.0f,
            1.0f
        };
        cmdList->ClearRenderTargetView(
            m_midMeshProductionDepthRtv.cpu,
            clearDepthOutput,
            0u,
            nullptr);
        D3D12_CPU_DESCRIPTOR_HANDLE renderTargets[] = {
            m_rtvHandles[m_currentFrameIndex].cpu,
            m_midMeshProductionDepthRtv.cpu
        };
        D3D12_CPU_DESCRIPTOR_HANDLE dsv = m_dsvHandle.cpu;
        cmdList->OMSetRenderTargets(
            2u,
            renderTargets,
            FALSE,
            &dsv);
        shadedPipeline->Bind(cmdList);
        cmdList->OMSetStencilRef(surfaceStencilRef);
        bindSurfaceDescriptors();
    }
    if (indirectDrawArgs && indirectDrawCommandCount > 0 && m_sparseSurfaceDrawSignature) {
        cmdList->ExecuteIndirect(
            m_sparseSurfaceDrawSignature.Get(),
            indirectDrawCommandCount,
            indirectDrawArgs,
            0,
            indirectDrawCount,
            0);
    } else {
        cmdList->DrawIndexedInstanced(drawableFaceCount * 6u, 1u, 0u, 0, 0u);
    }
    if (m_config.debugTerrainEvidence) {
        TerrainSparseObservation observation;
        observation.constantsGpuAddress = constantsGpuAddress;
        observation.surfaceFacesSRV = surfaceFacesSRV;
        observation.materialPaletteSRV = materialPaletteSRV;
        observation.surfaceRecordsSRV =
            surfaceRecordsSRV && surfaceRecordsSRV->IsValid()
                ? *surfaceRecordsSRV
                : surfaceFacesSRV;
        observation.surfaceClustersSRV =
            surfaceClustersSRV && surfaceClustersSRV->IsValid()
                ? *surfaceClustersSRV
                : surfaceFacesSRV;
        observation.sparseBrickPoolSRV =
            sparseMaterialLookupEnabled && sparseBrickPoolSRV
                ? *sparseBrickPoolSRV
                : surfaceFacesSRV;
        observation.sparsePageTableSRV =
            sparseMaterialLookupEnabled && sparsePageTableSRV
                ? *sparsePageTableSRV
                : surfaceFacesSRV;
        observation.sparseOccupancySRV =
            sparseMaterialLookupEnabled && sparseOccupancySRV
                ? *sparseOccupancySRV
                : surfaceFacesSRV;
        observation.sparsePageGenerationSRV =
            sparseMaterialLookupEnabled && sparsePageGenerationSRV
                ? *sparsePageGenerationSRV
                : surfaceFacesSRV;
        observation.indirectDrawArgs = indirectDrawArgs;
        observation.indirectDrawCommandCount =
            indirectDrawCommandCount;
        observation.indirectDrawCount = indirectDrawCount;
        observation.vertexView = *surfaceVertexIdView;
        observation.indexView = *surfaceIndexView;
        observation.drawableFaceCount = drawableFaceCount;
        observation.ownerId = underlaySurfacePass ? 3u : 4u;
        m_terrainSparseObservations.push_back(observation);
    }
    if (debugMidMeshNearestOracle) {
        auto productionToCopy = CD3DX12_RESOURCE_BARRIER::Transition(
            m_midMeshProductionDepthOutput.Get(),
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        auto observerSnapshotToCopy = CD3DX12_RESOURCE_BARRIER::Transition(
            m_midMeshProductionBeforeOracleOutput.Get(),
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_RESOURCE_BARRIER snapshotBarriers[] = {
            productionToCopy,
            observerSnapshotToCopy
        };
        cmdList->ResourceBarrier(2u, snapshotBarriers);
        cmdList->CopyResource(
            m_midMeshProductionBeforeOracleOutput.Get(),
            m_midMeshProductionDepthOutput.Get());
        auto productionRestore = CD3DX12_RESOURCE_BARRIER::Transition(
            m_midMeshProductionDepthOutput.Get(),
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        auto observerSnapshotRestore = CD3DX12_RESOURCE_BARRIER::Transition(
            m_midMeshProductionBeforeOracleOutput.Get(),
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_RESOURCE_BARRIER snapshotRestoreBarriers[] = {
            productionRestore,
            observerSnapshotRestore
        };
        cmdList->ResourceBarrier(2u, snapshotRestoreBarriers);

        constexpr float clearDepthOutput[4] = {
            1.0f,
            1.0f,
            1.0f,
            1.0f
        };
        cmdList->ClearRenderTargetView(
            m_midMeshNearestOracleRtv.cpu,
            clearDepthOutput,
            0u,
            nullptr);
        D3D12_CPU_DESCRIPTOR_HANDLE oracleRtv =
            m_midMeshNearestOracleRtv.cpu;
        D3D12_CPU_DESCRIPTOR_HANDLE oracleDsv =
            m_midMeshNearestOracleDsv.cpu;
        cmdList->OMSetRenderTargets(
            1u,
            &oracleRtv,
            FALSE,
            &oracleDsv);
        m_sparseSurfaceMidNearestOraclePipeline.Bind(cmdList);
        cmdList->OMSetStencilRef(kSparseSurfaceExactStencilRef);
        bindSurfaceDescriptors();
        drawSurfaceStreams();

        QueueMidMeshNearestOracleReadback(
            cmdList,
            camera.frameIndex);
        SetMainRenderTarget(cmdList);
    }

    if (drawBackgroundForegroundMask) {
        D3D12_CPU_DESCRIPTOR_HANDLE backgroundDsv = m_backgroundPassDsv.cpu;
        cmdList->OMSetRenderTargets(0, nullptr, FALSE, &backgroundDsv);
        SetViewportAndScissor(cmdList, m_backgroundPassWidth, m_backgroundPassHeight);
        depthPrepassPipeline->Bind(cmdList);
        cmdList->OMSetStencilRef(surfaceStencilRef);
        bindSurfaceDescriptors();
        drawSurfaceStreams();
        SetMainRenderTarget(cmdList);
    }
}

void Renderer::RenderOverlays(
    ID3D12GraphicsCommandList* cmdList,
    const DescriptorHandle& materialPaletteSRV,
    const CameraParams& camera,
    const BrushPreview* brushPreview,
    const CharacterPreview* characterPreview)
{
    if (!cmdList || !materialPaletteSRV.IsValid()) {
        return;
    }
    const BrushPreview* visibleBrushPreview = SelectPublicBrushPreview(brushPreview, camera);
    if (!visibleBrushPreview) {
        LogSuppressedBrushPreview(brushPreview, camera, "overlay");
    }
    const bool hasBrush = visibleBrushPreview != nullptr;
    const bool hasCharacter = characterPreview && characterPreview->visible;
    if (!hasBrush && !hasCharacter) {
        return;
    }

    ID3D12DescriptorHeap* heaps[] = { m_heapManager.GetShaderVisibleCbvSrvUavHeap() };
    cmdList->SetDescriptorHeaps(1, heaps);
    m_overlayPipeline.Bind(cmdList);

    FrameConstantsCpu constants = {};
    constants.cameraPosition[0] = camera.posX;
    constants.cameraPosition[1] = camera.posY;
    constants.cameraPosition[2] = camera.posZ;
    constants.cameraPosition[3] = camera.fov;
    constants.cameraForward[0] = camera.forwardX;
    constants.cameraForward[1] = camera.forwardY;
    constants.cameraForward[2] = camera.forwardZ;
    constants.cameraForward[3] = camera.aspectRatio;
    constants.cameraRight[0] = camera.rightX;
    constants.cameraRight[1] = camera.rightY;
    constants.cameraRight[2] = camera.rightZ;
    constants.cameraRight[3] = 0.0f;
    constants.cameraUp[0] = camera.upX;
    constants.cameraUp[1] = camera.upY;
    constants.cameraUp[2] = camera.upZ;
    constants.cameraUp[3] = 0.0f;
    constants.viewportWidth = static_cast<float>(m_width);
    constants.viewportHeight = static_cast<float>(m_height);
    constants.frameIndex = camera.frameIndex;
    constants.debugMode = camera.debugMode;

    if (hasBrush) {
        constants.brushPosition[0] = visibleBrushPreview->posX;
        constants.brushPosition[1] = visibleBrushPreview->posY;
        constants.brushPosition[2] = visibleBrushPreview->posZ;
        constants.brushPosition[3] = visibleBrushPreview->radius;
        constants.brushParams[0] = static_cast<float>(visibleBrushPreview->material);
        constants.brushParams[1] = static_cast<float>(visibleBrushPreview->shape);
        constants.brushParams[2] = 1.0f;
    }
    if (hasCharacter) {
        constants.characterPosition[0] = characterPreview->feetX;
        constants.characterPosition[1] = characterPreview->feetY;
        constants.characterPosition[2] = characterPreview->feetZ;
        constants.characterPosition[3] = 1.0f;
    }

    static_assert(sizeof(constants) <= kFrameConstantUploadBytes);
    UploadBuffer& frameConstantsUpload = m_overlayConstantUploads[m_currentFrameIndex];
    if (void* mapped = frameConstantsUpload.GetMappedData()) {
        std::memcpy(mapped, &constants, sizeof(constants));
    }

    cmdList->SetGraphicsRootConstantBufferView(0, frameConstantsUpload.GetGPUVirtualAddress());
    cmdList->SetGraphicsRootDescriptorTable(1, materialPaletteSRV.gpu);
    cmdList->DrawInstanced(3, 1, 0, 0);
}

void Renderer::RenderCrosshair(ID3D12GraphicsCommandList* cmdList) {
    (void)cmdList;
    // Crosshair is drawn by ImGui in the app layer. This legacy function used
    // the voxel raymarch pipeline with partial constants in scissored strips,
    // which produced world-space scanline artifacts if called.
}

Result<void> Renderer::OnResize(uint32_t width, uint32_t height) {
    m_width = width;
    m_height = height;

    auto result = CreateRTVsForSwapchain();
    if (!result) {
        return result;
    }
    result = CreateDepthBuffer();
    if (!result) {
        return result;
    }
    result = CreateMidMeshNearestOracleResources();
    if (!result) {
        return result;
    }
    result = CreateTerrainEvidenceResources();
    if (!result) {
        return result;
    }
    if (UseBackgroundPassSplit()) {
        result = CreateBackgroundPassResources();
        if (!result) {
            return result;
        }
    }
    if (m_config.midPassEnabled) {
        result = CreateMidPassResources();
        if (!result) {
            return result;
        }
    }
    return {};
}

Result<void> Renderer::CreateFullscreenPipeline(ID3D12Device* device) {
    // Compile shaders
    std::filesystem::path vsPath = m_config.shaderPath / "Graphics" / "VS_Fullscreen.hlsl";
    std::filesystem::path psPath = m_config.shaderPath / "Graphics" / "PS_Raymarch.hlsl";

    auto vsResult = m_shaderCompiler.CompileVertexShader(vsPath, L"main", m_config.debugShaders);
    if (!vsResult) {
        return Error("Failed to compile vertex shader: {}", vsResult.error());
    }
    m_fullscreenVS = vsResult.value();
    if (!m_fullscreenVS.IsValid()) {
        return Error("Vertex shader compilation failed: {}", m_fullscreenVS.errors);
    }

    auto psResult =
        m_shaderCompiler.CompilePixelShader(
            psPath,
            L"main",
            m_config.debugShaders);
    if (!psResult) {
        return Error("Failed to compile pixel shader: {}", psResult.error());
    }
    m_fullscreenPS = psResult.value();
    if (!m_fullscreenPS.IsValid()) {
        return Error("Pixel shader compilation failed: {}", m_fullscreenPS.errors);
    }

    // Create pipeline
    GraphicsPipelineDesc pipelineDesc;
    pipelineDesc.vertexShader = m_fullscreenVS;
    pipelineDesc.pixelShader = m_fullscreenPS;
    pipelineDesc.debugName = "FullscreenPipeline";

    // Root signature parameters (for voxel rendering)
    // b0: FrameConstants CBV. This used to be 56 DWORD root constants, which
    // left too little room for sparse near-field descriptor tables.
    RootParameter frameConstantsParam;
    frameConstantsParam.type = RootParamType::ConstantBuffer;
    frameConstantsParam.shaderRegister = 0;  // register b0
    frameConstantsParam.registerSpace = 0;   // space 0
    frameConstantsParam.visibility = D3D12_SHADER_VISIBILITY_ALL;
    pipelineDesc.rootParams.push_back(frameConstantsParam);

    // t0: VoxelGrid SRV (descriptor table for structured buffer)
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        0,  // register t0
        0,  // space 0
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,  // numDescriptors
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t1: MaterialPalette texture (descriptor table)
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        1,  // register t1
        0,  // space 0
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,  // numDescriptors
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t2: Far voxel octree nodes
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        2,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t3: Far voxel octree pages
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        3,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t4: Far voxel octree page index grid
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        4,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t5: Dense render-window chunk-valid mask
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        5,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t6: Sparse near-field brick voxel pool
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        6,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t7: Sparse near-field page table
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        7,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t8: Sparse near-field occupancy metadata
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        8,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t9: Sparse near-field physical page generations
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        9,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t10: Sparse mid-field clipmap tile metadata
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        10,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t11: Sparse mid-field clipmap tile lookup hash table
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        11,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t12: Sparse mid-field clipmap height/material samples
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        12,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t13: Sparse mid-field coarse voxel brick metadata
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        13,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t14: Sparse mid-field coarse voxel brick lookup
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        14,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t15: Sparse mid-field coarse voxel brick samples
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        15,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t16: Sparse surface-extracted faces
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        16,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // t17: Sparse surface face ranges by brick
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        17,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });

    // u0: Optional render ownership counters. This is sampled diagnostic
    // instrumentation, not part of the renderer's correctness path.
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        0,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_UAV
    });
    // Static sampler s0
    pipelineDesc.staticSamplers.push_back({
        0,  // register s0
        0,  // space 0
        D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_SHADER_VISIBILITY_PIXEL
    });

    // Render target format (swapchain format)
    pipelineDesc.rtvFormats.push_back(DXGI_FORMAT_R8G8B8A8_UNORM);
    // No input layout needed for fullscreen triangle
    pipelineDesc.inputLayout.clear();

    // Sparse raster surfaces are the foreground owner and write depth/stencil
    // first. The fullscreen raymarch is now a background/color pass only: it
    // shades pixels whose stencil is still zero, but does not publish depth
    // ownership because it no longer writes SV_Depth.
    pipelineDesc.depthEnable = true;
    pipelineDesc.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pipelineDesc.depthFunc = D3D12_COMPARISON_FUNC_LESS;
    pipelineDesc.stencilEnable = true;
    pipelineDesc.stencilReadMask = 0xFFu;
    pipelineDesc.stencilWriteMask = 0x00u;
    pipelineDesc.frontStencilFunc = D3D12_COMPARISON_FUNC_EQUAL;
    pipelineDesc.frontStencilPassOp = D3D12_STENCIL_OP_KEEP;
    pipelineDesc.frontStencilFailOp = D3D12_STENCIL_OP_KEEP;
    pipelineDesc.frontStencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    pipelineDesc.dsvFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    // Sparse extracted faces are emitted with outward CCW winding in the
    // engine's world-space convention. Tell D3D about that contract so
    // fixed-function backface culling can reject hidden faces before raster.
    pipelineDesc.frontCounterClockwise = true;
    // The sparse-surface VS already rejects back-facing extracted faces using
    // the packed face normal and SV_ClipDistance. Keep fixed-function culling
    // disabled here: the generated quads are reconstructed in shader space,
    // and a winding/clip convention mismatch can drop valid exact faces before
    // they write the foreground stencil mask. When that happens, the later
    // fullscreen mid/far raymarch owns pixels even though exact surface draw
    // records exist and are closer.
    pipelineDesc.cullMode = D3D12_CULL_MODE_NONE;

    auto result = m_fullscreenPipeline.Initialize(device, pipelineDesc);
    if (!result) {
        return Error("Failed to create fullscreen pipeline: {}", result.error());
    }

    spdlog::info("Fullscreen pipeline created successfully");

    if (m_config.debugRaymarchBackgroundCandidate) {
        const std::filesystem::path backgroundOnlyPath =
            m_config.shaderPath / "Graphics" / "PS_RaymarchBackground.hlsl";
        ShaderCompileOptions backgroundOnlyOptions;
        backgroundOnlyOptions.entryPoint = L"main";
        backgroundOnlyOptions.target = L"ps_6_0";
        backgroundOnlyOptions.debugInfo = m_config.debugShaders;
        backgroundOnlyOptions.optimizationLevel3 = true;
        auto backgroundOnlyResult =
            m_shaderCompiler.CompileFromFile(
                backgroundOnlyPath,
                backgroundOnlyOptions);
        if (!backgroundOnlyResult) {
            return Error(
                "Failed to compile background-only raymarch shader: {}",
                backgroundOnlyResult.error());
        }
        m_backgroundOnlyPS = backgroundOnlyResult.value();
        if (!m_backgroundOnlyPS.IsValid()) {
            return Error(
                "Background-only raymarch shader compilation failed: {}",
                m_backgroundOnlyPS.errors);
        }

        GraphicsPipelineDesc backgroundOnlyDesc = pipelineDesc;
        backgroundOnlyDesc.pixelShader = m_backgroundOnlyPS;
        backgroundOnlyDesc.debugName = "BackgroundOnlyPipeline";
        auto backgroundPipelineResult =
            m_backgroundOnlyPipeline.Initialize(device, backgroundOnlyDesc);
        if (!backgroundPipelineResult) {
            return Error(
                "Failed to create background-only raymarch pipeline: {}",
                backgroundPipelineResult.error());
        }
        spdlog::info(
            "Background-only diagnostic pipeline created successfully bytes={}",
            m_backgroundOnlyPS.bytecode.size());

        if (m_config.debugTerrainEvidence) {
            ShaderCompileOptions evidenceOptions = backgroundOnlyOptions;
            evidenceOptions.defines.push_back(
                L"VENPOD_TERRAIN_EVIDENCE=1");
            auto evidenceResult =
                m_shaderCompiler.CompileFromFile(
                    backgroundOnlyPath,
                    evidenceOptions);
            if (!evidenceResult) {
                return Error(
                    "Failed to compile background evidence shader: {}",
                    evidenceResult.error());
            }
            m_backgroundOnlyEvidencePS = evidenceResult.value();
            if (!m_backgroundOnlyEvidencePS.IsValid()) {
                return Error(
                    "Background evidence shader compilation failed: {}",
                    m_backgroundOnlyEvidencePS.errors);
            }
            GraphicsPipelineDesc evidenceDesc = pipelineDesc;
            evidenceDesc.pixelShader = m_backgroundOnlyEvidencePS;
            evidenceDesc.debugName = "BackgroundOnlyEvidencePipeline";
            evidenceDesc.rtvFormats = {
                DXGI_FORMAT_R8G8B8A8_UNORM,
                DXGI_FORMAT_R32_FLOAT,
                DXGI_FORMAT_R32_FLOAT
            };
            auto evidencePipelineResult =
                m_backgroundOnlyEvidencePipeline.Initialize(
                    device,
                    evidenceDesc);
            if (!evidencePipelineResult) {
                return Error(
                    "Failed to create background evidence pipeline: {}",
                    evidencePipelineResult.error());
            }
            spdlog::info(
                "Background evidence diagnostic pipeline created "
                "successfully bytes={}",
                m_backgroundOnlyEvidencePS.bytecode.size());
        }
    }

    if (UseBackgroundPassSplit()) {
        auto repairResult =
            CreateShallowTerrainRepairPipeline(device, pipelineDesc);
        if (!repairResult) {
            return Error(
                "Failed to create shallow terrain repair pipeline: {}",
                repairResult.error());
        }
    }

    // Optionally build a second "mid-only" raymarch overlay pipeline that reuses
    // this exact pipeline description (root signature, depth/stencil, RTV) but
    // swaps in the RAYMARCH_MID_ONLY shader variant and alpha-over blending. It
    // is composited over the full raymarch pass at draw time.
    if (m_config.midPassEnabled) {
        auto midResult = CreateMidPassPipeline(device, pipelineDesc);
        if (!midResult) {
            return Error("Failed to create mid pass pipeline: {}", midResult.error());
        }
    }

    return {};
}

Result<void> Renderer::CreateShallowTerrainRepairPipeline(
    ID3D12Device* device,
    GraphicsPipelineDesc fullscreenDesc)
{
    const std::filesystem::path computePath =
        m_config.shaderPath /
        "Compute" /
        "CS_ExactTerrainRepairDepth.hlsl";
    auto computeResult =
        m_shaderCompiler.CompileComputeShader(
            computePath,
            L"main",
            m_config.debugShaders);
    if (!computeResult) {
        return Error(
            "Failed to compile exact terrain repair depth shader: {}",
            computeResult.error());
    }
    m_exactTerrainRepairDepthCS = computeResult.value();
    if (!m_exactTerrainRepairDepthCS.IsValid()) {
        return Error(
            "Exact terrain repair depth shader compilation failed: {}",
            m_exactTerrainRepairDepthCS.errors);
    }
    ComputePipelineDesc computeDesc;
    computeDesc.computeShader = m_exactTerrainRepairDepthCS;
    computeDesc.debugName = "ExactTerrainRepairDepthPipeline";
    computeDesc.rootParams.push_back({
        RootParamType::ConstantBuffer,
        0u,
        0u,
        1u
    });
    computeDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        0u,
        0u,
        1u,
        D3D12_DESCRIPTOR_RANGE_TYPE_UAV
    });
    computeDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        1u,
        0u,
        1u,
        D3D12_DESCRIPTOR_RANGE_TYPE_UAV
    });
    auto computePipelineResult =
        m_exactTerrainRepairDepthPipeline.Initialize(
            device,
            computeDesc);
    if (!computePipelineResult) {
        return Error(
            "Failed to create exact terrain repair depth pipeline: {}",
            computePipelineResult.error());
    }

    const std::filesystem::path repairPath =
        m_config.shaderPath / "Graphics" / "PS_ShallowTerrainRepair.hlsl";
    ShaderCompileOptions options;
    options.entryPoint = L"main";
    options.target = L"ps_6_0";
    options.debugInfo = m_config.debugShaders;
    options.optimizationLevel3 = true;
    if (m_config.debugTerrainEvidence) {
        options.defines.push_back(L"VENPOD_TERRAIN_EVIDENCE=1");
    }
    auto compileResult =
        m_shaderCompiler.CompileFromFile(repairPath, options);
    if (!compileResult) {
        return Error(
            "Failed to compile shallow terrain repair shader: {}",
            compileResult.error());
    }
    m_shallowTerrainRepairPS = compileResult.value();
    if (!m_shallowTerrainRepairPS.IsValid()) {
        return Error(
            "Shallow terrain repair shader compilation failed: {}",
            m_shallowTerrainRepairPS.errors);
    }

    fullscreenDesc.pixelShader = m_shallowTerrainRepairPS;
    fullscreenDesc.debugName = "ShallowTerrainRepairPipeline";
    fullscreenDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        18u,
        0u,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1u,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });
    if (m_config.debugTerrainEvidence) {
        fullscreenDesc.rtvFormats = {
            DXGI_FORMAT_R8G8B8A8_UNORM,
            DXGI_FORMAT_R32_UINT,
            DXGI_FORMAT_R32_FLOAT
        };
        fullscreenDesc.rootParams.push_back({
            RootParamType::Constants32Bit,
            1u,
            0u,
            D3D12_SHADER_VISIBILITY_PIXEL,
            1u,
            D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
            1u
        });
        for (uint32_t shaderRegister = 1u;
             shaderRegister <= 3u;
             ++shaderRegister) {
            fullscreenDesc.rootParams.push_back({
                RootParamType::DescriptorTable,
                shaderRegister,
                0,
                D3D12_SHADER_VISIBILITY_PIXEL,
                1,
                D3D12_DESCRIPTOR_RANGE_TYPE_UAV
            });
        }
    }

    auto result =
        m_shallowTerrainRepairPipeline.Initialize(
            device,
            fullscreenDesc);
    if (!result) {
        return Error(
            "Failed to create shallow terrain repair pipeline: {}",
            result.error());
    }
    spdlog::info(
        "Shallow terrain repair pipeline created successfully bytes={} "
        "computeBytes={} evidence={}",
        m_shallowTerrainRepairPS.bytecode.size(),
        m_exactTerrainRepairDepthCS.bytecode.size(),
        m_config.debugTerrainEvidence ? 1u : 0u);
    return {};
}

Result<void> Renderer::CreateMidPassPipeline(ID3D12Device* device, GraphicsPipelineDesc fullscreenDesc) {
    // Compile the mid-only variant of PS_Raymarch (RAYMARCH_MID_ONLY=1). This is
    // the small analytic-gradient shading path that does not fit the full
    // uber-shader PSO, so it gets its own pipeline.
    std::filesystem::path psPath = m_config.shaderPath / "Graphics" / "PS_Raymarch.hlsl";

    ShaderCompileOptions psOptions;
    psOptions.entryPoint = L"main";
    psOptions.target = L"ps_6_0";
    psOptions.debugInfo = m_config.debugShaders;
    psOptions.optimizationLevel3 = true;
    psOptions.defines.push_back(L"RAYMARCH_MID_ONLY=1");
    auto psResult = m_shaderCompiler.CompileFromFile(psPath, psOptions);
    if (!psResult) {
        return Error("Failed to compile mid pass pixel shader: {}", psResult.error());
    }
    m_midPassPS = psResult.value();
    if (!m_midPassPS.IsValid()) {
        return Error("Mid pass pixel shader compilation failed: {}", m_midPassPS.errors);
    }

    // Reuse the fullscreen pipeline description verbatim (same root params,
    // sampler, RTV format, depth/stencil, cull) and only swap the pixel shader
    // and enable alpha-over blending so the mid terrain composites over the
    // already-drawn full raymarch pass.
    fullscreenDesc.vertexShader = m_fullscreenVS;
    fullscreenDesc.pixelShader = m_midPassPS;
    // The low-res mid pass renders into its own cleared (transparent) color
    // target, NOT over the main RT, so it does not alpha-blend here and does
    // not need a depth/stencil test. The alpha-over composite happens later in
    // m_midCompositePipeline (which performs the stencil==0 ownership test at
    // full resolution). Disabling depth/stencil here means the low-res pass
    // needs no matching-resolution DSV.
    fullscreenDesc.blendEnable = false;
    fullscreenDesc.depthEnable = false;
    fullscreenDesc.stencilEnable = false;
    fullscreenDesc.debugName = "MidPassPipeline";

    auto result = m_midPassPipeline.Initialize(device, fullscreenDesc);
    if (!result) {
        return Error("Failed to create mid pass pipeline: {}", result.error());
    }

    spdlog::info("Mid pass pipeline created successfully");
    return {};
}

Result<void> Renderer::CreateDagRaymarchPipeline(ID3D12Device* device) {
    // Compile the separate DAG raymarch pixel shader (reuses the fullscreen VS).
    std::filesystem::path psPath = m_config.shaderPath / "Graphics" / "PS_DagRaymarch.hlsl";
    ShaderCompileOptions psOptions;
    psOptions.entryPoint = L"main";
    psOptions.target = L"ps_6_0";
    psOptions.debugInfo = m_config.debugShaders;
    psOptions.optimizationLevel3 = true;
    auto psResult = m_shaderCompiler.CompileFromFile(psPath, psOptions);
    if (!psResult) {
        return Error("Failed to compile DAG raymarch pixel shader: {}", psResult.error());
    }
    m_dagRaymarchPS = psResult.value();
    if (!m_dagRaymarchPS.IsValid()) {
        return Error("DAG raymarch pixel shader compilation failed: {}", m_dagRaymarchPS.errors);
    }

    GraphicsPipelineDesc desc;
    desc.vertexShader = m_fullscreenVS;
    desc.pixelShader = m_dagRaymarchPS;

    // b0: FrameConstants CBV
    RootParameter cbv;
    cbv.type = RootParamType::ConstantBuffer;
    cbv.shaderRegister = 0;
    cbv.registerSpace = 0;
    cbv.visibility = D3D12_SHADER_VISIBILITY_ALL;
    desc.rootParams.push_back(cbv);
    // t0 DagNodes, t1 DagChildPointers, t2 DagPages, t3 DagPageIndex
    for (uint32_t reg = 0; reg < 4; ++reg) {
        desc.rootParams.push_back({
            RootParamType::DescriptorTable,
            reg,
            0,
            D3D12_SHADER_VISIBILITY_PIXEL,
            1,
            D3D12_DESCRIPTOR_RANGE_TYPE_SRV
        });
    }

    desc.rtvFormats.push_back(DXGI_FORMAT_R8G8B8A8_UNORM);
    desc.inputLayout.clear();
    // Mirror the fullscreen pass's stencil ownership exactly (paint only where the near
    // mesh left stencil == 0), and add alpha blending so the DAG overwrites the existing
    // mid/far background where a ray hits (alpha 1) and leaves it where it misses (alpha 0).
    desc.depthEnable = true;
    desc.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    desc.depthFunc = D3D12_COMPARISON_FUNC_LESS;
    desc.stencilEnable = true;
    desc.stencilReadMask = 0xFFu;
    desc.stencilWriteMask = 0x00u;
    desc.frontStencilFunc = D3D12_COMPARISON_FUNC_EQUAL;
    desc.frontStencilPassOp = D3D12_STENCIL_OP_KEEP;
    desc.frontStencilFailOp = D3D12_STENCIL_OP_KEEP;
    desc.frontStencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    desc.dsvFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    desc.blendEnable = true;
    desc.cullMode = D3D12_CULL_MODE_NONE;
    desc.debugName = "DagRaymarchPipeline";

    auto result = m_dagRaymarchPipeline.Initialize(device, desc);
    if (!result) {
        return Error("Failed to create DAG raymarch pipeline: {}", result.error());
    }
    spdlog::info("DAG raymarch pipeline created successfully");
    return {};
}

void Renderer::RenderDagRaymarch(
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
    float rootMinY)
{
    if (!cmdList) return;
    if (!dagNodeSRV.IsValid() || !dagChildPtrSRV.IsValid() ||
        !dagPageSRV.IsValid() || !dagPageIndexSRV.IsValid()) {
        return;
    }
    if (dagNodeCount == 0u || dagPageCount == 0u || pageSize <= 0.0f) {
        return;
    }
    if (m_dagRaymarchPipeline.GetPSO() == nullptr) {
        return;
    }

    ID3D12DescriptorHeap* heaps[] = { m_heapManager.GetShaderVisibleCbvSrvUavHeap() };
    cmdList->SetDescriptorHeaps(1, heaps);

    SetMainRenderTarget(cmdList);
    m_dagRaymarchPipeline.Bind(cmdList);
    cmdList->OMSetStencilRef(0);

    FrameConstantsCpu constants = {};
    constants.cameraPosition[0] = FiniteOr(camera.posX, 0.0f);
    constants.cameraPosition[1] = FiniteOr(camera.posY, 0.0f);
    constants.cameraPosition[2] = FiniteOr(camera.posZ, 0.0f);
    constants.cameraPosition[3] = ClampFinite(camera.fov, 1.0f, 175.0f, 75.0f);
    constants.cameraForward[0] = FiniteOr(camera.forwardX, 0.0f);
    constants.cameraForward[1] = FiniteOr(camera.forwardY, 0.0f);
    constants.cameraForward[2] = FiniteOr(camera.forwardZ, 1.0f);
    constants.cameraForward[3] = std::max(0.001f, FiniteOr(camera.aspectRatio, 1.0f));
    constants.cameraRight[0] = FiniteOr(camera.rightX, 1.0f);
    constants.cameraRight[1] = FiniteOr(camera.rightY, 0.0f);
    constants.cameraRight[2] = FiniteOr(camera.rightZ, 0.0f);
    constants.cameraUp[0] = FiniteOr(camera.upX, 0.0f);
    constants.cameraUp[1] = FiniteOr(camera.upY, 1.0f);
    constants.cameraUp[2] = FiniteOr(camera.upZ, 0.0f);
    constants.sunDirection[0] = 0.5f;
    constants.sunDirection[1] = 1.0f;
    constants.sunDirection[2] = 0.3f;
    constants.sunDirection[3] = 1.0f;
    constants.viewportWidth = static_cast<float>(m_width);
    constants.viewportHeight = static_cast<float>(m_height);
    constants.frameIndex = camera.frameIndex;
    constants.debugMode = camera.debugMode;
    constants.farFieldParams[0] = 1.0f;
    constants.farFieldParams[1] = static_cast<float>(dagPageCount);
    constants.farFieldParams[2] = static_cast<float>(dagNodeCount);
    constants.farFieldParams[3] = pageSize;
    constants.farFieldGridParams[0] = static_cast<float>(pageRadius);
    constants.farFieldGridParams[1] = static_cast<float>(pageRadius * 2 + 1);
    constants.farFieldGridParams[2] = rootMinY;
    constants.farFieldGridParams[3] = 0.0f;

    UploadBuffer& frameConstantsUpload = m_dagConstantUploads[m_currentFrameIndex];
    if (void* mapped = frameConstantsUpload.GetMappedData()) {
        std::memcpy(mapped, &constants, sizeof(constants));
    }
    cmdList->SetGraphicsRootConstantBufferView(0, frameConstantsUpload.GetGPUVirtualAddress());
    cmdList->SetGraphicsRootDescriptorTable(1, dagNodeSRV.gpu);
    cmdList->SetGraphicsRootDescriptorTable(2, dagChildPtrSRV.gpu);
    cmdList->SetGraphicsRootDescriptorTable(3, dagPageSRV.gpu);
    cmdList->SetGraphicsRootDescriptorTable(4, dagPageIndexSRV.gpu);
    cmdList->DrawInstanced(3, 1, 0, 0);
}

Result<void> Renderer::CreateSparseSurfacePipeline(ID3D12Device* device) {
    std::filesystem::path vsPath = m_config.shaderPath / "Graphics" / "VS_SparseSurface.hlsl";
    std::filesystem::path psPath = m_config.shaderPath / "Graphics" / "PS_SparseSurface.hlsl";
    std::filesystem::path earlyDepthPsPath =
        m_config.shaderPath / "Graphics" / "PS_SparseSurfaceEarlyDepth.hlsl";
    std::filesystem::path depthPrepassPsPath =
        m_config.shaderPath / "Graphics" / "PS_SparseSurfaceDepthPrepass.hlsl";

    auto vsResult = m_shaderCompiler.CompileVertexShader(vsPath, L"main", m_config.debugShaders);
    if (!vsResult) {
        return Error("Failed to compile sparse surface vertex shader: {}", vsResult.error());
    }
    m_sparseSurfaceVS = vsResult.value();
    if (!m_sparseSurfaceVS.IsValid()) {
        return Error("Sparse surface vertex shader compilation failed: {}", m_sparseSurfaceVS.errors);
    }

    const wchar_t* sparseSurfaceEntry = L"main";
    auto psResult = m_shaderCompiler.CompilePixelShader(
        psPath,
        sparseSurfaceEntry,
        m_config.debugShaders);
    if (!psResult) {
        return Error("Failed to compile sparse surface pixel shader: {}", psResult.error());
    }
    m_sparseSurfacePS = psResult.value();
    if (!m_sparseSurfacePS.IsValid()) {
        return Error("Sparse surface pixel shader compilation failed: {}", m_sparseSurfacePS.errors);
    }
    if (m_config.debugMidMeshNearestOracle) {
        const wchar_t* mrtEntry =
            m_config.debugMidMeshNearestOracleFaultDepthOffset
                ? L"mainMrtFaultDepthOffset"
                : L"mainMrt";
        auto mrtPsResult =
            m_shaderCompiler.CompilePixelShader(
                psPath,
                mrtEntry,
                m_config.debugShaders);
        if (!mrtPsResult) {
            return Error(
                "Failed to compile sparse surface MRT pixel shader: {}",
                mrtPsResult.error());
        }
        m_sparseSurfaceMrtPS = mrtPsResult.value();
        if (!m_sparseSurfaceMrtPS.IsValid()) {
            return Error(
                "Sparse surface MRT pixel shader compilation failed: {}",
                m_sparseSurfaceMrtPS.errors);
        }
        auto oraclePsResult =
            m_shaderCompiler.CompilePixelShader(
                psPath,
                L"mainNearestOracle",
                m_config.debugShaders);
        if (!oraclePsResult) {
            return Error(
                "Failed to compile nearest-oracle pixel shader: {}",
                oraclePsResult.error());
        }
        m_sparseSurfaceNearestOraclePS = oraclePsResult.value();
        if (!m_sparseSurfaceNearestOraclePS.IsValid()) {
            return Error(
                "Nearest-oracle pixel shader compilation failed: {}",
                m_sparseSurfaceNearestOraclePS.errors);
        }
    }
    if (m_config.debugTerrainEvidence) {
        const wchar_t* winnerEntry =
            m_config.debugTerrainEvidenceFaultOwnerZero
                ? L"mainTerrainWinnerFaultOwnerZero"
                : L"mainTerrainWinner";
        auto winnerPsResult =
            m_shaderCompiler.CompilePixelShader(
                psPath,
                winnerEntry,
                m_config.debugShaders);
        if (!winnerPsResult) {
            return Error(
                "Failed to compile terrain winner observer shader: {}",
                winnerPsResult.error());
        }
        m_sparseSurfaceTerrainWinnerPS = winnerPsResult.value();
        if (!m_sparseSurfaceTerrainWinnerPS.IsValid()) {
            return Error(
                "Terrain winner observer shader compilation failed: {}",
                m_sparseSurfaceTerrainWinnerPS.errors);
        }
        const wchar_t* attemptEntry =
            m_config.debugTerrainEvidenceFaultOverlapDepth
                ? L"mainTerrainAttemptFaultOverlapDepth"
                : L"mainTerrainAttempt";
        auto attemptPsResult =
            m_shaderCompiler.CompilePixelShader(
                psPath,
                attemptEntry,
                m_config.debugShaders);
        if (!attemptPsResult) {
            return Error(
                "Failed to compile terrain attempt observer shader: {}",
                attemptPsResult.error());
        }
        m_sparseSurfaceTerrainAttemptPS = attemptPsResult.value();
        if (!m_sparseSurfaceTerrainAttemptPS.IsValid()) {
            return Error(
                "Terrain attempt observer shader compilation failed: {}",
                m_sparseSurfaceTerrainAttemptPS.errors);
        }
    }

    if (m_config.sparseSurfaceDepthPrepass) {
        auto earlyDepthPsResult =
            m_shaderCompiler.CompilePixelShader(
                earlyDepthPsPath,
                sparseSurfaceEntry,
                m_config.debugShaders);
        if (!earlyDepthPsResult) {
            return Error("Failed to compile sparse surface early-depth pixel shader: {}", earlyDepthPsResult.error());
        }
        m_sparseSurfaceEarlyDepthPS = earlyDepthPsResult.value();
        if (!m_sparseSurfaceEarlyDepthPS.IsValid()) {
            return Error(
                "Sparse surface early-depth pixel shader compilation failed: {}",
                m_sparseSurfaceEarlyDepthPS.errors);
        }

        auto depthPrepassPsResult =
            m_shaderCompiler.CompilePixelShader(depthPrepassPsPath, L"main", m_config.debugShaders);
        if (!depthPrepassPsResult) {
            return Error("Failed to compile sparse surface depth-prepass pixel shader: {}", depthPrepassPsResult.error());
        }
        m_sparseSurfaceDepthPrepassPS = depthPrepassPsResult.value();
        if (!m_sparseSurfaceDepthPrepassPS.IsValid()) {
            return Error(
                "Sparse surface depth-prepass pixel shader compilation failed: {}",
                m_sparseSurfaceDepthPrepassPS.errors);
        }
    }

    GraphicsPipelineDesc pipelineDesc;
    pipelineDesc.vertexShader = m_sparseSurfaceVS;
    pipelineDesc.pixelShader = m_sparseSurfacePS;
    pipelineDesc.debugName = "SparseSurfacePipeline";

    pipelineDesc.rootParams.push_back({
        RootParamType::ConstantBuffer,
        0,
        0,
        D3D12_SHADER_VISIBILITY_ALL
    });
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        0,
        0,
        D3D12_SHADER_VISIBILITY_VERTEX,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        1,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        0,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_UAV
    });
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        2,
        0,
        D3D12_SHADER_VISIBILITY_VERTEX,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        3,
        0,
        D3D12_SHADER_VISIBILITY_VERTEX,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        6,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        7,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        8,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        9,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });
    pipelineDesc.staticSamplers.push_back({
        0,
        0,
        D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_SHADER_VISIBILITY_PIXEL
    });
    pipelineDesc.rtvFormats.push_back(DXGI_FORMAT_R8G8B8A8_UNORM);
    D3D12_INPUT_ELEMENT_DESC faceVertexElement = {};
    faceVertexElement.SemanticName = "FACEVERTEX";
    faceVertexElement.SemanticIndex = 0;
    faceVertexElement.Format = DXGI_FORMAT_R32_UINT;
    faceVertexElement.InputSlot = 0;
    faceVertexElement.AlignedByteOffset = 0;
    faceVertexElement.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
    faceVertexElement.InstanceDataStepRate = 0;
    pipelineDesc.inputLayout.push_back(faceVertexElement);
    pipelineDesc.depthEnable = true;
    pipelineDesc.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pipelineDesc.depthFunc = D3D12_COMPARISON_FUNC_LESS;
    pipelineDesc.stencilEnable = true;
    pipelineDesc.stencilReadMask = 0xFFu;
    pipelineDesc.stencilWriteMask = 0xFFu;
    pipelineDesc.frontStencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pipelineDesc.frontStencilPassOp = D3D12_STENCIL_OP_REPLACE;
    pipelineDesc.frontStencilFailOp = D3D12_STENCIL_OP_KEEP;
    pipelineDesc.frontStencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    pipelineDesc.dsvFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    pipelineDesc.frontCounterClockwise = true;
    pipelineDesc.cullMode = D3D12_CULL_MODE_BACK;
    pipelineDesc.conservativeRaster = true;

    if (m_config.sparseSurfaceDepthPrepass) {
        GraphicsPipelineDesc depthPrepassDesc = pipelineDesc;
        depthPrepassDesc.pixelShader = m_sparseSurfaceDepthPrepassPS;
        depthPrepassDesc.debugName = "SparseSurfaceDepthPrepassPipeline";
        depthPrepassDesc.rtvFormats.clear();
        auto depthPrepassResult =
            m_sparseSurfaceDepthPrepassPipeline.Initialize(device, depthPrepassDesc);
        if (!depthPrepassResult) {
            return Error("Failed to create sparse surface depth-prepass pipeline: {}", depthPrepassResult.error());
        }
        spdlog::info("Sparse surface depth pre-pass pipeline created successfully");

        GraphicsPipelineDesc underlayDepthPrepassDesc = depthPrepassDesc;
        underlayDepthPrepassDesc.debugName = "SparseSurfaceUnderlayDepthPrepassPipeline";
        underlayDepthPrepassDesc.stencilWriteMask = 0x00u;
        underlayDepthPrepassDesc.frontStencilFunc =
            m_config.debugMidUnderlayDepthContract
                ? D3D12_COMPARISON_FUNC_NOT_EQUAL
                : D3D12_COMPARISON_FUNC_EQUAL;
        underlayDepthPrepassDesc.frontStencilPassOp = D3D12_STENCIL_OP_KEEP;
        underlayDepthPrepassDesc.frontStencilFailOp = D3D12_STENCIL_OP_KEEP;
        underlayDepthPrepassDesc.frontStencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        auto underlayDepthPrepassResult =
            m_sparseSurfaceUnderlayDepthPrepassPipeline.Initialize(device, underlayDepthPrepassDesc);
        if (!underlayDepthPrepassResult) {
            return Error(
                "Failed to create sparse surface underlay depth-prepass pipeline: {}",
                underlayDepthPrepassResult.error());
        }
        spdlog::info("Sparse surface underlay depth pre-pass pipeline created successfully");

        pipelineDesc.pixelShader = m_sparseSurfaceEarlyDepthPS;
        pipelineDesc.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        pipelineDesc.depthFunc = D3D12_COMPARISON_FUNC_EQUAL;
    }

    GraphicsPipelineDesc underlayDesc = pipelineDesc;
    underlayDesc.debugName = "SparseSurfaceUnderlayPipeline";
    // The mid pass is a fallback owner. Exact sparse surfaces draw first and
    // write stencil=1; mid may claim only pixels still unowned. It then writes
    // stencil=1 for the pixels it owns so fullscreen background cannot overpaint
    // valid mid geometry.
    underlayDesc.pixelShader =
        m_config.debugMidUnderlayDepthContract && m_sparseSurfaceEarlyDepthPS.IsValid()
            ? m_sparseSurfaceEarlyDepthPS
            : m_sparseSurfacePS;
    underlayDesc.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    underlayDesc.depthFunc =
        m_config.debugMidUnderlayDepthContract
            ? D3D12_COMPARISON_FUNC_EQUAL
            : D3D12_COMPARISON_FUNC_LESS;
    underlayDesc.frontStencilFunc = D3D12_COMPARISON_FUNC_NOT_EQUAL;
    underlayDesc.frontStencilPassOp = D3D12_STENCIL_OP_REPLACE;
    underlayDesc.frontStencilFailOp = D3D12_STENCIL_OP_KEEP;
    underlayDesc.frontStencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    auto underlayResult = m_sparseSurfaceUnderlayPipeline.Initialize(device, underlayDesc);
    if (!underlayResult) {
        return Error("Failed to create sparse surface underlay pipeline: {}", underlayResult.error());
    }
    spdlog::info("Sparse surface underlay pipeline created successfully");
    if (m_config.debugTerrainEvidence) {
        GraphicsPipelineDesc winnerDesc = pipelineDesc;
        winnerDesc.pixelShader = m_sparseSurfaceTerrainWinnerPS;
        winnerDesc.debugName = "SparseSurfaceTerrainWinnerPipeline";
        winnerDesc.rtvFormats = {
            DXGI_FORMAT_R32_UINT,
            DXGI_FORMAT_R32_FLOAT
        };
        winnerDesc.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        winnerDesc.depthFunc = D3D12_COMPARISON_FUNC_LESS;
        winnerDesc.stencilWriteMask = 0xFFu;
        winnerDesc.frontStencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        winnerDesc.frontStencilPassOp = D3D12_STENCIL_OP_REPLACE;
        auto winnerResult =
            m_sparseSurfaceTerrainWinnerPipeline.Initialize(
                device,
                winnerDesc);
        if (!winnerResult) {
            return Error(
                "Failed to create sparse terrain winner observer pipeline: {}",
                winnerResult.error());
        }

        GraphicsPipelineDesc underlayWinnerDesc = winnerDesc;
        underlayWinnerDesc.debugName =
            "SparseSurfaceTerrainUnderlayWinnerPipeline";
        underlayWinnerDesc.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        underlayWinnerDesc.frontStencilFunc =
            D3D12_COMPARISON_FUNC_NOT_EQUAL;
        auto underlayWinnerResult =
            m_sparseSurfaceTerrainUnderlayWinnerPipeline.Initialize(
                device,
                underlayWinnerDesc);
        if (!underlayWinnerResult) {
            return Error(
                "Failed to create sparse terrain underlay observer pipeline: {}",
                underlayWinnerResult.error());
        }

        GraphicsPipelineDesc attemptDesc = pipelineDesc;
        attemptDesc.pixelShader = m_sparseSurfaceTerrainAttemptPS;
        attemptDesc.debugName = "SparseSurfaceTerrainAttemptPipeline";
        attemptDesc.rtvFormats.clear();
        attemptDesc.depthEnable = false;
        attemptDesc.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        attemptDesc.stencilEnable = false;
        attemptDesc.dsvFormat = DXGI_FORMAT_UNKNOWN;
        for (uint32_t reg = 1u; reg <= 7u; ++reg) {
            attemptDesc.rootParams.push_back({
                RootParamType::DescriptorTable,
                reg,
                0,
                D3D12_SHADER_VISIBILITY_PIXEL,
                1,
                D3D12_DESCRIPTOR_RANGE_TYPE_UAV
            });
        }
        auto attemptResult =
            m_sparseSurfaceTerrainAttemptPipeline.Initialize(
                device,
                attemptDesc);
        if (!attemptResult) {
            return Error(
                "Failed to create sparse terrain attempt observer pipeline: {}",
                attemptResult.error());
        }
        spdlog::info(
            "Sparse terrain observer pipelines created "
            "(ownerZeroFault={} overlapDepthFault={})",
            m_config.debugTerrainEvidenceFaultOwnerZero ? 1u : 0u,
            m_config.debugTerrainEvidenceFaultOverlapDepth ? 1u : 0u);
    }
    if (m_config.debugMidMeshNearestOracle) {
        GraphicsPipelineDesc mrtDesc = underlayDesc;
        mrtDesc.pixelShader = m_sparseSurfaceMrtPS;
        mrtDesc.debugName = "SparseSurfaceUnderlayMrtPipeline";
        mrtDesc.rtvFormats.clear();
        mrtDesc.rtvFormats.push_back(DXGI_FORMAT_R8G8B8A8_UNORM);
        mrtDesc.rtvFormats.push_back(DXGI_FORMAT_R32_FLOAT);
        auto mrtResult =
            m_sparseSurfaceUnderlayMrtPipeline.Initialize(device, mrtDesc);
        if (!mrtResult) {
            return Error(
                "Failed to create sparse surface underlay MRT pipeline: {}",
                mrtResult.error());
        }

        GraphicsPipelineDesc oracleDesc = underlayDesc;
        oracleDesc.pixelShader = m_sparseSurfaceNearestOraclePS;
        oracleDesc.debugName = "SparseSurfaceMidNearestOraclePipeline";
        oracleDesc.rtvFormats.clear();
        oracleDesc.rtvFormats.push_back(DXGI_FORMAT_R32_FLOAT);
        oracleDesc.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        oracleDesc.depthFunc = D3D12_COMPARISON_FUNC_LESS;
        oracleDesc.stencilWriteMask = 0x00u;
        oracleDesc.frontStencilFunc = D3D12_COMPARISON_FUNC_NOT_EQUAL;
        oracleDesc.frontStencilPassOp = D3D12_STENCIL_OP_KEEP;
        oracleDesc.frontStencilFailOp = D3D12_STENCIL_OP_KEEP;
        oracleDesc.frontStencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
        auto oracleResult =
            m_sparseSurfaceMidNearestOraclePipeline.Initialize(
                device,
                oracleDesc);
        if (!oracleResult) {
            return Error(
                "Failed to create sparse surface nearest-oracle pipeline: {}",
                oracleResult.error());
        }
        spdlog::info(
            "Sparse surface mid nearest-oracle pipelines created successfully "
            "(faultDepthOffset={})",
            m_config.debugMidMeshNearestOracleFaultDepthOffset ? 1u : 0u);
    }

    auto result = m_sparseSurfacePipeline.Initialize(device, pipelineDesc);
    if (!result) {
        return Error("Failed to create sparse surface pipeline: {}", result.error());
    }
    spdlog::info("Sparse surface pipeline created successfully");
    return {};
}

Result<void> Renderer::CreateOverlayPipeline(ID3D12Device* device) {
    std::filesystem::path vsPath = m_config.shaderPath / "Graphics" / "VS_Fullscreen.hlsl";
    std::filesystem::path psPath = m_config.shaderPath / "Graphics" / "PS_Overlay.hlsl";

    CompiledShader overlayVS = m_fullscreenVS;
    if (!overlayVS.IsValid()) {
        auto vsResult = m_shaderCompiler.CompileVertexShader(vsPath, L"main", m_config.debugShaders);
        if (!vsResult) {
            return Error("Failed to compile overlay vertex shader: {}", vsResult.error());
        }
        overlayVS = vsResult.value();
    }

    auto psResult = m_shaderCompiler.CompilePixelShader(psPath, L"main", m_config.debugShaders);
    if (!psResult) {
        return Error("Failed to compile overlay pixel shader: {}", psResult.error());
    }
    m_overlayPS = psResult.value();
    if (!m_overlayPS.IsValid()) {
        return Error("Overlay pixel shader compilation failed: {}", m_overlayPS.errors);
    }

    GraphicsPipelineDesc pipelineDesc;
    pipelineDesc.vertexShader = overlayVS;
    pipelineDesc.pixelShader = m_overlayPS;
    pipelineDesc.debugName = "OverlayPipeline";
    pipelineDesc.rootParams.push_back({
        RootParamType::ConstantBuffer,
        0,
        0,
        D3D12_SHADER_VISIBILITY_ALL
    });
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        1,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });
    pipelineDesc.staticSamplers.push_back({
        0,
        0,
        D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_SHADER_VISIBILITY_PIXEL
    });
    pipelineDesc.rtvFormats.push_back(DXGI_FORMAT_R8G8B8A8_UNORM);
    pipelineDesc.inputLayout.clear();
    pipelineDesc.depthEnable = false;
    pipelineDesc.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pipelineDesc.stencilEnable = false;
    pipelineDesc.dsvFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    pipelineDesc.cullMode = D3D12_CULL_MODE_NONE;
    pipelineDesc.blendEnable = true;

    auto result = m_overlayPipeline.Initialize(device, pipelineDesc);
    if (!result) {
        return Error("Failed to create overlay pipeline: {}", result.error());
    }

    spdlog::info("Overlay pipeline created successfully");
    return {};
}

Result<void> Renderer::CreateBackgroundCompositePipeline(ID3D12Device* device) {
    if (!UseBackgroundPassSplit()) {
        return {};
    }
    std::filesystem::path psPath = m_config.shaderPath / "Graphics" / "PS_BackgroundComposite.hlsl";

    CompiledShader compositeVS = m_fullscreenVS;
    if (!compositeVS.IsValid()) {
        std::filesystem::path vsPath = m_config.shaderPath / "Graphics" / "VS_Fullscreen.hlsl";
        auto vsResult = m_shaderCompiler.CompileVertexShader(vsPath, L"main", m_config.debugShaders);
        if (!vsResult) {
            return Error("Failed to compile background composite vertex shader: {}", vsResult.error());
        }
        compositeVS = vsResult.value();
    }

    ShaderCompileOptions psOptions;
    psOptions.entryPoint = L"main";
    psOptions.target = L"ps_6_0";
    psOptions.debugInfo = m_config.debugShaders;
    psOptions.optimizationLevel3 = true;
    if (m_config.backgroundPassCompositeForceColor) {
        psOptions.defines.push_back(L"VENPOD_BACKGROUND_COMPOSITE_FORCE_COLOR=1");
    }
    if (m_config.debugTerrainEvidence) {
        psOptions.defines.push_back(L"VENPOD_TERRAIN_EVIDENCE=1");
        if (m_config.debugTerrainEvidenceFaultOwnerZero) {
            psOptions.defines.push_back(
                L"VENPOD_TERRAIN_EVIDENCE_FAULT_OWNER_ZERO=1");
        }
        if (m_config.debugTerrainEvidenceFaultBackgroundDepth) {
            psOptions.defines.push_back(
                L"VENPOD_TERRAIN_EVIDENCE_FAULT_BACKGROUND_DEPTH=1");
        }
    }
    auto psResult = m_shaderCompiler.CompileFromFile(psPath, psOptions);
    if (!psResult) {
        return Error("Failed to compile background composite pixel shader: {}", psResult.error());
    }
    m_backgroundCompositePS = psResult.value();
    if (!m_backgroundCompositePS.IsValid()) {
        return Error("Background composite pixel shader compilation failed: {}", m_backgroundCompositePS.errors);
    }

    GraphicsPipelineDesc pipelineDesc;
    pipelineDesc.vertexShader = compositeVS;
    pipelineDesc.pixelShader = m_backgroundCompositePS;
    pipelineDesc.debugName = "BackgroundCompositePipeline";
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        0,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });
    if (m_config.debugTerrainEvidence) {
        pipelineDesc.rootParams.push_back({
            RootParamType::DescriptorTable,
            1,
            0,
            D3D12_SHADER_VISIBILITY_PIXEL,
            1,
            D3D12_DESCRIPTOR_RANGE_TYPE_SRV
        });
        pipelineDesc.rootParams.push_back({
            RootParamType::DescriptorTable,
            2,
            0,
            D3D12_SHADER_VISIBILITY_PIXEL,
            1,
            D3D12_DESCRIPTOR_RANGE_TYPE_SRV
        });
    }
    pipelineDesc.staticSamplers.push_back({
        0,
        0,
        D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_SHADER_VISIBILITY_PIXEL
    });
    pipelineDesc.rtvFormats.push_back(DXGI_FORMAT_R8G8B8A8_UNORM);
    if (m_config.debugTerrainEvidence) {
        pipelineDesc.rtvFormats.push_back(DXGI_FORMAT_R32_UINT);
        pipelineDesc.rtvFormats.push_back(DXGI_FORMAT_R32_FLOAT);
    }
    pipelineDesc.inputLayout.clear();
    pipelineDesc.depthEnable = false;
    pipelineDesc.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pipelineDesc.depthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pipelineDesc.stencilEnable = !m_config.backgroundPassCompositeDebug;
    pipelineDesc.stencilReadMask = 0xFFu;
    pipelineDesc.stencilWriteMask = 0x00u;
    pipelineDesc.frontStencilFunc = D3D12_COMPARISON_FUNC_EQUAL;
    pipelineDesc.frontStencilPassOp = D3D12_STENCIL_OP_KEEP;
    pipelineDesc.frontStencilFailOp = D3D12_STENCIL_OP_KEEP;
    pipelineDesc.frontStencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    pipelineDesc.dsvFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    pipelineDesc.cullMode = D3D12_CULL_MODE_NONE;

    auto result = m_backgroundCompositePipeline.Initialize(device, pipelineDesc);
    if (!result) {
        return Error("Failed to create background composite pipeline: {}", result.error());
    }

    if (m_config.debugTerrainEvidence) {
        ShaderCompileOptions attemptOptions;
        attemptOptions.entryPoint = L"main";
        attemptOptions.target = L"ps_6_0";
        attemptOptions.debugInfo = m_config.debugShaders;
        attemptOptions.optimizationLevel3 = true;
        attemptOptions.defines.push_back(
            L"VENPOD_TERRAIN_EVIDENCE=1");
        attemptOptions.defines.push_back(
            L"VENPOD_TERRAIN_EVIDENCE_ATTEMPT=1");
        auto attemptPsResult =
            m_shaderCompiler.CompileFromFile(psPath, attemptOptions);
        if (!attemptPsResult) {
            return Error(
                "Failed to compile background evidence attempt shader: {}",
                attemptPsResult.error());
        }
        m_backgroundEvidenceAttemptPS = attemptPsResult.value();
        if (!m_backgroundEvidenceAttemptPS.IsValid()) {
            return Error(
                "Background evidence attempt shader compilation failed: {}",
                m_backgroundEvidenceAttemptPS.errors);
        }

        GraphicsPipelineDesc attemptDesc;
        attemptDesc.vertexShader = compositeVS;
        attemptDesc.pixelShader = m_backgroundEvidenceAttemptPS;
        attemptDesc.debugName = "BackgroundEvidenceAttemptPipeline";
        RootParameter attemptWidth;
        attemptWidth.type = RootParamType::Constants32Bit;
        attemptWidth.shaderRegister = 0u;
        attemptWidth.visibility = D3D12_SHADER_VISIBILITY_PIXEL;
        attemptWidth.num32BitValues = 1u;
        attemptDesc.rootParams.push_back(attemptWidth);
        for (uint32_t reg = 1u; reg <= 2u; ++reg) {
            attemptDesc.rootParams.push_back({
                RootParamType::DescriptorTable,
                reg,
                0,
                D3D12_SHADER_VISIBILITY_PIXEL,
                1,
                D3D12_DESCRIPTOR_RANGE_TYPE_SRV
            });
        }
        for (uint32_t reg = 1u; reg <= 3u; ++reg) {
            attemptDesc.rootParams.push_back({
                RootParamType::DescriptorTable,
                reg,
                0,
                D3D12_SHADER_VISIBILITY_PIXEL,
                1,
                D3D12_DESCRIPTOR_RANGE_TYPE_UAV
            });
        }
        attemptDesc.staticSamplers.push_back({
            0,
            0,
            D3D12_FILTER_MIN_MAG_MIP_LINEAR,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            D3D12_SHADER_VISIBILITY_PIXEL
        });
        attemptDesc.inputLayout.clear();
        attemptDesc.rtvFormats.clear();
        attemptDesc.depthEnable = false;
        attemptDesc.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        attemptDesc.stencilEnable = false;
        attemptDesc.dsvFormat = DXGI_FORMAT_UNKNOWN;
        attemptDesc.cullMode = D3D12_CULL_MODE_NONE;
        auto attemptResult =
            m_backgroundEvidenceAttemptPipeline.Initialize(
                device,
                attemptDesc);
        if (!attemptResult) {
            return Error(
                "Failed to create background evidence attempt pipeline: {}",
                attemptResult.error());
        }
    }

    spdlog::info(
        "Background composite pipeline created successfully forceColor={}",
        m_config.backgroundPassCompositeForceColor ? 1 : 0);
    return {};
}

Result<void> Renderer::CreateBackgroundTemporalPipeline(ID3D12Device* device) {
    // TAA lane increment 2 (env VENPOD_BG_TEMPORAL, default off): reprojected
    // history blend over the fresh background. Env is read here directly so the
    // pipeline exists regardless of Create*Resources ordering.
    const char* bgTemporalEnv = std::getenv("VENPOD_BG_TEMPORAL");
    const bool temporalEnabled =
        bgTemporalEnv != nullptr && bgTemporalEnv[0] != '0' && bgTemporalEnv[0] != '\0';
    if (!UseBackgroundPassSplit() || !temporalEnabled) {
        return {};
    }

    if (const char* blendEnv = std::getenv("VENPOD_BG_TEMPORAL_BLEND")) {
        const float parsed = static_cast<float>(std::atof(blendEnv));
        if (parsed > 0.0f && parsed <= 0.95f) {
            m_backgroundTemporalBlend = parsed;
        }
    }

    std::filesystem::path psPath = m_config.shaderPath / "Graphics" / "PS_BackgroundTemporal.hlsl";

    CompiledShader temporalVS = m_fullscreenVS;
    if (!temporalVS.IsValid()) {
        std::filesystem::path vsPath = m_config.shaderPath / "Graphics" / "VS_Fullscreen.hlsl";
        auto vsResult = m_shaderCompiler.CompileVertexShader(vsPath, L"main", m_config.debugShaders);
        if (!vsResult) {
            return Error("Failed to compile background temporal vertex shader: {}", vsResult.error());
        }
        temporalVS = vsResult.value();
    }

    ShaderCompileOptions psOptions;
    psOptions.entryPoint = L"main";
    psOptions.target = L"ps_6_0";
    psOptions.debugInfo = m_config.debugShaders;
    psOptions.optimizationLevel3 = true;
    auto psResult = m_shaderCompiler.CompileFromFile(psPath, psOptions);
    if (!psResult) {
        return Error("Failed to compile background temporal pixel shader: {}", psResult.error());
    }
    m_backgroundTemporalPS = psResult.value();
    if (!m_backgroundTemporalPS.IsValid()) {
        return Error("Background temporal pixel shader compilation failed: {}", m_backgroundTemporalPS.errors);
    }

    GraphicsPipelineDesc pipelineDesc;
    pipelineDesc.vertexShader = temporalVS;
    pipelineDesc.pixelShader = m_backgroundTemporalPS;
    pipelineDesc.debugName = "BackgroundTemporalPipeline";
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        0,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });
    RootParameter temporalConstants{};
    temporalConstants.type = RootParamType::Constants32Bit;
    temporalConstants.shaderRegister = 0;
    temporalConstants.visibility = D3D12_SHADER_VISIBILITY_PIXEL;
    temporalConstants.num32BitValues = 36;
    pipelineDesc.rootParams.push_back(temporalConstants);
    pipelineDesc.staticSamplers.push_back({
        0,
        0,
        D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_SHADER_VISIBILITY_PIXEL
    });
    pipelineDesc.rtvFormats.push_back(DXGI_FORMAT_R8G8B8A8_UNORM);
    pipelineDesc.inputLayout.clear();
    // Blends into the background color target while its DSV is still bound:
    // depth/stencil fully disabled, but the DSV format must match.
    pipelineDesc.blendEnable = true;
    pipelineDesc.depthEnable = false;
    pipelineDesc.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pipelineDesc.depthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pipelineDesc.stencilEnable = false;
    pipelineDesc.dsvFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    pipelineDesc.cullMode = D3D12_CULL_MODE_NONE;

    auto result = m_backgroundTemporalPipeline.Initialize(device, pipelineDesc);
    if (!result) {
        return Error("Failed to create background temporal pipeline: {}", result.error());
    }

    spdlog::info(
        "Background temporal pipeline created successfully blend={:.2f}",
        m_backgroundTemporalBlend);
    return {};
}

Result<void> Renderer::CreateMidCompositePipeline(ID3D12Device* device) {
    if (!m_config.midPassEnabled) {
        return {};
    }
    std::filesystem::path psPath = m_config.shaderPath / "Graphics" / "PS_MidComposite.hlsl";

    CompiledShader compositeVS = m_fullscreenVS;
    if (!compositeVS.IsValid()) {
        std::filesystem::path vsPath = m_config.shaderPath / "Graphics" / "VS_Fullscreen.hlsl";
        auto vsResult = m_shaderCompiler.CompileVertexShader(vsPath, L"main", m_config.debugShaders);
        if (!vsResult) {
            return Error("Failed to compile mid composite vertex shader: {}", vsResult.error());
        }
        compositeVS = vsResult.value();
    }

    ShaderCompileOptions psOptions;
    psOptions.entryPoint = L"main";
    psOptions.target = L"ps_6_0";
    psOptions.debugInfo = m_config.debugShaders;
    psOptions.optimizationLevel3 = true;
    auto psResult = m_shaderCompiler.CompileFromFile(psPath, psOptions);
    if (!psResult) {
        return Error("Failed to compile mid composite pixel shader: {}", psResult.error());
    }
    m_midCompositePS = psResult.value();
    if (!m_midCompositePS.IsValid()) {
        return Error("Mid composite pixel shader compilation failed: {}", m_midCompositePS.errors);
    }

    GraphicsPipelineDesc pipelineDesc;
    pipelineDesc.vertexShader = compositeVS;
    pipelineDesc.pixelShader = m_midCompositePS;
    pipelineDesc.debugName = "MidCompositePipeline";
    pipelineDesc.rootParams.push_back({
        RootParamType::DescriptorTable,
        0,
        0,
        D3D12_SHADER_VISIBILITY_PIXEL,
        1,
        D3D12_DESCRIPTOR_RANGE_TYPE_SRV
    });
    pipelineDesc.staticSamplers.push_back({
        0,
        0,
        D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_SHADER_VISIBILITY_PIXEL
    });
    pipelineDesc.rtvFormats.push_back(DXGI_FORMAT_R8G8B8A8_UNORM);
    pipelineDesc.inputLayout.clear();
    // The upscaled mid composite only writes where the surface raster did not
    // own the pixel (stencil == 0), mirroring the fullscreen/background
    // composite, and alpha-over blends so mid coverage composites over the full
    // pass already in the main RT.
    pipelineDesc.depthEnable = true;
    pipelineDesc.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pipelineDesc.depthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pipelineDesc.stencilEnable = true;
    pipelineDesc.stencilReadMask = 0xFFu;
    pipelineDesc.stencilWriteMask = 0x00u;
    pipelineDesc.frontStencilFunc = D3D12_COMPARISON_FUNC_EQUAL;
    pipelineDesc.frontStencilPassOp = D3D12_STENCIL_OP_KEEP;
    pipelineDesc.frontStencilFailOp = D3D12_STENCIL_OP_KEEP;
    pipelineDesc.frontStencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    pipelineDesc.dsvFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    pipelineDesc.cullMode = D3D12_CULL_MODE_NONE;
    pipelineDesc.blendEnable = true;

    auto result = m_midCompositePipeline.Initialize(device, pipelineDesc);
    if (!result) {
        return Error("Failed to create mid composite pipeline: {}", result.error());
    }

    spdlog::info("Mid composite pipeline created successfully");
    return {};
}

Result<void> Renderer::CreateSparseSurfaceDrawCommandSignature(ID3D12Device* device) {
    if (!device) {
        return Error("Renderer::CreateSparseSurfaceDrawCommandSignature - device is null");
    }

    D3D12_INDIRECT_ARGUMENT_DESC argument = {};
    argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;

    D3D12_COMMAND_SIGNATURE_DESC desc = {};
    desc.ByteStride = sizeof(uint32_t) * 5u;
    desc.NumArgumentDescs = 1u;
    desc.pArgumentDescs = &argument;
    desc.NodeMask = 0u;

    HRESULT hr = device->CreateCommandSignature(
        &desc,
        nullptr,
        IID_PPV_ARGS(&m_sparseSurfaceDrawSignature));
    if (FAILED(hr)) {
        return Error("Failed to create sparse surface draw command signature: HRESULT 0x{:08x}",
            static_cast<uint32_t>(hr));
    }

    spdlog::info("Sparse surface indirect draw command signature created");
    return {};
}

Result<void> Renderer::CreateRTVsForSwapchain() {
    if (!m_device || !m_window) {
        return Error("Device or window not initialized");
    }

    ID3D12Device* device = m_device->GetDevice();
    // Free old RTVs
    for (auto& handle : m_rtvHandles) {
        if (handle.IsValid()) {
            m_heapManager.FreeRtv(handle);
        }
    }

    // Create new RTVs for each back buffer
    for (uint32_t i = 0; i < VENPOD::Window::BUFFER_COUNT; i++) {
        ID3D12Resource* backBuffer = m_window->GetBackBuffer(i);
        if (!backBuffer) {
            return Error("Back buffer {} is null", i);
        }

        m_rtvHandles[i] = m_heapManager.AllocateRtv();
        if (!m_rtvHandles[i].IsValid()) {
            return Error("Failed to allocate RTV for back buffer {}", i);
        }

        device->CreateRenderTargetView(backBuffer, nullptr, m_rtvHandles[i].cpu);
    }

    spdlog::debug("Created {} RTVs for swapchain", VENPOD::Window::BUFFER_COUNT);
    return {};
}

Result<void> Renderer::CreateDepthBuffer() {
    if (!m_device || !m_window) {
        return Error("Device or window not initialized");
    }

    ID3D12Device* device = m_device->GetDevice();
    if (!m_dsvHandle.IsValid()) {
        m_dsvHandle = m_heapManager.AllocateDsv();
        if (!m_dsvHandle.IsValid()) {
            return Error("Failed to allocate sparse surface DSV");
        }
    }

    m_depthBuffer.Reset();

    D3D12_CLEAR_VALUE clearValue = {};
    clearValue.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    clearValue.DepthStencil.Depth = 1.0f;
    clearValue.DepthStencil.Stencil = 0;

    auto heapProps = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
    auto depthDesc = CD3DX12_RESOURCE_DESC::Tex2D(
        DXGI_FORMAT_D24_UNORM_S8_UINT,
        static_cast<UINT64>(std::max(1u, m_width)),
        static_cast<UINT>(std::max(1u, m_height)),
        1,
        1,
        1,
        0,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);

    HRESULT hr = device->CreateCommittedResource(
        &heapProps,
        D3D12_HEAP_FLAG_NONE,
        &depthDesc,
        D3D12_RESOURCE_STATE_DEPTH_WRITE,
        &clearValue,
        IID_PPV_ARGS(&m_depthBuffer));
    if (FAILED(hr)) {
        return Error("Failed to create sparse surface depth buffer: 0x{:08X}", hr);
    }

    D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};
    dsvDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
    device->CreateDepthStencilView(m_depthBuffer.Get(), &dsvDesc, m_dsvHandle.cpu);
    spdlog::debug("Created sparse surface depth/stencil buffer {}x{}", m_width, m_height);
    return {};
}

void Renderer::DestroyTerrainEvidenceResources() {
    if (m_terrainEvidenceOwnerRtv.IsValid()) {
        m_heapManager.FreeRtv(m_terrainEvidenceOwnerRtv);
    }
    if (m_terrainEvidenceDepthRtv.IsValid()) {
        m_heapManager.FreeRtv(m_terrainEvidenceDepthRtv);
    }
    if (m_terrainEvidenceDsv.IsValid()) {
        m_heapManager.FreeDsv(m_terrainEvidenceDsv);
    }
    m_terrainAttemptMask.Shutdown();
    m_terrainAttemptMinDepthD24.Shutdown();
    m_terrainAttemptMaxDepthD24.Shutdown();
    for (GPUBuffer& buffer : m_terrainAttemptOwnerMinDepthD24) {
        buffer.Shutdown();
    }
    for (GPUBuffer& buffer : m_terrainAttemptOwnerMaxDepthD24) {
        buffer.Shutdown();
    }
    m_terrainEvidenceOwner.Reset();
    m_terrainEvidenceDepth.Reset();
    m_terrainEvidenceDepthStencil.Reset();
    m_terrainMainColorBefore.Reset();
    m_terrainMainColorAfter.Reset();
    m_terrainMainDepthBefore.Reset();
    m_terrainMainDepthAfter.Reset();
    for (TerrainEvidenceReadbackSlot& slot :
         m_terrainEvidenceReadbacks) {
        slot = {};
    }
    m_terrainEvidenceReadbackFootprint = {};
    m_terrainEvidenceDepthReadbackFootprint = {};
    m_terrainMainColorReadbackFootprint = {};
    m_terrainMainDepthReadbackFootprint = {};
    m_terrainEvidenceReadbackBytes = 0u;
    m_terrainEvidenceDepthReadbackBytes = 0u;
    m_terrainMainColorReadbackBytes = 0u;
    m_terrainMainDepthReadbackBytes = 0u;
    m_terrainAttemptReadbackBytes = 0u;
    m_exactTerrainHeightProbeBytes = 0u;
    m_terrainEvidenceRawQueued = 0u;
    m_terrainSparseObservations.clear();
}

Result<void> Renderer::CreateTerrainEvidenceResources() {
    DestroyTerrainEvidenceResources();
    if (!m_config.debugTerrainEvidence) {
        return {};
    }
    if (!m_device || !m_device->GetDevice()) {
        return Error("D3D12 device is not initialized");
    }

    ID3D12Device* device = m_device->GetDevice();
    const uint32_t width = std::max(1u, m_width);
    const uint32_t height = std::max(1u, m_height);
    auto defaultHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
    D3D12_CLEAR_VALUE ownerClear = {};
    ownerClear.Format = DXGI_FORMAT_R32_UINT;
    auto ownerDesc = CD3DX12_RESOURCE_DESC::Tex2D(
        DXGI_FORMAT_R32_UINT,
        width,
        height,
        1,
        1,
        1,
        0,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    HRESULT hr = device->CreateCommittedResource(
        &defaultHeap,
        D3D12_HEAP_FLAG_NONE,
        &ownerDesc,
        D3D12_RESOURCE_STATE_RENDER_TARGET,
        &ownerClear,
        IID_PPV_ARGS(&m_terrainEvidenceOwner));
    if (FAILED(hr)) {
        DestroyTerrainEvidenceResources();
        return Error(
            "Failed to create terrain owner target: 0x{:08X}",
            static_cast<uint32_t>(hr));
    }
    m_terrainEvidenceOwner->SetName(L"TerrainEvidenceOwner");

    D3D12_CLEAR_VALUE depthClear = {};
    depthClear.Format = DXGI_FORMAT_R32_FLOAT;
    depthClear.Color[0] = 1.0f;
    depthClear.Color[1] = 1.0f;
    depthClear.Color[2] = 1.0f;
    depthClear.Color[3] = 1.0f;
    auto depthDesc = CD3DX12_RESOURCE_DESC::Tex2D(
        DXGI_FORMAT_R32_FLOAT,
        width,
        height,
        1,
        1,
        1,
        0,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    hr = device->CreateCommittedResource(
        &defaultHeap,
        D3D12_HEAP_FLAG_NONE,
        &depthDesc,
        D3D12_RESOURCE_STATE_RENDER_TARGET,
        &depthClear,
        IID_PPV_ARGS(&m_terrainEvidenceDepth));
    if (FAILED(hr)) {
        DestroyTerrainEvidenceResources();
        return Error(
            "Failed to create terrain selected-depth target: 0x{:08X}",
            static_cast<uint32_t>(hr));
    }
    m_terrainEvidenceDepth->SetName(L"TerrainEvidenceDepth");

    m_terrainEvidenceOwnerRtv = m_heapManager.AllocateRtv();
    m_terrainEvidenceDepthRtv = m_heapManager.AllocateRtv();
    if (!m_terrainEvidenceOwnerRtv.IsValid() ||
        !m_terrainEvidenceDepthRtv.IsValid()) {
        DestroyTerrainEvidenceResources();
        return Error("Failed to allocate terrain evidence RTVs");
    }
    D3D12_RENDER_TARGET_VIEW_DESC ownerRtvDesc = {};
    ownerRtvDesc.Format = DXGI_FORMAT_R32_UINT;
    ownerRtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device->CreateRenderTargetView(
        m_terrainEvidenceOwner.Get(),
        &ownerRtvDesc,
        m_terrainEvidenceOwnerRtv.cpu);
    D3D12_RENDER_TARGET_VIEW_DESC depthRtvDesc = {};
    depthRtvDesc.Format = DXGI_FORMAT_R32_FLOAT;
    depthRtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device->CreateRenderTargetView(
        m_terrainEvidenceDepth.Get(),
        &depthRtvDesc,
        m_terrainEvidenceDepthRtv.cpu);

    D3D12_CLEAR_VALUE terrainDsvClear = {};
    terrainDsvClear.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    terrainDsvClear.DepthStencil.Depth = 1.0f;
    terrainDsvClear.DepthStencil.Stencil = 0u;
    auto terrainDsvDesc = CD3DX12_RESOURCE_DESC::Tex2D(
        DXGI_FORMAT_D24_UNORM_S8_UINT,
        width,
        height,
        1,
        1,
        1,
        0,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    hr = device->CreateCommittedResource(
        &defaultHeap,
        D3D12_HEAP_FLAG_NONE,
        &terrainDsvDesc,
        D3D12_RESOURCE_STATE_DEPTH_WRITE,
        &terrainDsvClear,
        IID_PPV_ARGS(&m_terrainEvidenceDepthStencil));
    if (FAILED(hr)) {
        DestroyTerrainEvidenceResources();
        return Error(
            "Failed to create terrain observer depth/stencil: 0x{:08X}",
            static_cast<uint32_t>(hr));
    }
    m_terrainEvidenceDepthStencil->SetName(
        L"TerrainEvidenceDepthStencil");
    m_terrainEvidenceDsv = m_heapManager.AllocateDsv();
    if (!m_terrainEvidenceDsv.IsValid()) {
        DestroyTerrainEvidenceResources();
        return Error("Failed to allocate terrain observer DSV");
    }
    D3D12_DEPTH_STENCIL_VIEW_DESC terrainDsvView = {};
    terrainDsvView.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    terrainDsvView.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device->CreateDepthStencilView(
        m_terrainEvidenceDepthStencil.Get(),
        &terrainDsvView,
        m_terrainEvidenceDsv.cpu);

    ID3D12Resource* backBuffer = m_window
        ? m_window->GetBackBuffer(0u)
        : nullptr;
    if (!backBuffer || !m_depthBuffer) {
        DestroyTerrainEvidenceResources();
        return Error(
            "Main color/depth resources unavailable for terrain observer");
    }
    const D3D12_RESOURCE_DESC mainColorDesc = backBuffer->GetDesc();
    const D3D12_RESOURCE_DESC mainDepthDesc = m_depthBuffer->GetDesc();
    auto createSnapshot = [&](
        const D3D12_RESOURCE_DESC& desc,
        const D3D12_CLEAR_VALUE* clearValue,
        ComPtr<ID3D12Resource>& resource,
        const wchar_t* name) -> Result<void> {
        const HRESULT snapshotHr =
            device->CreateCommittedResource(
                &defaultHeap,
                D3D12_HEAP_FLAG_NONE,
                &desc,
                D3D12_RESOURCE_STATE_COPY_DEST,
                clearValue,
                IID_PPV_ARGS(&resource));
        if (FAILED(snapshotHr)) {
            return Error(
                "Failed to create terrain observer snapshot: 0x{:08X}",
                static_cast<uint32_t>(snapshotHr));
        }
        resource->SetName(name);
        return {};
    };
    auto snapshotResult = createSnapshot(
        mainColorDesc,
        nullptr,
        m_terrainMainColorBefore,
        L"TerrainMainColorBefore");
    if (!snapshotResult) {
        DestroyTerrainEvidenceResources();
        return snapshotResult;
    }
    snapshotResult = createSnapshot(
        mainColorDesc,
        nullptr,
        m_terrainMainColorAfter,
        L"TerrainMainColorAfter");
    if (!snapshotResult) {
        DestroyTerrainEvidenceResources();
        return snapshotResult;
    }
    snapshotResult = createSnapshot(
        mainDepthDesc,
        nullptr,
        m_terrainMainDepthBefore,
        L"TerrainMainDepthBefore");
    if (!snapshotResult) {
        DestroyTerrainEvidenceResources();
        return snapshotResult;
    }
    snapshotResult = createSnapshot(
        mainDepthDesc,
        nullptr,
        m_terrainMainDepthAfter,
        L"TerrainMainDepthAfter");
    if (!snapshotResult) {
        DestroyTerrainEvidenceResources();
        return snapshotResult;
    }

    const uint64_t pixelCount =
        static_cast<uint64_t>(width) *
        static_cast<uint64_t>(height);
    m_terrainAttemptReadbackBytes =
        pixelCount * sizeof(uint32_t);
    auto createAttemptBuffer = [&](
        GPUBuffer& buffer,
        const char* name) -> Result<void> {
        auto bufferResult = buffer.Initialize(
            device,
            m_terrainAttemptReadbackBytes,
            BufferUsage::RawBuffer |
                BufferUsage::UnorderedAccess,
            0u,
            name);
        if (!bufferResult) {
            return bufferResult;
        }
        return buffer.CreateUAV(device, m_heapManager);
    };
    auto attemptResult = createAttemptBuffer(
        m_terrainAttemptMask,
        "TerrainAttemptMask");
    if (!attemptResult) {
        DestroyTerrainEvidenceResources();
        return attemptResult;
    }
    attemptResult = createAttemptBuffer(
        m_terrainAttemptMinDepthD24,
        "TerrainAttemptMinDepthD24");
    if (!attemptResult) {
        DestroyTerrainEvidenceResources();
        return attemptResult;
    }
    attemptResult = createAttemptBuffer(
        m_terrainAttemptMaxDepthD24,
        "TerrainAttemptMaxDepthD24");
    if (!attemptResult) {
        DestroyTerrainEvidenceResources();
        return attemptResult;
    }
    for (uint32_t ownerIndex = 0u;
         ownerIndex < kTerrainSparseOwnerCount;
         ++ownerIndex) {
        const uint32_t ownerId = ownerIndex + 3u;
        const std::string minName =
            "TerrainAttemptOwner" + std::to_string(ownerId) +
            "MinDepthD24";
        attemptResult = createAttemptBuffer(
            m_terrainAttemptOwnerMinDepthD24[ownerIndex],
            minName.c_str());
        if (!attemptResult) {
            DestroyTerrainEvidenceResources();
            return attemptResult;
        }
        const std::string maxName =
            "TerrainAttemptOwner" + std::to_string(ownerId) +
            "MaxDepthD24";
        attemptResult = createAttemptBuffer(
            m_terrainAttemptOwnerMaxDepthD24[ownerIndex],
            maxName.c_str());
        if (!attemptResult) {
            DestroyTerrainEvidenceResources();
            return attemptResult;
        }
    }

    UINT rows = 0u;
    UINT64 rowBytes = 0u;
    device->GetCopyableFootprints(
        &ownerDesc,
        0,
        1,
        0,
        &m_terrainEvidenceReadbackFootprint,
        &rows,
        &rowBytes,
        &m_terrainEvidenceReadbackBytes);
    UINT depthRows = 0u;
    UINT64 depthRowBytes = 0u;
    device->GetCopyableFootprints(
        &depthDesc,
        0,
        1,
        0,
        &m_terrainEvidenceDepthReadbackFootprint,
        &depthRows,
        &depthRowBytes,
        &m_terrainEvidenceDepthReadbackBytes);
    UINT mainColorRows = 0u;
    UINT64 mainColorRowBytes = 0u;
    device->GetCopyableFootprints(
        &mainColorDesc,
        0,
        1,
        0,
        &m_terrainMainColorReadbackFootprint,
        &mainColorRows,
        &mainColorRowBytes,
        &m_terrainMainColorReadbackBytes);
    UINT mainDepthRows = 0u;
    UINT64 mainDepthRowBytes = 0u;
    device->GetCopyableFootprints(
        &mainDepthDesc,
        0,
        1,
        0,
        &m_terrainMainDepthReadbackFootprint,
        &mainDepthRows,
        &mainDepthRowBytes,
        &m_terrainMainDepthReadbackBytes);
    if (rows != height ||
        m_terrainEvidenceReadbackFootprint.Footprint.RowPitch == 0u ||
        m_terrainEvidenceReadbackBytes == 0u ||
        depthRows != height ||
        m_terrainEvidenceDepthReadbackFootprint.Footprint.RowPitch == 0u ||
        m_terrainEvidenceDepthReadbackBytes == 0u ||
        mainColorRows != height ||
        m_terrainMainColorReadbackFootprint.Footprint.RowPitch == 0u ||
        m_terrainMainColorReadbackBytes == 0u ||
        mainDepthRows != height ||
        m_terrainMainDepthReadbackFootprint.Footprint.RowPitch == 0u ||
        m_terrainMainDepthReadbackBytes == 0u) {
        DestroyTerrainEvidenceResources();
        return Error("Invalid terrain evidence readback footprint");
    }
    auto readbackHeap =
        CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
    auto readbackDesc =
        CD3DX12_RESOURCE_DESC::Buffer(m_terrainEvidenceReadbackBytes);
    auto depthReadbackDesc =
        CD3DX12_RESOURCE_DESC::Buffer(
            m_terrainEvidenceDepthReadbackBytes);
    auto mainColorReadbackDesc =
        CD3DX12_RESOURCE_DESC::Buffer(
            m_terrainMainColorReadbackBytes);
    auto mainDepthReadbackDesc =
        CD3DX12_RESOURCE_DESC::Buffer(
            m_terrainMainDepthReadbackBytes);
    auto attemptReadbackDesc =
        CD3DX12_RESOURCE_DESC::Buffer(m_terrainAttemptReadbackBytes);
    m_exactTerrainHeightProbeBytes =
        static_cast<uint64_t>(kTerrainHeightProbeCount) *
        sizeof(TerrainHeightProbeRecord);
    auto heightProbeReadbackDesc =
        CD3DX12_RESOURCE_DESC::Buffer(
            m_exactTerrainHeightProbeBytes);
    for (uint32_t slotIndex = 0u;
         slotIndex < VENPOD::Window::BUFFER_COUNT;
         ++slotIndex) {
        TerrainEvidenceReadbackSlot& slot =
            m_terrainEvidenceReadbacks[slotIndex];
        hr = device->CreateCommittedResource(
            &readbackHeap,
            D3D12_HEAP_FLAG_NONE,
            &readbackDesc,
            D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,
            IID_PPV_ARGS(&slot.owner));
        if (FAILED(hr)) {
            DestroyTerrainEvidenceResources();
            return Error(
                "Failed to create terrain owner readback {}: 0x{:08X}",
                slotIndex,
                static_cast<uint32_t>(hr));
        }
        hr = device->CreateCommittedResource(
            &readbackHeap,
            D3D12_HEAP_FLAG_NONE,
            &depthReadbackDesc,
            D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,
            IID_PPV_ARGS(&slot.depth));
        if (FAILED(hr)) {
            DestroyTerrainEvidenceResources();
            return Error(
                "Failed to create terrain depth readback {}: 0x{:08X}",
                slotIndex,
                static_cast<uint32_t>(hr));
        }
        auto createReadback = [&](
            const D3D12_RESOURCE_DESC& desc,
            ComPtr<ID3D12Resource>& resource,
            const char* label) -> Result<void> {
            const HRESULT readbackHr =
                device->CreateCommittedResource(
                    &readbackHeap,
                    D3D12_HEAP_FLAG_NONE,
                    &desc,
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr,
                    IID_PPV_ARGS(&resource));
            if (FAILED(readbackHr)) {
                return Error(
                    "Failed to create terrain {} readback {}: 0x{:08X}",
                    label,
                    slotIndex,
                    static_cast<uint32_t>(readbackHr));
            }
            return {};
        };
        auto readbackResult = createReadback(
            depthReadbackDesc,
            slot.exactRepairDistance,
            "exact-repair-distance");
        if (!readbackResult) {
            DestroyTerrainEvidenceResources();
            return readbackResult;
        }
        readbackResult = createReadback(
            heightProbeReadbackDesc,
            slot.exactHeightProbes,
            "exact-height-probes");
        if (!readbackResult) {
            DestroyTerrainEvidenceResources();
            return readbackResult;
        }
        readbackResult = createReadback(
            attemptReadbackDesc,
            slot.attempt,
            "attempt");
        if (!readbackResult) {
            DestroyTerrainEvidenceResources();
            return readbackResult;
        }
        readbackResult = createReadback(
            attemptReadbackDesc,
            slot.minDepthD24,
            "min-depth");
        if (!readbackResult) {
            DestroyTerrainEvidenceResources();
            return readbackResult;
        }
        readbackResult = createReadback(
            attemptReadbackDesc,
            slot.maxDepthD24,
            "max-depth");
        if (!readbackResult) {
            DestroyTerrainEvidenceResources();
            return readbackResult;
        }
        for (uint32_t ownerIndex = 0u;
             ownerIndex < kTerrainSparseOwnerCount;
             ++ownerIndex) {
            const uint32_t ownerId = ownerIndex + 3u;
            const std::string minLabel =
                "owner-" + std::to_string(ownerId) + "-min-depth";
            readbackResult = createReadback(
                attemptReadbackDesc,
                slot.ownerMinDepthD24[ownerIndex],
                minLabel.c_str());
            if (!readbackResult) {
                DestroyTerrainEvidenceResources();
                return readbackResult;
            }
            const std::string maxLabel =
                "owner-" + std::to_string(ownerId) + "-max-depth";
            readbackResult = createReadback(
                attemptReadbackDesc,
                slot.ownerMaxDepthD24[ownerIndex],
                maxLabel.c_str());
            if (!readbackResult) {
                DestroyTerrainEvidenceResources();
                return readbackResult;
            }
        }
        readbackResult = createReadback(
            mainColorReadbackDesc,
            slot.mainColorBefore,
            "main-color-before");
        if (!readbackResult) {
            DestroyTerrainEvidenceResources();
            return readbackResult;
        }
        readbackResult = createReadback(
            mainColorReadbackDesc,
            slot.mainColorAfter,
            "main-color-after");
        if (!readbackResult) {
            DestroyTerrainEvidenceResources();
            return readbackResult;
        }
        readbackResult = createReadback(
            mainDepthReadbackDesc,
            slot.mainDepthBefore,
            "main-depth-before");
        if (!readbackResult) {
            DestroyTerrainEvidenceResources();
            return readbackResult;
        }
        readbackResult = createReadback(
            mainDepthReadbackDesc,
            slot.mainDepthAfter,
            "main-depth-after");
        if (!readbackResult) {
            DestroyTerrainEvidenceResources();
            return readbackResult;
        }
    }
    spdlog::info(
        "Terrain evidence resources created: {}x{} rowPitch={} bytes={}",
        width,
        height,
        m_terrainEvidenceReadbackFootprint.Footprint.RowPitch,
        m_terrainEvidenceReadbackBytes);
    return {};
}

void Renderer::RetireTerrainEvidence(uint32_t frameIndex) {
    if (!m_config.debugTerrainEvidence ||
        frameIndex >= VENPOD::Window::BUFFER_COUNT) {
        return;
    }
    TerrainEvidenceReadbackSlot& slot =
        m_terrainEvidenceReadbacks[frameIndex];
    if (!slot.pending || !slot.owner || !slot.depth ||
        !slot.exactRepairDistance || !slot.exactHeightProbes) {
        return;
    }

    void* ownerMapped = nullptr;
    void* depthMapped = nullptr;
    void* exactRepairDistanceMapped = nullptr;
    void* exactHeightProbesMapped = nullptr;
    void* attemptMapped = nullptr;
    void* minDepthMapped = nullptr;
    void* maxDepthMapped = nullptr;
    std::array<void*, kTerrainSparseOwnerCount>
        ownerMinDepthMapped = {};
    std::array<void*, kTerrainSparseOwnerCount>
        ownerMaxDepthMapped = {};
    void* mainColorBeforeMapped = nullptr;
    void* mainColorAfterMapped = nullptr;
    void* mainDepthBeforeMapped = nullptr;
    void* mainDepthAfterMapped = nullptr;
    void* backgroundMonolithMapped = nullptr;
    void* backgroundCandidateMapped = nullptr;
    void* finalMonolithColorMapped = nullptr;
    void* finalCandidateColorMapped = nullptr;
    void* finalMonolithDepthMapped = nullptr;
    void* finalCandidateDepthMapped = nullptr;
    const bool backgroundEquivalenceExpected =
        m_config.debugRaymarchBackgroundEquivalence &&
        slot.backgroundMonolith &&
        slot.backgroundCandidate &&
        slot.finalMonolithColor &&
        slot.finalCandidateColor &&
        slot.finalMonolithDepth &&
        slot.finalCandidateDepth &&
        m_backgroundEquivalenceReadbackBytes > 0u;
    const D3D12_RANGE ownerReadRange{
        0,
        static_cast<SIZE_T>(m_terrainEvidenceReadbackBytes)
    };
    const D3D12_RANGE depthReadRange{
        0,
        static_cast<SIZE_T>(m_terrainEvidenceDepthReadbackBytes)
    };
    const D3D12_RANGE mainColorReadRange{
        0,
        static_cast<SIZE_T>(m_terrainMainColorReadbackBytes)
    };
    const D3D12_RANGE mainDepthReadRange{
        0,
        static_cast<SIZE_T>(m_terrainMainDepthReadbackBytes)
    };
    const D3D12_RANGE backgroundReadRange{
        0,
        static_cast<SIZE_T>(m_backgroundEquivalenceReadbackBytes)
    };
    const D3D12_RANGE finalColorReadRange{
        0,
        static_cast<SIZE_T>(m_backgroundFinalColorReadbackBytes)
    };
    const D3D12_RANGE finalDepthReadRange{
        0,
        static_cast<SIZE_T>(m_backgroundFinalDepthReadbackBytes)
    };
    const HRESULT ownerHr =
        slot.owner->Map(0, &ownerReadRange, &ownerMapped);
    const HRESULT depthHr =
        slot.depth->Map(0, &depthReadRange, &depthMapped);
    const HRESULT exactRepairDistanceHr =
        slot.exactRepairDistance->Map(
            0,
            &depthReadRange,
            &exactRepairDistanceMapped);
    const D3D12_RANGE heightProbeReadRange{
        0,
        static_cast<SIZE_T>(m_exactTerrainHeightProbeBytes)
    };
    const HRESULT exactHeightProbesHr =
        slot.exactHeightProbes->Map(
            0,
            &heightProbeReadRange,
            &exactHeightProbesMapped);
    const D3D12_RANGE attemptReadRange{
        0,
        static_cast<SIZE_T>(m_terrainAttemptReadbackBytes)
    };
    const HRESULT attemptHr =
        slot.attempt->Map(0, &attemptReadRange, &attemptMapped);
    const HRESULT minDepthHr =
        slot.minDepthD24->Map(
            0,
            &attemptReadRange,
            &minDepthMapped);
    const HRESULT maxDepthHr =
        slot.maxDepthD24->Map(
            0,
            &attemptReadRange,
            &maxDepthMapped);
    std::array<HRESULT, kTerrainSparseOwnerCount>
        ownerMinDepthHr = {};
    std::array<HRESULT, kTerrainSparseOwnerCount>
        ownerMaxDepthHr = {};
    for (uint32_t ownerIndex = 0u;
         ownerIndex < kTerrainSparseOwnerCount;
         ++ownerIndex) {
        ownerMinDepthHr[ownerIndex] =
            slot.ownerMinDepthD24[ownerIndex]->Map(
                0,
                &attemptReadRange,
                &ownerMinDepthMapped[ownerIndex]);
        ownerMaxDepthHr[ownerIndex] =
            slot.ownerMaxDepthD24[ownerIndex]->Map(
                0,
                &attemptReadRange,
                &ownerMaxDepthMapped[ownerIndex]);
    }
    const bool ownerDepthMapFailed =
        std::any_of(
            ownerMinDepthHr.begin(),
            ownerMinDepthHr.end(),
            [](HRESULT hr) { return FAILED(hr); }) ||
        std::any_of(
            ownerMaxDepthHr.begin(),
            ownerMaxDepthHr.end(),
            [](HRESULT hr) { return FAILED(hr); }) ||
        std::any_of(
            ownerMinDepthMapped.begin(),
            ownerMinDepthMapped.end(),
            [](const void* mapped) { return mapped == nullptr; }) ||
        std::any_of(
            ownerMaxDepthMapped.begin(),
            ownerMaxDepthMapped.end(),
            [](const void* mapped) { return mapped == nullptr; });
    const HRESULT mainColorBeforeHr =
        slot.mainColorBefore->Map(
            0,
            &mainColorReadRange,
            &mainColorBeforeMapped);
    const HRESULT mainColorAfterHr =
        slot.mainColorAfter->Map(
            0,
            &mainColorReadRange,
            &mainColorAfterMapped);
    const HRESULT mainDepthBeforeHr =
        slot.mainDepthBefore->Map(
            0,
            &mainDepthReadRange,
            &mainDepthBeforeMapped);
    const HRESULT mainDepthAfterHr =
        slot.mainDepthAfter->Map(
            0,
            &mainDepthReadRange,
            &mainDepthAfterMapped);
    const HRESULT backgroundMonolithHr =
        backgroundEquivalenceExpected
            ? slot.backgroundMonolith->Map(
                0,
                &backgroundReadRange,
                &backgroundMonolithMapped)
            : S_OK;
    const HRESULT backgroundCandidateHr =
        backgroundEquivalenceExpected
            ? slot.backgroundCandidate->Map(
                0,
                &backgroundReadRange,
                &backgroundCandidateMapped)
            : S_OK;
    const HRESULT finalMonolithColorHr =
        backgroundEquivalenceExpected
            ? slot.finalMonolithColor->Map(
                0,
                &finalColorReadRange,
                &finalMonolithColorMapped)
            : S_OK;
    const HRESULT finalCandidateColorHr =
        backgroundEquivalenceExpected
            ? slot.finalCandidateColor->Map(
                0,
                &finalColorReadRange,
                &finalCandidateColorMapped)
            : S_OK;
    const HRESULT finalMonolithDepthHr =
        backgroundEquivalenceExpected
            ? slot.finalMonolithDepth->Map(
                0,
                &finalDepthReadRange,
                &finalMonolithDepthMapped)
            : S_OK;
    const HRESULT finalCandidateDepthHr =
        backgroundEquivalenceExpected
            ? slot.finalCandidateDepth->Map(
                0,
                &finalDepthReadRange,
                &finalCandidateDepthMapped)
            : S_OK;
    if (FAILED(ownerHr) || FAILED(depthHr) ||
        FAILED(exactRepairDistanceHr) ||
        FAILED(exactHeightProbesHr) ||
        FAILED(attemptHr) ||
        FAILED(minDepthHr) ||
        FAILED(maxDepthHr) ||
        ownerDepthMapFailed ||
        FAILED(mainColorBeforeHr) ||
        FAILED(mainColorAfterHr) ||
        FAILED(mainDepthBeforeHr) ||
        FAILED(mainDepthAfterHr) ||
        FAILED(backgroundMonolithHr) ||
        FAILED(backgroundCandidateHr) ||
        FAILED(finalMonolithColorHr) ||
        FAILED(finalCandidateColorHr) ||
        FAILED(finalMonolithDepthHr) ||
        FAILED(finalCandidateDepthHr) ||
        !ownerMapped || !depthMapped || !exactRepairDistanceMapped ||
        !exactHeightProbesMapped ||
        !attemptMapped || !minDepthMapped || !maxDepthMapped ||
        !mainColorBeforeMapped || !mainColorAfterMapped ||
        !mainDepthBeforeMapped || !mainDepthAfterMapped ||
        (backgroundEquivalenceExpected &&
         (!backgroundMonolithMapped || !backgroundCandidateMapped ||
          !finalMonolithColorMapped || !finalCandidateColorMapped ||
          !finalMonolithDepthMapped || !finalCandidateDepthMapped))) {
        spdlog::error(
            "TERRAIN_EVIDENCE_MAP_FAILURE frame={} "
            "owner=0x{:08X} depth=0x{:08X} "
            "exactRepair=0x{:08X} exactHeight=0x{:08X} "
            "attempt=0x{:08X} "
            "minDepth=0x{:08X} maxDepth=0x{:08X} "
            "colorBefore=0x{:08X} colorAfter=0x{:08X} "
            "mainDepthBefore=0x{:08X} mainDepthAfter=0x{:08X} "
            "backgroundMonolith=0x{:08X} backgroundCandidate=0x{:08X} "
            "finalColor=0x{:08X}/0x{:08X} "
            "finalDepth=0x{:08X}/0x{:08X}",
            slot.frame,
            static_cast<uint32_t>(ownerHr),
            static_cast<uint32_t>(depthHr),
            static_cast<uint32_t>(exactRepairDistanceHr),
            static_cast<uint32_t>(exactHeightProbesHr),
            static_cast<uint32_t>(attemptHr),
            static_cast<uint32_t>(minDepthHr),
            static_cast<uint32_t>(maxDepthHr),
            static_cast<uint32_t>(mainColorBeforeHr),
            static_cast<uint32_t>(mainColorAfterHr),
            static_cast<uint32_t>(mainDepthBeforeHr),
            static_cast<uint32_t>(mainDepthAfterHr),
            static_cast<uint32_t>(backgroundMonolithHr),
            static_cast<uint32_t>(backgroundCandidateHr),
            static_cast<uint32_t>(finalMonolithColorHr),
            static_cast<uint32_t>(finalCandidateColorHr),
            static_cast<uint32_t>(finalMonolithDepthHr),
            static_cast<uint32_t>(finalCandidateDepthHr));
        LogTerrainEvidenceDeviceDiagnostics(
            m_device ? m_device->GetDevice() : nullptr);
        const D3D12_RANGE noWrite{0, 0};
        struct MappedResource {
            ID3D12Resource* resource;
            void* mapped;
        };
        const MappedResource resources[] = {
            {slot.owner.Get(), ownerMapped},
            {slot.depth.Get(), depthMapped},
            {slot.exactRepairDistance.Get(), exactRepairDistanceMapped},
            {slot.exactHeightProbes.Get(), exactHeightProbesMapped},
            {slot.attempt.Get(), attemptMapped},
            {slot.minDepthD24.Get(), minDepthMapped},
            {slot.maxDepthD24.Get(), maxDepthMapped},
            {slot.ownerMinDepthD24[0].Get(), ownerMinDepthMapped[0]},
            {slot.ownerMaxDepthD24[0].Get(), ownerMaxDepthMapped[0]},
            {slot.ownerMinDepthD24[1].Get(), ownerMinDepthMapped[1]},
            {slot.ownerMaxDepthD24[1].Get(), ownerMaxDepthMapped[1]},
            {slot.mainColorBefore.Get(), mainColorBeforeMapped},
            {slot.mainColorAfter.Get(), mainColorAfterMapped},
            {slot.mainDepthBefore.Get(), mainDepthBeforeMapped},
            {slot.mainDepthAfter.Get(), mainDepthAfterMapped},
            {slot.backgroundMonolith.Get(), backgroundMonolithMapped},
            {slot.backgroundCandidate.Get(), backgroundCandidateMapped},
            {slot.finalMonolithColor.Get(), finalMonolithColorMapped},
            {slot.finalCandidateColor.Get(), finalCandidateColorMapped},
            {slot.finalMonolithDepth.Get(), finalMonolithDepthMapped},
            {slot.finalCandidateDepth.Get(), finalCandidateDepthMapped}
        };
        for (const MappedResource& resource : resources) {
            if (resource.resource && resource.mapped) {
                resource.resource->Unmap(0, &noWrite);
            }
        }
        spdlog::error(
            "TERRAIN_EVIDENCE_SKIP frame={} reason=map-failed",
            slot.frame);
        slot.pending = false;
        slot.rawRequested = false;
        slot.observerDraws = 0u;
        slot.camera = {};
        return;
    }

    uint64_t ownerHistogram[6] = {};
    uint64_t invalidOwnerPixels = 0u;
    uint64_t invalidDepthPixels = 0u;
    uint64_t ownedDepthMissingPixels = 0u;
    uint64_t attemptNonePixels = 0u;
    uint64_t attemptSinglePixels = 0u;
    uint64_t attemptOverlapPixels = 0u;
    uint64_t overlapDepthConflictPixels = 0u;
    uint64_t selectedNotAttemptedPixels = 0u;
    uint64_t selectedDepthOutsideAttemptRangePixels = 0u;
    uint64_t attemptedButUnownedPixels = 0u;
    uint64_t invalidAttemptPixels = 0u;
    uint64_t mainColorChangedPixels = 0u;
    uint64_t mainDepthChangedPixels = 0u;
    uint64_t backgroundChangedBytes = 0u;
    uint64_t finalColorChangedBytes = 0u;
    uint64_t finalDepthChangedBytes = 0u;
    uint64_t oracleExpectedTerrain = 0u;
    uint64_t oracleExpectedSky = 0u;
    uint64_t oracleInvalid = 0u;
    uint64_t oracleOwnerGaps = 0u;
    uint64_t oracleDepthMissing = 0u;
    uint64_t oracleDepthMismatch = 0u;
    std::vector<TerrainOracleBinaryRecord> terrainOracleRecords;
    std::array<
        TerrainHeightProbeRecord,
        kTerrainHeightProbeCount> cpuHeightProbes = {};
    const uint32_t ownerRowPitch =
        m_terrainEvidenceReadbackFootprint.Footprint.RowPitch;
    const uint32_t depthRowPitch =
        m_terrainEvidenceDepthReadbackFootprint.Footprint.RowPitch;
    const uint32_t mainColorRowPitch =
        m_terrainMainColorReadbackFootprint.Footprint.RowPitch;
    const uint32_t mainDepthRowPitch =
        m_terrainMainDepthReadbackFootprint.Footprint.RowPitch;
    const auto* ownerBytes =
        static_cast<const uint8_t*>(ownerMapped);
    const auto* depthBytes =
        static_cast<const uint8_t*>(depthMapped);
    const auto* exactRepairDistanceBytes =
        static_cast<const uint8_t*>(exactRepairDistanceMapped);
    const auto* exactHeightProbes =
        static_cast<const TerrainHeightProbeRecord*>(
            exactHeightProbesMapped);
    const auto* attempts =
        static_cast<const uint32_t*>(attemptMapped);
    const auto* minimumDepths =
        static_cast<const uint32_t*>(minDepthMapped);
    const auto* maximumDepths =
        static_cast<const uint32_t*>(maxDepthMapped);
    std::array<
        const uint32_t*,
        kTerrainSparseOwnerCount> ownerMinimumDepths = {};
    std::array<
        const uint32_t*,
        kTerrainSparseOwnerCount> ownerMaximumDepths = {};
    for (uint32_t ownerIndex = 0u;
         ownerIndex < kTerrainSparseOwnerCount;
         ++ownerIndex) {
        ownerMinimumDepths[ownerIndex] =
            static_cast<const uint32_t*>(
                ownerMinDepthMapped[ownerIndex]);
        ownerMaximumDepths[ownerIndex] =
            static_cast<const uint32_t*>(
                ownerMaxDepthMapped[ownerIndex]);
    }
    const auto* mainColorBeforeBytes =
        static_cast<const uint8_t*>(mainColorBeforeMapped);
    const auto* mainColorAfterBytes =
        static_cast<const uint8_t*>(mainColorAfterMapped);
    const auto* mainDepthBeforeBytes =
        static_cast<const uint8_t*>(mainDepthBeforeMapped);
    const auto* mainDepthAfterBytes =
        static_cast<const uint8_t*>(mainDepthAfterMapped);
    const auto* backgroundMonolithBytes =
        static_cast<const uint8_t*>(backgroundMonolithMapped);
    const auto* backgroundCandidateBytes =
        static_cast<const uint8_t*>(backgroundCandidateMapped);
    const auto* finalMonolithColorBytes =
        static_cast<const uint8_t*>(finalMonolithColorMapped);
    const auto* finalCandidateColorBytes =
        static_cast<const uint8_t*>(finalCandidateColorMapped);
    const auto* finalMonolithDepthBytes =
        static_cast<const uint8_t*>(finalMonolithDepthMapped);
    const auto* finalCandidateDepthBytes =
        static_cast<const uint8_t*>(finalCandidateDepthMapped);
    constexpr uint32_t ownerAttemptBits =
        (1u << 1u) |
        (1u << 2u) |
        (1u << 3u) |
        (1u << 4u) |
        (1u << 5u);
    constexpr uint32_t exactRepairProducerBit = 1u << 6u;
    constexpr uint32_t validAttemptBits =
        ownerAttemptBits | exactRepairProducerBit;
    for (uint32_t y = 0u; y < m_height; ++y) {
        const auto* ownerRow = reinterpret_cast<const uint32_t*>(
            ownerBytes + static_cast<size_t>(y) * ownerRowPitch);
        const auto* depthRow = reinterpret_cast<const float*>(
            depthBytes + static_cast<size_t>(y) * depthRowPitch);
        const auto* colorBeforeRow =
            mainColorBeforeBytes +
            static_cast<size_t>(y) * mainColorRowPitch;
        const auto* colorAfterRow =
            mainColorAfterBytes +
            static_cast<size_t>(y) * mainColorRowPitch;
        const auto* mainDepthBeforeRow =
            reinterpret_cast<const uint32_t*>(
                mainDepthBeforeBytes +
                static_cast<size_t>(y) * mainDepthRowPitch);
        const auto* mainDepthAfterRow =
            reinterpret_cast<const uint32_t*>(
                mainDepthAfterBytes +
                static_cast<size_t>(y) * mainDepthRowPitch);
        for (uint32_t x = 0u; x < m_width; ++x) {
            const size_t pixelIndex =
                static_cast<size_t>(y) * m_width + x;
            const uint32_t ownerId = ownerRow[x];
            const float depthValue = depthRow[x];
            const bool ownerValid = ownerId <= 5u;
            if (ownerValid) {
                ++ownerHistogram[ownerId];
            } else {
                ++invalidOwnerPixels;
            }
            const bool depthValid =
                std::isfinite(depthValue) &&
                depthValue >= 0.0f &&
                depthValue <= 1.0f;
            invalidDepthPixels += depthValid ? 0u : 1u;
            ownedDepthMissingPixels +=
                ownerValid && ownerId != 0u &&
                (!depthValid || depthValue >= 1.0f)
                    ? 1u
                    : 0u;
            const uint32_t attemptMask = attempts[pixelIndex];
            const uint32_t minimumDepth =
                minimumDepths[pixelIndex];
            const uint32_t maximumDepth =
                maximumDepths[pixelIndex];
            const uint32_t knownMask =
                attemptMask & ownerAttemptBits;
            const uint32_t attemptCount =
                std::popcount(knownMask);
            bool invalidAttempt =
                (attemptMask & ~validAttemptBits) != 0u;
            invalidAttempt =
                invalidAttempt ||
                ((attemptMask & exactRepairProducerBit) != 0u &&
                 (knownMask & (1u << 1u)) == 0u);
            if (attemptCount == 0u) {
                ++attemptNonePixels;
                invalidAttempt =
                    invalidAttempt ||
                    minimumDepth != UINT32_MAX ||
                    maximumDepth != 0u;
            } else {
                if (attemptCount == 1u) {
                    ++attemptSinglePixels;
                } else {
                    ++attemptOverlapPixels;
                }
                invalidAttempt =
                    invalidAttempt ||
                    minimumDepth > 0xFFFFFFu ||
                    maximumDepth > 0xFFFFFFu ||
                    minimumDepth > maximumDepth;
                if (attemptCount > 1u &&
                    maximumDepth > minimumDepth + 1u) {
                    ++overlapDepthConflictPixels;
                }
            }
            for (uint32_t ownerIndex = 0u;
                 ownerIndex < kTerrainSparseOwnerCount;
                 ++ownerIndex) {
                const uint32_t sparseOwnerId = ownerIndex + 3u;
                const bool ownerAttempted =
                    (knownMask & (1u << sparseOwnerId)) != 0u;
                const uint32_t ownerMinimumDepth =
                    ownerMinimumDepths[ownerIndex][pixelIndex];
                const uint32_t ownerMaximumDepth =
                    ownerMaximumDepths[ownerIndex][pixelIndex];
                invalidAttempt =
                    invalidAttempt ||
                    (ownerAttempted
                        ? ownerMinimumDepth > 0xFFFFFFu ||
                          ownerMaximumDepth > 0xFFFFFFu ||
                          ownerMinimumDepth > ownerMaximumDepth
                        : ownerMinimumDepth != UINT32_MAX ||
                          ownerMaximumDepth != 0u);
            }
            if (ownerId != 0u &&
                ownerId <= 5u &&
                (knownMask & (1u << ownerId)) == 0u) {
                ++selectedNotAttemptedPixels;
            }
            if (ownerId != 0u &&
                ownerId <= 5u &&
                depthValid &&
                (knownMask & (1u << ownerId)) != 0u &&
                attemptCount != 0u) {
                const uint32_t selectedDepthD24 =
                    static_cast<uint32_t>(
                        std::llround(
                            std::clamp(depthValue, 0.0f, 1.0f) *
                            16777215.0f));
                if (ownerId >= 3u && ownerId <= 4u) {
                    const uint32_t ownerIndex = ownerId - 3u;
                    const uint32_t ownerMinimumDepth =
                        ownerMinimumDepths[ownerIndex][pixelIndex];
                    const uint32_t ownerMaximumDepth =
                        ownerMaximumDepths[ownerIndex][pixelIndex];
                    if (selectedDepthD24 + 1u < ownerMinimumDepth ||
                        selectedDepthD24 > ownerMaximumDepth + 1u) {
                        ++selectedDepthOutsideAttemptRangePixels;
                    }
                }
            }
            if (ownerId == 0u && attemptCount != 0u) {
                ++attemptedButUnownedPixels;
            }
            invalidAttemptPixels += invalidAttempt ? 1u : 0u;
            mainColorChangedPixels +=
                std::memcmp(
                    colorBeforeRow +
                        static_cast<size_t>(x) * 4u,
                    colorAfterRow +
                        static_cast<size_t>(x) * 4u,
                    4u) != 0
                    ? 1u
                    : 0u;
            mainDepthChangedPixels +=
                mainDepthBeforeRow[x] != mainDepthAfterRow[x]
                    ? 1u
                    : 0u;
        }
    }
    if (backgroundEquivalenceExpected) {
        const uint32_t backgroundRowPitch =
            m_backgroundEquivalenceReadbackFootprint.Footprint.RowPitch;
        const size_t contiguousBackgroundRowBytes =
            static_cast<size_t>(m_backgroundPassWidth) * 4u;
        for (uint32_t y = 0u; y < m_backgroundPassHeight; ++y) {
            const uint8_t* monolithRow =
                backgroundMonolithBytes +
                static_cast<size_t>(y) * backgroundRowPitch;
            const uint8_t* candidateRow =
                backgroundCandidateBytes +
                static_cast<size_t>(y) * backgroundRowPitch;
            for (size_t byteIndex = 0u;
                 byteIndex < contiguousBackgroundRowBytes;
                 ++byteIndex) {
                backgroundChangedBytes +=
                    monolithRow[byteIndex] != candidateRow[byteIndex]
                        ? 1u
                        : 0u;
            }
        }
        const uint32_t finalColorRowPitch =
            m_backgroundFinalColorReadbackFootprint.Footprint.RowPitch;
        const uint32_t finalDepthRowPitch =
            m_backgroundFinalDepthReadbackFootprint.Footprint.RowPitch;
        const size_t finalRowBytes =
            static_cast<size_t>(m_width) * 4u;
        for (uint32_t y = 0u; y < m_height; ++y) {
            const uint8_t* monolithColorRow =
                finalMonolithColorBytes +
                static_cast<size_t>(y) * finalColorRowPitch;
            const uint8_t* candidateColorRow =
                finalCandidateColorBytes +
                static_cast<size_t>(y) * finalColorRowPitch;
            const uint8_t* monolithDepthRow =
                finalMonolithDepthBytes +
                static_cast<size_t>(y) * finalDepthRowPitch;
            const uint8_t* candidateDepthRow =
                finalCandidateDepthBytes +
                static_cast<size_t>(y) * finalDepthRowPitch;
            for (size_t byteIndex = 0u;
                 byteIndex < finalRowBytes;
                 ++byteIndex) {
                finalColorChangedBytes +=
                    monolithColorRow[byteIndex] !=
                    candidateColorRow[byteIndex]
                        ? 1u
                        : 0u;
                finalDepthChangedBytes +=
                    monolithDepthRow[byteIndex] !=
                    candidateDepthRow[byteIndex]
                        ? 1u
                        : 0u;
            }
        }
    }

    if (slot.rawRequested) {
        const size_t pixelCount =
            static_cast<size_t>(m_width) * m_height;
        std::vector<uint8_t> selected(pixelCount, 0u);
        auto selectPixel = [&](uint32_t x, uint32_t y) {
            if (x < m_width && y < m_height) {
                selected[static_cast<size_t>(y) * m_width + x] = 1u;
            }
        };
        for (uint32_t gridY = 0u;
             gridY < kTerrainOracleGridHeight;
             ++gridY) {
            const uint32_t y = std::min(
                m_height - 1u,
                static_cast<uint32_t>(
                    (static_cast<uint64_t>(2u * gridY + 1u) * m_height) /
                    (2u * kTerrainOracleGridHeight)));
            for (uint32_t gridX = 0u;
                 gridX < kTerrainOracleGridWidth;
                 ++gridX) {
                const uint32_t x = std::min(
                    m_width - 1u,
                    static_cast<uint32_t>(
                        (static_cast<uint64_t>(2u * gridX + 1u) * m_width) /
                        (2u * kTerrainOracleGridWidth)));
                selectPixel(x, y);
            }
        }
        for (uint32_t y = 0u; y < m_height; ++y) {
            const auto* ownerRow = reinterpret_cast<const uint32_t*>(
                ownerBytes + static_cast<size_t>(y) * ownerRowPitch);
            uint32_t x = 0u;
            while (x < m_width) {
                if (ownerRow[x] != 0u) {
                    ++x;
                    continue;
                }
                const uint32_t runStart = x;
                while (x < m_width && ownerRow[x] == 0u) {
                    ++x;
                }
                const uint32_t runEnd = x - 1u;
                selectPixel(runStart, y);
                selectPixel(runStart + (runEnd - runStart) / 2u, y);
                selectPixel(runEnd, y);
            }
        }

        const Simulation::SparseTerrainGenerator terrain(
            slot.camera.worldSeed);
        for (uint32_t probeIndex = 0u;
             probeIndex < kTerrainHeightProbeCount;
             ++probeIndex) {
            const auto [worldX, worldZ] =
                TerrainHeightProbeCoordinate(
                    slot.camera,
                    probeIndex);
            cpuHeightProbes[probeIndex] = {
                slot.camera.worldSeed,
                worldX,
                worldZ,
                terrain.HeightAt(worldX, worldZ),
            };
        }
        const double horizon = std::max({
            1.0,
            static_cast<double>(slot.camera.raymarchMaxDistance),
            static_cast<double>(slot.camera.midFieldEndDistance),
            static_cast<double>(slot.camera.midFieldFarHandoffDistance),
            static_cast<double>(slot.camera.surfaceRasterMaxDistance),
            static_cast<double>(slot.camera.publicSurfaceRasterMaxDistance),
        });
        terrainOracleRecords.reserve(
            static_cast<size_t>(kTerrainOracleGridWidth) *
                kTerrainOracleGridHeight +
            static_cast<size_t>(m_height) * 3u);
        for (uint32_t y = 0u; y < m_height; ++y) {
            const auto* ownerRow = reinterpret_cast<const uint32_t*>(
                ownerBytes + static_cast<size_t>(y) * ownerRowPitch);
            const auto* depthRow = reinterpret_cast<const float*>(
                depthBytes + static_cast<size_t>(y) * depthRowPitch);
            for (uint32_t x = 0u; x < m_width; ++x) {
                if (selected[static_cast<size_t>(y) * m_width + x] == 0u) {
                    continue;
                }
                const Simulation::TerrainOracleRay ray =
                    BuildTerrainOracleRay(
                        slot.camera,
                        x,
                        y,
                        m_width,
                        m_height);
                const Simulation::TerrainOracleHit hit =
                    Simulation::TraceGeneratedTerrainExact(
                        terrain,
                        ray,
                        horizon);
                const float retainedHitDistance =
                    static_cast<float>(hit.distance);
                terrainOracleRecords.push_back({
                    x,
                    y,
                    static_cast<uint32_t>(hit.status),
                    static_cast<uint32_t>(hit.kind),
                    retainedHitDistance,
                    hit.visitedColumns,
                });
                if (hit.status ==
                    Simulation::TerrainOracleStatus::Covered) {
                    ++oracleExpectedTerrain;
                    const uint32_t owner = ownerRow[x];
                    const float depth = depthRow[x];
                    if (owner == 0u) {
                        ++oracleOwnerGaps;
                    }
                    if (!std::isfinite(depth) || depth >= 1.0f) {
                        ++oracleDepthMissing;
                    } else {
                        constexpr double nearPlane = 0.05;
                        constexpr double farPlane = 10000.0;
                        const double viewDirection =
                            ray.directionX * slot.camera.forwardX +
                            ray.directionY * slot.camera.forwardY +
                            ray.directionZ * slot.camera.forwardZ;
                        const double viewZ =
                            std::max(
                                viewDirection *
                                    static_cast<double>(retainedHitDistance),
                                nearPlane);
                        const double expectedDepth =
                            std::min(
                                std::clamp(
                                    (viewZ - nearPlane) /
                                        (farPlane - nearPlane),
                                    0.0,
                                    1.0),
                                0.999999);
                        if (std::abs(
                                static_cast<double>(depth) -
                                expectedDepth) >
                            kTerrainOracleDepthTolerance) {
                            ++oracleDepthMismatch;
                        }
                    }
                } else if (
                    hit.status == Simulation::TerrainOracleStatus::Sky) {
                    ++oracleExpectedSky;
                } else {
                    ++oracleInvalid;
                }
            }
        }
    }

    if (slot.rawRequested) {
        std::error_code createDirError;
        std::filesystem::create_directories(
            m_config.debugTerrainEvidenceRawDir,
            createDirError);
        std::ostringstream frameName;
        frameName << std::setw(4) << std::setfill('0') << slot.frame;
        const std::string frameText = frameName.str();
        const std::filesystem::path ownerPath =
            m_config.debugTerrainEvidenceRawDir /
            ("terrain_owner_frame_" + frameText + ".u32");
        const std::filesystem::path depthPath =
            m_config.debugTerrainEvidenceRawDir /
            ("terrain_depth_frame_" + frameText + ".f32");
        const std::filesystem::path exactRepairDistancePath =
            m_config.debugTerrainEvidenceRawDir /
            ("terrain_exact_repair_distance_frame_" +
             frameText + ".f32");
        const std::filesystem::path cpuHeightProbePath =
            m_config.debugTerrainEvidenceRawDir /
            ("terrain_height_probe_cpu_frame_" +
             frameText + ".bin");
        const std::filesystem::path gpuHeightProbePath =
            m_config.debugTerrainEvidenceRawDir /
            ("terrain_height_probe_gpu_frame_" +
             frameText + ".bin");
        const std::filesystem::path metadataPath =
            m_config.debugTerrainEvidenceRawDir /
            ("terrain_frame_" + frameText + ".json");
        const std::filesystem::path oraclePath =
            m_config.debugTerrainEvidenceRawDir /
            ("terrain_oracle_frame_" + frameText + ".bin");
        const std::filesystem::path attemptPath =
            m_config.debugTerrainEvidenceRawDir /
            ("terrain_attempt_frame_" + frameText + ".u32");
        const std::filesystem::path minDepthPath =
            m_config.debugTerrainEvidenceRawDir /
            ("terrain_min_depth_d24_frame_" + frameText + ".u32");
        const std::filesystem::path maxDepthPath =
            m_config.debugTerrainEvidenceRawDir /
            ("terrain_max_depth_d24_frame_" + frameText + ".u32");
        std::array<
            std::filesystem::path,
            kTerrainSparseOwnerCount> ownerMinDepthPaths;
        std::array<
            std::filesystem::path,
            kTerrainSparseOwnerCount> ownerMaxDepthPaths;
        for (uint32_t ownerIndex = 0u;
             ownerIndex < kTerrainSparseOwnerCount;
             ++ownerIndex) {
            const std::string ownerText =
                std::to_string(ownerIndex + 3u);
            ownerMinDepthPaths[ownerIndex] =
                m_config.debugTerrainEvidenceRawDir /
                ("terrain_owner_" + ownerText +
                 "_min_depth_d24_frame_" + frameText + ".u32");
            ownerMaxDepthPaths[ownerIndex] =
                m_config.debugTerrainEvidenceRawDir /
                ("terrain_owner_" + ownerText +
                 "_max_depth_d24_frame_" + frameText + ".u32");
        }
        const std::filesystem::path mainColorBeforePath =
            m_config.debugTerrainEvidenceRawDir /
            ("terrain_main_color_before_frame_" + frameText + ".rgba8");
        const std::filesystem::path mainColorAfterPath =
            m_config.debugTerrainEvidenceRawDir /
            ("terrain_main_color_after_frame_" + frameText + ".rgba8");
        const std::filesystem::path mainDepthBeforePath =
            m_config.debugTerrainEvidenceRawDir /
            ("terrain_main_depth_before_frame_" + frameText + ".u32");
        const std::filesystem::path mainDepthAfterPath =
            m_config.debugTerrainEvidenceRawDir /
            ("terrain_main_depth_after_frame_" + frameText + ".u32");
        bool rawWriteOk = !createDirError;
        std::ofstream ownerOut;
        std::ofstream depthOut;
        std::ofstream exactRepairDistanceOut;
        std::ofstream cpuHeightProbeOut;
        std::ofstream gpuHeightProbeOut;
        std::ofstream attemptOut;
        std::ofstream minDepthOut;
        std::ofstream maxDepthOut;
        std::array<
            std::ofstream,
            kTerrainSparseOwnerCount> ownerMinDepthOut;
        std::array<
            std::ofstream,
            kTerrainSparseOwnerCount> ownerMaxDepthOut;
        std::ofstream mainColorBeforeOut;
        std::ofstream mainColorAfterOut;
        std::ofstream mainDepthBeforeOut;
        std::ofstream mainDepthAfterOut;
        std::ofstream oracleOut;
        if (rawWriteOk) {
            ownerOut.open(ownerPath, std::ios::binary);
            depthOut.open(depthPath, std::ios::binary);
            exactRepairDistanceOut.open(
                exactRepairDistancePath,
                std::ios::binary);
            cpuHeightProbeOut.open(
                cpuHeightProbePath,
                std::ios::binary);
            gpuHeightProbeOut.open(
                gpuHeightProbePath,
                std::ios::binary);
            attemptOut.open(attemptPath, std::ios::binary);
            minDepthOut.open(minDepthPath, std::ios::binary);
            maxDepthOut.open(maxDepthPath, std::ios::binary);
            for (uint32_t ownerIndex = 0u;
                 ownerIndex < kTerrainSparseOwnerCount;
                 ++ownerIndex) {
                ownerMinDepthOut[ownerIndex].open(
                    ownerMinDepthPaths[ownerIndex],
                    std::ios::binary);
                ownerMaxDepthOut[ownerIndex].open(
                    ownerMaxDepthPaths[ownerIndex],
                    std::ios::binary);
            }
            mainColorBeforeOut.open(
                mainColorBeforePath,
                std::ios::binary);
            mainColorAfterOut.open(
                mainColorAfterPath,
                std::ios::binary);
            mainDepthBeforeOut.open(
                mainDepthBeforePath,
                std::ios::binary);
            mainDepthAfterOut.open(
                mainDepthAfterPath,
                std::ios::binary);
            oracleOut.open(oraclePath, std::ios::binary);
            rawWriteOk =
                static_cast<bool>(ownerOut) &&
                static_cast<bool>(depthOut) &&
                static_cast<bool>(exactRepairDistanceOut) &&
                static_cast<bool>(cpuHeightProbeOut) &&
                static_cast<bool>(gpuHeightProbeOut) &&
                static_cast<bool>(attemptOut) &&
                static_cast<bool>(minDepthOut) &&
                static_cast<bool>(maxDepthOut) &&
                std::all_of(
                    ownerMinDepthOut.begin(),
                    ownerMinDepthOut.end(),
                    [](const std::ofstream& out) {
                        return static_cast<bool>(out);
                    }) &&
                std::all_of(
                    ownerMaxDepthOut.begin(),
                    ownerMaxDepthOut.end(),
                    [](const std::ofstream& out) {
                        return static_cast<bool>(out);
                    }) &&
                static_cast<bool>(mainColorBeforeOut) &&
                static_cast<bool>(mainColorAfterOut) &&
                static_cast<bool>(mainDepthBeforeOut) &&
                static_cast<bool>(mainDepthAfterOut) &&
                static_cast<bool>(oracleOut);
        }
        if (rawWriteOk) {
            const std::streamsize contiguousRowBytes =
                static_cast<std::streamsize>(
                    static_cast<uint64_t>(m_width) * sizeof(uint32_t));
            for (uint32_t y = 0u; y < m_height; ++y) {
                ownerOut.write(
                    reinterpret_cast<const char*>(
                        ownerBytes +
                        static_cast<size_t>(y) * ownerRowPitch),
                    contiguousRowBytes);
                depthOut.write(
                    reinterpret_cast<const char*>(
                        depthBytes +
                        static_cast<size_t>(y) * depthRowPitch),
                    contiguousRowBytes);
                exactRepairDistanceOut.write(
                    reinterpret_cast<const char*>(
                        exactRepairDistanceBytes +
                        static_cast<size_t>(y) * depthRowPitch),
                    contiguousRowBytes);
                mainColorBeforeOut.write(
                    reinterpret_cast<const char*>(
                        mainColorBeforeBytes +
                        static_cast<size_t>(y) * mainColorRowPitch),
                    contiguousRowBytes);
                mainColorAfterOut.write(
                    reinterpret_cast<const char*>(
                        mainColorAfterBytes +
                        static_cast<size_t>(y) * mainColorRowPitch),
                    contiguousRowBytes);
                mainDepthBeforeOut.write(
                    reinterpret_cast<const char*>(
                        mainDepthBeforeBytes +
                        static_cast<size_t>(y) * mainDepthRowPitch),
                    contiguousRowBytes);
                mainDepthAfterOut.write(
                    reinterpret_cast<const char*>(
                        mainDepthAfterBytes +
                        static_cast<size_t>(y) * mainDepthRowPitch),
                    contiguousRowBytes);
            }
            cpuHeightProbeOut.write(
                reinterpret_cast<const char*>(
                    cpuHeightProbes.data()),
                static_cast<std::streamsize>(
                    m_exactTerrainHeightProbeBytes));
            gpuHeightProbeOut.write(
                reinterpret_cast<const char*>(
                    exactHeightProbes),
                static_cast<std::streamsize>(
                    m_exactTerrainHeightProbeBytes));
            attemptOut.write(
                reinterpret_cast<const char*>(attempts),
                static_cast<std::streamsize>(
                    m_terrainAttemptReadbackBytes));
            minDepthOut.write(
                reinterpret_cast<const char*>(minimumDepths),
                static_cast<std::streamsize>(
                    m_terrainAttemptReadbackBytes));
            maxDepthOut.write(
                reinterpret_cast<const char*>(maximumDepths),
                static_cast<std::streamsize>(
                    m_terrainAttemptReadbackBytes));
            for (uint32_t ownerIndex = 0u;
                 ownerIndex < kTerrainSparseOwnerCount;
                 ++ownerIndex) {
                ownerMinDepthOut[ownerIndex].write(
                    reinterpret_cast<const char*>(
                        ownerMinimumDepths[ownerIndex]),
                    static_cast<std::streamsize>(
                        m_terrainAttemptReadbackBytes));
                ownerMaxDepthOut[ownerIndex].write(
                    reinterpret_cast<const char*>(
                        ownerMaximumDepths[ownerIndex]),
                    static_cast<std::streamsize>(
                        m_terrainAttemptReadbackBytes));
            }
            TerrainOracleBinaryHeader oracleHeader;
            oracleHeader.recordCount =
                static_cast<uint32_t>(terrainOracleRecords.size());
            oracleHeader.width = m_width;
            oracleHeader.height = m_height;
            oracleHeader.frame = slot.frame;
            oracleHeader.worldSeed = slot.camera.worldSeed;
            oracleOut.write(
                reinterpret_cast<const char*>(&oracleHeader),
                sizeof(oracleHeader));
            if (!terrainOracleRecords.empty()) {
                oracleOut.write(
                    reinterpret_cast<const char*>(
                        terrainOracleRecords.data()),
                    static_cast<std::streamsize>(
                        terrainOracleRecords.size() *
                        sizeof(TerrainOracleBinaryRecord)));
            }
            rawWriteOk =
                static_cast<bool>(ownerOut) &&
                static_cast<bool>(depthOut) &&
                static_cast<bool>(exactRepairDistanceOut) &&
                static_cast<bool>(cpuHeightProbeOut) &&
                static_cast<bool>(gpuHeightProbeOut) &&
                static_cast<bool>(attemptOut) &&
                static_cast<bool>(minDepthOut) &&
                static_cast<bool>(maxDepthOut) &&
                std::all_of(
                    ownerMinDepthOut.begin(),
                    ownerMinDepthOut.end(),
                    [](const std::ofstream& out) {
                        return static_cast<bool>(out);
                    }) &&
                std::all_of(
                    ownerMaxDepthOut.begin(),
                    ownerMaxDepthOut.end(),
                    [](const std::ofstream& out) {
                        return static_cast<bool>(out);
                    }) &&
                static_cast<bool>(mainColorBeforeOut) &&
                static_cast<bool>(mainColorAfterOut) &&
                static_cast<bool>(mainDepthBeforeOut) &&
                static_cast<bool>(mainDepthAfterOut) &&
                static_cast<bool>(oracleOut);
        }
        ownerOut.close();
        depthOut.close();
        exactRepairDistanceOut.close();
        cpuHeightProbeOut.close();
        gpuHeightProbeOut.close();
        attemptOut.close();
        minDepthOut.close();
        maxDepthOut.close();
        for (std::ofstream& out : ownerMinDepthOut) {
            out.close();
        }
        for (std::ofstream& out : ownerMaxDepthOut) {
            out.close();
        }
        mainColorBeforeOut.close();
        mainColorAfterOut.close();
        mainDepthBeforeOut.close();
        mainDepthAfterOut.close();
        oracleOut.close();
        if (rawWriteOk) {
            std::ofstream metadataOut(
                metadataPath,
                std::ios::binary);
            metadataOut
                << std::setprecision(
                    std::numeric_limits<float>::max_digits10)
                << "{\n"
                << "  \"frame\": " << slot.frame << ",\n"
                << "  \"schemaVersion\": 7,\n"
                << "  \"width\": " << m_width << ",\n"
                << "  \"height\": " << m_height << ",\n"
                << "  \"ownerFormat\": \"uint32-le-row-major-top-down\",\n"
                << "  \"depthFormat\": \"float32-le-row-major-top-down\",\n"
                << "  \"attemptFormat\": "
                   "\"uint32-le-owner-and-producer-bitmask-row-major-top-down\",\n"
                << "  \"depthD24Format\": "
                   "\"uint32-le-d24-row-major-top-down\",\n"
                << "  \"mainColorFormat\": "
                   "\"rgba8-row-major-top-down\",\n"
                << "  \"mainDepthFormat\": "
                   "\"uint32-le-d24s8-row-major-top-down\",\n"
                << "  \"ownerIds\": {\"sky\": 0, \"farFallback\": 1, "
                   "\"midRay\": 2, \"midMesh\": 3, \"exact\": 4, "
                   "\"dag\": 5},\n"
                << "  \"owner\": \""
                << ownerPath.filename().string() << "\",\n"
                << "  \"depth\": \""
                << depthPath.filename().string() << "\",\n"
                << "  \"exactRepairDistance\": \""
                << exactRepairDistancePath.filename().string()
                << "\",\n"
                << "  \"heightProbeCpu\": \""
                << cpuHeightProbePath.filename().string()
                << "\",\n"
                << "  \"heightProbeGpu\": \""
                << gpuHeightProbePath.filename().string()
                << "\",\n"
                << "  \"heightProbeCount\": "
                << kTerrainHeightProbeCount << ",\n"
                << "  \"attempt\": \""
                << attemptPath.filename().string() << "\",\n"
                << "  \"minDepthD24\": \""
                << minDepthPath.filename().string() << "\",\n"
                << "  \"maxDepthD24\": \""
                << maxDepthPath.filename().string() << "\",\n"
                << "  \"owner3MinDepthD24\": \""
                << ownerMinDepthPaths[0].filename().string() << "\",\n"
                << "  \"owner3MaxDepthD24\": \""
                << ownerMaxDepthPaths[0].filename().string() << "\",\n"
                << "  \"owner4MinDepthD24\": \""
                << ownerMinDepthPaths[1].filename().string() << "\",\n"
                << "  \"owner4MaxDepthD24\": \""
                << ownerMaxDepthPaths[1].filename().string() << "\",\n"
                << "  \"mainColorBefore\": \""
                << mainColorBeforePath.filename().string() << "\",\n"
                << "  \"mainColorAfter\": \""
                << mainColorAfterPath.filename().string() << "\",\n"
                << "  \"mainDepthBefore\": \""
                << mainDepthBeforePath.filename().string() << "\",\n"
                << "  \"mainDepthAfter\": \""
                << mainDepthAfterPath.filename().string() << "\",\n"
                << "  \"oracle\": \""
                << oraclePath.filename().string() << "\",\n"
                << "  \"oracleGridWidth\": "
                << kTerrainOracleGridWidth << ",\n"
                << "  \"oracleGridHeight\": "
                << kTerrainOracleGridHeight << ",\n"
                << "  \"oracleDepthTolerance\": "
                << kTerrainOracleDepthTolerance << ",\n"
                << "  \"camera\": {\n"
                << "    \"position\": ["
                << slot.camera.posX << ", " << slot.camera.posY << ", "
                << slot.camera.posZ << "],\n"
                << "    \"forward\": ["
                << slot.camera.forwardX << ", " << slot.camera.forwardY
                << ", " << slot.camera.forwardZ << "],\n"
                << "    \"right\": ["
                << slot.camera.rightX << ", " << slot.camera.rightY
                << ", " << slot.camera.rightZ << "],\n"
                << "    \"up\": ["
                << slot.camera.upX << ", " << slot.camera.upY << ", "
                << slot.camera.upZ << "],\n"
                << "    \"fov\": " << slot.camera.fov << ",\n"
                << "    \"aspectRatio\": "
                << slot.camera.aspectRatio << ",\n"
                << "    \"horizon\": "
                << std::max({
                    1.0f,
                    slot.camera.raymarchMaxDistance,
                    slot.camera.midFieldEndDistance,
                    slot.camera.midFieldFarHandoffDistance,
                    slot.camera.surfaceRasterMaxDistance,
                    slot.camera.publicSurfaceRasterMaxDistance,
                }) << ",\n"
                << "    \"worldSeed\": "
                << slot.camera.worldSeed << "\n"
                << "  },\n"
                << "  \"cameraFloatBits\": {\n"
                << "    \"position\": ["
                << std::bit_cast<uint32_t>(slot.camera.posX) << ", "
                << std::bit_cast<uint32_t>(slot.camera.posY) << ", "
                << std::bit_cast<uint32_t>(slot.camera.posZ) << "],\n"
                << "    \"forward\": ["
                << std::bit_cast<uint32_t>(slot.camera.forwardX) << ", "
                << std::bit_cast<uint32_t>(slot.camera.forwardY) << ", "
                << std::bit_cast<uint32_t>(slot.camera.forwardZ) << "],\n"
                << "    \"right\": ["
                << std::bit_cast<uint32_t>(slot.camera.rightX) << ", "
                << std::bit_cast<uint32_t>(slot.camera.rightY) << ", "
                << std::bit_cast<uint32_t>(slot.camera.rightZ) << "],\n"
                << "    \"up\": ["
                << std::bit_cast<uint32_t>(slot.camera.upX) << ", "
                << std::bit_cast<uint32_t>(slot.camera.upY) << ", "
                << std::bit_cast<uint32_t>(slot.camera.upZ) << "],\n"
                << "    \"fov\": "
                << std::bit_cast<uint32_t>(slot.camera.fov) << ",\n"
                << "    \"aspectRatio\": "
                << std::bit_cast<uint32_t>(slot.camera.aspectRatio) << ",\n"
                << "    \"horizon\": "
                << std::bit_cast<uint32_t>(
                    std::max({
                        1.0f,
                        slot.camera.raymarchMaxDistance,
                        slot.camera.midFieldEndDistance,
                        slot.camera.midFieldFarHandoffDistance,
                        slot.camera.surfaceRasterMaxDistance,
                        slot.camera.publicSurfaceRasterMaxDistance,
                    }))
                << "\n"
                << "  }\n"
                << "}\n";
            rawWriteOk = static_cast<bool>(metadataOut);
        }
        const uint64_t rawBytes =
            static_cast<uint64_t>(m_width) *
            static_cast<uint64_t>(m_height) *
            sizeof(float);
        if (rawWriteOk) {
            spdlog::info(
                "TERRAIN_EVIDENCE_RAW frame={} status=ok width={} "
                "height={} bytesPerFile={} owner={} depth={} "
                "exactRepairDistance={} metadata={}",
                slot.frame,
                m_width,
                m_height,
                rawBytes,
                ownerPath.string(),
                depthPath.string(),
                exactRepairDistancePath.string(),
                metadataPath.string());
        } else {
            spdlog::error(
                "TERRAIN_EVIDENCE_RAW frame={} status=error directory={} "
                "createDirError={}",
                slot.frame,
                m_config.debugTerrainEvidenceRawDir.string(),
                createDirError.message());
        }
    }

    if (backgroundEquivalenceExpected) {
        spdlog::info(
            "RAYMARCH_BACKGROUND_EQUIVALENCE frame={} width={} height={} "
            "changedBytes={} faultColor={}",
            slot.frame,
            m_backgroundPassWidth,
            m_backgroundPassHeight,
            backgroundChangedBytes,
            m_config.debugRaymarchBackgroundEquivalenceFaultColor ? 1u : 0u);
        if (slot.rawRequested) {
            std::ostringstream frameName;
            frameName << std::setw(4) << std::setfill('0') << slot.frame;
            const std::string frameText = frameName.str();
            const std::filesystem::path monolithPath =
                m_config.debugTerrainEvidenceRawDir /
                ("raymarch_background_monolith_frame_" +
                 frameText + ".rgba8");
            const std::filesystem::path candidatePath =
                m_config.debugTerrainEvidenceRawDir /
                ("raymarch_background_candidate_frame_" +
                 frameText + ".rgba8");
            std::ofstream monolithOut(monolithPath, std::ios::binary);
            std::ofstream candidateOut(candidatePath, std::ios::binary);
            const uint32_t backgroundRowPitch =
                m_backgroundEquivalenceReadbackFootprint.Footprint.RowPitch;
            const std::streamsize rowBytes =
                static_cast<std::streamsize>(
                    static_cast<uint64_t>(m_backgroundPassWidth) * 4u);
            for (uint32_t y = 0u;
                 y < m_backgroundPassHeight &&
                 monolithOut && candidateOut;
                 ++y) {
                monolithOut.write(
                    reinterpret_cast<const char*>(
                        backgroundMonolithBytes +
                        static_cast<size_t>(y) * backgroundRowPitch),
                    rowBytes);
                candidateOut.write(
                    reinterpret_cast<const char*>(
                        backgroundCandidateBytes +
                        static_cast<size_t>(y) * backgroundRowPitch),
                    rowBytes);
            }
            if (!monolithOut || !candidateOut) {
                spdlog::error(
                    "RAYMARCH_BACKGROUND_EQUIVALENCE_RAW frame={} status=error",
                    slot.frame);
            } else {
                spdlog::info(
                    "RAYMARCH_BACKGROUND_EQUIVALENCE_RAW frame={} status=ok "
                    "monolith={} candidate={}",
                    slot.frame,
                    monolithPath.string(),
                    candidatePath.string());
            }
            const std::filesystem::path finalMonolithColorPath =
                m_config.debugTerrainEvidenceRawDir /
                ("raymarch_final_monolith_color_frame_" +
                 frameText + ".rgba8");
            const std::filesystem::path finalCandidateColorPath =
                m_config.debugTerrainEvidenceRawDir /
                ("raymarch_final_candidate_color_frame_" +
                 frameText + ".rgba8");
            const std::filesystem::path finalMonolithDepthPath =
                m_config.debugTerrainEvidenceRawDir /
                ("raymarch_final_monolith_depth_frame_" +
                 frameText + ".u32");
            const std::filesystem::path finalCandidateDepthPath =
                m_config.debugTerrainEvidenceRawDir /
                ("raymarch_final_candidate_depth_frame_" +
                 frameText + ".u32");
            std::ofstream finalMonolithColorOut(
                finalMonolithColorPath,
                std::ios::binary);
            std::ofstream finalCandidateColorOut(
                finalCandidateColorPath,
                std::ios::binary);
            std::ofstream finalMonolithDepthOut(
                finalMonolithDepthPath,
                std::ios::binary);
            std::ofstream finalCandidateDepthOut(
                finalCandidateDepthPath,
                std::ios::binary);
            const uint32_t finalColorRowPitch =
                m_backgroundFinalColorReadbackFootprint.Footprint.RowPitch;
            const uint32_t finalDepthRowPitch =
                m_backgroundFinalDepthReadbackFootprint.Footprint.RowPitch;
            const std::streamsize finalRowBytes =
                static_cast<std::streamsize>(
                    static_cast<uint64_t>(m_width) * 4u);
            for (uint32_t y = 0u;
                 y < m_height &&
                 finalMonolithColorOut &&
                 finalCandidateColorOut &&
                 finalMonolithDepthOut &&
                 finalCandidateDepthOut;
                 ++y) {
                finalMonolithColorOut.write(
                    reinterpret_cast<const char*>(
                        finalMonolithColorBytes +
                        static_cast<size_t>(y) * finalColorRowPitch),
                    finalRowBytes);
                finalCandidateColorOut.write(
                    reinterpret_cast<const char*>(
                        finalCandidateColorBytes +
                        static_cast<size_t>(y) * finalColorRowPitch),
                    finalRowBytes);
                finalMonolithDepthOut.write(
                    reinterpret_cast<const char*>(
                        finalMonolithDepthBytes +
                        static_cast<size_t>(y) * finalDepthRowPitch),
                    finalRowBytes);
                finalCandidateDepthOut.write(
                    reinterpret_cast<const char*>(
                        finalCandidateDepthBytes +
                        static_cast<size_t>(y) * finalDepthRowPitch),
                    finalRowBytes);
            }
            if (!finalMonolithColorOut ||
                !finalCandidateColorOut ||
                !finalMonolithDepthOut ||
                !finalCandidateDepthOut) {
                spdlog::error(
                    "RAYMARCH_BACKGROUND_FINAL_EQUIVALENCE_RAW "
                    "frame={} status=error",
                    slot.frame);
            } else {
                spdlog::info(
                    "RAYMARCH_BACKGROUND_FINAL_EQUIVALENCE_RAW "
                    "frame={} status=ok",
                    slot.frame);
            }
        }
        spdlog::info(
            "RAYMARCH_BACKGROUND_FINAL_EQUIVALENCE frame={} "
            "width={} height={} colorChangedBytes={} "
            "depthChangedBytes={} faultColor={} faultDepth={}",
            slot.frame,
            m_width,
            m_height,
            finalColorChangedBytes,
            finalDepthChangedBytes,
            m_config.debugRaymarchFinalEquivalenceFaultColor ? 1u : 0u,
            m_config.debugRaymarchFinalEquivalenceFaultDepth ? 1u : 0u);
    }

    const D3D12_RANGE noWrite{0, 0};
    ID3D12Resource* mappedResources[] = {
        slot.owner.Get(),
        slot.depth.Get(),
        slot.exactRepairDistance.Get(),
        slot.exactHeightProbes.Get(),
        slot.attempt.Get(),
        slot.minDepthD24.Get(),
        slot.maxDepthD24.Get(),
        slot.ownerMinDepthD24[0].Get(),
        slot.ownerMaxDepthD24[0].Get(),
        slot.ownerMinDepthD24[1].Get(),
        slot.ownerMaxDepthD24[1].Get(),
        slot.mainColorBefore.Get(),
        slot.mainColorAfter.Get(),
        slot.mainDepthBefore.Get(),
        slot.mainDepthAfter.Get(),
        slot.backgroundMonolith.Get(),
        slot.backgroundCandidate.Get(),
        slot.finalMonolithColor.Get(),
        slot.finalCandidateColor.Get(),
        slot.finalMonolithDepth.Get(),
        slot.finalCandidateDepth.Get()
    };
    for (ID3D12Resource* resource : mappedResources) {
        if (resource) {
            resource->Unmap(0, &noWrite);
        }
    }
    spdlog::info(
        "TERRAIN_EVIDENCE frame={} width={} height={} sky={} farFallback={} "
        "midRay={} midMesh={} exact={} dag={} invalidOwner={} invalidDepth={} "
        "ownedDepthMissing={}",
        slot.frame,
        m_width,
        m_height,
        ownerHistogram[0],
        ownerHistogram[1],
        ownerHistogram[2],
        ownerHistogram[3],
        ownerHistogram[4],
        ownerHistogram[5],
        invalidOwnerPixels,
        invalidDepthPixels,
        ownedDepthMissingPixels);
    spdlog::info(
        "TERRAIN_ATTEMPT_EVIDENCE frame={} none={} single={} overlap={} "
        "overlapDepthConflict={} selectedNotAttempted={} "
        "selectedDepthOutsideAttemptRange={} attemptedButUnowned={} "
        "invalid={}",
        slot.frame,
        attemptNonePixels,
        attemptSinglePixels,
        attemptOverlapPixels,
        overlapDepthConflictPixels,
        selectedNotAttemptedPixels,
        selectedDepthOutsideAttemptRangePixels,
        attemptedButUnownedPixels,
        invalidAttemptPixels);
    spdlog::info(
        "TERRAIN_EVIDENCE_OBSERVER frame={} draws={} "
        "colorChangedPixels={} depthChangedPixels={}",
        slot.frame,
        slot.observerDraws,
        mainColorChangedPixels,
        mainDepthChangedPixels);
    if (!terrainOracleRecords.empty()) {
        spdlog::info(
            "TERRAIN_PROCEDURAL_COVERAGE frame={} samples={} "
            "expectedTerrain={} expectedSky={} invalid={} ownerGaps={} "
            "depthMissing={} depthMismatch={} depthTolerance={}",
            slot.frame,
            terrainOracleRecords.size(),
            oracleExpectedTerrain,
            oracleExpectedSky,
            oracleInvalid,
            oracleOwnerGaps,
            oracleDepthMissing,
            oracleDepthMismatch,
            kTerrainOracleDepthTolerance);
    }
    slot.pending = false;
    slot.rawRequested = false;
    slot.observerDraws = 0u;
    slot.camera = {};
}

void Renderer::RetireAllTerrainEvidenceReadbacks() {
    if (!m_config.debugTerrainEvidence) {
        return;
    }
    for (uint32_t frameIndex = 0u;
         frameIndex < VENPOD::Window::BUFFER_COUNT;
         ++frameIndex) {
        RetireTerrainEvidence(frameIndex);
    }
    LogTerrainEvidenceValidationSummary(
        m_device ? m_device->GetDevice() : nullptr);
}

void Renderer::RenderQueuedTerrainEvidenceObservers(
    ID3D12GraphicsCommandList* cmdList)
{
    if (!cmdList ||
        !m_config.debugTerrainEvidence ||
        m_terrainSparseObservations.empty() ||
        !m_window ||
        !m_depthBuffer ||
        !m_terrainMainColorBefore ||
        !m_terrainMainColorAfter ||
        !m_terrainMainDepthBefore ||
        !m_terrainMainDepthAfter ||
        !m_terrainEvidenceDsv.IsValid() ||
        m_sparseSurfaceTerrainWinnerPipeline.GetPSO() == nullptr ||
        m_sparseSurfaceTerrainUnderlayWinnerPipeline.GetPSO() == nullptr ||
        m_sparseSurfaceTerrainAttemptPipeline.GetPSO() == nullptr) {
        return;
    }
    ID3D12Resource* backBuffer =
        m_window->GetBackBuffer(m_currentFrameIndex);
    if (!backBuffer) {
        return;
    }

    auto snapshotMain = [&](
        ID3D12Resource* colorDestination,
        ID3D12Resource* depthDestination) {
        D3D12_RESOURCE_BARRIER toCopy[] = {
            CD3DX12_RESOURCE_BARRIER::Transition(
                backBuffer,
                D3D12_RESOURCE_STATE_RENDER_TARGET,
                D3D12_RESOURCE_STATE_COPY_SOURCE),
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_depthBuffer.Get(),
                D3D12_RESOURCE_STATE_DEPTH_WRITE,
                D3D12_RESOURCE_STATE_COPY_SOURCE)
        };
        cmdList->ResourceBarrier(2u, toCopy);
        cmdList->CopyResource(colorDestination, backBuffer);
        cmdList->CopyResource(depthDestination, m_depthBuffer.Get());
        D3D12_RESOURCE_BARRIER restore[] = {
            CD3DX12_RESOURCE_BARRIER::Transition(
                backBuffer,
                D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_RENDER_TARGET),
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_depthBuffer.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_DEPTH_WRITE)
        };
        cmdList->ResourceBarrier(2u, restore);
    };
    snapshotMain(
        m_terrainMainColorBefore.Get(),
        m_terrainMainDepthBefore.Get());

    if (m_config.debugTerrainEvidenceFaultObserverMutation) {
        const D3D12_RECT faultRect{0, 0, 1, 1};
        const float faultColor[4] = {1.0f, 0.0f, 1.0f, 1.0f};
        cmdList->ClearRenderTargetView(
            m_rtvHandles[m_currentFrameIndex].cpu,
            faultColor,
            1u,
            &faultRect);
        cmdList->ClearDepthStencilView(
            m_dsvHandle.cpu,
            D3D12_CLEAR_FLAG_DEPTH,
            0.5f,
            0u,
            1u,
            &faultRect);
    }

    ID3D12DescriptorHeap* heaps[] = {
        m_heapManager.GetShaderVisibleCbvSrvUavHeap()
    };
    cmdList->SetDescriptorHeaps(1u, heaps);
    SetViewportAndScissor(cmdList, m_width, m_height);

    auto bindObservation = [&](
        const TerrainSparseObservation& observation,
        bool bindAttemptUavs) {
        cmdList->SetGraphicsRootConstantBufferView(
            0,
            observation.constantsGpuAddress);
        cmdList->SetGraphicsRootDescriptorTable(
            1,
            observation.surfaceFacesSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            2,
            observation.materialPaletteSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            3,
            m_dummyRenderOwnershipUAV.GetShaderVisibleUAV().gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            4,
            observation.surfaceRecordsSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            5,
            observation.surfaceClustersSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            6,
            observation.sparseBrickPoolSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            7,
            observation.sparsePageTableSRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            8,
            observation.sparseOccupancySRV.gpu);
        cmdList->SetGraphicsRootDescriptorTable(
            9,
            observation.sparsePageGenerationSRV.gpu);
        if (bindAttemptUavs) {
            cmdList->SetGraphicsRootDescriptorTable(
                10,
                m_terrainAttemptMask.GetShaderVisibleUAV().gpu);
            cmdList->SetGraphicsRootDescriptorTable(
                11,
                m_terrainAttemptMinDepthD24.
                    GetShaderVisibleUAV().gpu);
            cmdList->SetGraphicsRootDescriptorTable(
                12,
                m_terrainAttemptMaxDepthD24.
                    GetShaderVisibleUAV().gpu);
            for (uint32_t ownerIndex = 0u;
                 ownerIndex < kTerrainSparseOwnerCount;
                 ++ownerIndex) {
                cmdList->SetGraphicsRootDescriptorTable(
                    13u + ownerIndex * 2u,
                    m_terrainAttemptOwnerMinDepthD24[ownerIndex].
                        GetShaderVisibleUAV().gpu);
                cmdList->SetGraphicsRootDescriptorTable(
                    14u + ownerIndex * 2u,
                    m_terrainAttemptOwnerMaxDepthD24[ownerIndex].
                        GetShaderVisibleUAV().gpu);
            }
        }
        cmdList->IASetVertexBuffers(
            0u,
            1u,
            &observation.vertexView);
        cmdList->IASetIndexBuffer(&observation.indexView);
    };
    auto drawObservation = [&](
        const TerrainSparseObservation& observation) {
        if (observation.indirectDrawArgs &&
            observation.indirectDrawCommandCount > 0u &&
            m_sparseSurfaceDrawSignature) {
            cmdList->ExecuteIndirect(
                m_sparseSurfaceDrawSignature.Get(),
                observation.indirectDrawCommandCount,
                observation.indirectDrawArgs,
                0u,
                observation.indirectDrawCount,
                0u);
        } else {
            cmdList->DrawIndexedInstanced(
                observation.drawableFaceCount * 6u,
                1u,
                0u,
                0,
                0u);
        }
        ++m_terrainObserverDrawsThisFrame;
    };

    D3D12_CPU_DESCRIPTOR_HANDLE winnerRtvs[] = {
        m_terrainEvidenceOwnerRtv.cpu,
        m_terrainEvidenceDepthRtv.cpu
    };
    cmdList->OMSetRenderTargets(
        2u,
        winnerRtvs,
        FALSE,
        &m_terrainEvidenceDsv.cpu);
    for (const TerrainSparseObservation& observation :
         m_terrainSparseObservations) {
        DX12GraphicsPipeline& pipeline =
            observation.ownerId == 3u
                ? m_sparseSurfaceTerrainUnderlayWinnerPipeline
                : m_sparseSurfaceTerrainWinnerPipeline;
        pipeline.Bind(cmdList);
        cmdList->OMSetStencilRef(1u);
        bindObservation(observation, false);
        drawObservation(observation);
    }

    cmdList->OMSetRenderTargets(0u, nullptr, FALSE, nullptr);
    m_sparseSurfaceTerrainAttemptPipeline.Bind(cmdList);
    for (const TerrainSparseObservation& observation :
         m_terrainSparseObservations) {
        bindObservation(observation, true);
        drawObservation(observation);
    }
    D3D12_RESOURCE_BARRIER attemptBarriers[
        3u + kTerrainSparseOwnerCount * 2u] = {};
    ID3D12Resource* attemptResources[] = {
        m_terrainAttemptMask.GetResource(),
        m_terrainAttemptMinDepthD24.GetResource(),
        m_terrainAttemptMaxDepthD24.GetResource(),
        m_terrainAttemptOwnerMinDepthD24[0].GetResource(),
        m_terrainAttemptOwnerMaxDepthD24[0].GetResource(),
        m_terrainAttemptOwnerMinDepthD24[1].GetResource(),
        m_terrainAttemptOwnerMaxDepthD24[1].GetResource()
    };
    for (uint32_t index = 0u;
         index < std::size(attemptResources);
         ++index) {
        attemptBarriers[index].Type =
            D3D12_RESOURCE_BARRIER_TYPE_UAV;
        attemptBarriers[index].UAV.pResource =
            attemptResources[index];
    }
    cmdList->ResourceBarrier(
        static_cast<UINT>(std::size(attemptBarriers)),
        attemptBarriers);

    snapshotMain(
        m_terrainMainColorAfter.Get(),
        m_terrainMainDepthAfter.Get());
    SetMainRenderTarget(cmdList);
}

void Renderer::QueueTerrainEvidenceReadback(
    ID3D12GraphicsCommandList* cmdList,
    uint32_t frameNumber,
    const CameraParams& camera)
{
    if (!cmdList ||
        !m_config.debugTerrainEvidence ||
        m_currentFrameIndex >= VENPOD::Window::BUFFER_COUNT ||
        !m_terrainEvidenceOwner ||
        !m_terrainEvidenceDepth ||
        !m_exactTerrainRepairDistance ||
        !m_exactTerrainHeightProbes.GetResource() ||
        !m_terrainMainColorBefore ||
        !m_terrainMainColorAfter ||
        !m_terrainMainDepthBefore ||
        !m_terrainMainDepthAfter) {
        return;
    }
    spdlog::info(
        "TERRAIN_EVIDENCE_QUEUE frame={} slot={}",
        frameNumber,
        m_currentFrameIndex);
    const bool backgroundEquivalenceQueued =
        m_config.debugRaymarchBackgroundEquivalence &&
        m_backgroundEquivalenceMonolith &&
        m_backgroundEquivalenceCandidate &&
        m_backgroundFinalMonolithColor &&
        m_backgroundFinalCandidateColor &&
        m_backgroundFinalMonolithDepth &&
        m_backgroundFinalCandidateDepth &&
        m_backgroundEquivalenceReadbackBytes > 0u;
    auto resetBackgroundEquivalenceSnapshots = [&]() {
        if (!backgroundEquivalenceQueued) {
            return;
        }
        D3D12_RESOURCE_BARRIER barriers[] = {
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundEquivalenceMonolith.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_COPY_DEST),
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundEquivalenceCandidate.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_COPY_DEST),
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundFinalMonolithColor.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_COPY_DEST),
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundFinalCandidateColor.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_COPY_DEST),
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundFinalMonolithDepth.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_COPY_DEST),
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_backgroundFinalCandidateDepth.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_COPY_DEST)
        };
        cmdList->ResourceBarrier(6u, barriers);
    };
    if (frameNumber ==
        m_config.debugTerrainEvidenceDropReadbackFrame) {
        spdlog::warn(
            "TERRAIN_EVIDENCE_SKIP frame={} reason=injected-drop",
            frameNumber);
        resetBackgroundEquivalenceSnapshots();
        return;
    }
    TerrainEvidenceReadbackSlot& slot =
        m_terrainEvidenceReadbacks[m_currentFrameIndex];
    if (slot.pending) {
        spdlog::error(
            "TERRAIN_EVIDENCE_SKIP frame={} reason=readback-slot-busy "
            "slot={} pendingFrame={}",
            frameNumber,
            m_currentFrameIndex,
            slot.frame);
        resetBackgroundEquivalenceSnapshots();
        return;
    }
    if (!slot.exactRepairDistance || !slot.exactHeightProbes) {
        spdlog::error(
            "TERRAIN_EVIDENCE_SKIP frame={} "
            "reason=missing-exact-repair-readback slot={}",
            frameNumber,
            m_currentFrameIndex);
        resetBackgroundEquivalenceSnapshots();
        return;
    }

    if (m_exactTerrainRepairDistanceState !=
        D3D12_RESOURCE_STATE_COPY_SOURCE) {
        auto exactRepairToCopy =
            CD3DX12_RESOURCE_BARRIER::Transition(
                m_exactTerrainRepairDistance.Get(),
                m_exactTerrainRepairDistanceState,
                D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmdList->ResourceBarrier(1u, &exactRepairToCopy);
        m_exactTerrainRepairDistanceState =
            D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    m_exactTerrainHeightProbes.TransitionTo(
        cmdList,
        D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_RESOURCE_BARRIER toCopy[] = {
        CD3DX12_RESOURCE_BARRIER::Transition(
            m_terrainEvidenceOwner.Get(),
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_COPY_SOURCE),
        CD3DX12_RESOURCE_BARRIER::Transition(
            m_terrainEvidenceDepth.Get(),
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_COPY_SOURCE),
        CD3DX12_RESOURCE_BARRIER::Transition(
            m_terrainMainColorBefore.Get(),
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_COPY_SOURCE),
        CD3DX12_RESOURCE_BARRIER::Transition(
            m_terrainMainColorAfter.Get(),
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_COPY_SOURCE),
        CD3DX12_RESOURCE_BARRIER::Transition(
            m_terrainMainDepthBefore.Get(),
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_COPY_SOURCE),
        CD3DX12_RESOURCE_BARRIER::Transition(
            m_terrainMainDepthAfter.Get(),
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_COPY_SOURCE)
    };
    cmdList->ResourceBarrier(6u, toCopy);
    m_terrainAttemptMask.TransitionTo(
        cmdList,
        D3D12_RESOURCE_STATE_COPY_SOURCE);
    m_terrainAttemptMinDepthD24.TransitionTo(
        cmdList,
        D3D12_RESOURCE_STATE_COPY_SOURCE);
    m_terrainAttemptMaxDepthD24.TransitionTo(
        cmdList,
        D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (uint32_t ownerIndex = 0u;
         ownerIndex < kTerrainSparseOwnerCount;
         ++ownerIndex) {
        m_terrainAttemptOwnerMinDepthD24[ownerIndex].TransitionTo(
            cmdList,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        m_terrainAttemptOwnerMaxDepthD24[ownerIndex].TransitionTo(
            cmdList,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
    }
    D3D12_TEXTURE_COPY_LOCATION ownerDst = {};
    ownerDst.pResource = slot.owner.Get();
    ownerDst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    ownerDst.PlacedFootprint = m_terrainEvidenceReadbackFootprint;
    D3D12_TEXTURE_COPY_LOCATION depthDst = ownerDst;
    depthDst.pResource = slot.depth.Get();
    depthDst.PlacedFootprint =
        m_terrainEvidenceDepthReadbackFootprint;
    D3D12_TEXTURE_COPY_LOCATION ownerSrc = {};
    ownerSrc.pResource = m_terrainEvidenceOwner.Get();
    ownerSrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    ownerSrc.SubresourceIndex = 0u;
    D3D12_TEXTURE_COPY_LOCATION depthSrc = ownerSrc;
    depthSrc.pResource = m_terrainEvidenceDepth.Get();
    cmdList->CopyTextureRegion(
        &ownerDst,
        0,
        0,
        0,
        &ownerSrc,
        nullptr);
    cmdList->CopyTextureRegion(
        &depthDst,
        0,
        0,
        0,
        &depthSrc,
        nullptr);
    auto copyTextureToReadback = [&](
        ID3D12Resource* source,
        ID3D12Resource* destination,
        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint) {
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = destination;
        dst.Type =
            D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = footprint;
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = source;
        src.Type =
            D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0u;
        cmdList->CopyTextureRegion(
            &dst,
            0u,
            0u,
            0u,
            &src,
            nullptr);
    };
    copyTextureToReadback(
        m_exactTerrainRepairDistance.Get(),
        slot.exactRepairDistance.Get(),
        m_terrainEvidenceDepthReadbackFootprint);
    cmdList->CopyBufferRegion(
        slot.exactHeightProbes.Get(),
        0u,
        m_exactTerrainHeightProbes.GetResource(),
        0u,
        m_exactTerrainHeightProbeBytes);
    copyTextureToReadback(
        m_terrainMainColorBefore.Get(),
        slot.mainColorBefore.Get(),
        m_terrainMainColorReadbackFootprint);
    copyTextureToReadback(
        m_terrainMainColorAfter.Get(),
        slot.mainColorAfter.Get(),
        m_terrainMainColorReadbackFootprint);
    copyTextureToReadback(
        m_terrainMainDepthBefore.Get(),
        slot.mainDepthBefore.Get(),
        m_terrainMainDepthReadbackFootprint);
    copyTextureToReadback(
        m_terrainMainDepthAfter.Get(),
        slot.mainDepthAfter.Get(),
        m_terrainMainDepthReadbackFootprint);
    if (backgroundEquivalenceQueued &&
        slot.backgroundMonolith &&
        slot.backgroundCandidate &&
        slot.finalMonolithColor &&
        slot.finalCandidateColor &&
        slot.finalMonolithDepth &&
        slot.finalCandidateDepth) {
        if (m_config.debugRaymarchBackgroundEquivalenceFaultColor) {
            D3D12_RESOURCE_BARRIER toFaultCopy =
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_backgroundEquivalenceCandidate.Get(),
                    D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_COPY_DEST);
            cmdList->ResourceBarrier(1u, &toFaultCopy);
            D3D12_TEXTURE_COPY_LOCATION faultDestination = {};
            faultDestination.pResource =
                m_backgroundEquivalenceCandidate.Get();
            faultDestination.Type =
                D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            faultDestination.SubresourceIndex = 0u;
            D3D12_TEXTURE_COPY_LOCATION faultSource = {};
            faultSource.pResource =
                m_backgroundEquivalenceFaultUpload.Get();
            faultSource.Type =
                D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            faultSource.PlacedFootprint.Offset = 0u;
            faultSource.PlacedFootprint.Footprint.Format =
                DXGI_FORMAT_R8G8B8A8_UNORM;
            faultSource.PlacedFootprint.Footprint.Width = 1u;
            faultSource.PlacedFootprint.Footprint.Height = 1u;
            faultSource.PlacedFootprint.Footprint.Depth = 1u;
            faultSource.PlacedFootprint.Footprint.RowPitch =
                D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
            const D3D12_BOX faultSourceBox{
                0u, 0u, 0u, 1u, 1u, 1u
            };
            cmdList->CopyTextureRegion(
                &faultDestination,
                0u,
                0u,
                0u,
                &faultSource,
                &faultSourceBox);
            D3D12_RESOURCE_BARRIER fromFaultCopy =
                CD3DX12_RESOURCE_BARRIER::Transition(
                    m_backgroundEquivalenceCandidate.Get(),
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    D3D12_RESOURCE_STATE_COPY_SOURCE);
            cmdList->ResourceBarrier(1u, &fromFaultCopy);
        }
        copyTextureToReadback(
            m_backgroundEquivalenceMonolith.Get(),
            slot.backgroundMonolith.Get(),
            m_backgroundEquivalenceReadbackFootprint);
        copyTextureToReadback(
            m_backgroundEquivalenceCandidate.Get(),
            slot.backgroundCandidate.Get(),
            m_backgroundEquivalenceReadbackFootprint);
        copyTextureToReadback(
            m_backgroundFinalMonolithColor.Get(),
            slot.finalMonolithColor.Get(),
            m_backgroundFinalColorReadbackFootprint);
        copyTextureToReadback(
            m_backgroundFinalCandidateColor.Get(),
            slot.finalCandidateColor.Get(),
            m_backgroundFinalColorReadbackFootprint);
        copyTextureToReadback(
            m_backgroundFinalMonolithDepth.Get(),
            slot.finalMonolithDepth.Get(),
            m_backgroundFinalDepthReadbackFootprint);
        copyTextureToReadback(
            m_backgroundFinalCandidateDepth.Get(),
            slot.finalCandidateDepth.Get(),
            m_backgroundFinalDepthReadbackFootprint);
    }
    cmdList->CopyBufferRegion(
        slot.attempt.Get(),
        0u,
        m_terrainAttemptMask.GetResource(),
        0u,
        m_terrainAttemptReadbackBytes);
    cmdList->CopyBufferRegion(
        slot.minDepthD24.Get(),
        0u,
        m_terrainAttemptMinDepthD24.GetResource(),
        0u,
        m_terrainAttemptReadbackBytes);
    cmdList->CopyBufferRegion(
        slot.maxDepthD24.Get(),
        0u,
        m_terrainAttemptMaxDepthD24.GetResource(),
        0u,
        m_terrainAttemptReadbackBytes);
    for (uint32_t ownerIndex = 0u;
         ownerIndex < kTerrainSparseOwnerCount;
         ++ownerIndex) {
        cmdList->CopyBufferRegion(
            slot.ownerMinDepthD24[ownerIndex].Get(),
            0u,
            m_terrainAttemptOwnerMinDepthD24[ownerIndex].GetResource(),
            0u,
            m_terrainAttemptReadbackBytes);
        cmdList->CopyBufferRegion(
            slot.ownerMaxDepthD24[ownerIndex].Get(),
            0u,
            m_terrainAttemptOwnerMaxDepthD24[ownerIndex].GetResource(),
            0u,
            m_terrainAttemptReadbackBytes);
    }
    D3D12_RESOURCE_BARRIER restore[] = {
        CD3DX12_RESOURCE_BARRIER::Transition(
            m_terrainEvidenceOwner.Get(),
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_RENDER_TARGET),
        CD3DX12_RESOURCE_BARRIER::Transition(
            m_terrainEvidenceDepth.Get(),
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_RENDER_TARGET),
        CD3DX12_RESOURCE_BARRIER::Transition(
            m_terrainMainColorBefore.Get(),
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_COPY_DEST),
        CD3DX12_RESOURCE_BARRIER::Transition(
            m_terrainMainColorAfter.Get(),
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_COPY_DEST),
        CD3DX12_RESOURCE_BARRIER::Transition(
            m_terrainMainDepthBefore.Get(),
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_COPY_DEST),
        CD3DX12_RESOURCE_BARRIER::Transition(
            m_terrainMainDepthAfter.Get(),
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_COPY_DEST)
    };
    cmdList->ResourceBarrier(6u, restore);
    auto exactRepairRestore =
        CD3DX12_RESOURCE_BARRIER::Transition(
            m_exactTerrainRepairDistance.Get(),
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    cmdList->ResourceBarrier(1u, &exactRepairRestore);
    m_exactTerrainRepairDistanceState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    m_exactTerrainHeightProbes.TransitionTo(
        cmdList,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_terrainAttemptMask.TransitionTo(
        cmdList,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_terrainAttemptMinDepthD24.TransitionTo(
        cmdList,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_terrainAttemptMaxDepthD24.TransitionTo(
        cmdList,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    for (uint32_t ownerIndex = 0u;
         ownerIndex < kTerrainSparseOwnerCount;
         ++ownerIndex) {
        m_terrainAttemptOwnerMinDepthD24[ownerIndex].TransitionTo(
            cmdList,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_terrainAttemptOwnerMaxDepthD24[ownerIndex].TransitionTo(
            cmdList,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    resetBackgroundEquivalenceSnapshots();

    slot.frame = frameNumber;
    slot.pending = true;
    slot.rawRequested = false;
    slot.observerDraws = m_terrainObserverDrawsThisFrame;
    slot.camera = camera;
    if (!m_config.debugTerrainEvidenceRawDir.empty() &&
        m_terrainEvidenceRawQueued <
            m_config.debugTerrainEvidenceRawCount &&
        frameNumber >=
            m_config.debugTerrainEvidenceRawStartFrame) {
        const uint32_t relative =
            frameNumber -
            m_config.debugTerrainEvidenceRawStartFrame;
        if ((relative %
             m_config.debugTerrainEvidenceRawIntervalFrames) == 0u) {
            slot.rawRequested = true;
            ++m_terrainEvidenceRawQueued;
        }
    }
}

void Renderer::DestroyMidMeshNearestOracleResources() {
    if (m_midMeshNearestOracleDsv.IsValid()) {
        m_heapManager.FreeDsv(m_midMeshNearestOracleDsv);
    }
    if (m_midMeshNearestOracleRtv.IsValid()) {
        m_heapManager.FreeRtv(m_midMeshNearestOracleRtv);
    }
    if (m_midMeshProductionDepthRtv.IsValid()) {
        m_heapManager.FreeRtv(m_midMeshProductionDepthRtv);
    }
    m_midMeshNearestOracleDepth.Reset();
    m_midMeshNearestOracleOutput.Reset();
    m_midMeshProductionDepthOutput.Reset();
    m_midMeshProductionBeforeOracleOutput.Reset();
    for (MidMeshNearestOracleReadbackSlot& slot :
         m_midMeshNearestOracleReadbacks) {
        slot = {};
    }
    m_midMeshNearestOracleReadbackFootprint = {};
    m_midMeshNearestOracleReadbackBytes = 0u;
    m_midMeshNearestOracleRawQueued = 0u;
}

Result<void> Renderer::CreateMidMeshNearestOracleResources() {
    DestroyMidMeshNearestOracleResources();
    if (!m_config.debugMidMeshNearestOracle) {
        return {};
    }
    if (!m_device || !m_device->GetDevice()) {
        return Error("D3D12 device is not initialized");
    }

    ID3D12Device* device = m_device->GetDevice();
    const uint32_t width = std::max(1u, m_width);
    const uint32_t height = std::max(1u, m_height);
    auto defaultHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);

    D3D12_CLEAR_VALUE depthClear = {};
    depthClear.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    depthClear.DepthStencil.Depth = 1.0f;
    depthClear.DepthStencil.Stencil = 0u;
    auto depthDesc = CD3DX12_RESOURCE_DESC::Tex2D(
        DXGI_FORMAT_D24_UNORM_S8_UINT,
        width,
        height,
        1,
        1,
        1,
        0,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    HRESULT hr = device->CreateCommittedResource(
        &defaultHeap,
        D3D12_HEAP_FLAG_NONE,
        &depthDesc,
        D3D12_RESOURCE_STATE_DEPTH_WRITE,
        &depthClear,
        IID_PPV_ARGS(&m_midMeshNearestOracleDepth));
    if (FAILED(hr)) {
        DestroyMidMeshNearestOracleResources();
        return Error(
            "Failed to create oracle D24S8 target: 0x{:08X}",
            static_cast<uint32_t>(hr));
    }
    m_midMeshNearestOracleDepth->SetName(L"MidMeshNearestOracleDepth");
    m_midMeshNearestOracleDsv = m_heapManager.AllocateDsv();
    if (!m_midMeshNearestOracleDsv.IsValid()) {
        DestroyMidMeshNearestOracleResources();
        return Error("Failed to allocate oracle DSV");
    }
    D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};
    dsvDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device->CreateDepthStencilView(
        m_midMeshNearestOracleDepth.Get(),
        &dsvDesc,
        m_midMeshNearestOracleDsv.cpu);

    D3D12_CLEAR_VALUE floatClear = {};
    floatClear.Format = DXGI_FORMAT_R32_FLOAT;
    floatClear.Color[0] = 1.0f;
    floatClear.Color[1] = 1.0f;
    floatClear.Color[2] = 1.0f;
    floatClear.Color[3] = 1.0f;
    auto outputDesc = CD3DX12_RESOURCE_DESC::Tex2D(
        DXGI_FORMAT_R32_FLOAT,
        width,
        height,
        1,
        1,
        1,
        0,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    auto createOutput = [&](ComPtr<ID3D12Resource>& resource, const wchar_t* name) {
        const HRESULT outputHr = device->CreateCommittedResource(
            &defaultHeap,
            D3D12_HEAP_FLAG_NONE,
            &outputDesc,
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            &floatClear,
            IID_PPV_ARGS(&resource));
        if (SUCCEEDED(outputHr)) {
            resource->SetName(name);
        }
        return outputHr;
    };
    hr = createOutput(
        m_midMeshNearestOracleOutput,
        L"MidMeshNearestOracleOutput");
    if (FAILED(hr)) {
        DestroyMidMeshNearestOracleResources();
        return Error(
            "Failed to create oracle R32 target: 0x{:08X}",
            static_cast<uint32_t>(hr));
    }
    hr = createOutput(
        m_midMeshProductionDepthOutput,
        L"MidMeshProductionDepthOutput");
    if (FAILED(hr)) {
        DestroyMidMeshNearestOracleResources();
        return Error(
            "Failed to create production R32 target: 0x{:08X}",
            static_cast<uint32_t>(hr));
    }
    hr = createOutput(
        m_midMeshProductionBeforeOracleOutput,
        L"MidMeshProductionBeforeOracleOutput");
    if (FAILED(hr)) {
        DestroyMidMeshNearestOracleResources();
        return Error(
            "Failed to create production-before-observer R32 target: 0x{:08X}",
            static_cast<uint32_t>(hr));
    }
    m_midMeshNearestOracleRtv = m_heapManager.AllocateRtv();
    m_midMeshProductionDepthRtv = m_heapManager.AllocateRtv();
    if (!m_midMeshNearestOracleRtv.IsValid() ||
        !m_midMeshProductionDepthRtv.IsValid()) {
        DestroyMidMeshNearestOracleResources();
        return Error("Failed to allocate nearest-oracle RTVs");
    }
    D3D12_RENDER_TARGET_VIEW_DESC rtvDesc = {};
    rtvDesc.Format = DXGI_FORMAT_R32_FLOAT;
    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device->CreateRenderTargetView(
        m_midMeshNearestOracleOutput.Get(),
        &rtvDesc,
        m_midMeshNearestOracleRtv.cpu);
    device->CreateRenderTargetView(
        m_midMeshProductionDepthOutput.Get(),
        &rtvDesc,
        m_midMeshProductionDepthRtv.cpu);

    UINT rows = 0u;
    UINT64 rowBytes = 0u;
    device->GetCopyableFootprints(
        &outputDesc,
        0,
        1,
        0,
        &m_midMeshNearestOracleReadbackFootprint,
        &rows,
        &rowBytes,
        &m_midMeshNearestOracleReadbackBytes);
    if (rows != height ||
        m_midMeshNearestOracleReadbackFootprint.Footprint.RowPitch == 0u ||
        m_midMeshNearestOracleReadbackBytes == 0u) {
        DestroyMidMeshNearestOracleResources();
        return Error("Invalid nearest-oracle readback footprint");
    }
    auto readbackHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
    auto readbackDesc = CD3DX12_RESOURCE_DESC::Buffer(
        m_midMeshNearestOracleReadbackBytes);
    for (uint32_t slotIndex = 0u;
         slotIndex < VENPOD::Window::BUFFER_COUNT;
         ++slotIndex) {
        MidMeshNearestOracleReadbackSlot& slot =
            m_midMeshNearestOracleReadbacks[slotIndex];
        hr = device->CreateCommittedResource(
            &readbackHeap,
            D3D12_HEAP_FLAG_NONE,
            &readbackDesc,
            D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,
            IID_PPV_ARGS(&slot.oracle));
        if (FAILED(hr)) {
            DestroyMidMeshNearestOracleResources();
            return Error(
                "Failed to create oracle readback {}: 0x{:08X}",
                slotIndex,
                static_cast<uint32_t>(hr));
        }
        hr = device->CreateCommittedResource(
            &readbackHeap,
            D3D12_HEAP_FLAG_NONE,
            &readbackDesc,
            D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,
            IID_PPV_ARGS(&slot.productionBeforeOracle));
        if (FAILED(hr)) {
            DestroyMidMeshNearestOracleResources();
            return Error(
                "Failed to create production-before-observer readback {}: 0x{:08X}",
                slotIndex,
                static_cast<uint32_t>(hr));
        }
        hr = device->CreateCommittedResource(
            &readbackHeap,
            D3D12_HEAP_FLAG_NONE,
            &readbackDesc,
            D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,
            IID_PPV_ARGS(&slot.production));
        if (FAILED(hr)) {
            DestroyMidMeshNearestOracleResources();
            return Error(
                "Failed to create production readback {}: 0x{:08X}",
                slotIndex,
                static_cast<uint32_t>(hr));
        }
    }
    spdlog::info(
        "Mid-mesh nearest oracle resources created: {}x{} rowPitch={} bytes={}",
        width,
        height,
        m_midMeshNearestOracleReadbackFootprint.Footprint.RowPitch,
        m_midMeshNearestOracleReadbackBytes);
    return {};
}

void Renderer::RetireMidMeshNearestOracle(uint32_t frameIndex) {
    if (!m_config.debugMidMeshNearestOracle ||
        frameIndex >= VENPOD::Window::BUFFER_COUNT) {
        return;
    }
    MidMeshNearestOracleReadbackSlot& slot =
        m_midMeshNearestOracleReadbacks[frameIndex];
    if (!slot.pending ||
        !slot.oracle ||
        !slot.production ||
        !slot.productionBeforeOracle) {
        return;
    }

    void* oracleMapped = nullptr;
    void* productionMapped = nullptr;
    void* productionBeforeOracleMapped = nullptr;
    const D3D12_RANGE readRange{
        0,
        static_cast<SIZE_T>(m_midMeshNearestOracleReadbackBytes)
    };
    const HRESULT oracleHr =
        slot.oracle->Map(0, &readRange, &oracleMapped);
    const HRESULT productionHr =
        slot.production->Map(0, &readRange, &productionMapped);
    const HRESULT productionBeforeOracleHr =
        slot.productionBeforeOracle->Map(
            0,
            &readRange,
            &productionBeforeOracleMapped);
    if (FAILED(oracleHr) || FAILED(productionHr) ||
        FAILED(productionBeforeOracleHr) ||
        !oracleMapped || !productionMapped ||
        !productionBeforeOracleMapped) {
        if (oracleMapped) {
            const D3D12_RANGE noWrite{0, 0};
            slot.oracle->Unmap(0, &noWrite);
        }
        if (productionMapped) {
            const D3D12_RANGE noWrite{0, 0};
            slot.production->Unmap(0, &noWrite);
        }
        if (productionBeforeOracleMapped) {
            const D3D12_RANGE noWrite{0, 0};
            slot.productionBeforeOracle->Unmap(0, &noWrite);
        }
        spdlog::error(
            "MIDMESH_NEAREST_ORACLE frame={} mapFailed oracle=0x{:08X} "
            "production=0x{:08X} productionBeforeObserver=0x{:08X}",
            slot.frame,
            static_cast<uint32_t>(oracleHr),
            static_cast<uint32_t>(productionHr),
            static_cast<uint32_t>(productionBeforeOracleHr));
        spdlog::error(
            "MIDMESH_NEAREST_ORACLE_SKIP frame={} reason=map-failed",
            slot.frame);
        slot.pending = false;
        slot.rawRequested = false;
        return;
    }

    constexpr uint32_t kD24Max = (1u << 24u) - 1u;
    auto quantizeD24 = [](float depth) {
        if (!std::isfinite(depth)) {
            return kD24Max;
        }
        return static_cast<uint32_t>(std::lround(
            std::clamp(depth, 0.0f, 1.0f) *
            static_cast<float>(kD24Max)));
    };
    uint64_t eligiblePixels = 0u;
    uint64_t shadedPixels = 0u;
    uint64_t missingPixels = 0u;
    uint64_t extraPixels = 0u;
    uint64_t depthMismatchPixels = 0u;
    uint64_t observerChangedPixels = 0u;
    const uint32_t rowPitch =
        m_midMeshNearestOracleReadbackFootprint.Footprint.RowPitch;
    const auto* oracleBytes = static_cast<const uint8_t*>(oracleMapped);
    const auto* productionBytes =
        static_cast<const uint8_t*>(productionMapped);
    const auto* productionBeforeOracleBytes =
        static_cast<const uint8_t*>(productionBeforeOracleMapped);
    for (uint32_t y = 0u; y < m_height; ++y) {
        const auto* oracleRow = reinterpret_cast<const float*>(
            oracleBytes + static_cast<size_t>(y) * rowPitch);
        const auto* productionRow = reinterpret_cast<const float*>(
            productionBytes + static_cast<size_t>(y) * rowPitch);
        const auto* productionBeforeOracleRow =
            reinterpret_cast<const float*>(
                productionBeforeOracleBytes +
                static_cast<size_t>(y) * rowPitch);
        for (uint32_t x = 0u; x < m_width; ++x) {
            const uint32_t oracleDepth = quantizeD24(oracleRow[x]);
            const uint32_t productionDepth =
                quantizeD24(productionRow[x]);
            const bool eligible = oracleDepth < kD24Max;
            const bool shaded = productionDepth < kD24Max;
            eligiblePixels += eligible ? 1u : 0u;
            shadedPixels += shaded ? 1u : 0u;
            missingPixels += eligible && !shaded ? 1u : 0u;
            extraPixels += !eligible && shaded ? 1u : 0u;
            if (eligible && shaded) {
                const uint32_t delta =
                    oracleDepth > productionDepth
                        ? oracleDepth - productionDepth
                        : productionDepth - oracleDepth;
                depthMismatchPixels += delta > 1u ? 1u : 0u;
            }
            observerChangedPixels +=
                std::memcmp(
                    &productionRow[x],
                    &productionBeforeOracleRow[x],
                    sizeof(float)) != 0
                    ? 1u
                    : 0u;
        }
    }
    if (slot.rawRequested) {
        std::error_code createDirError;
        std::filesystem::create_directories(
            m_config.debugMidMeshNearestOracleRawDir,
            createDirError);
        std::ostringstream frameName;
        frameName << std::setw(4) << std::setfill('0') << slot.frame;
        const std::string frameText = frameName.str();
        const std::filesystem::path oraclePath =
            m_config.debugMidMeshNearestOracleRawDir /
            ("oracle_depth_frame_" + frameText + ".f32");
        const std::filesystem::path productionPath =
            m_config.debugMidMeshNearestOracleRawDir /
            ("production_depth_frame_" + frameText + ".f32");
        const std::filesystem::path productionBeforeOraclePath =
            m_config.debugMidMeshNearestOracleRawDir /
            ("production_before_oracle_depth_frame_" + frameText + ".f32");
        const std::filesystem::path metadataPath =
            m_config.debugMidMeshNearestOracleRawDir /
            ("depth_frame_" + frameText + ".json");
        bool rawWriteOk = !createDirError;
        std::ofstream oracleOut;
        std::ofstream productionOut;
        std::ofstream productionBeforeOracleOut;
        if (rawWriteOk) {
            oracleOut.open(oraclePath, std::ios::binary);
            productionOut.open(productionPath, std::ios::binary);
            productionBeforeOracleOut.open(
                productionBeforeOraclePath,
                std::ios::binary);
            rawWriteOk = static_cast<bool>(oracleOut) &&
                static_cast<bool>(productionOut) &&
                static_cast<bool>(productionBeforeOracleOut);
        }
        if (rawWriteOk) {
            const std::streamsize contiguousRowBytes =
                static_cast<std::streamsize>(
                    static_cast<uint64_t>(m_width) * sizeof(float));
            for (uint32_t y = 0u; y < m_height; ++y) {
                oracleOut.write(
                    reinterpret_cast<const char*>(
                        oracleBytes + static_cast<size_t>(y) * rowPitch),
                    contiguousRowBytes);
                productionOut.write(
                    reinterpret_cast<const char*>(
                        productionBytes + static_cast<size_t>(y) * rowPitch),
                    contiguousRowBytes);
                productionBeforeOracleOut.write(
                    reinterpret_cast<const char*>(
                        productionBeforeOracleBytes +
                        static_cast<size_t>(y) * rowPitch),
                    contiguousRowBytes);
            }
            rawWriteOk = static_cast<bool>(oracleOut) &&
                static_cast<bool>(productionOut) &&
                static_cast<bool>(productionBeforeOracleOut);
        }
        oracleOut.close();
        productionOut.close();
        productionBeforeOracleOut.close();
        if (rawWriteOk) {
            std::ofstream metadataOut(metadataPath, std::ios::binary);
            metadataOut
                << "{\n"
                << "  \"frame\": " << slot.frame << ",\n"
                << "  \"width\": " << m_width << ",\n"
                << "  \"height\": " << m_height << ",\n"
                << "  \"format\": \"float32-le-row-major-top-down\",\n"
                << "  \"oracle\": \"" << oraclePath.filename().string() << "\",\n"
                << "  \"production\": \"" << productionPath.filename().string() << "\",\n"
                << "  \"productionBeforeOracle\": \""
                << productionBeforeOraclePath.filename().string() << "\"\n"
                << "}\n";
            rawWriteOk = static_cast<bool>(metadataOut);
        }
        const uint64_t rawBytes =
            static_cast<uint64_t>(m_width) *
            static_cast<uint64_t>(m_height) *
            sizeof(float);
        if (rawWriteOk) {
            spdlog::info(
                "MIDMESH_NEAREST_ORACLE_RAW frame={} status=ok width={} height={} bytesPerFile={} "
                "oracle={} production={} productionBeforeOracle={} metadata={}",
                slot.frame,
                m_width,
                m_height,
                rawBytes,
                oraclePath.string(),
                productionPath.string(),
                productionBeforeOraclePath.string(),
                metadataPath.string());
        } else {
            spdlog::error(
                "MIDMESH_NEAREST_ORACLE_RAW frame={} status=error directory={} createDirError={}",
                slot.frame,
                m_config.debugMidMeshNearestOracleRawDir.string(),
                createDirError.message());
        }
    }
    const D3D12_RANGE noWrite{0, 0};
    slot.oracle->Unmap(0, &noWrite);
    slot.production->Unmap(0, &noWrite);
    slot.productionBeforeOracle->Unmap(0, &noWrite);
    spdlog::info(
        "MIDMESH_NEAREST_ORACLE_OBSERVER frame={} order=post-production "
        "changedPixels={}",
        slot.frame,
        observerChangedPixels);
    const uint64_t violations =
        missingPixels + extraPixels + depthMismatchPixels;
    spdlog::info(
        "MIDMESH_NEAREST_ORACLE frame={} eligiblePixels={} shadedPixels={} "
        "missingPixels={} extraPixels={} depthMismatchPixels={} violations={}",
        slot.frame,
        eligiblePixels,
        shadedPixels,
        missingPixels,
        extraPixels,
        depthMismatchPixels,
        violations);
    slot.pending = false;
    slot.rawRequested = false;
}

void Renderer::RetireAllMidMeshNearestOracleReadbacks() {
    if (!m_config.debugMidMeshNearestOracle) {
        return;
    }
    for (uint32_t frameIndex = 0u;
         frameIndex < VENPOD::Window::BUFFER_COUNT;
         ++frameIndex) {
        RetireMidMeshNearestOracle(frameIndex);
    }
}

void Renderer::QueueMidMeshNearestOracleReadback(
    ID3D12GraphicsCommandList* cmdList,
    uint32_t frameNumber)
{
    if (!cmdList ||
        !m_config.debugMidMeshNearestOracle ||
        m_currentFrameIndex >= VENPOD::Window::BUFFER_COUNT ||
        !m_midMeshNearestOracleOutput ||
        !m_midMeshProductionDepthOutput ||
        !m_midMeshProductionBeforeOracleOutput) {
        return;
    }
    spdlog::info(
        "MIDMESH_NEAREST_ORACLE_QUEUE frame={} slot={}",
        frameNumber,
        m_currentFrameIndex);
    if (frameNumber ==
        m_config.debugMidMeshNearestOracleDropReadbackFrame) {
        spdlog::warn(
            "MIDMESH_NEAREST_ORACLE_SKIP frame={} reason=injected-drop",
            frameNumber);
        return;
    }
    MidMeshNearestOracleReadbackSlot& slot =
        m_midMeshNearestOracleReadbacks[m_currentFrameIndex];
    if (slot.pending ||
        !slot.oracle ||
        !slot.production ||
        !slot.productionBeforeOracle) {
        spdlog::warn(
            "MIDMESH_NEAREST_ORACLE frame={} readbackSlotBusy={}",
            frameNumber,
            m_currentFrameIndex);
        spdlog::warn(
            "MIDMESH_NEAREST_ORACLE_SKIP frame={} reason=readback-slot-busy slot={}",
            frameNumber,
            m_currentFrameIndex);
        return;
    }

    D3D12_TEXTURE_COPY_LOCATION destination = {};
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint =
        m_midMeshNearestOracleReadbackFootprint;
    D3D12_TEXTURE_COPY_LOCATION source = {};
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    source.SubresourceIndex = 0u;
    ID3D12Resource* outputs[] = {
        m_midMeshNearestOracleOutput.Get(),
        m_midMeshProductionDepthOutput.Get(),
        m_midMeshProductionBeforeOracleOutput.Get()
    };
    ID3D12Resource* readbacks[] = {
        slot.oracle.Get(),
        slot.production.Get(),
        slot.productionBeforeOracle.Get()
    };
    auto toCopy = CD3DX12_RESOURCE_BARRIER::Transition(
        outputs[0],
        D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_STATE_COPY_SOURCE);
    auto toCopyProduction = CD3DX12_RESOURCE_BARRIER::Transition(
        outputs[1],
        D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_STATE_COPY_SOURCE);
    auto toCopyProductionBeforeOracle =
        CD3DX12_RESOURCE_BARRIER::Transition(
            outputs[2],
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_RESOURCE_BARRIER toCopyBarriers[] = {
        toCopy,
        toCopyProduction,
        toCopyProductionBeforeOracle
    };
    cmdList->ResourceBarrier(3u, toCopyBarriers);
    for (uint32_t i = 0u; i < 3u; ++i) {
        destination.pResource = readbacks[i];
        source.pResource = outputs[i];
        cmdList->CopyTextureRegion(
            &destination,
            0u,
            0u,
            0u,
            &source,
            nullptr);
    }
    auto restoreOracle = CD3DX12_RESOURCE_BARRIER::Transition(
        outputs[0],
        D3D12_RESOURCE_STATE_COPY_SOURCE,
        D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto restoreProduction = CD3DX12_RESOURCE_BARRIER::Transition(
        outputs[1],
        D3D12_RESOURCE_STATE_COPY_SOURCE,
        D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto restoreProductionBeforeOracle =
        CD3DX12_RESOURCE_BARRIER::Transition(
            outputs[2],
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_RESOURCE_BARRIER restoreBarriers[] = {
        restoreOracle,
        restoreProduction,
        restoreProductionBeforeOracle
    };
    cmdList->ResourceBarrier(3u, restoreBarriers);
    slot.frame = frameNumber;
    slot.pending = true;
    slot.rawRequested = false;
    if (!m_config.debugMidMeshNearestOracleRawDir.empty() &&
        m_midMeshNearestOracleRawQueued <
            m_config.debugMidMeshNearestOracleRawCount &&
        frameNumber >=
            m_config.debugMidMeshNearestOracleRawStartFrame) {
        const uint32_t frameOffset =
            frameNumber -
            m_config.debugMidMeshNearestOracleRawStartFrame;
        if ((frameOffset %
             m_config.debugMidMeshNearestOracleRawIntervalFrames) == 0u) {
            slot.rawRequested = true;
            ++m_midMeshNearestOracleRawQueued;
        }
    }
}

void Renderer::DestroyBackgroundPassResources() {
    if (m_backgroundPassSrv.IsValid()) {
        m_heapManager.FreeShaderVisibleCbvSrvUav(m_backgroundPassSrv);
    }
    if (m_backgroundPassStagingSrv.IsValid()) {
        m_heapManager.FreeStagingCbvSrvUav(m_backgroundPassStagingSrv);
    }
    if (m_backgroundEquivalenceCandidateSrv.IsValid()) {
        m_heapManager.FreeShaderVisibleCbvSrvUav(
            m_backgroundEquivalenceCandidateSrv);
    }
    if (m_backgroundEquivalenceCandidateStagingSrv.IsValid()) {
        m_heapManager.FreeStagingCbvSrvUav(
            m_backgroundEquivalenceCandidateStagingSrv);
    }
    if (m_backgroundPassRtv.IsValid()) {
        m_heapManager.FreeRtv(m_backgroundPassRtv);
    }
    if (m_backgroundPassDsv.IsValid()) {
        m_heapManager.FreeDsv(m_backgroundPassDsv);
    }
    if (m_backgroundPassHistorySrv.IsValid()) {
        m_heapManager.FreeShaderVisibleCbvSrvUav(m_backgroundPassHistorySrv);
    }
    if (m_backgroundPassHistoryStagingSrv.IsValid()) {
        m_heapManager.FreeStagingCbvSrvUav(m_backgroundPassHistoryStagingSrv);
    }
    if (m_backgroundEvidenceOwnerSrv.IsValid()) {
        m_heapManager.FreeShaderVisibleCbvSrvUav(
            m_backgroundEvidenceOwnerSrv);
    }
    if (m_backgroundEvidenceOwnerStagingSrv.IsValid()) {
        m_heapManager.FreeStagingCbvSrvUav(
            m_backgroundEvidenceOwnerStagingSrv);
    }
    if (m_backgroundEvidenceDepthSrv.IsValid()) {
        m_heapManager.FreeShaderVisibleCbvSrvUav(
            m_backgroundEvidenceDepthSrv);
    }
    if (m_backgroundEvidenceDepthStagingSrv.IsValid()) {
        m_heapManager.FreeStagingCbvSrvUav(
            m_backgroundEvidenceDepthStagingSrv);
    }
    if (m_exactTerrainRepairDistanceSrv.IsValid()) {
        m_heapManager.FreeShaderVisibleCbvSrvUav(
            m_exactTerrainRepairDistanceSrv);
    }
    if (m_exactTerrainRepairDistanceStagingSrv.IsValid()) {
        m_heapManager.FreeStagingCbvSrvUav(
            m_exactTerrainRepairDistanceStagingSrv);
    }
    if (m_exactTerrainRepairDistanceUav.IsValid()) {
        m_heapManager.FreeShaderVisibleCbvSrvUav(
            m_exactTerrainRepairDistanceUav);
    }
    if (m_exactTerrainRepairDistanceStagingUav.IsValid()) {
        m_heapManager.FreeStagingCbvSrvUav(
            m_exactTerrainRepairDistanceStagingUav);
    }
    if (m_backgroundEvidenceOwnerRtv.IsValid()) {
        m_heapManager.FreeRtv(m_backgroundEvidenceOwnerRtv);
    }
    if (m_backgroundEvidenceDepthRtv.IsValid()) {
        m_heapManager.FreeRtv(m_backgroundEvidenceDepthRtv);
    }
    if (m_backgroundFinalCandidateRtv.IsValid()) {
        m_heapManager.FreeRtv(m_backgroundFinalCandidateRtv);
    }
    if (m_backgroundFinalCandidateDsv.IsValid()) {
        m_heapManager.FreeDsv(m_backgroundFinalCandidateDsv);
    }
    m_backgroundPassHistory.Reset();
    m_backgroundPassHistoryState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    m_backgroundHistoryValid = false;
    m_backgroundPrevCameraValid = false;
    m_backgroundPassColor.Reset();
    m_backgroundPassDepth.Reset();
    m_backgroundEquivalenceMonolith.Reset();
    m_backgroundEquivalenceCandidate.Reset();
    m_backgroundEquivalenceFaultUpload.Reset();
    m_backgroundFinalMonolithColor.Reset();
    m_backgroundFinalCandidateColor.Reset();
    m_backgroundFinalMonolithDepth.Reset();
    m_backgroundFinalCandidateDepth.Reset();
    for (TerrainEvidenceReadbackSlot& slot :
         m_terrainEvidenceReadbacks) {
        slot.backgroundMonolith.Reset();
        slot.backgroundCandidate.Reset();
        slot.finalMonolithColor.Reset();
        slot.finalCandidateColor.Reset();
        slot.finalMonolithDepth.Reset();
        slot.finalCandidateDepth.Reset();
    }
    m_backgroundEquivalenceReadbackFootprint = {};
    m_backgroundEquivalenceReadbackBytes = 0u;
    m_backgroundFinalColorReadbackFootprint = {};
    m_backgroundFinalDepthReadbackFootprint = {};
    m_backgroundFinalColorReadbackBytes = 0u;
    m_backgroundFinalDepthReadbackBytes = 0u;
    m_backgroundEvidenceOwner.Reset();
    m_backgroundEvidenceDepth.Reset();
    m_exactTerrainRepairDistance.Reset();
    m_exactTerrainHeightProbes.Shutdown();
    m_backgroundPassColorState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    m_backgroundEvidenceState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    m_exactTerrainRepairDistanceState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    m_backgroundPassWidth = 0;
    m_backgroundPassHeight = 0;
}

Result<void> Renderer::CreateBackgroundPassResources() {
    if (!UseBackgroundPassSplit()) {
        DestroyBackgroundPassResources();
        return {};
    }
    if (!m_device) {
        return Error("Device not initialized");
    }
    ID3D12Device* device = m_device->GetDevice();
    if (!device) {
        return Error("D3D12 device not initialized");
    }

    DestroyBackgroundPassResources();

    const float scale = std::clamp(m_config.backgroundPassScale, 0.25f, 1.0f);
    m_backgroundPassWidth = std::max(
        1u,
        static_cast<uint32_t>(std::lround(static_cast<float>(std::max(1u, m_width)) * scale)));
    m_backgroundPassHeight = std::max(
        1u,
        static_cast<uint32_t>(std::lround(static_cast<float>(std::max(1u, m_height)) * scale)));

    auto heapProps = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
    D3D12_CLEAR_VALUE colorClear = {};
    colorClear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    colorClear.Color[0] = 0.42f;
    colorClear.Color[1] = 0.55f;
    colorClear.Color[2] = 0.74f;
    colorClear.Color[3] = 1.0f;
    auto colorDesc = CD3DX12_RESOURCE_DESC::Tex2D(
        DXGI_FORMAT_R8G8B8A8_UNORM,
        static_cast<UINT64>(m_backgroundPassWidth),
        static_cast<UINT>(m_backgroundPassHeight),
        1,
        1,
        1,
        0,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    HRESULT hr = device->CreateCommittedResource(
        &heapProps,
        D3D12_HEAP_FLAG_NONE,
        &colorDesc,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        &colorClear,
        IID_PPV_ARGS(&m_backgroundPassColor));
    if (FAILED(hr)) {
        DestroyBackgroundPassResources();
        return Error("Failed to create background pass color target: 0x{:08X}", hr);
    }
    m_backgroundPassColor->SetName(L"BackgroundPassColor");
    m_backgroundPassColorState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    m_backgroundPassRtv = m_heapManager.AllocateRtv();
    if (!m_backgroundPassRtv.IsValid()) {
        DestroyBackgroundPassResources();
        return Error("Failed to allocate background pass RTV");
    }
    device->CreateRenderTargetView(m_backgroundPassColor.Get(), nullptr, m_backgroundPassRtv.cpu);

    m_backgroundPassStagingSrv = m_heapManager.AllocateStagingCbvSrvUav();
    if (!m_backgroundPassStagingSrv.IsValid()) {
        DestroyBackgroundPassResources();
        return Error("Failed to allocate background pass staging SRV");
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;
    srvDesc.Texture2D.PlaneSlice = 0;
    srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
    device->CreateShaderResourceView(m_backgroundPassColor.Get(), &srvDesc, m_backgroundPassStagingSrv.cpu);
    m_backgroundPassSrv = m_heapManager.CopyToShaderVisible(device, m_backgroundPassStagingSrv);
    if (!m_backgroundPassSrv.IsValid()) {
        DestroyBackgroundPassResources();
        return Error("Failed to allocate background pass shader-visible SRV");
    }
    device->CreateShaderResourceView(m_backgroundPassColor.Get(), &srvDesc, m_backgroundPassSrv.cpu);

    auto exactRepairDesc = CD3DX12_RESOURCE_DESC::Tex2D(
        DXGI_FORMAT_R32_FLOAT,
        static_cast<UINT64>(std::max(1u, m_width)),
        static_cast<UINT>(std::max(1u, m_height)),
        1,
        1,
        1,
        0,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    hr = device->CreateCommittedResource(
        &heapProps,
        D3D12_HEAP_FLAG_NONE,
        &exactRepairDesc,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        nullptr,
        IID_PPV_ARGS(&m_exactTerrainRepairDistance));
    if (FAILED(hr)) {
        DestroyBackgroundPassResources();
        return Error(
            "Failed to create exact terrain repair distance target: 0x{:08X}",
            hr);
    }
    m_exactTerrainRepairDistance->SetName(
        L"ExactTerrainRepairDistance");
    m_exactTerrainRepairDistanceState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    D3D12_SHADER_RESOURCE_VIEW_DESC exactRepairSrvDesc = {};
    exactRepairSrvDesc.Format = DXGI_FORMAT_R32_FLOAT;
    exactRepairSrvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    exactRepairSrvDesc.Shader4ComponentMapping =
        D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    exactRepairSrvDesc.Texture2D.MostDetailedMip = 0u;
    exactRepairSrvDesc.Texture2D.MipLevels = 1u;
    exactRepairSrvDesc.Texture2D.PlaneSlice = 0u;
    exactRepairSrvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
    m_exactTerrainRepairDistanceStagingSrv =
        m_heapManager.AllocateStagingCbvSrvUav();
    if (!m_exactTerrainRepairDistanceStagingSrv.IsValid()) {
        DestroyBackgroundPassResources();
        return Error(
            "Failed to allocate exact terrain repair staging SRV");
    }
    device->CreateShaderResourceView(
        m_exactTerrainRepairDistance.Get(),
        &exactRepairSrvDesc,
        m_exactTerrainRepairDistanceStagingSrv.cpu);
    m_exactTerrainRepairDistanceSrv =
        m_heapManager.CopyToShaderVisible(
            device,
            m_exactTerrainRepairDistanceStagingSrv);
    if (!m_exactTerrainRepairDistanceSrv.IsValid()) {
        DestroyBackgroundPassResources();
        return Error(
            "Failed to allocate exact terrain repair visible SRV");
    }
    device->CreateShaderResourceView(
        m_exactTerrainRepairDistance.Get(),
        &exactRepairSrvDesc,
        m_exactTerrainRepairDistanceSrv.cpu);

    D3D12_UNORDERED_ACCESS_VIEW_DESC exactRepairUavDesc = {};
    exactRepairUavDesc.Format = DXGI_FORMAT_R32_FLOAT;
    exactRepairUavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    exactRepairUavDesc.Texture2D.MipSlice = 0u;
    exactRepairUavDesc.Texture2D.PlaneSlice = 0u;
    m_exactTerrainRepairDistanceStagingUav =
        m_heapManager.AllocateStagingCbvSrvUav();
    if (!m_exactTerrainRepairDistanceStagingUav.IsValid()) {
        DestroyBackgroundPassResources();
        return Error(
            "Failed to allocate exact terrain repair staging UAV");
    }
    device->CreateUnorderedAccessView(
        m_exactTerrainRepairDistance.Get(),
        nullptr,
        &exactRepairUavDesc,
        m_exactTerrainRepairDistanceStagingUav.cpu);
    m_exactTerrainRepairDistanceUav =
        m_heapManager.CopyToShaderVisible(
            device,
            m_exactTerrainRepairDistanceStagingUav);
    if (!m_exactTerrainRepairDistanceUav.IsValid()) {
        DestroyBackgroundPassResources();
        return Error(
            "Failed to allocate exact terrain repair visible UAV");
    }
    device->CreateUnorderedAccessView(
        m_exactTerrainRepairDistance.Get(),
        nullptr,
        &exactRepairUavDesc,
        m_exactTerrainRepairDistanceUav.cpu);

    auto heightProbeResult = m_exactTerrainHeightProbes.Initialize(
        device,
        static_cast<uint64_t>(kTerrainHeightProbeCount) *
            sizeof(TerrainHeightProbeRecord),
        BufferUsage::StructuredBuffer |
            BufferUsage::UnorderedAccess,
        sizeof(TerrainHeightProbeRecord),
        "ExactTerrainHeightProbes");
    if (!heightProbeResult) {
        DestroyBackgroundPassResources();
        return Error(
            "Failed to create exact terrain height probes: {}",
            heightProbeResult.error());
    }
    heightProbeResult =
        m_exactTerrainHeightProbes.CreateUAV(
            device,
            m_heapManager);
    if (!heightProbeResult) {
        DestroyBackgroundPassResources();
        return Error(
            "Failed to create exact terrain height probe UAV: {}",
            heightProbeResult.error());
    }

    if (m_config.debugTerrainEvidence &&
        m_config.debugRaymarchBackgroundEquivalence) {
        auto createEquivalenceSnapshot = [&](
            ComPtr<ID3D12Resource>& resource,
            const wchar_t* name) -> Result<void> {
            const HRESULT snapshotHr = device->CreateCommittedResource(
                &heapProps,
                D3D12_HEAP_FLAG_NONE,
                &colorDesc,
                D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr,
                IID_PPV_ARGS(&resource));
            if (FAILED(snapshotHr)) {
                return Error(
                    "Failed to create background equivalence snapshot: 0x{:08X}",
                    static_cast<uint32_t>(snapshotHr));
            }
            resource->SetName(name);
            return {};
        };
        auto equivalenceResult = createEquivalenceSnapshot(
            m_backgroundEquivalenceMonolith,
            L"BackgroundEquivalenceMonolith");
        if (!equivalenceResult) {
            DestroyBackgroundPassResources();
            return equivalenceResult;
        }
        equivalenceResult = createEquivalenceSnapshot(
            m_backgroundEquivalenceCandidate,
            L"BackgroundEquivalenceCandidate");
        if (!equivalenceResult) {
            DestroyBackgroundPassResources();
            return equivalenceResult;
        }
        m_backgroundEquivalenceCandidateStagingSrv =
            m_heapManager.AllocateStagingCbvSrvUav();
        if (!m_backgroundEquivalenceCandidateStagingSrv.IsValid()) {
            DestroyBackgroundPassResources();
            return Error(
                "Failed to allocate candidate equivalence staging SRV");
        }
        device->CreateShaderResourceView(
            m_backgroundEquivalenceCandidate.Get(),
            &srvDesc,
            m_backgroundEquivalenceCandidateStagingSrv.cpu);
        m_backgroundEquivalenceCandidateSrv =
            m_heapManager.CopyToShaderVisible(
                device,
                m_backgroundEquivalenceCandidateStagingSrv);
        if (!m_backgroundEquivalenceCandidateSrv.IsValid()) {
            DestroyBackgroundPassResources();
            return Error(
                "Failed to allocate candidate equivalence visible SRV");
        }
        ID3D12Resource* equivalenceBackBuffer =
            m_window ? m_window->GetBackBuffer(0u) : nullptr;
        if (!equivalenceBackBuffer || !m_depthBuffer) {
            DestroyBackgroundPassResources();
            return Error(
                "Main color/depth unavailable for final equivalence");
        }
        const D3D12_RESOURCE_DESC finalColorDesc =
            equivalenceBackBuffer->GetDesc();
        const D3D12_RESOURCE_DESC finalDepthDesc =
            m_depthBuffer->GetDesc();
        auto createFinalSnapshot = [&](
            const D3D12_RESOURCE_DESC& desc,
            const D3D12_CLEAR_VALUE* clearValue,
            ComPtr<ID3D12Resource>& resource,
            const wchar_t* name) -> Result<void> {
            const HRESULT finalHr = device->CreateCommittedResource(
                &heapProps,
                D3D12_HEAP_FLAG_NONE,
                &desc,
                D3D12_RESOURCE_STATE_COPY_DEST,
                clearValue,
                IID_PPV_ARGS(&resource));
            if (FAILED(finalHr)) {
                return Error(
                    "Failed to create final equivalence target: 0x{:08X}",
                    static_cast<uint32_t>(finalHr));
            }
            resource->SetName(name);
            return {};
        };
        equivalenceResult = createFinalSnapshot(
            finalColorDesc,
            nullptr,
            m_backgroundFinalMonolithColor,
            L"BackgroundFinalMonolithColor");
        if (!equivalenceResult) {
            DestroyBackgroundPassResources();
            return equivalenceResult;
        }
        equivalenceResult = createFinalSnapshot(
            finalColorDesc,
            nullptr,
            m_backgroundFinalCandidateColor,
            L"BackgroundFinalCandidateColor");
        if (!equivalenceResult) {
            DestroyBackgroundPassResources();
            return equivalenceResult;
        }
        D3D12_CLEAR_VALUE finalDepthClear = {};
        finalDepthClear.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        finalDepthClear.DepthStencil.Depth = 1.0f;
        finalDepthClear.DepthStencil.Stencil = 0u;
        equivalenceResult = createFinalSnapshot(
            finalDepthDesc,
            &finalDepthClear,
            m_backgroundFinalMonolithDepth,
            L"BackgroundFinalMonolithDepth");
        if (!equivalenceResult) {
            DestroyBackgroundPassResources();
            return equivalenceResult;
        }
        D3D12_CLEAR_VALUE finalCandidateDepthClear = finalDepthClear;
        if (m_config.debugRaymarchFinalEquivalenceFaultDepth) {
            finalCandidateDepthClear.DepthStencil.Depth = 0.5f;
        }
        equivalenceResult = createFinalSnapshot(
            finalDepthDesc,
            &finalCandidateDepthClear,
            m_backgroundFinalCandidateDepth,
            L"BackgroundFinalCandidateDepth");
        if (!equivalenceResult) {
            DestroyBackgroundPassResources();
            return equivalenceResult;
        }
        m_backgroundFinalCandidateRtv = m_heapManager.AllocateRtv();
        m_backgroundFinalCandidateDsv = m_heapManager.AllocateDsv();
        if (!m_backgroundFinalCandidateRtv.IsValid() ||
            !m_backgroundFinalCandidateDsv.IsValid()) {
            DestroyBackgroundPassResources();
            return Error(
                "Failed to allocate final equivalence RTV/DSV");
        }
        device->CreateRenderTargetView(
            m_backgroundFinalCandidateColor.Get(),
            nullptr,
            m_backgroundFinalCandidateRtv.cpu);
        D3D12_DEPTH_STENCIL_VIEW_DESC finalDsvDesc = {};
        finalDsvDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        finalDsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(
            m_backgroundFinalCandidateDepth.Get(),
            &finalDsvDesc,
            m_backgroundFinalCandidateDsv.cpu);
        if (m_config.debugRaymarchBackgroundEquivalenceFaultColor ||
            m_config.debugRaymarchPreCompositeFaultMode == 1u ||
            m_config.debugRaymarchFinalEquivalenceFaultColor) {
            const auto uploadHeap =
                CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);
            const auto uploadDesc = CD3DX12_RESOURCE_DESC::Buffer(
                D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
            const HRESULT faultUploadHr = device->CreateCommittedResource(
                &uploadHeap,
                D3D12_HEAP_FLAG_NONE,
                &uploadDesc,
                D3D12_RESOURCE_STATE_GENERIC_READ,
                nullptr,
                IID_PPV_ARGS(&m_backgroundEquivalenceFaultUpload));
            if (FAILED(faultUploadHr)) {
                DestroyBackgroundPassResources();
                return Error(
                    "Failed to create background equivalence fault upload: "
                    "0x{:08X}",
                    static_cast<uint32_t>(faultUploadHr));
            }
            m_backgroundEquivalenceFaultUpload->SetName(
                L"BackgroundEquivalenceFaultUpload");
            void* mappedFaultUpload = nullptr;
            const D3D12_RANGE noRead{0u, 0u};
            const HRESULT mapHr = m_backgroundEquivalenceFaultUpload->Map(
                0u,
                &noRead,
                &mappedFaultUpload);
            if (FAILED(mapHr) || !mappedFaultUpload) {
                DestroyBackgroundPassResources();
                return Error(
                    "Failed to map background equivalence fault upload: "
                    "0x{:08X}",
                    static_cast<uint32_t>(mapHr));
            }
            std::memset(
                mappedFaultUpload,
                0,
                D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
            auto* faultPixel = static_cast<uint8_t*>(mappedFaultUpload);
            faultPixel[0] = 0xffu;
            faultPixel[1] = 0x00u;
            faultPixel[2] = 0xffu;
            faultPixel[3] = 0xffu;
            const D3D12_RANGE writtenRange{0u, 4u};
            m_backgroundEquivalenceFaultUpload->Unmap(
                0u,
                &writtenRange);
        }

        UINT equivalenceRows = 0u;
        UINT64 equivalenceRowBytes = 0u;
        device->GetCopyableFootprints(
            &colorDesc,
            0u,
            1u,
            0u,
            &m_backgroundEquivalenceReadbackFootprint,
            &equivalenceRows,
            &equivalenceRowBytes,
            &m_backgroundEquivalenceReadbackBytes);
        if (equivalenceRows != m_backgroundPassHeight ||
            m_backgroundEquivalenceReadbackFootprint.Footprint.RowPitch == 0u ||
            m_backgroundEquivalenceReadbackBytes == 0u) {
            DestroyBackgroundPassResources();
            return Error("Invalid background equivalence readback footprint");
        }
        UINT finalColorRows = 0u;
        UINT finalDepthRows = 0u;
        UINT64 finalColorRowBytes = 0u;
        UINT64 finalDepthRowBytes = 0u;
        device->GetCopyableFootprints(
            &finalColorDesc,
            0u,
            1u,
            0u,
            &m_backgroundFinalColorReadbackFootprint,
            &finalColorRows,
            &finalColorRowBytes,
            &m_backgroundFinalColorReadbackBytes);
        device->GetCopyableFootprints(
            &finalDepthDesc,
            0u,
            1u,
            0u,
            &m_backgroundFinalDepthReadbackFootprint,
            &finalDepthRows,
            &finalDepthRowBytes,
            &m_backgroundFinalDepthReadbackBytes);
        if (finalColorRows != m_height ||
            finalDepthRows != m_height ||
            m_backgroundFinalColorReadbackBytes == 0u ||
            m_backgroundFinalDepthReadbackBytes == 0u) {
            DestroyBackgroundPassResources();
            return Error(
                "Invalid final equivalence readback footprint");
        }
        const auto readbackHeap =
            CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
        const auto readbackDesc = CD3DX12_RESOURCE_DESC::Buffer(
            m_backgroundEquivalenceReadbackBytes);
        const auto finalColorReadbackDesc =
            CD3DX12_RESOURCE_DESC::Buffer(
                m_backgroundFinalColorReadbackBytes);
        const auto finalDepthReadbackDesc =
            CD3DX12_RESOURCE_DESC::Buffer(
                m_backgroundFinalDepthReadbackBytes);
        for (uint32_t slotIndex = 0u;
             slotIndex < VENPOD::Window::BUFFER_COUNT;
             ++slotIndex) {
            TerrainEvidenceReadbackSlot& slot =
                m_terrainEvidenceReadbacks[slotIndex];
            const HRESULT monolithHr = device->CreateCommittedResource(
                &readbackHeap,
                D3D12_HEAP_FLAG_NONE,
                &readbackDesc,
                D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr,
                IID_PPV_ARGS(&slot.backgroundMonolith));
            const HRESULT candidateHr = device->CreateCommittedResource(
                &readbackHeap,
                D3D12_HEAP_FLAG_NONE,
                &readbackDesc,
                D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr,
                IID_PPV_ARGS(&slot.backgroundCandidate));
            const HRESULT finalMonolithColorHr =
                device->CreateCommittedResource(
                    &readbackHeap,
                    D3D12_HEAP_FLAG_NONE,
                    &finalColorReadbackDesc,
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr,
                    IID_PPV_ARGS(&slot.finalMonolithColor));
            const HRESULT finalCandidateColorHr =
                device->CreateCommittedResource(
                    &readbackHeap,
                    D3D12_HEAP_FLAG_NONE,
                    &finalColorReadbackDesc,
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr,
                    IID_PPV_ARGS(&slot.finalCandidateColor));
            const HRESULT finalMonolithDepthHr =
                device->CreateCommittedResource(
                    &readbackHeap,
                    D3D12_HEAP_FLAG_NONE,
                    &finalDepthReadbackDesc,
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr,
                    IID_PPV_ARGS(&slot.finalMonolithDepth));
            const HRESULT finalCandidateDepthHr =
                device->CreateCommittedResource(
                    &readbackHeap,
                    D3D12_HEAP_FLAG_NONE,
                    &finalDepthReadbackDesc,
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr,
                    IID_PPV_ARGS(&slot.finalCandidateDepth));
            if (FAILED(monolithHr) || FAILED(candidateHr) ||
                FAILED(finalMonolithColorHr) ||
                FAILED(finalCandidateColorHr) ||
                FAILED(finalMonolithDepthHr) ||
                FAILED(finalCandidateDepthHr)) {
                DestroyBackgroundPassResources();
                return Error(
                    "Failed to create background equivalence readback {}",
                    slotIndex);
            }
        }
    }

    if (m_config.debugTerrainEvidence) {
        D3D12_CLEAR_VALUE evidenceClear = {};
        evidenceClear.Format = DXGI_FORMAT_R32_FLOAT;
        auto evidenceDesc = CD3DX12_RESOURCE_DESC::Tex2D(
            DXGI_FORMAT_R32_FLOAT,
            static_cast<UINT64>(m_backgroundPassWidth),
            static_cast<UINT>(m_backgroundPassHeight),
            1,
            1,
            1,
            0,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        auto createEvidence = [&](
            ComPtr<ID3D12Resource>& resource,
            DescriptorHandle& rtv,
            DescriptorHandle& stagingSrv,
            DescriptorHandle& visibleSrv,
            const wchar_t* name,
            float clearValue) -> Result<void> {
            for (float& component : evidenceClear.Color) {
                component = clearValue;
            }
            const HRESULT evidenceHr =
                device->CreateCommittedResource(
                    &heapProps,
                    D3D12_HEAP_FLAG_NONE,
                    &evidenceDesc,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                    &evidenceClear,
                    IID_PPV_ARGS(&resource));
            if (FAILED(evidenceHr)) {
                return Error(
                    "Failed to create background evidence target: 0x{:08X}",
                    static_cast<uint32_t>(evidenceHr));
            }
            resource->SetName(name);
            rtv = m_heapManager.AllocateRtv();
            stagingSrv =
                m_heapManager.AllocateStagingCbvSrvUav();
            if (!rtv.IsValid() || !stagingSrv.IsValid()) {
                return Error(
                    "Failed to allocate background evidence descriptors");
            }
            D3D12_RENDER_TARGET_VIEW_DESC evidenceRtvDesc = {};
            evidenceRtvDesc.Format = DXGI_FORMAT_R32_FLOAT;
            evidenceRtvDesc.ViewDimension =
                D3D12_RTV_DIMENSION_TEXTURE2D;
            device->CreateRenderTargetView(
                resource.Get(),
                &evidenceRtvDesc,
                rtv.cpu);
            D3D12_SHADER_RESOURCE_VIEW_DESC evidenceSrvDesc = {};
            evidenceSrvDesc.Format = DXGI_FORMAT_R32_FLOAT;
            evidenceSrvDesc.ViewDimension =
                D3D12_SRV_DIMENSION_TEXTURE2D;
            evidenceSrvDesc.Shader4ComponentMapping =
                D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            evidenceSrvDesc.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(
                resource.Get(),
                &evidenceSrvDesc,
                stagingSrv.cpu);
            visibleSrv =
                m_heapManager.CopyToShaderVisible(
                    device,
                    stagingSrv);
            if (!visibleSrv.IsValid()) {
                return Error(
                    "Failed to allocate visible background evidence SRV");
            }
            device->CreateShaderResourceView(
                resource.Get(),
                &evidenceSrvDesc,
                visibleSrv.cpu);
            return {};
        };
        auto evidenceResult = createEvidence(
            m_backgroundEvidenceOwner,
            m_backgroundEvidenceOwnerRtv,
            m_backgroundEvidenceOwnerStagingSrv,
            m_backgroundEvidenceOwnerSrv,
            L"BackgroundEvidenceOwner",
            0.0f);
        if (!evidenceResult) {
            DestroyBackgroundPassResources();
            return evidenceResult;
        }
        evidenceResult = createEvidence(
            m_backgroundEvidenceDepth,
            m_backgroundEvidenceDepthRtv,
            m_backgroundEvidenceDepthStagingSrv,
            m_backgroundEvidenceDepthSrv,
            L"BackgroundEvidenceDepth",
            1.0f);
        if (!evidenceResult) {
            DestroyBackgroundPassResources();
            return evidenceResult;
        }
        m_backgroundEvidenceState =
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }

    // Temporal history (TAA lane increment 1, env-gated, default off): same
    // desc as the color target so CopyResource is legal; the increment-2 blend
    // pass renders into it, so keep the RENDER_TARGET flag.
    const char* bgTemporalEnv = std::getenv("VENPOD_BG_TEMPORAL");
    m_backgroundTemporalEnabled =
        bgTemporalEnv != nullptr && bgTemporalEnv[0] != '0' && bgTemporalEnv[0] != '\0';
    if (m_backgroundTemporalEnabled) {
        hr = device->CreateCommittedResource(
            &heapProps,
            D3D12_HEAP_FLAG_NONE,
            &colorDesc,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            &colorClear,
            IID_PPV_ARGS(&m_backgroundPassHistory));
        if (FAILED(hr)) {
            DestroyBackgroundPassResources();
            return Error("Failed to create background temporal history: 0x{:08X}", hr);
        }
        m_backgroundPassHistory->SetName(L"BackgroundPassHistory");
        m_backgroundPassHistoryState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        m_backgroundPassHistoryStagingSrv = m_heapManager.AllocateStagingCbvSrvUav();
        if (!m_backgroundPassHistoryStagingSrv.IsValid()) {
            DestroyBackgroundPassResources();
            return Error("Failed to allocate background history staging SRV");
        }
        device->CreateShaderResourceView(
            m_backgroundPassHistory.Get(), &srvDesc, m_backgroundPassHistoryStagingSrv.cpu);
        m_backgroundPassHistorySrv =
            m_heapManager.CopyToShaderVisible(device, m_backgroundPassHistoryStagingSrv);
        if (!m_backgroundPassHistorySrv.IsValid()) {
            DestroyBackgroundPassResources();
            return Error("Failed to allocate background history shader-visible SRV");
        }
        device->CreateShaderResourceView(
            m_backgroundPassHistory.Get(), &srvDesc, m_backgroundPassHistorySrv.cpu);
    }

    D3D12_CLEAR_VALUE depthClear = {};
    depthClear.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    depthClear.DepthStencil.Depth = 1.0f;
    depthClear.DepthStencil.Stencil = 0;
    auto depthDesc = CD3DX12_RESOURCE_DESC::Tex2D(
        DXGI_FORMAT_D24_UNORM_S8_UINT,
        static_cast<UINT64>(m_backgroundPassWidth),
        static_cast<UINT>(m_backgroundPassHeight),
        1,
        1,
        1,
        0,
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    hr = device->CreateCommittedResource(
        &heapProps,
        D3D12_HEAP_FLAG_NONE,
        &depthDesc,
        D3D12_RESOURCE_STATE_DEPTH_WRITE,
        &depthClear,
        IID_PPV_ARGS(&m_backgroundPassDepth));
    if (FAILED(hr)) {
        DestroyBackgroundPassResources();
        return Error("Failed to create background pass depth target: 0x{:08X}", hr);
    }
    m_backgroundPassDepth->SetName(L"BackgroundPassDepth");

    m_backgroundPassDsv = m_heapManager.AllocateDsv();
    if (!m_backgroundPassDsv.IsValid()) {
        DestroyBackgroundPassResources();
        return Error("Failed to allocate background pass DSV");
    }
    D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};
    dsvDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
    device->CreateDepthStencilView(m_backgroundPassDepth.Get(), &dsvDesc, m_backgroundPassDsv.cpu);

    spdlog::info(
        "Background pass resources created: {}x{} scale={:.3f} main={}x{} srvIndex={} stagingSrvIndex={}",
        m_backgroundPassWidth,
        m_backgroundPassHeight,
        scale,
        m_width,
        m_height,
        m_backgroundPassSrv.heapIndex,
        m_backgroundPassStagingSrv.heapIndex);
    return {};
}

void Renderer::DestroyMidPassResources() {
    if (m_midPassSrv.IsValid()) {
        m_heapManager.FreeShaderVisibleCbvSrvUav(m_midPassSrv);
    }
    if (m_midPassStagingSrv.IsValid()) {
        m_heapManager.FreeStagingCbvSrvUav(m_midPassStagingSrv);
    }
    if (m_midPassRtv.IsValid()) {
        m_heapManager.FreeRtv(m_midPassRtv);
    }
    if (m_midEvidenceOwnerSrv.IsValid()) {
        m_heapManager.FreeShaderVisibleCbvSrvUav(
            m_midEvidenceOwnerSrv);
    }
    if (m_midEvidenceOwnerStagingSrv.IsValid()) {
        m_heapManager.FreeStagingCbvSrvUav(
            m_midEvidenceOwnerStagingSrv);
    }
    if (m_midEvidenceDepthSrv.IsValid()) {
        m_heapManager.FreeShaderVisibleCbvSrvUav(
            m_midEvidenceDepthSrv);
    }
    if (m_midEvidenceDepthStagingSrv.IsValid()) {
        m_heapManager.FreeStagingCbvSrvUav(
            m_midEvidenceDepthStagingSrv);
    }
    if (m_midEvidenceOwnerRtv.IsValid()) {
        m_heapManager.FreeRtv(m_midEvidenceOwnerRtv);
    }
    if (m_midEvidenceDepthRtv.IsValid()) {
        m_heapManager.FreeRtv(m_midEvidenceDepthRtv);
    }
    m_midPassColor.Reset();
    m_midEvidenceOwner.Reset();
    m_midEvidenceDepth.Reset();
    m_midPassColorState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    m_midEvidenceState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    m_midPassWidth = 0;
    m_midPassHeight = 0;
}

Result<void> Renderer::CreateMidPassResources() {
    if (!m_config.midPassEnabled) {
        DestroyMidPassResources();
        return {};
    }
    if (!m_device) {
        return Error("Device not initialized");
    }
    ID3D12Device* device = m_device->GetDevice();
    if (!device) {
        return Error("D3D12 device not initialized");
    }

    DestroyMidPassResources();

    // Allow >1.0 = SSAA supersample of the mid pass (diagnostic + quality lever).
    const float scale = std::clamp(m_config.midPassScale, 0.25f, 2.0f);
    m_midPassWidth = std::max(
        1u,
        static_cast<uint32_t>(std::lround(static_cast<float>(std::max(1u, m_width)) * scale)));
    m_midPassHeight = std::max(
        1u,
        static_cast<uint32_t>(std::lround(static_cast<float>(std::max(1u, m_height)) * scale)));

    auto heapProps = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
    D3D12_CLEAR_VALUE colorClear = {};
    colorClear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    colorClear.Color[0] = 0.0f;
    colorClear.Color[1] = 0.0f;
    colorClear.Color[2] = 0.0f;
    colorClear.Color[3] = 0.0f;
    auto colorDesc = CD3DX12_RESOURCE_DESC::Tex2D(
        DXGI_FORMAT_R8G8B8A8_UNORM,
        static_cast<UINT64>(m_midPassWidth),
        static_cast<UINT>(m_midPassHeight),
        1,
        1,
        1,
        0,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    HRESULT hr = device->CreateCommittedResource(
        &heapProps,
        D3D12_HEAP_FLAG_NONE,
        &colorDesc,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        &colorClear,
        IID_PPV_ARGS(&m_midPassColor));
    if (FAILED(hr)) {
        DestroyMidPassResources();
        return Error("Failed to create mid pass color target: 0x{:08X}", hr);
    }
    m_midPassColor->SetName(L"MidPassColor");
    m_midPassColorState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    m_midPassRtv = m_heapManager.AllocateRtv();
    if (!m_midPassRtv.IsValid()) {
        DestroyMidPassResources();
        return Error("Failed to allocate mid pass RTV");
    }
    device->CreateRenderTargetView(m_midPassColor.Get(), nullptr, m_midPassRtv.cpu);

    m_midPassStagingSrv = m_heapManager.AllocateStagingCbvSrvUav();
    if (!m_midPassStagingSrv.IsValid()) {
        DestroyMidPassResources();
        return Error("Failed to allocate mid pass staging SRV");
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;
    srvDesc.Texture2D.PlaneSlice = 0;
    srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
    device->CreateShaderResourceView(m_midPassColor.Get(), &srvDesc, m_midPassStagingSrv.cpu);
    m_midPassSrv = m_heapManager.CopyToShaderVisible(device, m_midPassStagingSrv);
    if (!m_midPassSrv.IsValid()) {
        DestroyMidPassResources();
        return Error("Failed to allocate mid pass shader-visible SRV");
    }
    device->CreateShaderResourceView(m_midPassColor.Get(), &srvDesc, m_midPassSrv.cpu);

    if (m_config.debugTerrainEvidence) {
        D3D12_CLEAR_VALUE evidenceClear = {};
        evidenceClear.Format = DXGI_FORMAT_R32_FLOAT;
        auto evidenceDesc = CD3DX12_RESOURCE_DESC::Tex2D(
            DXGI_FORMAT_R32_FLOAT,
            static_cast<UINT64>(m_midPassWidth),
            static_cast<UINT>(m_midPassHeight),
            1,
            1,
            1,
            0,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        auto createEvidence = [&](
            ComPtr<ID3D12Resource>& resource,
            DescriptorHandle& rtv,
            DescriptorHandle& stagingSrv,
            DescriptorHandle& visibleSrv,
            const wchar_t* name,
            float clearValue) -> Result<void> {
            for (float& component : evidenceClear.Color) {
                component = clearValue;
            }
            const HRESULT evidenceHr =
                device->CreateCommittedResource(
                    &heapProps,
                    D3D12_HEAP_FLAG_NONE,
                    &evidenceDesc,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                    &evidenceClear,
                    IID_PPV_ARGS(&resource));
            if (FAILED(evidenceHr)) {
                return Error(
                    "Failed to create mid evidence target: 0x{:08X}",
                    static_cast<uint32_t>(evidenceHr));
            }
            resource->SetName(name);
            rtv = m_heapManager.AllocateRtv();
            stagingSrv =
                m_heapManager.AllocateStagingCbvSrvUav();
            if (!rtv.IsValid() || !stagingSrv.IsValid()) {
                return Error(
                    "Failed to allocate mid evidence descriptors");
            }
            D3D12_RENDER_TARGET_VIEW_DESC evidenceRtvDesc = {};
            evidenceRtvDesc.Format = DXGI_FORMAT_R32_FLOAT;
            evidenceRtvDesc.ViewDimension =
                D3D12_RTV_DIMENSION_TEXTURE2D;
            device->CreateRenderTargetView(
                resource.Get(),
                &evidenceRtvDesc,
                rtv.cpu);
            D3D12_SHADER_RESOURCE_VIEW_DESC evidenceSrvDesc = {};
            evidenceSrvDesc.Format = DXGI_FORMAT_R32_FLOAT;
            evidenceSrvDesc.ViewDimension =
                D3D12_SRV_DIMENSION_TEXTURE2D;
            evidenceSrvDesc.Shader4ComponentMapping =
                D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            evidenceSrvDesc.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(
                resource.Get(),
                &evidenceSrvDesc,
                stagingSrv.cpu);
            visibleSrv =
                m_heapManager.CopyToShaderVisible(
                    device,
                    stagingSrv);
            if (!visibleSrv.IsValid()) {
                return Error(
                    "Failed to allocate visible mid evidence SRV");
            }
            device->CreateShaderResourceView(
                resource.Get(),
                &evidenceSrvDesc,
                visibleSrv.cpu);
            return {};
        };
        auto evidenceResult = createEvidence(
            m_midEvidenceOwner,
            m_midEvidenceOwnerRtv,
            m_midEvidenceOwnerStagingSrv,
            m_midEvidenceOwnerSrv,
            L"MidEvidenceOwner",
            0.0f);
        if (!evidenceResult) {
            DestroyMidPassResources();
            return evidenceResult;
        }
        evidenceResult = createEvidence(
            m_midEvidenceDepth,
            m_midEvidenceDepthRtv,
            m_midEvidenceDepthStagingSrv,
            m_midEvidenceDepthSrv,
            L"MidEvidenceDepth",
            1.0f);
        if (!evidenceResult) {
            DestroyMidPassResources();
            return evidenceResult;
        }
        m_midEvidenceState =
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }

    spdlog::info(
        "Mid pass resources created: {}x{} scale={:.3f} main={}x{} srvIndex={} stagingSrvIndex={}",
        m_midPassWidth,
        m_midPassHeight,
        scale,
        m_width,
        m_height,
        m_midPassSrv.heapIndex,
        m_midPassStagingSrv.heapIndex);
    return {};
}


} // namespace VENPOD::Graphics
