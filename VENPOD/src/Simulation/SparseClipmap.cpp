#include "SparseClipmap.h"

#include "Simulation/HeightAtAttribution.h"
#include "SparseEditStore.h"
#include "SparseSurfaceCache.h"
#include "TerrainConstants.h"
#include "Utils/BitPacking.h"

#include <SDL3/SDL.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>
#include <atomic>
#include <chrono>
#include <cmath>
#include <iterator>
#include <limits>
#include <thread>
#include <unordered_map>

namespace VENPOD::Simulation {

namespace {

uint32_t NextPowerOfTwo(uint32_t value) {
    if (value <= 1u) {
        return 1u;
    }
    --value;
    value |= value >> 1u;
    value |= value >> 2u;
    value |= value >> 4u;
    value |= value >> 8u;
    value |= value >> 16u;
    return value + 1u;
}

float FiniteOr(float value, float fallback) {
    return std::isfinite(value) ? value : fallback;
}

float WaitTicksToMs(uint64_t startTicks) {
    const uint64_t endTicks = SDL_GetPerformanceCounter();
    const uint64_t frequency = SDL_GetPerformanceFrequency();
    if (frequency == 0u || endTicks < startTicks) {
        return 0.0f;
    }
    return static_cast<float>(
        (static_cast<double>(endTicks - startTicks) * 1000.0) /
        static_cast<double>(frequency));
}

double FiniteOr(double value, double fallback) {
    return std::isfinite(value) ? value : fallback;
}

int32_t UnpackMidHeightSurfaceSampleY(uint32_t packedSample) {
    return static_cast<int32_t>(packedSample & 0xFFFFu) - 32768;
}

uint8_t UnpackMidHeightSurfaceSampleMaterial(uint32_t packedSample) {
    return static_cast<uint8_t>((packedSample >> 16u) & 0xFFu);
}

int32_t QuantizeMidHeightSurfaceY(int32_t y, uint32_t terraceStep) {
    const int32_t step = static_cast<int32_t>(std::max(1u, terraceStep));
    return FloorDiv(y, step) * step;
}

uint32_t PackMidHeightSurfaceVoxel(uint8_t material, int32_t x, int32_t y, int32_t z) {
    uint32_t hash = 2166136261u;
    hash = (hash ^ static_cast<uint32_t>(x)) * 16777619u;
    hash = (hash ^ static_cast<uint32_t>(y)) * 16777619u;
    hash = (hash ^ static_cast<uint32_t>(z)) * 16777619u;
    hash = (hash ^ 0x9E3779B9u) * 16777619u;
    const uint8_t variant = static_cast<uint8_t>(hash & 0xFFu);
    return Utils::PackVoxel(material, variant, 0, Utils::StateFlags::VisualSurface);
}

bool IsMidHeightSurfaceSolidMaterial(uint8_t material) {
    return material != Utils::Material::Air && material != Utils::Material::Water;
}

float ElapsedMs(std::chrono::steady_clock::time_point start, std::chrono::steady_clock::time_point end) {
    return std::chrono::duration<float, std::milli>(end - start).count();
}

int32_t ClampDoubleToInt32(double value) {
    value = FiniteOr(value, 0.0);
    if (value <= static_cast<double>(std::numeric_limits<int32_t>::min())) {
        return std::numeric_limits<int32_t>::min();
    }
    if (value >= static_cast<double>(std::numeric_limits<int32_t>::max())) {
        return std::numeric_limits<int32_t>::max();
    }
    return static_cast<int32_t>(value);
}

int32_t FloorToInt32Clamped(double value) {
    return ClampDoubleToInt32(std::floor(FiniteOr(value, 0.0)));
}

int32_t CeilToInt32Clamped(double value) {
    return ClampDoubleToInt32(std::ceil(FiniteOr(value, 0.0)));
}

int32_t RoundToInt32Clamped(double value) {
    return ClampDoubleToInt32(std::round(FiniteOr(value, 0.0)));
}

int32_t QuantizeFloatToInt(float value, float scale) {
    return RoundToInt32Clamped(static_cast<double>(FiniteOr(value, 0.0f)) * static_cast<double>(scale));
}

// When the camera is not translating, voxel interest is treated as view-INDEPENDENT
// (a radial surround that loads once) so pure yaw does not rebuild interest or
// re-request terrain generation. Default ON; escape hatch to restore the old
// view-biased-always behavior for A/B. See the stationary look-around perf fix.
bool StationaryViewIndependentInterestEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("VENPOD_SPARSE_STATIONARY_VIEW_INDEPENDENT_INTEREST");
        return env == nullptr || std::atoi(env) != 0;
    }();
    return enabled;
}

uint32_t QuantizeFloatToUint(float value, float scale) {
    const int32_t quantized = QuantizeFloatToInt(value, scale);
    return quantized <= 0 ? 0u : static_cast<uint32_t>(quantized);
}

int32_t FloorToGridCoordClamped(float worldCoord, float cellSize, int32_t coordMargin = 0) {
    const double cell = std::max(1.0, static_cast<double>(FiniteOr(cellSize, 1.0f)));
    const int32_t safeMargin = std::max(0, coordMargin);
    const double maxCoord =
        std::floor((static_cast<double>(std::numeric_limits<int32_t>::max()) - cell) / cell) -
        static_cast<double>(safeMargin);
    const double minCoord =
        std::ceil((static_cast<double>(std::numeric_limits<int32_t>::min()) + cell) / cell) +
        static_cast<double>(safeMargin);
    if (minCoord > maxCoord) {
        return 0;
    }
    const double raw = std::floor(static_cast<double>(FiniteOr(worldCoord, 0.0f)) / cell);
    return ClampDoubleToInt32(std::clamp(raw, minCoord, maxCoord));
}

int32_t SaturatingAddInt32(int32_t lhs, int32_t rhs) {
    const int64_t sum = static_cast<int64_t>(lhs) + static_cast<int64_t>(rhs);
    if (sum < static_cast<int64_t>(std::numeric_limits<int32_t>::min())) {
        return std::numeric_limits<int32_t>::min();
    }
    if (sum > static_cast<int64_t>(std::numeric_limits<int32_t>::max())) {
        return std::numeric_limits<int32_t>::max();
    }
    return static_cast<int32_t>(sum);
}

int32_t FloorDiv2Int32(int32_t value) {
    return value >= 0 ? value / 2 : -(((-value) + 1) / 2);
}

uint32_t HashClipmapTileCoord(const SparseClipmapTileCoord& coord) {
    uint32_t hash = 2166136261u;
    hash = (hash ^ static_cast<uint32_t>(coord.ring)) * 16777619u;
    hash = (hash ^ static_cast<uint32_t>(coord.x)) * 16777619u;
    hash = (hash ^ static_cast<uint32_t>(coord.z)) * 16777619u;
    return hash;
}

uint32_t HashVoxelClipmapCoord(const SparseVoxelClipmapCoord& coord) {
    uint32_t hash = 2166136261u;
    hash = (hash ^ static_cast<uint32_t>(coord.ring)) * 16777619u;
    hash = (hash ^ static_cast<uint32_t>(coord.x)) * 16777619u;
    hash = (hash ^ static_cast<uint32_t>(coord.y)) * 16777619u;
    hash = (hash ^ static_cast<uint32_t>(coord.z)) * 16777619u;
    return hash;
}

struct GridDdaAxis {
    int32_t step = 0;
    float nextT = std::numeric_limits<float>::infinity();
    float deltaT = std::numeric_limits<float>::infinity();
};

GridDdaAxis BuildGridDdaAxis(float origin, float direction, float cellSize, int32_t cellCoord) {
    GridDdaAxis axis;
    if (std::abs(direction) <= 0.00001f) {
        return axis;
    }
    axis.step = direction > 0.0f ? 1 : -1;
    const float boundary = axis.step > 0
        ? static_cast<float>(cellCoord + 1) * cellSize
        : static_cast<float>(cellCoord) * cellSize;
    axis.nextT = (boundary - origin) / direction;
    if (!std::isfinite(axis.nextT) || axis.nextT < 0.0f) {
        axis.nextT = 0.0f;
    }
    axis.deltaT = cellSize / std::abs(direction);
    return axis;
}

std::vector<SparseClipmapTileCoord> BuildTileLine2D(
    int32_t ring,
    float startX,
    float startZ,
    float endX,
    float endZ,
    float cellSize,
    uint32_t maxCoords)
{
    std::vector<SparseClipmapTileCoord> coords;
    if (maxCoords == 0 || cellSize <= 0.0f) {
        return coords;
    }

    const float dx = endX - startX;
    const float dz = endZ - startZ;
    const float length = std::sqrt(dx * dx + dz * dz);
    int32_t x = FloorToGridCoordClamped(startX, cellSize, 16);
    int32_t z = FloorToGridCoordClamped(startZ, cellSize, 16);
    coords.push_back({ring, x, z});
    if (!std::isfinite(length) || length <= 0.0001f || maxCoords == 1u) {
        return coords;
    }

    const float invLength = 1.0f / length;
    const float dirX = dx * invLength;
    const float dirZ = dz * invLength;
    GridDdaAxis axisX = BuildGridDdaAxis(startX, dirX, cellSize, x);
    GridDdaAxis axisZ = BuildGridDdaAxis(startZ, dirZ, cellSize, z);
    float distance = 0.0f;
    const uint32_t maxDdaSteps = std::clamp<uint32_t>(
        static_cast<uint32_t>(std::ceil(length / cellSize)) * 4u + 8u,
        1u,
        std::max<uint32_t>(maxCoords * 4u, 8u));
    for (uint32_t stepIndex = 0;
         distance <= length && stepIndex < maxDdaSteps && coords.size() < maxCoords;
         ++stepIndex) {
        const float nextDistance = std::min(axisX.nextT, axisZ.nextT);
        if (!std::isfinite(nextDistance) || nextDistance > length) {
            break;
        }
        const float tieEpsilon = 0.0005f;
        if (axisX.nextT <= nextDistance + tieEpsilon) {
            x = SaturatingAddInt32(x, axisX.step);
            axisX.nextT += axisX.deltaT;
        }
        if (axisZ.nextT <= nextDistance + tieEpsilon) {
            z = SaturatingAddInt32(z, axisZ.step);
            axisZ.nextT += axisZ.deltaT;
        }
        distance = std::max(nextDistance + 0.0001f, distance + 0.0001f);
        const SparseClipmapTileCoord coord{ring, x, z};
        if (coords.empty() || !(coords.back() == coord)) {
            coords.push_back(coord);
        }
    }
    return coords;
}

std::vector<SparseClipmapSampleRange> BuildCoalescedSampleRanges(
    const std::vector<uint32_t>& dirtySlots,
    uint32_t maxSlots,
    uint32_t dirtyStartSlot,
    uint32_t dirtyEndSlot)
{
    std::vector<SparseClipmapSampleRange> ranges;
    if (maxSlots == 0) {
        return ranges;
    }
    if (dirtyStartSlot == UINT32_MAX || dirtyStartSlot > dirtyEndSlot) {
        ranges.push_back({0u, maxSlots});
        return ranges;
    }

    std::vector<uint32_t> slots;
    slots.reserve(dirtySlots.size());
    for (uint32_t slot : dirtySlots) {
        if (slot < maxSlots) {
            slots.push_back(slot);
        }
    }
    if (slots.empty()) {
        const uint32_t startSlot = std::min(dirtyStartSlot, maxSlots);
        if (startSlot >= maxSlots) {
            return ranges;
        }
        const uint32_t slotCount = std::min(dirtyEndSlot - dirtyStartSlot + 1u, maxSlots - startSlot);
        ranges.push_back({startSlot, slotCount});
        return ranges;
    }

    std::sort(slots.begin(), slots.end());
    slots.erase(std::unique(slots.begin(), slots.end()), slots.end());
    uint32_t rangeStart = slots.front();
    uint32_t previous = rangeStart;
    for (size_t i = 1; i < slots.size(); ++i) {
        const uint32_t slot = slots[i];
        if (slot == previous + 1u) {
            previous = slot;
            continue;
        }
        ranges.push_back({rangeStart, previous - rangeStart + 1u});
        rangeStart = slot;
        previous = slot;
    }
    ranges.push_back({rangeStart, previous - rangeStart + 1u});
    return ranges;
}

uint32_t CountSampleRangeSlots(const std::vector<SparseClipmapSampleRange>& ranges) {
    uint32_t total = 0;
    for (const SparseClipmapSampleRange& range : ranges) {
        total += range.slotCount;
    }
    return total;
}

}

SparseClipmapPolicy::SparseClipmapPolicy(const SparseClipmapConfig& config)
    : m_config(config)
{
    const SparseClipmapConfig defaults;
    m_config.startDistance = FiniteOr(m_config.startDistance, defaults.startDistance);
    m_config.endDistance = FiniteOr(m_config.endDistance, defaults.endDistance);
    m_config.minCellSize = FiniteOr(m_config.minCellSize, defaults.minCellSize);
    m_config.nearExitPadding = FiniteOr(m_config.nearExitPadding, defaults.nearExitPadding);
    m_config.motionLookaheadMinSpeed =
        FiniteOr(m_config.motionLookaheadMinSpeed, defaults.motionLookaheadMinSpeed);
    m_config.pumpBudgetMs = FiniteOr(m_config.pumpBudgetMs, defaults.pumpBudgetMs);
    m_config.startDistance = std::max(0.0f, m_config.startDistance);
    m_config.endDistance = std::max(m_config.startDistance + 1.0f, m_config.endDistance);
    // Allow finer mid voxels (was clamped >=4, which made gentle slopes read as coarse
    // concentric "contour map" terraces). With huge perf+brick headroom (120fps, ~12-16k
    // of 49k bricks) a finer cell gives tighter, natural terraces matching the near.
    m_config.minCellSize = std::max(2.0f, m_config.minCellSize);
    m_config.nearExitPadding = std::max(0.0f, m_config.nearExitPadding);
    m_config.ringCount = std::clamp<uint32_t>(m_config.ringCount, 1u, 8u);
    m_config.tileRadius = std::clamp<uint32_t>(m_config.tileRadius, 1u, 8u);
    m_config.tileSampleSide = std::clamp<uint32_t>(m_config.tileSampleSide, 9u, 65u);
    m_config.maxTiles = std::max(m_config.maxTiles, m_config.ringCount);
    // TANDEM (fine-mid): clamp raised 8 -> 32 so the fine cell-4 voxel bubble can
    // reach the visible mid (radius 8 ~= 512u, radius 24 ~= 1536u, radius 32 ~= 2k).
    // Gated by the 49152 brick cap + ring-0 quota bias below.
    m_config.voxelBrickRadiusXz = std::clamp<uint32_t>(m_config.voxelBrickRadiusXz, 1u, 32u);
    m_config.voxelBrickRadiusY = std::clamp<uint32_t>(m_config.voxelBrickRadiusY, 0u, 4u);
    m_config.maxVoxelBricks = std::max(m_config.maxVoxelBricks, m_config.ringCount);
    m_config.voxelInterestCapacityPercent = std::clamp<uint32_t>(
        m_config.voxelInterestCapacityPercent,
        25u,
        100u);
    m_config.motionLookaheadMinSpeed = std::max(0.0f, m_config.motionLookaheadMinSpeed);
    m_config.motionLookaheadSteps = std::clamp<uint32_t>(m_config.motionLookaheadSteps, 1u, 8u);
    m_config.interestUpdateIntervalFrames =
        std::clamp<uint32_t>(m_config.interestUpdateIntervalFrames, 1u, 12u);
    m_config.pumpBudgetMs = std::max(0.0f, m_config.pumpBudgetMs);
    if (!m_config.parallelVoxelPump) {
        m_config.parallelVoxelPumpPersistentWorkers = false;
    }
    m_config.parallelVoxelPumpMaxWorkers =
        std::clamp<uint32_t>(m_config.parallelVoxelPumpMaxWorkers, 1u, 16u);
    m_config.parallelVoxelPumpMinBricks =
        std::clamp<uint32_t>(m_config.parallelVoxelPumpMinBricks, 2u, 256u);
    if (!m_config.asyncNoncriticalGeneration &&
        !m_config.asyncVisibleCriticalGeneration) {
        m_config.asyncNoncriticalGenerationQueueMax = 0u;
    }
    m_config.asyncNoncriticalGenerationQueueMax =
        std::clamp<uint32_t>(m_config.asyncNoncriticalGenerationQueueMax, 0u, 4096u);
    m_config.asyncNoncriticalGenerationMaxEnqueuePerFrame =
        std::clamp<uint32_t>(m_config.asyncNoncriticalGenerationMaxEnqueuePerFrame, 1u, 512u);
    m_config.asyncNoncriticalGenerationMaxApplyPerFrame =
        std::clamp<uint32_t>(m_config.asyncNoncriticalGenerationMaxApplyPerFrame, 1u, 512u);
    m_config.asyncVisibleCriticalGenerationMaxEnqueuePerFrame =
        std::clamp<uint32_t>(m_config.asyncVisibleCriticalGenerationMaxEnqueuePerFrame, 1u, 512u);
    m_config.asyncVisibleCriticalGenerationMaxApplyPerFrame =
        std::clamp<uint32_t>(m_config.asyncVisibleCriticalGenerationMaxApplyPerFrame, 1u, 512u);
}

bool SparseClipmapPolicy::IsEnabled() const {
    return m_config.enabled && m_config.endDistance > m_config.startDistance;
}

float SparseClipmapPolicy::TransitionStartAfterNearExit(float nearExitDistance) const {
    if (!IsEnabled()) {
        return m_config.endDistance;
    }
    const float finiteNearExit = std::max(0.0f, FiniteOr(nearExitDistance, 0.0f));
    return std::max(m_config.startDistance, finiteNearExit + m_config.nearExitPadding);
}

float SparseClipmapPolicy::BackgroundStartAfterNearVolumeExit(float nearVolumeExitDistance) const {
    const float finiteNearExit = std::max(0.0f, FiniteOr(nearVolumeExitDistance, 0.0f));
    if (!IsEnabled()) {
        return finiteNearExit;
    }
    return std::max(m_config.startDistance, finiteNearExit + m_config.nearExitPadding);
}

float SparseClipmapPolicy::FarLayerStartAfterBackground(float backgroundStartDistance) const {
    const float finiteBackgroundStart = std::max(0.0f, FiniteOr(backgroundStartDistance, 0.0f));
    if (!IsEnabled()) {
        return finiteBackgroundStart;
    }

    const float span = m_config.endDistance - m_config.startDistance;
    const float handoffDistance = m_config.startDistance + span * 0.62f;
    // Far layers are continuity behind the mid hierarchy, not a replacement
    // for missing mid/near data. Clamp inside the clipmap range so unusually
    // large near volumes can still push the handoff later.
    return std::max(finiteBackgroundStart, std::min(m_config.endDistance, handoffDistance));
}

float SparseClipmapPolicy::MissingNearPageBackgroundStart(
    float firstMissingDistance,
    float nearVolumeExitDistance,
    float missingPagePadding) const
{
    const float paddedMissingDistance =
        std::max(0.0f, FiniteOr(firstMissingDistance, 0.0f)) +
        std::max(0.0f, FiniteOr(missingPagePadding, 0.0f));
    return std::max(paddedMissingDistance, BackgroundStartAfterNearVolumeExit(nearVolumeExitDistance));
}

bool SparseClipmapPolicy::AllowsBackgroundForMissingNearPage(
    float firstMissingDistance,
    float nearVolumeExitDistance) const
{
    if (!std::isfinite(firstMissingDistance)) {
        return false;
    }
    return firstMissingDistance >= MissingNearPageBackgroundStart(firstMissingDistance, nearVolumeExitDistance, 0.0f);
}

bool SparseClipmapPolicy::OwnsRaySegment(
    float segmentStartDistance,
    float segmentEndDistance,
    float nearExitDistance) const
{
    if (!IsEnabled() ||
        !std::isfinite(segmentStartDistance) ||
        !std::isfinite(segmentEndDistance) ||
        segmentEndDistance <= segmentStartDistance) {
        return false;
    }

    const float transitionStart = TransitionStartAfterNearExit(nearExitDistance);
    if (transitionStart >= m_config.endDistance) {
        return false;
    }
    return segmentEndDistance >= transitionStart && segmentStartDistance <= m_config.endDistance;
}

float SparseClipmapPolicy::CellSizeForDistance(float distanceFromCamera) const {
    if (!IsEnabled() || !std::isfinite(distanceFromCamera)) {
        return m_config.minCellSize;
    }

    const float span = std::max(1.0f, m_config.endDistance - m_config.startDistance);
    const float t = std::clamp((distanceFromCamera - m_config.startDistance) / span, 0.0f, 0.9999f);
    const uint32_t ring = std::min(
        static_cast<uint32_t>(std::floor(t * static_cast<float>(m_config.ringCount))),
        m_config.ringCount - 1u);
    return m_config.minCellSize * std::pow(m_config.ringGrowthFactor, static_cast<float>(ring));
}

std::vector<SparseClipmapRing> SparseClipmapPolicy::BuildRings() const {
    std::vector<SparseClipmapRing> rings;
    if (!IsEnabled()) {
        return rings;
    }

    rings.reserve(m_config.ringCount);
    const float span = m_config.endDistance - m_config.startDistance;
    for (uint32_t ring = 0; ring < m_config.ringCount; ++ring) {
        const float startT = static_cast<float>(ring) / static_cast<float>(m_config.ringCount);
        const float endT = static_cast<float>(ring + 1u) / static_cast<float>(m_config.ringCount);
        rings.push_back({
            m_config.startDistance + span * startT,
            m_config.startDistance + span * endT,
            m_config.minCellSize * std::pow(m_config.ringGrowthFactor, static_cast<float>(ring))
        });
    }
    return rings;
}

SparseClipmapTransitionMetadata SparseClipmapPolicy::BuildTransitionMetadata() const {
    SparseClipmapTransitionMetadata metadata;
    metadata.startDistance = m_config.startDistance;
    metadata.endDistance = m_config.endDistance;
    metadata.minCellSize = m_config.minCellSize;
    metadata.enabled = IsEnabled();
    metadata.farHandoffDistance = metadata.enabled
        ? FarLayerStartAfterBackground(m_config.startDistance)
        : std::max(0.0f, m_config.startDistance);
    return metadata;
}

SparseClipmapTransitionMetadata SparseClipmapPolicy::BuildTransitionMetadataAfterNearExit(
    float nearVolumeExitDistance) const
{
    SparseClipmapTransitionMetadata metadata;
    metadata.endDistance = m_config.endDistance;
    metadata.minCellSize = m_config.minCellSize;
    const float adjustedStart = BackgroundStartAfterNearVolumeExit(nearVolumeExitDistance);
    metadata.enabled = IsEnabled() && adjustedStart < metadata.endDistance;
    metadata.startDistance = metadata.enabled
        ? adjustedStart
        : std::clamp(adjustedStart, 0.0f, metadata.endDistance);
    metadata.farHandoffDistance = metadata.enabled
        ? FarLayerStartAfterBackground(metadata.startDistance)
        : metadata.startDistance;
    return metadata;
}

size_t SparseClipmapTileCoordHash::operator()(const SparseClipmapTileCoord& coord) const noexcept {
    return static_cast<size_t>(HashClipmapTileCoord(coord));
}

SparseClipmapResidencyMetadata BuildClipmapResidencyMetadata(const SparseClipmapCacheStats& stats) {
    SparseClipmapResidencyMetadata metadata;
    const uint32_t heightCovered =
        stats.interestedTiles > stats.missingInterestedTiles
            ? stats.interestedTiles - stats.missingInterestedTiles
            : 0u;
    const uint32_t voxelCovered =
        stats.interestedVoxelBricks > stats.missingInterestedVoxelBricks
            ? stats.interestedVoxelBricks - stats.missingInterestedVoxelBricks
            : 0u;
    metadata.heightCoverageRatio = stats.interestedTiles > 0
        ? std::clamp(static_cast<float>(heightCovered) / static_cast<float>(stats.interestedTiles), 0.0f, 1.0f)
        : 0.0f;
    metadata.voxelCoverageRatio = stats.interestedVoxelBricks > 0
        ? std::clamp(static_cast<float>(voxelCovered) / static_cast<float>(stats.interestedVoxelBricks), 0.0f, 1.0f)
        : 0.0f;
    metadata.residentHeightTiles = stats.residentTiles;
    metadata.residentVoxelBricks = stats.residentVoxelBricks;
    return metadata;
}

size_t SparseVoxelClipmapCoordHash::operator()(const SparseVoxelClipmapCoord& coord) const noexcept {
    return static_cast<size_t>(HashVoxelClipmapCoord(coord));
}

SparseClipmapTileCache::~SparseClipmapTileCache() {
    StopAsyncNoncriticalVoxelGenerationWorker();
    StopPersistentVoxelPumpWorkers();
}

void SparseClipmapTileCache::ShutdownWorkers() {
    StopAsyncNoncriticalVoxelGenerationWorker();
    StopPersistentVoxelPumpWorkers();
}

bool SparseClipmapTileCache::Initialize(const SparseClipmapConfig& config) {
    StopAsyncNoncriticalVoxelGenerationWorker();
    StopPersistentVoxelPumpWorkers();
    m_config = SparseClipmapPolicy(config).Config();
    m_terrain = SparseTerrainGenerator(m_config.seed);
    m_tiles.clear();
    m_tiles.resize(m_config.maxTiles);
    m_freeSlots.clear();
    m_slotByCoord.clear();
    ++m_midMeshResidencyEpoch;  // residency changed -> invalidate per-tile LOD cache
    m_generationQueue.clear();
    m_queuedSet.clear();
    m_interestSet.clear();
    m_voxelBricks.clear();
    m_voxelBricks.resize(m_config.maxVoxelBricks);
    m_freeVoxelSlots.clear();
    m_voxelSlotByCoord.clear();
    m_voxelGenerationQueue.clear();
    m_queuedVoxelSet.clear();
    m_voxelBacklogFirstFrame.clear();
    m_voxelInterestSet.clear();
    m_visiblePriorityVoxelSet.clear();
    m_asyncVisibleReservations.clear();
    m_asyncNoncriticalGenerationEnqueuedLastFrame = 0;
    m_asyncNoncriticalGenerationCompletedLastFrame = 0;
    m_asyncNoncriticalGenerationAppliedLastFrame = 0;
    m_asyncNoncriticalGenerationDiscardedLastFrame = 0;
    m_asyncNoncriticalGenerationDuplicateSyncLastFrame = 0;
    m_asyncVisibleCriticalGenerationEnqueuedLastFrame = 0;
    m_asyncVisibleCriticalGenerationCompletedLastFrame = 0;
    m_asyncVisibleCriticalGenerationAppliedLastFrame = 0;
    m_asyncVisibleCriticalGenerationDiscardedLastFrame = 0;
    m_asyncVisibleCriticalGenerationDuplicateSyncLastFrame = 0;
    m_asyncVisibleReservationAppliedLastFrame = 0;
    m_asyncVisibleReservationApplyDeferredLastFrame = 0;
    m_asyncVisibleReservationApplyLimitLastFrame = UINT32_MAX;
    m_asyncNoncriticalGenerationWorkerMsLastFrame = 0.0f;
    m_asyncNoncriticalGenerationApplyMsLastFrame = 0.0f;
    m_persistentVoxelPumpWaitMsLastFrame = 0.0f;
    m_asyncNoncriticalGenerationWaitMsLastFrame = 0.0f;
    m_heightPumpQueueMsLastFrame = 0.0f;
    m_heightPumpDispatchMsLastFrame = 0.0f;
    m_heightPumpJoinMsLastFrame = 0.0f;
    m_heightPumpWorkerMaxMsLastFrame = 0.0f;
    m_heightPumpGenerateMsLastFrame = 0.0f;
    m_heightPumpCommitMsLastFrame = 0.0f;
    m_heightPumpPendingTilesLastFrame = 0;
    m_heightPumpWorkersLastFrame = 0;
    m_predictedVisibleAdmissionStatsFrame = 0u;
    m_lastStatsFrame = 0;
    m_pumpBudgetHitLastFrame = 0;
    m_prunedVoxelBacklogLastFrame = 0;
    m_effectivePumpBudgetMsLastFrame = 0.0f;
    m_heightPumpLastNonzeroMsPerTile = 0.0f;
    m_dirtySerial = 1;
    m_heightDirtySerial = 1;
    m_voxelDirtySerial = 1;
    m_dirtyHeightStartSlot = UINT32_MAX;
    m_dirtyHeightEndSlot = 0;
    m_dirtyVoxelStartSlot = UINT32_MAX;
    m_dirtyVoxelEndSlot = 0;
    m_dirtyHeightSlots.clear();
    m_dirtyVoxelSlots.clear();

    for (uint32_t slot = 0; slot < m_config.maxTiles; ++slot) {
        m_tiles[slot].record.slot = UINT32_MAX;
        m_tiles[slot].packedSamples.clear();
        m_freeSlots.push_back(m_config.maxTiles - 1u - slot);
    }
    for (uint32_t slot = 0; slot < m_config.maxVoxelBricks; ++slot) {
        m_voxelBricks[slot].slot = UINT32_MAX;
        m_voxelBricks[slot].voxels.clear();
        m_freeVoxelSlots.push_back(m_config.maxVoxelBricks - 1u - slot);
    }

    RefreshStats();
    return true;
}

void SparseClipmapTileCache::SetEditStore(const SparseEditStore* edits) {
    m_edits = edits;
}

void SparseClipmapTileCache::SetFarSvoFallbackMetadata(const SparseClipmapFarSvoFallbackMetadata& metadata) {
    m_farSvoFallbackMetadata = metadata;
}

void SparseClipmapTileCache::StartPersistentVoxelPumpWorkers(uint32_t workerCount)
{
    workerCount = std::clamp<uint32_t>(workerCount, 1u, m_config.parallelVoxelPumpMaxWorkers);
    if (workerCount <= 1u) {
        StopPersistentVoxelPumpWorkers();
        return;
    }
    if (m_persistentVoxelPumpThreads.size() == static_cast<size_t>(workerCount)) {
        return;
    }

    StopPersistentVoxelPumpWorkers();
    {
        std::lock_guard<std::mutex> lock(m_persistentVoxelPumpMutex);
        m_persistentVoxelPumpStop = false;
        m_persistentVoxelPumpActive = false;
        m_persistentVoxelPumpSlots = nullptr;
        m_persistentVoxelPumpPolicy = nullptr;
        m_persistentVoxelPumpElapsedMs = nullptr;
        m_persistentVoxelPumpColumnCounters = nullptr;
        m_persistentVoxelPumpColumnEntries = nullptr;
        m_persistentVoxelPumpUseColumnCache = false;
        m_persistentVoxelPumpNext = 0;
        m_persistentVoxelPumpRemaining = 0;
    }

    m_persistentVoxelPumpThreads.reserve(workerCount);
    for (uint32_t index = 0; index < workerCount; ++index) {
        m_persistentVoxelPumpThreads.emplace_back(
            [this, index]() { PersistentVoxelPumpWorkerLoop(index); });
    }
}

void SparseClipmapTileCache::StopPersistentVoxelPumpWorkers()
{
    {
        std::lock_guard<std::mutex> lock(m_persistentVoxelPumpMutex);
        m_persistentVoxelPumpStop = true;
        m_persistentVoxelPumpActive = false;
        m_persistentVoxelPumpSlots = nullptr;
        m_persistentVoxelPumpPolicy = nullptr;
        m_persistentVoxelPumpElapsedMs = nullptr;
        m_persistentVoxelPumpColumnCounters = nullptr;
        m_persistentVoxelPumpColumnEntries = nullptr;
        m_persistentVoxelPumpUseColumnCache = false;
        m_persistentVoxelPumpNext = 0;
        m_persistentVoxelPumpRemaining = 0;
    }
    m_persistentVoxelPumpCv.notify_all();
    for (std::thread& worker : m_persistentVoxelPumpThreads) {
        if (worker.joinable()) {
            worker.join();
        }
    }
    m_persistentVoxelPumpThreads.clear();
    {
        std::lock_guard<std::mutex> lock(m_persistentVoxelPumpMutex);
        m_persistentVoxelPumpStop = false;
    }
}

void SparseClipmapTileCache::PersistentVoxelPumpWorkerLoop(uint32_t workerIndex)
{
    std::unordered_map<uint64_t, VoxelColumnSample> workerColumnCache;
    uint64_t localBatchSerial = 0;

    for (;;) {
        size_t workIndex = 0;
        const std::vector<uint32_t>* slots = nullptr;
        const SparseClipmapPolicy* policy = nullptr;
        std::vector<float>* elapsedMs = nullptr;
        std::vector<VoxelColumnCacheCounters>* columnCounters = nullptr;
        std::vector<uint32_t>* columnEntries = nullptr;
        bool useColumnCache = false;
        uint64_t batchSerial = 0;

        {
            std::unique_lock<std::mutex> lock(m_persistentVoxelPumpMutex);
            m_persistentVoxelPumpCv.wait(lock, [this]() {
                return m_persistentVoxelPumpStop || m_persistentVoxelPumpActive;
            });
            if (m_persistentVoxelPumpStop) {
                break;
            }
            if (!m_persistentVoxelPumpSlots ||
                !m_persistentVoxelPumpPolicy ||
                !m_persistentVoxelPumpElapsedMs) {
                continue;
            }
            if (m_persistentVoxelPumpNext >= m_persistentVoxelPumpSlots->size()) {
                m_persistentVoxelPumpCv.wait(lock, [this]() {
                    return m_persistentVoxelPumpStop ||
                        !m_persistentVoxelPumpActive ||
                        (m_persistentVoxelPumpSlots &&
                         m_persistentVoxelPumpNext < m_persistentVoxelPumpSlots->size());
                });
                continue;
            }

            workIndex = m_persistentVoxelPumpNext++;
            slots = m_persistentVoxelPumpSlots;
            policy = m_persistentVoxelPumpPolicy;
            elapsedMs = m_persistentVoxelPumpElapsedMs;
            columnCounters = m_persistentVoxelPumpColumnCounters;
            columnEntries = m_persistentVoxelPumpColumnEntries;
            useColumnCache = m_persistentVoxelPumpUseColumnCache;
            batchSerial = m_persistentVoxelPumpBatchSerial;
        }

        if (localBatchSerial != batchSerial) {
            workerColumnCache.clear();
            localBatchSerial = batchSerial;
        }

        const auto generateStart = std::chrono::steady_clock::now();
        VoxelColumnCacheCounters* counters = nullptr;
        if (useColumnCache &&
            columnCounters &&
            workerIndex < columnCounters->size()) {
            counters = &(*columnCounters)[workerIndex];
        }
        GenerateVoxelBrick(
            (*slots)[workIndex],
            *policy,
            useColumnCache ? &workerColumnCache : nullptr,
            counters);
        (*elapsedMs)[workIndex] = ElapsedMs(generateStart, std::chrono::steady_clock::now());
        if (useColumnCache &&
            columnEntries &&
            workerIndex < columnEntries->size()) {
            (*columnEntries)[workerIndex] = static_cast<uint32_t>(
                std::min<size_t>(workerColumnCache.size(), std::numeric_limits<uint32_t>::max()));
        }

        {
            std::lock_guard<std::mutex> lock(m_persistentVoxelPumpMutex);
            if (m_persistentVoxelPumpRemaining > 0u) {
                --m_persistentVoxelPumpRemaining;
            }
            if (m_persistentVoxelPumpRemaining == 0u) {
                m_persistentVoxelPumpActive = false;
                m_persistentVoxelPumpSlots = nullptr;
                m_persistentVoxelPumpPolicy = nullptr;
                m_persistentVoxelPumpElapsedMs = nullptr;
                m_persistentVoxelPumpColumnCounters = nullptr;
                m_persistentVoxelPumpColumnEntries = nullptr;
                m_persistentVoxelPumpUseColumnCache = false;
                m_persistentVoxelPumpDoneCv.notify_one();
            }
        }
        m_persistentVoxelPumpCv.notify_one();
    }
}

bool SparseClipmapTileCache::GenerateVoxelBricksWithPersistentWorkers(
    const std::vector<uint32_t>& slots,
    const SparseClipmapPolicy& policy,
    bool useWorkerColumnCache,
    std::vector<float>& elapsedMs,
    std::vector<VoxelColumnCacheCounters>& workerColumnCounters,
    std::vector<uint32_t>& workerColumnEntries,
    uint32_t workerCount)
{
    if (!policy.Config().parallelVoxelPumpPersistentWorkers ||
        slots.empty() ||
        elapsedMs.size() < slots.size() ||
        workerCount <= 1u) {
        return false;
    }

    StartPersistentVoxelPumpWorkers(workerCount);
    if (m_persistentVoxelPumpThreads.empty()) {
        return false;
    }

    {
        std::unique_lock<std::mutex> lock(m_persistentVoxelPumpMutex);
        const uint64_t waitStartTicks = SDL_GetPerformanceCounter();
        m_persistentVoxelPumpDoneCv.wait(lock, [this]() {
            return !m_persistentVoxelPumpActive;
        });
        m_persistentVoxelPumpWaitMsLastFrame += WaitTicksToMs(waitStartTicks);
        ++m_persistentVoxelPumpBatchSerial;
        m_persistentVoxelPumpSlots = &slots;
        m_persistentVoxelPumpPolicy = &policy;
        m_persistentVoxelPumpElapsedMs = &elapsedMs;
        m_persistentVoxelPumpColumnCounters = &workerColumnCounters;
        m_persistentVoxelPumpColumnEntries = &workerColumnEntries;
        m_persistentVoxelPumpUseColumnCache = useWorkerColumnCache;
        m_persistentVoxelPumpNext = 0;
        m_persistentVoxelPumpRemaining = slots.size();
        m_persistentVoxelPumpActive = true;
    }
    m_persistentVoxelPumpCv.notify_all();

    {
        std::unique_lock<std::mutex> lock(m_persistentVoxelPumpMutex);
        const uint64_t waitStartTicks = SDL_GetPerformanceCounter();
        m_persistentVoxelPumpDoneCv.wait(lock, [this]() {
            return !m_persistentVoxelPumpActive;
        });
        m_persistentVoxelPumpWaitMsLastFrame += WaitTicksToMs(waitStartTicks);
    }
    return true;
}

void SparseClipmapTileCache::StartAsyncNoncriticalVoxelGenerationWorkerIfNeeded()
{
    if ((!m_config.asyncNoncriticalGeneration &&
         !m_config.asyncVisibleCriticalGeneration) ||
        m_asyncNoncriticalGenerationThread.joinable()) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_asyncNoncriticalGenerationMutex);
        m_asyncNoncriticalGenerationStop = false;
    }

    const SparseTerrainGenerator terrain = m_terrain;
    m_asyncNoncriticalGenerationThread = std::thread([this, terrain]() {
        SparseClipmapTileCache generator;
        generator.m_terrain = terrain;
        std::unordered_map<uint64_t, VoxelColumnSample> columnCache;
        columnCache.reserve(8192);
        VoxelColumnCacheCounters columnCounters;
        for (;;) {
            AsyncVoxelGenerationRequest request;
            {
                std::unique_lock<std::mutex> lock(m_asyncNoncriticalGenerationMutex);
                m_asyncNoncriticalGenerationCv.wait(lock, [this]() {
                    return m_asyncNoncriticalGenerationStop ||
                        !m_asyncNoncriticalGenerationQueue.empty();
                });
                if (m_asyncNoncriticalGenerationStop) {
                    break;
                }
                request = std::move(m_asyncNoncriticalGenerationQueue.front());
                m_asyncNoncriticalGenerationQueue.pop_front();
            }

            SparseClipmapPolicy requestPolicy(request.config);
            generator.m_config = requestPolicy.Config();
            VoxelBrickPayload payload;
            payload.coord = request.coord;
            payload.slot = UINT32_MAX;
            payload.lastTouchedFrame = request.requestFrame;
            columnCounters = {};
            const auto start = std::chrono::steady_clock::now();
            generator.GenerateVoxelBrickPayload(
                payload,
                requestPolicy,
                &columnCache,
                &columnCounters);
            const float elapsedMs = ElapsedMs(start, std::chrono::steady_clock::now());
            if (columnCache.size() > 65536u) {
                columnCache.clear();
                columnCache.reserve(8192);
            }

            AsyncVoxelGenerationResult result;
            result.coord = request.coord;
            result.brick = std::move(payload);
            result.requestFrame = request.requestFrame;
            result.editRevision = request.editRevision;
            result.workerMs = elapsedMs;
            result.visibleCritical = request.visibleCritical;
            {
                std::lock_guard<std::mutex> lock(m_asyncNoncriticalGenerationMutex);
                if (m_asyncNoncriticalGenerationStop) {
                    break;
                }
                m_asyncNoncriticalGenerationResults.push_back(std::move(result));
            }
        }
    });
}

void SparseClipmapTileCache::StopAsyncNoncriticalVoxelGenerationWorker()
{
    {
        std::lock_guard<std::mutex> lock(m_asyncNoncriticalGenerationMutex);
        m_asyncNoncriticalGenerationStop = true;
    }
    m_asyncNoncriticalGenerationCv.notify_all();
    if (m_asyncNoncriticalGenerationThread.joinable()) {
        m_asyncNoncriticalGenerationThread.join();
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncNoncriticalGenerationMutex);
        m_asyncNoncriticalGenerationQueue.clear();
        m_asyncNoncriticalGenerationResults.clear();
        m_asyncNoncriticalGenerationPending.clear();
        m_asyncNoncriticalGenerationStop = false;
    }
}

bool SparseClipmapTileCache::TryQueueAsyncNoncriticalVoxelGeneration(
    const SparseVoxelClipmapCoord& coord,
    uint32_t frameIndex,
    const SparseClipmapPolicy& policy)
{
    return TryQueueAsyncVoxelGeneration(coord, frameIndex, policy, false);
}

bool SparseClipmapTileCache::TryQueueAsyncVoxelGeneration(
    const SparseVoxelClipmapCoord& coord,
    uint32_t frameIndex,
    const SparseClipmapPolicy& policy,
    bool visibleCritical,
    bool allowVisibleReservation,
    bool bypassEnqueueLimit)
{
    const SparseClipmapConfig& config = policy.Config();
    const bool coordIsVisibleCritical =
        m_visiblePriorityVoxelSet.find(coord) != m_visiblePriorityVoxelSet.end();
    const bool coordIsVisibleReservation =
        m_asyncVisibleReservations.find(coord) !=
        m_asyncVisibleReservations.end();
    const bool canUseVisibleReservation =
        visibleCritical && allowVisibleReservation && coordIsVisibleReservation;
    if ((visibleCritical && !config.asyncVisibleCriticalGeneration) ||
        (!visibleCritical && !config.asyncNoncriticalGeneration) ||
        policy.Config().asyncNoncriticalGenerationQueueMax == 0u ||
        policy.Config().sharedVoxelColumnCache ||
        // Per-coord edit gate: the async worker generates pristine bricks (its
        // generator has no edit store), so only bricks whose world AABB overlaps
        // an edit overlay must stay on the edit-aware sync path. The old global
        // "any edit anywhere" veto meant one brush stroke permanently disabled
        // async generation world-wide — every ring recenter after that streamed
        // at inline serial rates, and the raymarch showed miss-fallback pixels
        // (blue valley-atmosphere low / black high) until bricks caught up.
        VoxelBrickCoordIntersectsEditOverlays(coord, policy) ||
        (visibleCritical
            ? (!coordIsVisibleCritical && !(allowVisibleReservation && coordIsVisibleReservation))
            : coordIsVisibleCritical || coordIsVisibleReservation) ||
        m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end() ||
        m_queuedVoxelSet.find(coord) == m_queuedVoxelSet.end() ||
        (!canUseVisibleReservation &&
         !m_voxelInterestSet.empty() &&
         m_voxelInterestSet.find(coord) == m_voxelInterestSet.end())) {
        return false;
    }

    StartAsyncNoncriticalVoxelGenerationWorkerIfNeeded();
    if (!m_asyncNoncriticalGenerationThread.joinable()) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(m_asyncNoncriticalGenerationMutex);
        if (m_asyncNoncriticalGenerationPending.find(coord) !=
            m_asyncNoncriticalGenerationPending.end()) {
            return true;
        }
        const uint32_t enqueuedThisFrame = visibleCritical
            ? m_asyncVisibleCriticalGenerationEnqueuedLastFrame
            : m_asyncNoncriticalGenerationEnqueuedLastFrame;
        const uint32_t enqueueLimit = visibleCritical
            ? config.asyncVisibleCriticalGenerationMaxEnqueuePerFrame
            : config.asyncNoncriticalGenerationMaxEnqueuePerFrame;
        if (!bypassEnqueueLimit && enqueuedThisFrame >= enqueueLimit) {
            return false;
        }
        if (m_asyncNoncriticalGenerationPending.size() >=
            static_cast<size_t>(config.asyncNoncriticalGenerationQueueMax)) {
            return false;
        }

        AsyncVoxelGenerationRequest request;
        request.coord = coord;
        request.config = policy.Config();
        request.requestFrame = frameIndex;
        request.editRevision = m_edits ? m_edits->RevisionSerial() : 0ull;
        request.visibleCritical = visibleCritical;
        m_asyncNoncriticalGenerationPending.insert(coord);
        m_asyncNoncriticalGenerationQueue.push_back(std::move(request));
    }
    m_asyncNoncriticalGenerationCv.notify_one();
    if (visibleCritical) {
        ++m_asyncVisibleCriticalGenerationEnqueuedLastFrame;
    } else {
        ++m_asyncNoncriticalGenerationEnqueuedLastFrame;
    }
    return true;
}

uint32_t SparseClipmapTileCache::QueueAsyncVoxelGenerationMatchingPriority(
    bool requireVisiblePriority,
    uint32_t frameIndex,
    const SparseClipmapPolicy& policy)
{
    const SparseClipmapConfig& config = policy.Config();
    const bool asyncAllowed =
        requireVisiblePriority
            ? config.asyncVisibleCriticalGeneration
            : config.asyncNoncriticalGeneration;
    if (!asyncAllowed ||
        config.asyncNoncriticalGenerationQueueMax == 0u ||
        m_voxelGenerationQueue.empty()) {
        // No global edit veto here: TryQueueAsyncVoxelGeneration filters
        // edit-overlapping coords per brick.
        return 0u;
    }

    uint32_t queuedAsync = 0u;
    const uint32_t asyncEnqueueLimit = requireVisiblePriority
        ? config.asyncVisibleCriticalGenerationMaxEnqueuePerFrame
        : config.asyncNoncriticalGenerationMaxEnqueuePerFrame;
    if (requireVisiblePriority && !m_asyncVisibleReservations.empty()) {
        struct VisibleCandidate {
            SparseVoxelClipmapCoord coord;
            uint32_t deadlineFrame = UINT32_MAX;
            uint32_t sampleIndex = UINT32_MAX;
            uint32_t firstFrame = UINT32_MAX;
            uint32_t currentVisible = 0u;
        };
        std::vector<VisibleCandidate> candidates;
        candidates.reserve(m_voxelGenerationQueue.size());
        for (const SparseVoxelClipmapCoord& coord : m_voxelGenerationQueue) {
            const bool currentVisible =
                m_visiblePriorityVoxelSet.find(coord) != m_visiblePriorityVoxelSet.end();
            const auto reservationIt = m_asyncVisibleReservations.find(coord);
            const bool visibleReservation =
                reservationIt != m_asyncVisibleReservations.end();
            if (!currentVisible && !visibleReservation) {
                continue;
            }
            if (!visibleReservation &&
                !m_voxelInterestSet.empty() &&
                m_voxelInterestSet.find(coord) == m_voxelInterestSet.end()) {
                continue;
            }
            if (m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end()) {
                continue;
            }
            VisibleCandidate candidate;
            candidate.coord = coord;
            candidate.currentVisible = currentVisible ? 1u : 0u;
            if (currentVisible) {
                candidate.deadlineFrame = frameIndex;
                candidate.sampleIndex = 0u;
                candidate.firstFrame = frameIndex;
            } else {
                candidate.deadlineFrame = reservationIt->second.deadlineFrame;
                candidate.sampleIndex = reservationIt->second.sampleIndex;
                candidate.firstFrame = reservationIt->second.firstFrame;
            }
            candidates.push_back(candidate);
        }
        std::sort(
            candidates.begin(),
            candidates.end(),
            [](const VisibleCandidate& a, const VisibleCandidate& b) {
                if (a.currentVisible != b.currentVisible) {
                    return a.currentVisible > b.currentVisible;
                }
                if (a.deadlineFrame != b.deadlineFrame) {
                    return a.deadlineFrame < b.deadlineFrame;
                }
                if (a.sampleIndex != b.sampleIndex) {
                    return a.sampleIndex < b.sampleIndex;
                }
                if (a.firstFrame != b.firstFrame) {
                    return a.firstFrame < b.firstFrame;
                }
                if (a.coord.ring != b.coord.ring) {
                    return a.coord.ring < b.coord.ring;
                }
                if (a.coord.y != b.coord.y) {
                    return a.coord.y < b.coord.y;
                }
                if (a.coord.x != b.coord.x) {
                    return a.coord.x < b.coord.x;
                }
                return a.coord.z < b.coord.z;
            });
        std::unordered_set<SparseVoxelClipmapCoord, SparseVoxelClipmapCoordHash> pendingSnapshot;
        size_t pendingCount = 0u;
        {
            std::lock_guard<std::mutex> lock(m_asyncNoncriticalGenerationMutex);
            pendingCount = m_asyncNoncriticalGenerationPending.size();
            pendingSnapshot = m_asyncNoncriticalGenerationPending;
        }
        const uint32_t pendingFillLimit =
            pendingCount >= static_cast<size_t>(config.asyncNoncriticalGenerationQueueMax)
                ? 0u
                : static_cast<uint32_t>(
                      std::min<size_t>(
                          static_cast<size_t>(config.asyncNoncriticalGenerationQueueMax) -
                              pendingCount,
                          static_cast<size_t>(std::numeric_limits<uint32_t>::max())));
        const uint32_t deadlineFillLimit =
            std::max(asyncEnqueueLimit, pendingFillLimit);
        for (const VisibleCandidate& candidate : candidates) {
            if (queuedAsync >= deadlineFillLimit) {
                break;
            }
            if (pendingSnapshot.find(candidate.coord) != pendingSnapshot.end()) {
                continue;
            }
            if (TryQueueAsyncVoxelGeneration(
                    candidate.coord,
                    frameIndex,
                    policy,
                    true,
                    true,
                    queuedAsync >= asyncEnqueueLimit)) {
                pendingSnapshot.insert(candidate.coord);
                ++queuedAsync;
            }
        }
        return queuedAsync;
    }
    // Bound the scan: while moving, the queue holds a large persistent missing-voxel
    // backlog (single async worker can't clear it instantly). Scanning the whole queue
    // every frame to find enqueue candidates was the dominant 'clip' pump cost. Cap the
    // scan; the queue persists so unscanned coords are picked up on following frames
    // (best-available render shows them coarse until then). No correctness change.
    uint32_t scanned = 0u;
    const uint32_t scanCap = std::max<uint32_t>(asyncEnqueueLimit * 6u, 384u);
    for (auto it = m_voxelGenerationQueue.begin();
         it != m_voxelGenerationQueue.end() &&
             queuedAsync < asyncEnqueueLimit &&
             scanned < scanCap;
         ++it) {
        ++scanned;
        const SparseVoxelClipmapCoord coord = *it;
        const bool visiblePriority =
            m_visiblePriorityVoxelSet.find(coord) != m_visiblePriorityVoxelSet.end() ||
            m_asyncVisibleReservations.find(coord) != m_asyncVisibleReservations.end();
        if (visiblePriority != requireVisiblePriority) {
            continue;
        }
        const bool visibleReservation =
            m_asyncVisibleReservations.find(coord) != m_asyncVisibleReservations.end();
        if (!visibleReservation &&
            !m_voxelInterestSet.empty() &&
            m_voxelInterestSet.find(coord) == m_voxelInterestSet.end()) {
            continue;
        }
        if (m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end()) {
            continue;
        }
        if (TryQueueAsyncVoxelGeneration(
                coord,
                frameIndex,
                policy,
                requireVisiblePriority)) {
            ++queuedAsync;
        }
    }
    return queuedAsync;
}

void SparseClipmapTileCache::PrioritizeAsyncVoxelGenerationQueue()
{
    std::lock_guard<std::mutex> lock(m_asyncNoncriticalGenerationMutex);
    if (m_asyncNoncriticalGenerationQueue.size() <= 1u) {
        for (AsyncVoxelGenerationRequest& request : m_asyncNoncriticalGenerationQueue) {
            if (m_visiblePriorityVoxelSet.find(request.coord) != m_visiblePriorityVoxelSet.end() ||
                m_asyncVisibleReservations.find(request.coord) != m_asyncVisibleReservations.end()) {
                request.visibleCritical = true;
            }
        }
        return;
    }

    for (AsyncVoxelGenerationRequest& request : m_asyncNoncriticalGenerationQueue) {
        if (m_visiblePriorityVoxelSet.find(request.coord) != m_visiblePriorityVoxelSet.end() ||
            m_asyncVisibleReservations.find(request.coord) != m_asyncVisibleReservations.end()) {
            request.visibleCritical = true;
        }
    }

    std::stable_sort(
        m_asyncNoncriticalGenerationQueue.begin(),
        m_asyncNoncriticalGenerationQueue.end(),
        [this](const AsyncVoxelGenerationRequest& a, const AsyncVoxelGenerationRequest& b) {
            const bool aCurrentVisible =
                m_visiblePriorityVoxelSet.find(a.coord) != m_visiblePriorityVoxelSet.end();
            const bool bCurrentVisible =
                m_visiblePriorityVoxelSet.find(b.coord) != m_visiblePriorityVoxelSet.end();
            if (aCurrentVisible != bCurrentVisible) {
                return aCurrentVisible;
            }

            const auto aReservation = m_asyncVisibleReservations.find(a.coord);
            const auto bReservation = m_asyncVisibleReservations.find(b.coord);
            const bool aReserved = aReservation != m_asyncVisibleReservations.end();
            const bool bReserved = bReservation != m_asyncVisibleReservations.end();
            if (aReserved != bReserved) {
                return aReserved;
            }
            if (aReserved && bReserved) {
                if (aReservation->second.deadlineFrame != bReservation->second.deadlineFrame) {
                    return aReservation->second.deadlineFrame < bReservation->second.deadlineFrame;
                }
                if (aReservation->second.sampleIndex != bReservation->second.sampleIndex) {
                    return aReservation->second.sampleIndex < bReservation->second.sampleIndex;
                }
                if (aReservation->second.firstFrame != bReservation->second.firstFrame) {
                    return aReservation->second.firstFrame < bReservation->second.firstFrame;
                }
            }
            if (a.visibleCritical != b.visibleCritical) {
                return a.visibleCritical;
            }
            if (a.requestFrame != b.requestFrame) {
                return a.requestFrame < b.requestFrame;
            }
            if (a.coord.ring != b.coord.ring) {
                return a.coord.ring < b.coord.ring;
            }
            if (a.coord.y != b.coord.y) {
                return a.coord.y < b.coord.y;
            }
            if (a.coord.x != b.coord.x) {
                return a.coord.x < b.coord.x;
            }
            return a.coord.z < b.coord.z;
        });
}

bool SparseClipmapTileCache::RemoveQueuedVoxelCoord(const SparseVoxelClipmapCoord& coord)
{
    bool removed = false;
    for (auto it = m_voxelGenerationQueue.begin(); it != m_voxelGenerationQueue.end();) {
        if (*it == coord) {
            it = m_voxelGenerationQueue.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    if (removed) {
        m_queuedVoxelSet.erase(coord);
        m_voxelBacklogFirstFrame.erase(coord);
        m_visiblePriorityVoxelSet.erase(coord);
        m_asyncVisibleReservations.erase(coord);
    }
    return removed;
}

void SparseClipmapTileCache::PruneAsyncVisibleReservations(
    uint32_t frameIndex,
    uint32_t staleFrames)
{
    if (!m_config.asyncVisibleCriticalGeneration) {
        m_asyncVisibleReservations.clear();
        return;
    }
    for (auto it = m_asyncVisibleReservations.begin();
         it != m_asyncVisibleReservations.end();) {
        const SparseVoxelClipmapCoord coord = it->first;
        const AsyncVisibleReservation& reservation = it->second;
        const bool stale =
            staleFrames != UINT32_MAX &&
            frameIndex > reservation.lastSeenFrame &&
            frameIndex - reservation.lastSeenFrame > staleFrames;
        if (stale ||
            m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end() ||
            m_queuedVoxelSet.find(coord) == m_queuedVoxelSet.end()) {
            it = m_asyncVisibleReservations.erase(it);
            continue;
        }
        ++it;
    }
}

uint32_t SparseClipmapTileCache::ApplyAsyncNoncriticalVoxelGenerationCompletions(
    uint32_t frameIndex,
    const SparseClipmapPolicy& policy,
    uint32_t maxNoncriticalApply,
    uint32_t maxVisibleCriticalApply,
    uint32_t maxVisibleReservationApply)
{
    m_asyncVisibleReservationAppliedLastFrame = 0u;
    m_asyncVisibleReservationApplyDeferredLastFrame = 0u;
    m_asyncVisibleReservationApplyLimitLastFrame = UINT32_MAX;
    if (!policy.Config().asyncNoncriticalGeneration &&
        !policy.Config().asyncVisibleCriticalGeneration) {
        StopAsyncNoncriticalVoxelGenerationWorker();
        RefreshStats();
        return 0u;
    }

    const uint32_t noncriticalApplyLimit = std::min<uint32_t>(
        maxNoncriticalApply == UINT32_MAX
            ? policy.Config().asyncNoncriticalGenerationMaxApplyPerFrame
            : maxNoncriticalApply,
        policy.Config().asyncNoncriticalGenerationMaxApplyPerFrame);
    const uint32_t visibleCriticalApplyLimit = std::min<uint32_t>(
        maxVisibleCriticalApply == UINT32_MAX
            ? policy.Config().asyncVisibleCriticalGenerationMaxApplyPerFrame
            : maxVisibleCriticalApply,
        policy.Config().asyncVisibleCriticalGenerationMaxApplyPerFrame);
    const uint32_t visibleReservationApplyLimit =
        maxVisibleReservationApply == UINT32_MAX
            ? UINT32_MAX
            : std::min<uint32_t>(
                  maxVisibleReservationApply,
                  policy.Config().asyncVisibleCriticalGenerationMaxApplyPerFrame);
    m_asyncVisibleReservationApplyLimitLastFrame = visibleReservationApplyLimit;
    if (noncriticalApplyLimit == 0u && visibleCriticalApplyLimit == 0u) {
        RefreshStats();
        return 0u;
    }

    const auto applyStart = std::chrono::steady_clock::now();
    uint32_t applied = 0u;
    uint32_t scanned = 0u;
    size_t maxScans = 0u;
    {
        std::lock_guard<std::mutex> lock(m_asyncNoncriticalGenerationMutex);
        maxScans = m_asyncNoncriticalGenerationResults.size();
    }

    uint32_t appliedNoncritical = 0u;
    uint32_t appliedVisibleCritical = 0u;
    uint32_t appliedVisibleReservation = 0u;
    while ((appliedNoncritical < noncriticalApplyLimit ||
            appliedVisibleCritical < visibleCriticalApplyLimit) &&
           scanned < static_cast<uint32_t>(maxScans)) {
        AsyncVoxelGenerationResult result;
        {
            std::lock_guard<std::mutex> lock(m_asyncNoncriticalGenerationMutex);
            if (m_asyncNoncriticalGenerationResults.empty()) {
                break;
            }
            result = std::move(m_asyncNoncriticalGenerationResults.front());
            m_asyncNoncriticalGenerationResults.pop_front();
        }
        ++scanned;

        const bool queuedVisibleCriticalResult = result.visibleCritical;
        const bool currentVisibleCriticalResult =
            m_visiblePriorityVoxelSet.find(result.coord) !=
                m_visiblePriorityVoxelSet.end();
        const bool currentVisibleReservationResult =
            m_asyncVisibleReservations.find(result.coord) !=
                m_asyncVisibleReservations.end();
        const bool visibleCriticalResult =
            queuedVisibleCriticalResult ||
            currentVisibleCriticalResult ||
            currentVisibleReservationResult;
        const bool visibleReservationResult =
            visibleCriticalResult &&
            !currentVisibleCriticalResult &&
            currentVisibleReservationResult;
        if ((visibleCriticalResult &&
             appliedVisibleCritical >= visibleCriticalApplyLimit) ||
            (!visibleCriticalResult &&
             appliedNoncritical >= noncriticalApplyLimit)) {
            std::lock_guard<std::mutex> lock(m_asyncNoncriticalGenerationMutex);
            m_asyncNoncriticalGenerationResults.push_back(std::move(result));
            continue;
        }
        if (visibleReservationResult &&
            appliedVisibleReservation >= visibleReservationApplyLimit) {
            ++m_asyncVisibleReservationApplyDeferredLastFrame;
            std::lock_guard<std::mutex> lock(m_asyncNoncriticalGenerationMutex);
            m_asyncNoncriticalGenerationResults.push_back(std::move(result));
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(m_asyncNoncriticalGenerationMutex);
            m_asyncNoncriticalGenerationPending.erase(result.coord);
        }
        if (visibleCriticalResult) {
            ++m_asyncVisibleCriticalGenerationCompletedLastFrame;
        } else {
            ++m_asyncNoncriticalGenerationCompletedLastFrame;
        }
        m_asyncNoncriticalGenerationWorkerMsLastFrame += result.workerMs;

        // A pristine async result is correct for any brick that does not overlap
        // an edit overlay NOW — edits elsewhere (or revision churn from physics
        // settling) don't change this brick's content. Only overlapping bricks
        // are discarded (they regen through the edit-aware path). The old
        // `staleEditRevision || editsActive` blanket threw away every in-flight
        // result once any edit existed, so post-edit streaming never recovered.
        const bool overlapsEditsNow =
            VoxelBrickCoordIntersectsEditOverlays(result.coord, policy);
        const bool stillVisibleCritical =
            m_visiblePriorityVoxelSet.find(result.coord) != m_visiblePriorityVoxelSet.end() ||
            m_asyncVisibleReservations.find(result.coord) !=
                m_asyncVisibleReservations.end();
        const bool noLongerInterested =
            !m_voxelInterestSet.empty() &&
            m_voxelInterestSet.find(result.coord) == m_voxelInterestSet.end() &&
            !(visibleCriticalResult && stillVisibleCritical);
        if (overlapsEditsNow ||
            noLongerInterested ||
            (visibleCriticalResult && !stillVisibleCritical)) {
            RemoveQueuedVoxelCoord(result.coord);
            if (visibleCriticalResult) {
                ++m_asyncVisibleCriticalGenerationDiscardedLastFrame;
            } else {
                ++m_asyncNoncriticalGenerationDiscardedLastFrame;
            }
            continue;
        }
        if (m_voxelSlotByCoord.find(result.coord) != m_voxelSlotByCoord.end()) {
            RemoveQueuedVoxelCoord(result.coord);
            if (visibleCriticalResult) {
                ++m_asyncVisibleCriticalGenerationDuplicateSyncLastFrame;
            } else {
                ++m_asyncNoncriticalGenerationDuplicateSyncLastFrame;
            }
            continue;
        }
        if (!visibleCriticalResult &&
            m_freeVoxelSlots.empty() &&
            m_voxelSlotByCoord.size() >= m_voxelBricks.size()) {
            ++m_asyncNoncriticalGenerationDiscardedLastFrame;
            continue;
        }

        const uint32_t slot = AllocateVoxelSlot(result.coord, frameIndex);
        if (slot == UINT32_MAX) {
            if (visibleCriticalResult) {
                ++m_asyncVisibleCriticalGenerationDiscardedLastFrame;
            } else {
                ++m_asyncNoncriticalGenerationDiscardedLastFrame;
            }
            continue;
        }
        result.brick.slot = slot;
        result.brick.lastTouchedFrame = frameIndex;
        m_voxelBricks[slot] = std::move(result.brick);
        m_voxelSlotByCoord[result.coord] = slot;
        RemoveQueuedVoxelCoord(result.coord);
        RecordVoxelGenerationTiming(result.coord, result.workerMs);
        ++m_backlogVoxelPumpedLastFrame;
        ++m_dirtySerial;
        ++m_voxelDirtySerial;
        MarkVoxelSlotDirty(slot);
        ++applied;
        if (visibleCriticalResult) {
            ++appliedVisibleCritical;
            ++m_asyncVisibleCriticalGenerationAppliedLastFrame;
            if (visibleReservationResult) {
                ++appliedVisibleReservation;
                ++m_asyncVisibleReservationAppliedLastFrame;
            }
        } else {
            ++appliedNoncritical;
            ++m_asyncNoncriticalGenerationAppliedLastFrame;
        }
    }
    m_asyncNoncriticalGenerationApplyMsLastFrame +=
        ElapsedMs(applyStart, std::chrono::steady_clock::now());
    RefreshStats(0u, 0u, applied, 0u);
    return applied;
}

SparseClipmapTileCache::InterestSignature SparseClipmapTileCache::BuildInterestSignature(
    float cameraX,
    float cameraY,
    float cameraZ,
    const SparseClipmapPolicy& policy,
    float forwardX,
    float forwardY,
    float forwardZ,
    float velocityX,
    float velocityY,
    float velocityZ,
    float predictionSeconds) const
{
    const SparseClipmapConfig& config = policy.Config();
    InterestSignature signature;
    const float footprintCameraQuantum = 1.0f / std::max(
        config.minCellSize,
        config.minCellSize * static_cast<float>(SPARSE_BRICK_SIZE) * 0.125f);
    const float cameraQuantum = config.footprintInterestSignature
        ? footprintCameraQuantum
        : (1.0f / std::max(1.0f, config.minCellSize * 0.5f));
    const float velocityQuantum = config.footprintInterestSignature
        ? (1.0f / std::max(config.motionLookaheadMinSpeed, config.minCellSize * 4.0f))
        : (1.0f / std::max(1.0f, config.minCellSize));
    signature.cameraX = QuantizeFloatToInt(cameraX, cameraQuantum);
    signature.cameraY = QuantizeFloatToInt(cameraY, cameraQuantum);
    signature.cameraZ = QuantizeFloatToInt(cameraZ, cameraQuantum);
    const float forwardQuantum = config.footprintInterestSignature ? 16.0f : 64.0f;
    signature.forwardX = QuantizeFloatToInt(forwardX, forwardQuantum);
    signature.forwardY = QuantizeFloatToInt(forwardY, forwardQuantum);
    signature.forwardZ = QuantizeFloatToInt(forwardZ, forwardQuantum);
    signature.velocityX = QuantizeFloatToInt(velocityX, velocityQuantum);
    signature.velocityY = QuantizeFloatToInt(velocityY, velocityQuantum);
    signature.velocityZ = QuantizeFloatToInt(velocityZ, velocityQuantum);
    signature.predictionMillis = QuantizeFloatToUint(predictionSeconds, 1000.0f);
    signature.startDistance = QuantizeFloatToUint(config.startDistance, 100.0f);
    signature.endDistance = QuantizeFloatToUint(config.endDistance, 100.0f);
    signature.minCellSize = QuantizeFloatToUint(config.minCellSize, 100.0f);
    signature.tileRadius = config.tileRadius;
    signature.tileSampleSide = config.tileSampleSide;
    signature.ringCount = config.ringCount;
    signature.heightClipmapEnabled = config.heightClipmapEnabled ? 1u : 0u;
    signature.voxelClipmapEnabled = config.voxelClipmapEnabled ? 1u : 0u;
    signature.voxelBrickRadiusXz = config.voxelBrickRadiusXz;
    signature.voxelBrickRadiusY = config.voxelBrickRadiusY;
    signature.voxelInterestCapacityPercent = config.voxelInterestCapacityPercent;
    signature.motionLookaheadMinSpeed = QuantizeFloatToUint(config.motionLookaheadMinSpeed, 100.0f);
    signature.motionLookaheadSteps = config.motionLookaheadSteps;
    signature.interestUpdateIntervalFrames = config.interestUpdateIntervalFrames;
    signature.footprintInterestSignature = config.footprintInterestSignature ? 1u : 0u;
    signature.backlogAwarePump = config.backlogAwarePump ? 1u : 0u;
    signature.pumpBudgetMs = QuantizeFloatToUint(config.pumpBudgetMs, 100.0f);
    signature.drainReuseDiagnostics = config.drainReuseDiagnostics ? 1u : 0u;
    signature.fallbackValidityClassifier = config.fallbackValidityClassifier ? 1u : 0u;
    signature.fallbackContractDiagnostics = config.fallbackContractDiagnostics ? 1u : 0u;
    signature.farSvoFallbackProof = config.farSvoFallbackProof ? 1u : 0u;
    signature.asyncNoncriticalGeneration = config.asyncNoncriticalGeneration ? 1u : 0u;
    signature.asyncVisibleCriticalGeneration = config.asyncVisibleCriticalGeneration ? 1u : 0u;
    signature.asyncNoncriticalGenerationQueueMax = config.asyncNoncriticalGenerationQueueMax;
    signature.asyncNoncriticalGenerationMaxEnqueuePerFrame =
        config.asyncNoncriticalGenerationMaxEnqueuePerFrame;
    signature.asyncNoncriticalGenerationMaxApplyPerFrame =
        config.asyncNoncriticalGenerationMaxApplyPerFrame;
    signature.asyncVisibleCriticalGenerationMaxEnqueuePerFrame =
        config.asyncVisibleCriticalGenerationMaxEnqueuePerFrame;
    signature.asyncVisibleCriticalGenerationMaxApplyPerFrame =
        config.asyncVisibleCriticalGenerationMaxApplyPerFrame;
    signature.voxelInterestDetail = config.voxelInterestDetail ? 1u : 0u;
    signature.voxelInterestSignatureReuse = config.voxelInterestSignatureReuse ? 1u : 0u;
    signature.voxelInterestSignatureReuseMaxAgeFrames =
        config.voxelInterestSignatureReuseMaxAgeFrames;
    signature.sharedVoxelColumnCache = config.sharedVoxelColumnCache ? 1u : 0u;
    signature.directVoxelFootprintColumns = config.directVoxelFootprintColumns ? 1u : 0u;
    signature.parallelWorkerColumnCache = config.parallelWorkerColumnCache ? 1u : 0u;
    signature.parallelVoxelPump = config.parallelVoxelPump ? 1u : 0u;
    signature.parallelVoxelPumpPersistentWorkers =
        config.parallelVoxelPumpPersistentWorkers ? 1u : 0u;
    signature.parallelVoxelPumpMaxWorkers = config.parallelVoxelPumpMaxWorkers;
    signature.parallelVoxelPumpMinBricks = config.parallelVoxelPumpMinBricks;
    return signature;
}

SparseClipmapTileCache::InterestSignature SparseClipmapTileCache::BuildVoxelInterestSignature(
    float cameraX,
    float cameraY,
    float cameraZ,
    const SparseClipmapPolicy& policy,
    float forwardX,
    float forwardY,
    float forwardZ,
    float velocityX,
    float velocityY,
    float velocityZ,
    float predictionSeconds) const
{
    const SparseClipmapConfig& config = policy.Config();
    InterestSignature signature = BuildInterestSignature(
        cameraX,
        cameraY,
        cameraZ,
        policy,
        forwardX,
        forwardY,
        forwardZ,
        velocityX,
        velocityY,
        velocityZ,
        predictionSeconds);
    const float fineVoxelWorldSize = std::max(
        1.0f,
        config.minCellSize * static_cast<float>(SPARSE_BRICK_SIZE));
    const float cameraQuantum = 1.0f / std::max(1.0f, fineVoxelWorldSize * 0.5f);
    const float cameraYQuantum = 1.0f / std::max(1.0f, fineVoxelWorldSize);
    signature.cameraX = QuantizeFloatToInt(cameraX, cameraQuantum);
    signature.cameraY = QuantizeFloatToInt(cameraY, cameraYQuantum);
    signature.cameraZ = QuantizeFloatToInt(cameraZ, cameraQuantum);
    // Stationary look-around fix: when the camera is NOT translating, the resident
    // voxel working set is view-INDEPENDENT (a radial surround), so pure yaw must
    // not invalidate the interest signature. Folding forward into the signature here
    // made every camera turn rebuild voxel interest and re-request generation
    // (genPrep ~9ms/frame churn while pressure-trim evicted behind). Drop forward
    // from the signature below the motion threshold so turning reuses the cached
    // interest set; forward returns the moment translation resumes (look-ahead).
    const float signatureVelocityLen =
        std::sqrt(velocityX * velocityX + velocityY * velocityY + velocityZ * velocityZ);
    const bool signatureStationary =
        StationaryViewIndependentInterestEnabled() &&
        signatureVelocityLen < config.motionLookaheadMinSpeed;
    if (signatureStationary) {
        signature.forwardX = 0;
        signature.forwardY = 0;
        signature.forwardZ = 0;
    } else {
        signature.forwardX = QuantizeFloatToInt(forwardX, 4.0f);
        signature.forwardY = QuantizeFloatToInt(forwardY, 4.0f);
        signature.forwardZ = QuantizeFloatToInt(forwardZ, 4.0f);
    }
    const float velocityQuantum = 1.0f / std::max(
        fineVoxelWorldSize,
        config.motionLookaheadMinSpeed);
    signature.velocityX = QuantizeFloatToInt(velocityX, velocityQuantum);
    signature.velocityY = QuantizeFloatToInt(velocityY, velocityQuantum);
    signature.velocityZ = QuantizeFloatToInt(velocityZ, velocityQuantum);
    return signature;
}

void SparseClipmapTileCache::RefreshInterestTouchFrames(uint32_t frameIndex) {
    for (const SparseClipmapTileCoord& coord : m_interestSet) {
        auto existing = m_slotByCoord.find(coord);
        if (existing != m_slotByCoord.end()) {
            m_tiles[existing->second].record.lastTouchedFrame = frameIndex;
        }
    }
    for (const SparseVoxelClipmapCoord& coord : m_voxelInterestSet) {
        auto existing = m_voxelSlotByCoord.find(coord);
        if (existing != m_voxelSlotByCoord.end()) {
            m_voxelBricks[existing->second].lastTouchedFrame = frameIndex;
        }
    }
}

bool SparseClipmapTileCache::BrickIntersectsEditOverlays(
    int32_t originX,
    int32_t originY,
    int32_t originZ,
    int32_t worldSize,
    int32_t halo) const
{
    if (!m_edits || m_edits->EditedBrickCount() == 0) {
        return false;
    }
    // Cache the overlay world-AABBs; rebuild only when the edit revision moves.
    // A few thousand overlays rebuild in tens of microseconds, and the per-brick
    // test below is a linear pass over small structs — vastly cheaper than the
    // CPU per-voxel fill it gates.
    if (m_overlayAabbCacheRevision != m_edits->RevisionSerial()) {
        m_overlayAabbCache.clear();
        m_edits->ForEachOverlay([&](const BrickEditOverlay& overlay) {
            OverlayAabb box{};
            if (TryWorldVoxelFromBrickLocal(overlay.coord.x, 0, &box.minX) &&
                TryWorldVoxelFromBrickLocal(overlay.coord.y, 0, &box.minY) &&
                TryWorldVoxelFromBrickLocal(overlay.coord.z, 0, &box.minZ) &&
                TryWorldVoxelFromBrickLocal(overlay.coord.x, SPARSE_BRICK_SIZE - 1u, &box.maxX) &&
                TryWorldVoxelFromBrickLocal(overlay.coord.y, SPARSE_BRICK_SIZE - 1u, &box.maxY) &&
                TryWorldVoxelFromBrickLocal(overlay.coord.z, SPARSE_BRICK_SIZE - 1u, &box.maxZ)) {
                m_overlayAabbCache.push_back(box);
            }
        });
        m_overlayAabbCacheRevision = m_edits->RevisionSerial();
    }
    const int32_t minX = originX - halo;
    const int32_t minY = originY - halo;
    const int32_t minZ = originZ - halo;
    const int32_t maxX = SaturatingAddInt32(originX, worldSize - 1 + halo);
    const int32_t maxY = SaturatingAddInt32(originY, worldSize - 1 + halo);
    const int32_t maxZ = SaturatingAddInt32(originZ, worldSize - 1 + halo);
    for (const OverlayAabb& box : m_overlayAabbCache) {
        if (box.minX <= maxX && box.maxX >= minX &&
            box.minY <= maxY && box.maxY >= minY &&
            box.minZ <= maxZ && box.maxZ >= minZ) {
            return true;
        }
    }
    return false;
}

bool SparseClipmapTileCache::VoxelBrickCoordIntersectsEditOverlays(
    const SparseVoxelClipmapCoord& coord,
    const SparseClipmapPolicy& policy) const
{
    if (!m_edits || m_edits->EditedBrickCount() == 0u) {
        return false;
    }
    const auto rings = policy.BuildRings();
    if (coord.ring < 0 || static_cast<uint32_t>(coord.ring) >= rings.size()) {
        // Can't resolve the world AABB — treat as edited so it stays on the
        // safe edit-aware sync path.
        return true;
    }
    // Mirror GenerateVoxelBrickPayload's origin math exactly so the enqueue/apply
    // gate and the generator agree on which bricks are edit-adjacent.
    const SparseClipmapRing& ring = rings[static_cast<uint32_t>(coord.ring)];
    const int32_t brickWorldSize = std::max(1, RoundToInt32Clamped(
        static_cast<double>(ring.cellSize) * static_cast<double>(SPARSE_BRICK_SIZE)));
    const int32_t originX = FloorToInt32Clamped(
        static_cast<double>(coord.x) * static_cast<double>(brickWorldSize));
    const int32_t originY = FloorToInt32Clamped(
        static_cast<double>(coord.y) * static_cast<double>(brickWorldSize));
    const int32_t originZ = FloorToInt32Clamped(
        static_cast<double>(coord.z) * static_cast<double>(brickWorldSize));
    return BrickIntersectsEditOverlays(
        originX, originY, originZ, brickWorldSize,
        std::max(1, RoundToInt32Clamped(ring.cellSize)));
}

uint32_t SparseClipmapTileCache::InvalidateEditedOverlays(
    const SparseEditStore& edits,
    const SparseClipmapPolicy& policy,
    uint64_t sinceRevision)
{
    if (!policy.IsEnabled() || m_voxelBricks.empty()) {
        return 0;
    }

    // EDIT-HITCH FIX: the old shape was O(all overlays ever made x all resident
    // bricks) with a SYNCHRONOUS CPU regeneration of every brick under ANY
    // historical overlay, re-run on every edit-revision bump -- during continuous
    // painting that was ~17ms of pumpVoxel work EVERY frame ("we recheck
    // everything"). Now: (1) only overlays touched since `sinceRevision` are
    // considered, and (2) each maps to its overlapping mid bricks by direct grid
    // math per ring (brick origin = coord * cellSize*BRICK_SIZE), expanded by one
    // ring cell of halo (generation samples a 1-cell halo around the brick, so an
    // edit just outside the core AABB must still invalidate -- the old version
    // missed that). A fresh paint stroke touches 1-2 near bricks -> a handful of
    // mid bricks across rings; the inline regeneration stays (it is small now and
    // keeps edits responsive at distance).
    const auto rings = policy.BuildRings();
    std::unordered_set<uint32_t> invalidatedSlots;
    edits.ForEachOverlay([&](const BrickEditOverlay& overlay) {
        if (overlay.lastGlobalRevision <= sinceRevision) {
            return;
        }
        int32_t editMinX = 0;
        int32_t editMinY = 0;
        int32_t editMinZ = 0;
        int32_t editMaxX = 0;
        int32_t editMaxY = 0;
        int32_t editMaxZ = 0;
        if (!TryWorldVoxelFromBrickLocal(overlay.coord.x, 0, &editMinX) ||
            !TryWorldVoxelFromBrickLocal(overlay.coord.y, 0, &editMinY) ||
            !TryWorldVoxelFromBrickLocal(overlay.coord.z, 0, &editMinZ) ||
            !TryWorldVoxelFromBrickLocal(overlay.coord.x, SPARSE_BRICK_SIZE - 1u, &editMaxX) ||
            !TryWorldVoxelFromBrickLocal(overlay.coord.y, SPARSE_BRICK_SIZE - 1u, &editMaxY) ||
            !TryWorldVoxelFromBrickLocal(overlay.coord.z, SPARSE_BRICK_SIZE - 1u, &editMaxZ)) {
            return;
        }

        for (uint32_t ring = 0; ring < static_cast<uint32_t>(rings.size()); ++ring) {
            const int32_t brickWorldSize = std::max(1, RoundToInt32Clamped(
                static_cast<double>(std::max(1.0f, rings[ring].cellSize)) *
                static_cast<double>(SPARSE_BRICK_SIZE)));
            const int32_t halo = std::max(1, RoundToInt32Clamped(
                static_cast<double>(std::max(1.0f, rings[ring].cellSize))));
            const int32_t cMinX = FloorDiv(editMinX - halo, brickWorldSize);
            const int32_t cMaxX = FloorDiv(editMaxX + halo, brickWorldSize);
            const int32_t cMinY = FloorDiv(editMinY - halo, brickWorldSize);
            const int32_t cMaxY = FloorDiv(editMaxY + halo, brickWorldSize);
            const int32_t cMinZ = FloorDiv(editMinZ - halo, brickWorldSize);
            const int32_t cMaxZ = FloorDiv(editMaxZ + halo, brickWorldSize);
            for (int32_t cz = cMinZ; cz <= cMaxZ; ++cz) {
                for (int32_t cy = cMinY; cy <= cMaxY; ++cy) {
                    for (int32_t cx = cMinX; cx <= cMaxX; ++cx) {
                        const SparseVoxelClipmapCoord coord{
                            static_cast<int32_t>(ring), cx, cy, cz };
                        const auto it = m_voxelSlotByCoord.find(coord);
                        if (it == m_voxelSlotByCoord.end() ||
                            it->second >= m_voxelBricks.size()) {
                            // NEVER-RESIDENT brick in the edit footprint: a carve
                            // can EXPOSE fully-interior bricks that were never
                            // surface-bearing, so nothing ever requested them. The
                            // raymarch then tunnels through the non-resident pages
                            // to sky (blue/black void) and heals only as slow as
                            // per-frame ray feedback DISCOVERS the missing bricks
                            // layer by layer. We know the carve volume right here —
                            // queue them proactively (front of queue, same shape as
                            // QueueVoxelRenderFeedbackCoord) so the pump fills them
                            // ahead of ray discovery.
                            m_voxelInterestSet.insert(coord);
                            if (m_queuedVoxelSet.insert(coord).second) {
                                m_voxelGenerationQueue.push_front(coord);
                                if (m_config.backlogAwarePump) {
                                    m_voxelBacklogFirstFrame.emplace(coord, 0u);
                                }
                            }
                            continue;
                        }
                        const VoxelBrickPayload& brick = m_voxelBricks[it->second];
                        if (brick.slot != UINT32_MAX && brick.coord == coord) {
                            invalidatedSlots.insert(it->second);
                        }
                    }
                }
            }
        }
    });

    // Regeneration is DEFERRED to a small per-frame budget (PumpEditedBrickRegens):
    // a full CPU 16^3 brick rebuild costs ~2.5ms, and a moving brush invalidates
    // several bricks per frame across rings — regenerating them inline was a
    // sustained ~17ms/frame (the measured edit-hitch floor even after scoping the
    // scan). These are mid-DISTANCE bricks; trailing an edit by a few frames is
    // invisible, a 17ms frame is not. The brick stays visibly stale (not dirty-
    // marked) until its budgeted regen runs.
    for (uint32_t slot : invalidatedSlots) {
        if (m_editRegenQueued.insert(slot).second) {
            m_editRegenQueue.push_back(slot);
        }
    }
    return static_cast<uint32_t>(invalidatedSlots.size());
}

uint32_t SparseClipmapTileCache::PumpEditedBrickRegens(
    const SparseClipmapPolicy& policy,
    uint32_t maxBricks)
{
    if (m_editRegenQueue.empty() || !policy.IsEnabled()) {
        return 0;
    }
    // Catch-up: if a fast stroke outpaces the drain, raise the budget a notch
    // rather than letting the queue grow without bound.
    if (m_editRegenQueue.size() > 16) {
        maxBricks = std::max(maxBricks * 2u, 4u);
    }
    uint32_t regenerated = 0;
    while (regenerated < maxBricks && !m_editRegenQueue.empty()) {
        const uint32_t slot = m_editRegenQueue.front();
        m_editRegenQueue.pop_front();
        m_editRegenQueued.erase(slot);
        if (slot >= m_voxelBricks.size() || m_voxelBricks[slot].slot == UINT32_MAX) {
            continue; // evicted/reused since queued
        }
        GenerateVoxelBrick(slot, policy);
        MarkVoxelSlotDirty(slot);
        ++regenerated;
    }
    if (regenerated != 0) {
        ++m_dirtySerial;
        ++m_voxelDirtySerial;
        RefreshStats(0, 0, regenerated, 0);
    }
    return regenerated;
}

uint32_t SparseClipmapTileCache::InvalidateEditedHeightTiles(
    const SparseEditStore& edits,
    const SparseClipmapPolicy& policy,
    uint64_t sinceRevision)
{
    if (!policy.IsEnabled() || m_tiles.empty()) {
        return 0;
    }
    const auto rings = policy.BuildRings();
    const uint32_t side = std::max(2u, policy.Config().tileSampleSide);
    uint32_t queued = 0;
    edits.ForEachOverlay([&](const BrickEditOverlay& overlay) {
        if (overlay.lastGlobalRevision <= sinceRevision) {
            return;
        }
        int32_t editMinX = 0, editMinZ = 0, editMaxX = 0, editMaxZ = 0, unusedY = 0;
        if (!TryWorldVoxelFromBrickLocal(overlay.coord.x, 0, &editMinX) ||
            !TryWorldVoxelFromBrickLocal(overlay.coord.z, 0, &editMinZ) ||
            !TryWorldVoxelFromBrickLocal(overlay.coord.x, SPARSE_BRICK_SIZE - 1u, &editMaxX) ||
            !TryWorldVoxelFromBrickLocal(overlay.coord.z, SPARSE_BRICK_SIZE - 1u, &editMaxZ) ||
            !TryWorldVoxelFromBrickLocal(overlay.coord.y, 0, &unusedY)) {
            return;
        }
        for (uint32_t ring = 0; ring < static_cast<uint32_t>(rings.size()); ++ring) {
            const double cellSize = static_cast<double>(std::max(1.0f, rings[ring].cellSize));
            const int32_t tileWorldSize = std::max(1, RoundToInt32Clamped(
                cellSize * static_cast<double>(side - 1u)));
            const int32_t halo = std::max(1, RoundToInt32Clamped(cellSize));
            const int32_t cMinX = FloorDiv(editMinX - halo, tileWorldSize);
            const int32_t cMaxX = FloorDiv(editMaxX + halo, tileWorldSize);
            const int32_t cMinZ = FloorDiv(editMinZ - halo, tileWorldSize);
            const int32_t cMaxZ = FloorDiv(editMaxZ + halo, tileWorldSize);
            for (int32_t cz = cMinZ; cz <= cMaxZ; ++cz) {
                for (int32_t cx = cMinX; cx <= cMaxX; ++cx) {
                    const SparseClipmapTileCoord coord{ static_cast<int32_t>(ring), cx, cz };
                    const auto it = m_slotByCoord.find(coord);
                    if (it == m_slotByCoord.end() || it->second >= m_tiles.size()) {
                        continue;
                    }
                    const uint32_t slot = it->second;
                    if (m_tiles[slot].record.slot == UINT32_MAX ||
                        !(m_tiles[slot].record.coord == coord)) {
                        continue;
                    }
                    if (m_editHeightTileQueued.insert(slot).second) {
                        m_editHeightTileQueue.push_back(slot);
                        ++queued;
                    }
                }
            }
        }
    });
    return queued;
}

uint32_t SparseClipmapTileCache::PumpEditedHeightTileRegens(
    const SparseClipmapPolicy& policy,
    uint32_t maxTiles)
{
    if (m_editHeightTileQueue.empty() || !policy.IsEnabled()) {
        m_editHeightFramesSinceSerialBump = 0;
        return 0;
    }
    if (m_editHeightTileQueue.size() > 12) {
        maxTiles = std::max(maxTiles * 2u, 4u);
    }
    uint32_t regenerated = 0;
    while (regenerated < maxTiles && !m_editHeightTileQueue.empty()) {
        const uint32_t slot = m_editHeightTileQueue.front();
        m_editHeightTileQueue.pop_front();
        m_editHeightTileQueued.erase(slot);
        if (slot >= m_tiles.size() || m_tiles[slot].record.slot == UINT32_MAX) {
            continue; // evicted/reused since queued
        }
        GenerateTile(slot, policy);
        MarkHeightSlotDirty(slot);
        ++regenerated;
    }
    if (regenerated == 0) {
        return 0;
    }
    // Coalesce the full-snapshot mesh rebuild: bump the serial (which the launcher
    // watches to rebuild+upload the whole mid mesh) at most every few frames while
    // the queue is still draining, and always once it empties — so a sustained
    // stroke rebuilds the mesh a handful of times per second, not every frame.
    ++m_editHeightFramesSinceSerialBump;
    const bool drained = m_editHeightTileQueue.empty();
    // The mid-MESH rebuild this serial bump triggers is a full snapshot + GPU
    // upload (no partial-dirty path for this resource). The mesh is the mid-
    // DISTANCE layer; the close ground the player carves is the mid-VOXEL
    // raymarch, which reflects the edit live. So rebuild the mesh when the stroke
    // pauses (queue drains) and only force a mid-stroke refresh roughly twice a
    // second, instead of every few frames, so a long continuous stroke does not
    // spin full-mesh rebuilds it cannot show anyway.
    if (drained || m_editHeightFramesSinceSerialBump >= 30u) {
        ++m_dirtySerial;
        ++m_heightDirtySerial;
        m_editHeightFramesSinceSerialBump = 0;
        // Oscillator trace (Loop 110): edit-refresh cadence bump (global).
        static const bool s_heightSerialTraceE =
            std::getenv("VENPOD_HEIGHT_SERIAL_TRACE") != nullptr;
        if (s_heightSerialTraceE) {
            spdlog::info(
                "HEIGHT_SERIAL_TRACE site=editRefresh drained={}", drained ? 1 : 0);
        }
    }
    return regenerated;
}

void SparseClipmapTileCache::UpdateInterest(
    float cameraX,
    float cameraY,
    float cameraZ,
    uint32_t frameIndex,
    const SparseClipmapPolicy& policy,
    float forwardX,
    float forwardY,
    float forwardZ,
    float velocityX,
    float velocityY,
    float velocityZ,
    float predictionSeconds)
{
    m_lastStatsFrame = frameIndex;
    m_prunedVoxelBacklogLastFrame = 0;
    m_newlyInterestedTilesLastFrame = 0;
    m_newlyInterestedVoxelBricksLastFrame = 0;
    m_noLongerInterestedTilesLastFrame = 0;
    m_noLongerInterestedVoxelBricksLastFrame = 0;
    m_residentInterestedTilesLastFrame = 0;
    m_residentInterestedVoxelBricksLastFrame = 0;
    m_reusedInterestedTilesLastFrame = 0;
    m_reusedInterestedVoxelBricksLastFrame = 0;
    m_voxelInterestLineMsLastFrame = 0.0f;
    m_voxelInterestAnchorMsLastFrame = 0.0f;
    m_voxelInterestSortEmitMsLastFrame = 0.0f;
    m_voxelInterestBacklogMsLastFrame = 0.0f;
    m_voxelInterestDiagnosticsMsLastFrame = 0.0f;
    m_voxelInterestCandidatesLastFrame = 0;
    m_voxelInterestCandidateAttemptsLastFrame = 0;
    m_voxelInterestCandidateDuplicateHitsLastFrame = 0;
    m_voxelInterestCandidateScoreUpdatesLastFrame = 0;
    m_voxelInterestCandidateMaxRingUniqueLastFrame = 0;
    m_voxelInterestCandidateMaxRingAttemptsLastFrame = 0;
    m_voxelInterestLineCandidateAttemptsLastFrame = 0;
    m_voxelInterestLineCandidateDuplicateHitsLastFrame = 0;
    m_voxelInterestLineCandidateScoreUpdatesLastFrame = 0;
    m_voxelInterestAnchorTerrainCandidateAttemptsLastFrame = 0;
    m_voxelInterestAnchorTerrainCandidateDuplicateHitsLastFrame = 0;
    m_voxelInterestAnchorTerrainCandidateScoreUpdatesLastFrame = 0;
    m_voxelInterestAnchorFootprintCandidateAttemptsLastFrame = 0;
    m_voxelInterestAnchorFootprintCandidateDuplicateHitsLastFrame = 0;
    m_voxelInterestAnchorFootprintCandidateScoreUpdatesLastFrame = 0;
    m_voxelInterestAnchorCameraCandidateAttemptsLastFrame = 0;
    m_voxelInterestAnchorCameraCandidateDuplicateHitsLastFrame = 0;
    m_voxelInterestAnchorCameraCandidateScoreUpdatesLastFrame = 0;
    m_voxelInterestEmittedLastFrame = 0;
    m_voxelInterestReusedLastFrame = 0;
    m_voxelInterestReuseAgeLastFrame = 0;
    m_voxelInterestBudgetedRebuildsLastFrame = 0;
    m_voxelInterestRingsRebuiltLastFrame = 0;
    m_backlogVoxelEnqueuedLastFrame = 0;
    m_backlogVoxelCarriedLastFrame = 0;
    m_backlogVoxelResidentSkipLastFrame = 0;
    m_visiblePriorityTaggedLastFrame = 0;
    m_visiblePriorityPrioritizedLastFrame = 0;
    m_visiblePriorityVoxelSet.clear();
    m_asyncNoncriticalGenerationEnqueuedLastFrame = 0;
    m_asyncNoncriticalGenerationCompletedLastFrame = 0;
    m_asyncNoncriticalGenerationAppliedLastFrame = 0;
    m_asyncNoncriticalGenerationDiscardedLastFrame = 0;
    m_asyncNoncriticalGenerationDuplicateSyncLastFrame = 0;
    m_asyncVisibleCriticalGenerationEnqueuedLastFrame = 0;
    m_asyncVisibleCriticalGenerationCompletedLastFrame = 0;
    m_asyncVisibleCriticalGenerationAppliedLastFrame = 0;
    m_asyncVisibleCriticalGenerationDiscardedLastFrame = 0;
    m_asyncVisibleCriticalGenerationDuplicateSyncLastFrame = 0;
    m_asyncVisibleReservationAppliedLastFrame = 0;
    m_asyncVisibleReservationApplyDeferredLastFrame = 0;
    m_asyncVisibleReservationApplyLimitLastFrame = UINT32_MAX;
    m_asyncNoncriticalGenerationWorkerMsLastFrame = 0.0f;
    m_asyncNoncriticalGenerationApplyMsLastFrame = 0.0f;
    m_persistentVoxelPumpWaitMsLastFrame = 0.0f;
    m_asyncNoncriticalGenerationWaitMsLastFrame = 0.0f;
    if (!policy.IsEnabled() || m_tiles.empty()) {
        m_interestSet.clear();
        m_voxelInterestSet.clear();
        m_voxelGenerationQueue.clear();
        m_queuedVoxelSet.clear();
        m_voxelBacklogFirstFrame.clear();
        m_visiblePriorityVoxelSet.clear();
        m_asyncVisibleReservations.clear();
        m_lastInterestSignatureValid = false;
        m_lastVoxelInterestSignatureValid = false;
        m_lastInterestUpdateFrame = frameIndex;
        m_interestReusedLastFrame = 0;
        RefreshStats();
        m_stats.heightInterestAnchors = 0;
        m_stats.voxelInterestAnchors = 0;
        return;
    }

    cameraX = FiniteOr(cameraX, 0.0f);
    cameraY = FiniteOr(cameraY, 0.0f);
    cameraZ = FiniteOr(cameraZ, 0.0f);
    m_lastCameraYForStats = cameraY;
    forwardX = FiniteOr(forwardX, 0.0f);
    forwardY = FiniteOr(forwardY, 0.0f);
    forwardZ = FiniteOr(forwardZ, 0.0f);
    velocityX = FiniteOr(velocityX, 0.0f);
    velocityY = FiniteOr(velocityY, 0.0f);
    velocityZ = FiniteOr(velocityZ, 0.0f);
    predictionSeconds = std::max(0.0f, FiniteOr(predictionSeconds, 0.0f));

    // CLIPINTEREST PROFILE (env-gated, VENPOD_CLIPINTEREST_PROFILE=1): split UpdateInterest into
    // direct per-phase timers so the actual O(N) operation is MEASURED, not inferred from the
    // aggregate `clip` timer. Logs one line/frame: reuse reason, fullRebuild, set sizes, phase ms.
    static const bool ciProfile = (std::getenv("VENPOD_CLIPINTEREST_PROFILE") != nullptr);
    const auto ciEntryT = std::chrono::steady_clock::now();
    const size_t ciSetSizeBefore = m_interestSet.size();
    const size_t ciVoxelSizeBefore = m_voxelInterestSet.size();
    const auto ciSigT0 = std::chrono::steady_clock::now();
    const InterestSignature signature = BuildInterestSignature(
        cameraX,
        cameraY,
        cameraZ,
        policy,
        forwardX,
        forwardY,
        forwardZ,
        velocityX,
        velocityY,
        velocityZ,
        predictionSeconds);
    const double ciSigMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ciSigT0).count();
    const bool intervalReuse =
        m_lastInterestSignatureValid &&
        policy.Config().interestUpdateIntervalFrames > 1u &&
        frameIndex - m_lastInterestUpdateFrame < policy.Config().interestUpdateIntervalFrames;
    // Signature-churn hysteresis (Loop 101): under an edit-walk the quantized
    // camera/velocity signature flip-flops across quantum boundaries, firing
    // full rebuilds every 2-3 frames (~0.85ms/frame average, measured). Require
    // a CHANGED signature to hold for one extra frame before it forces a
    // rebuild — genuine motion still rebuilds (one frame later, under the
    // 2-frame interval anyway); boundary oscillation reuses instead.
    bool signatureChurnReuse = false;
    if (m_lastInterestSignatureValid &&
        !(signature == m_lastInterestSignature) &&
        !intervalReuse) {
        // Oscillation is sub-quantum by definition; a genuine fast move or
        // teleport must rebuild NOW (the stale-origin-skip contract).
        const float rebuildDx = cameraX - m_lastInterestRebuildCameraX;
        const float rebuildDy = cameraY - m_lastInterestRebuildCameraY;
        const float rebuildDz = cameraZ - m_lastInterestRebuildCameraZ;
        const float rebuildDistSq =
            rebuildDx * rebuildDx + rebuildDy * rebuildDy + rebuildDz * rebuildDz;
        const bool smallMove = rebuildDistSq < (18.0f * 18.0f);
        if (!smallMove) {
            m_pendingInterestSignatureValid = false;
        } else if (m_pendingInterestSignatureValid &&
            signature == m_pendingInterestSignature) {
            // Held for a second frame — let the rebuild proceed.
            m_pendingInterestSignatureValid = false;
        } else {
            m_pendingInterestSignature = signature;
            m_pendingInterestSignatureValid = true;
            signatureChurnReuse = true;
        }
    }
    if (m_lastInterestSignatureValid &&
        (signature == m_lastInterestSignature || intervalReuse || signatureChurnReuse)) {
        m_interestReusedLastFrame = 1;
        const bool ciSigMatch = (signature == m_lastInterestSignature);
        const auto ciRefreshT0 = std::chrono::steady_clock::now();
        RefreshInterestTouchFrames(frameIndex);
        const double ciRefreshMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ciRefreshT0).count();
        const auto ciStatsT0 = std::chrono::steady_clock::now();
        RefreshStats();
        const double ciStatsMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ciStatsT0).count();
        if (ciProfile) {
            spdlog::info(
                "CLIPINTEREST frame={} reuse={} fullRebuild=0 interval={} lastUpd={} setSize={} voxelSize={} "
                "sigMs={:.3f} refreshMs={:.3f} statsMs={:.3f} totalMs={:.3f}",
                frameIndex, ciSigMatch ? "sig" : "interval",
                policy.Config().interestUpdateIntervalFrames, m_lastInterestUpdateFrame,
                ciSetSizeBefore, ciVoxelSizeBefore, ciSigMs, ciRefreshMs, ciStatsMs,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ciEntryT).count());
        }
        return;
    }

    m_interestReusedLastFrame = 0;
    const auto ciRebuildBodyT0 = std::chrono::steady_clock::now();
    std::unordered_set<SparseClipmapTileCoord, SparseClipmapTileCoordHash> previousInterestSet;
    if (policy.Config().drainReuseDiagnostics) {
        previousInterestSet = m_interestSet;
    }
    m_interestSet.clear();
    m_generationQueue.clear();
    m_queuedSet.clear();
    const auto rings = policy.BuildRings();
    const int32_t radius = static_cast<int32_t>(policy.Config().tileRadius);
    const float tileCells = static_cast<float>(policy.Config().tileSampleSide - 1u);

    struct InterestAnchor {
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
        int32_t radiusBias = 0;
    };
    const float forwardLenXz = std::sqrt(forwardX * forwardX + forwardZ * forwardZ);
    const float invForwardLenXz = forwardLenXz > 0.001f ? 1.0f / forwardLenXz : 0.0f;
    const float forwardNormX = forwardX * invForwardLenXz;
    const float forwardNormZ = forwardZ * invForwardLenXz;
    const float predictedX = FiniteOr(cameraX + velocityX * predictionSeconds, cameraX);
    const float predictedY = FiniteOr(cameraY + velocityY * predictionSeconds, cameraY);
    const float predictedZ = FiniteOr(cameraZ + velocityZ * predictionSeconds, cameraZ);
    const float velocityLenXz = std::sqrt(velocityX * velocityX + velocityZ * velocityZ);
    const bool useMotionLookahead =
        predictionSeconds > 0.0f &&
        velocityLenXz >= policy.Config().motionLookaheadMinSpeed;
    // The forward/look-direction interest bias (the forward anchor + view fan)
    // projects the streamed-terrain region toward where the camera LOOKS. That is
    // useful while MOVING (pre-load the path), but while standing still it makes a
    // pure camera TURN sweep the whole interest region around the player -> a flood
    // of generate-ahead + evict-behind every frame = the measured look-around lag
    // (genPrep/hiddenExact/pressureTrim spike on turn). Gate the look-bias on
    // actually moving; when stationary, interest stays a camera-centred disc so
    // turning in place re-streams nothing. Env-overridable for A/B.
    // Default ON (was opt-in): profiling proved a pure camera TURN (fixed position)
    // sweeps the view-directional height interest, regenerating tiles -> HeightDirty
    // Serial climbed 449->971 over one stationary 360 -> ~20 full 1.5M-face mid-mesh
    // re-uploads of UNCHANGED terrain (41-58ms spikes). A/B: gating the look bias to
    // moving-only cut those uploads 20->2. So honor the unified stationary toggle by
    // default (look bias only while translating); the explicit env still forces A/B.
    // useMotionLookahead is velocity(translation)-based, so pure yaw never counts as
    // moving -> stationary turn keeps a camera-centred disc and re-streams nothing.
    static const char* sparseInterestLookBiasEnv =
        std::getenv("VENPOD_SPARSE_INTEREST_LOOK_BIAS_MOVING_ONLY");
    static const bool sparseInterestLookBiasMovingOnly =
        sparseInterestLookBiasEnv != nullptr
            ? std::atoi(sparseInterestLookBiasEnv) != 0
            : StationaryViewIndependentInterestEnabled();
    const bool applyLookBias = useMotionLookahead || !sparseInterestLookBiasMovingOnly;
    uint32_t heightAnchorCount = 0;
    if (policy.Config().heightClipmapEnabled) {
    for (uint32_t ring = 0; ring < rings.size(); ++ring) {
        const float tileWorldSize = std::max(1.0f, rings[ring].cellSize * tileCells);
        std::vector<InterestAnchor> anchors;
        anchors.reserve(3u + policy.Config().motionLookaheadSteps);
        anchors.push_back({cameraX, cameraY, cameraZ, 0});
        if (useMotionLookahead) {
            const uint32_t steps = std::max(1u, policy.Config().motionLookaheadSteps);
            for (uint32_t step = 1u; step <= steps; ++step) {
                const float t = static_cast<float>(step) / static_cast<float>(steps);
                anchors.push_back({
                    cameraX + (predictedX - cameraX) * t,
                    cameraY + (predictedY - cameraY) * t,
                    cameraZ + (predictedZ - cameraZ) * t,
                    -radius
                });
            }
        }
        if (applyLookBias) {
            anchors.push_back(
                {
                    cameraX + forwardNormX * tileWorldSize * std::max(1.0f, static_cast<float>(radius)),
                    cameraY + forwardY * tileWorldSize * 0.25f,
                    cameraZ + forwardNormZ * tileWorldSize * std::max(1.0f, static_cast<float>(radius)),
                    -std::max(1, radius / 2)
                });
        }
        anchors.push_back({predictedX, predictedY, predictedZ, -std::max(1, radius / 2)});

        const auto queueHeightCoord = [&](const SparseClipmapTileCoord& coord) {
            m_interestSet.insert(coord);

            auto existing = m_slotByCoord.find(coord);
            if (existing != m_slotByCoord.end()) {
                m_tiles[existing->second].record.lastTouchedFrame = frameIndex;
                return;
            }

            if (m_queuedSet.insert(coord).second) {
                m_generationQueue.push_back(coord);
            }
        };

        // Queue current/motion/forward centerline tiles before wider shells.
        // With small per-frame clipmap budgets this gives the streamer a
        // continuous visual breadcrumb path instead of spending the whole
        // budget on the local shell and only discovering the far predicted
        // tile later.
        for (const InterestAnchor& anchor : anchors) {
            const int32_t centerX = FloorToGridCoordClamped(anchor.x, tileWorldSize, radius + 2);
            const int32_t centerZ = FloorToGridCoordClamped(anchor.z, tileWorldSize, radius + 2);
            queueHeightCoord(SparseClipmapTileCoord{
                static_cast<int32_t>(ring),
                centerX,
                centerZ
            });
        }
        const uint32_t maxLineCoords = std::max<uint32_t>(
            2u,
            policy.Config().motionLookaheadSteps * 3u + 4u);
        if (useMotionLookahead) {
            for (const SparseClipmapTileCoord& coord : BuildTileLine2D(
                     static_cast<int32_t>(ring),
                     cameraX,
                     cameraZ,
                     predictedX,
                     predictedZ,
                     tileWorldSize,
                     maxLineCoords)) {
                queueHeightCoord(coord);
            }
        }
        const float forwardAnchorX =
            cameraX + forwardNormX * tileWorldSize * std::max(1.0f, static_cast<float>(radius));
        const float forwardAnchorZ =
            cameraZ + forwardNormZ * tileWorldSize * std::max(1.0f, static_cast<float>(radius));
        for (const SparseClipmapTileCoord& coord : BuildTileLine2D(
                 static_cast<int32_t>(ring),
                 cameraX,
                 cameraZ,
                 forwardAnchorX,
                 forwardAnchorZ,
                 tileWorldSize,
                 maxLineCoords)) {
            queueHeightCoord(coord);
        }
        // The screen can expose valley walls well outside the center ray. Queue
        // a bounded horizontal view fan so mid-distance height/column ownership
        // covers the visible silhouette without falling back to expensive
        // per-pixel far terrain searches. Only while MOVING - when stationary this
        // fan sweeps with the look direction and is the turn-in-place streaming lag.
        if (applyLookBias && forwardLenXz > 0.001f) {
            const float rightX = forwardNormZ;
            const float rightZ = -forwardNormX;
            const float fanDistance =
                tileWorldSize * std::max(1.0f, static_cast<float>(std::max(2, radius)));
            constexpr float kViewFanHalfWidth = 0.72f;
            for (int32_t fan = -2; fan <= 2; ++fan) {
                if (fan == 0) {
                    continue;
                }
                const float fanScale = static_cast<float>(fan) * 0.5f;
                const float fanEndX =
                    cameraX + forwardNormX * fanDistance + rightX * fanDistance * kViewFanHalfWidth * fanScale;
                const float fanEndZ =
                    cameraZ + forwardNormZ * fanDistance + rightZ * fanDistance * kViewFanHalfWidth * fanScale;
                for (const SparseClipmapTileCoord& coord : BuildTileLine2D(
                         static_cast<int32_t>(ring),
                         cameraX,
                         cameraZ,
                         fanEndX,
                         fanEndZ,
                         tileWorldSize,
                         maxLineCoords)) {
                    queueHeightCoord(coord);
                }
            }
        }

        const std::vector<InterestAnchor> shellAnchors = anchors;
        for (const InterestAnchor& anchor : shellAnchors) {
            const int32_t anchorRadius = std::max(1, radius + anchor.radiusBias);
            const int32_t centerX = FloorToGridCoordClamped(anchor.x, tileWorldSize, anchorRadius + 2);
            const int32_t centerZ = FloorToGridCoordClamped(anchor.z, tileWorldSize, anchorRadius + 2);
            ++heightAnchorCount;
            for (int32_t dz = -anchorRadius; dz <= anchorRadius; ++dz) {
                for (int32_t dx = -anchorRadius; dx <= anchorRadius; ++dx) {
                    queueHeightCoord(SparseClipmapTileCoord{
                        static_cast<int32_t>(ring),
                        SaturatingAddInt32(centerX, dx),
                        SaturatingAddInt32(centerZ, dz)
                    });
                }
            }
        }
    }
    }

    if (policy.Config().drainReuseDiagnostics) {
        for (const SparseClipmapTileCoord& coord : m_interestSet) {
            const bool wasPreviouslyInterested = previousInterestSet.erase(coord) != 0u;
            const bool resident = m_slotByCoord.find(coord) != m_slotByCoord.end();
            if (!wasPreviouslyInterested) {
                ++m_newlyInterestedTilesLastFrame;
            } else if (resident) {
                ++m_reusedInterestedTilesLastFrame;
            }
            if (resident) {
                ++m_residentInterestedTilesLastFrame;
            }
        }
        m_noLongerInterestedTilesLastFrame += static_cast<uint32_t>(std::min<size_t>(
            previousInterestSet.size(),
            static_cast<size_t>(std::numeric_limits<uint32_t>::max() - m_noLongerInterestedTilesLastFrame)));
    }

    const double ciHeightMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ciRebuildBodyT0).count();
    const auto ciStatsRbT0 = std::chrono::steady_clock::now();
    RefreshStats();
    const double ciStatsRbMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ciStatsRbT0).count();
    m_stats.heightInterestAnchors = heightAnchorCount;
    const auto ciVoxelT0 = std::chrono::steady_clock::now();
    UpdateVoxelInterest(
        cameraX,
        cameraY,
        cameraZ,
        frameIndex,
        policy,
        forwardX,
        forwardY,
        forwardZ,
        velocityX,
        velocityY,
        velocityZ,
        predictionSeconds);
    const double ciVoxelMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ciVoxelT0).count();
    m_lastInterestSignature = signature;
    m_lastInterestSignatureValid = true;
    m_lastInterestUpdateFrame = frameIndex;
    m_lastInterestRebuildCameraX = cameraX;
    m_lastInterestRebuildCameraY = cameraY;
    m_lastInterestRebuildCameraZ = cameraZ;
    if (ciProfile) {
        spdlog::info(
            "CLIPINTEREST frame={} reuse=none fullRebuild=1 interval={} setSize={}->{} voxelSize={}->{} "
            "sigMs={:.3f} heightMs={:.3f} statsMs={:.3f} voxelMs={:.3f} rebuildMs={:.3f} totalMs={:.3f}",
            frameIndex, policy.Config().interestUpdateIntervalFrames,
            ciSetSizeBefore, m_interestSet.size(), ciVoxelSizeBefore, m_voxelInterestSet.size(), ciSigMs,
            ciHeightMs, ciStatsRbMs, ciVoxelMs,
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ciRebuildBodyT0).count(),
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ciEntryT).count());
    }
}

uint32_t SparseClipmapTileCache::AllocateSlot(
    const SparseClipmapTileCoord& coord,
    uint32_t frameIndex)
{
    if (!m_freeSlots.empty()) {
        const uint32_t slot = m_freeSlots.back();
        m_freeSlots.pop_back();
        return slot;
    }

    uint32_t bestSlot = UINT32_MAX;
    uint32_t oldestFrame = std::numeric_limits<uint32_t>::max();
    for (uint32_t slot = 0; slot < m_tiles.size(); ++slot) {
        const SparseClipmapTileRecord& record = m_tiles[slot].record;
        if (record.slot == UINT32_MAX) {
            bestSlot = slot;
            break;
        }
        if (record.lastTouchedFrame < oldestFrame) {
            oldestFrame = record.lastTouchedFrame;
            bestSlot = slot;
        }
    }

    if (bestSlot == UINT32_MAX) {
        return UINT32_MAX;
    }

    const SparseClipmapTileCoord oldCoord = m_tiles[bestSlot].record.coord;
    m_slotByCoord.erase(oldCoord);
    ++m_midMeshResidencyEpoch;  // residency changed -> invalidate per-tile LOD cache
    m_tiles[bestSlot].packedSamples.clear();
    m_tiles[bestSlot].record = {};
    m_tiles[bestSlot].record.slot = bestSlot;
    m_tiles[bestSlot].record.coord = coord;
    m_tiles[bestSlot].record.lastTouchedFrame = frameIndex;
    ++m_dirtySerial;
    ++m_heightDirtySerial;
    MarkHeightSlotDirty(bestSlot);
    // Oscillator trace (Loop 110): slot reallocation churn.
    static const bool s_heightSerialTraceA =
        std::getenv("VENPOD_HEIGHT_SERIAL_TRACE") != nullptr;
    if (s_heightSerialTraceA) {
        spdlog::info(
            "HEIGHT_SERIAL_TRACE site=allocSerial coord=({},{},{}) slot={}",
            coord.ring, coord.x, coord.z, bestSlot);
    }
    return bestSlot;
}

uint32_t SparseClipmapTileCache::PumpGeneration(
    uint32_t maxTiles,
    uint32_t frameIndex,
    const SparseClipmapPolicy& policy)
{
    return PumpGeneration(maxTiles, maxTiles, frameIndex, policy);
}

uint32_t SparseClipmapTileCache::PumpGeneration(
    uint32_t maxHeightTiles,
    uint32_t maxVoxelBricks,
    uint32_t frameIndex,
    const SparseClipmapPolicy& policy)
{
    m_lastStatsFrame = frameIndex;
    m_pumpBudgetHitLastFrame = 0;
    m_backlogVoxelPumpedLastFrame = 0;
    m_backlogVoxelResidentSkipLastFrame = 0;
    m_generatedVoxelTimingCountLastFrame = 0;
    m_generatedVoxelMsAccumLastFrame = 0.0f;
    m_generatedVoxelMaxMsLastFrame = 0.0f;
    m_generatedVoxelBricksByRingLastFrame.fill(0u);
    m_sharedVoxelColumnHeightHitsLastFrame = 0;
    m_sharedVoxelColumnHeightMissesLastFrame = 0;
    m_sharedVoxelColumnReliefHitsLastFrame = 0;
    m_sharedVoxelColumnReliefMissesLastFrame = 0;
    m_parallelWorkerColumnCacheEntriesLastFrame = 0;
    m_parallelWorkerColumnHeightHitsLastFrame = 0;
    m_parallelWorkerColumnHeightMissesLastFrame = 0;
    m_parallelWorkerColumnReliefHitsLastFrame = 0;
    m_parallelWorkerColumnReliefMissesLastFrame = 0;
    m_parallelVoxelPumpBricksLastFrame = 0;
    m_parallelVoxelPumpWorkersLastFrame = 0;
    m_parallelVoxelPumpWallMsLastFrame = 0.0f;
    m_persistentVoxelPumpWaitMsLastFrame = 0.0f;
    m_asyncNoncriticalGenerationWaitMsLastFrame = 0.0f;
    m_heightPumpQueueMsLastFrame = 0.0f;
    m_heightPumpDispatchMsLastFrame = 0.0f;
    m_heightPumpJoinMsLastFrame = 0.0f;
    m_heightPumpWorkerMaxMsLastFrame = 0.0f;
    m_heightPumpGenerateMsLastFrame = 0.0f;
    m_heightPumpCommitMsLastFrame = 0.0f;
    m_heightPumpPendingTilesLastFrame = 0;
    m_heightPumpWorkersLastFrame = 0;
    if (policy.Config().sharedVoxelColumnCache) {
        m_sharedVoxelColumnCache.clear();
        m_sharedVoxelColumnCache.reserve(std::max<size_t>(
            m_sharedVoxelColumnCache.bucket_count(),
            static_cast<size_t>(SPARSE_BRICK_SIZE) *
                static_cast<size_t>(SPARSE_BRICK_SIZE) *
                256u));
    } else if (!m_sharedVoxelColumnCache.empty()) {
        m_sharedVoxelColumnCache.clear();
    }
    m_effectivePumpBudgetMsLastFrame =
        policy.Config().backlogAwarePump ? policy.Config().pumpBudgetMs : 0.0f;
    // Phase 1 hard pump time budget: always enforced, cannot be bypassed by the
    // coverage-emergency path that zeroes pumpBudgetMs.
    const float pumpHardBudgetMs = policy.Config().voxelPumpHardBudgetMs;
    const bool pumpHardBudgetActive = pumpHardBudgetMs > 0.0f;
    if (!policy.IsEnabled() || (maxHeightTiles == 0 && maxVoxelBricks == 0)) {
        RefreshStats();
        m_stats.pumpHeightMsLastFrame = 0.0f;
        m_stats.pumpVoxelMsLastFrame = 0.0f;
        return 0;
    }

    const auto heightPumpStart = std::chrono::steady_clock::now();
    uint32_t generated = 0;
    uint32_t evicted = 0;
    const bool parallelHeightPumpAllowed =
        policy.Config().heightClipmapEnabled &&
        policy.Config().parallelHeightPump &&
        policy.Config().parallelVoxelPumpMaxWorkers > 1u;
    uint32_t effectiveMaxHeightTiles = maxHeightTiles;
    if (pumpHardBudgetActive) {
        const uint32_t previousGeneratedHeight = m_stats.generatedTilesLastFrame;
        const float previousHeightPumpMs = m_stats.pumpHeightMsLastFrame;
        float heightMsPerTileEstimate = 0.0f;
        if (previousGeneratedHeight != 0u && previousHeightPumpMs > 0.0f) {
            heightMsPerTileEstimate =
                previousHeightPumpMs / static_cast<float>(previousGeneratedHeight);
        } else if (m_heightPumpLastNonzeroMsPerTile > 0.0f) {
            heightMsPerTileEstimate = m_heightPumpLastNonzeroMsPerTile;
        }
        if (std::isfinite(heightMsPerTileEstimate) && heightMsPerTileEstimate > 0.0f) {
            const uint32_t budgetTiles = std::max(
                1u,
                static_cast<uint32_t>(pumpHardBudgetMs / heightMsPerTileEstimate));
            effectiveMaxHeightTiles = std::min(effectiveMaxHeightTiles, budgetTiles);
        }
    }
    // Height tile generation is the dominant clip-section pump cost on a moving camera:
    // GenerateTile runs tileSampleSide^2 (33x33 = ~1089) heavy SparseTerrainGenerator
    // HeightAt evaluations per tile, and a cell-cross enqueues a burst of tiles that
    // generate single-threaded in one frame (measured: up to ~25ms). GenerateTile only
    // touches its own m_tiles[slot] payload and reads const terrain/policy, so it is
    // safe to fan across worker threads (exactly like the voxel brick pump below). The
    // queue drain + slot allocation + slot-map/dirty bookkeeping stay single-threaded
    // (they mutate shared maps); only the per-tile HeightAt work parallelizes. This is
    // coverage-neutral by construction: identical tiles, identical maxHeightTiles budget,
    // just off the single-thread critical path -- it cannot change which tiles stream.
    if (parallelHeightPumpAllowed) {
        struct PendingHeightGeneration {
            SparseClipmapTileCoord coord;
            uint32_t slot = UINT32_MAX;
        };
        std::vector<PendingHeightGeneration> pendingHeight;
        pendingHeight.reserve(effectiveMaxHeightTiles);
        const auto heightQueueStart = std::chrono::steady_clock::now();
        while (!m_generationQueue.empty() && generated < effectiveMaxHeightTiles) {
            const SparseClipmapTileCoord coord = m_generationQueue.front();
            m_generationQueue.pop_front();
            m_queuedSet.erase(coord);

            if (!m_interestSet.empty() && m_interestSet.find(coord) == m_interestSet.end()) {
                continue;
            }
            if (m_slotByCoord.find(coord) != m_slotByCoord.end()) {
                continue;
            }

            const bool wasFull = m_slotByCoord.size() >= m_tiles.size() && m_freeSlots.empty();
            const uint32_t slot = AllocateSlot(coord, frameIndex);
            if (slot == UINT32_MAX) {
                break;
            }
            evicted += wasFull ? 1u : 0u;
            m_tiles[slot].record.coord = coord;
            m_tiles[slot].record.slot = slot;
            m_tiles[slot].record.lastTouchedFrame = frameIndex;
            pendingHeight.push_back({coord, slot});
            ++generated;
        }
        m_heightPumpQueueMsLastFrame =
            ElapsedMs(heightQueueStart, std::chrono::steady_clock::now());
        m_heightPumpPendingTilesLastFrame = static_cast<uint32_t>(
            std::min<size_t>(
                pendingHeight.size(),
                static_cast<size_t>(std::numeric_limits<uint32_t>::max())));
        if (!pendingHeight.empty()) {
            const bool useHeightWorkers =
                pendingHeight.size() >=
                    static_cast<size_t>(std::max(2u, policy.Config().parallelHeightPumpMinTiles));
            const uint32_t heightWorkerCount = useHeightWorkers
                ? std::min<uint32_t>(
                      static_cast<uint32_t>(pendingHeight.size()),
                      policy.Config().parallelVoxelPumpMaxWorkers)
                : 1u;
            m_heightPumpWorkersLastFrame = heightWorkerCount;
            const auto heightGenerateStart = std::chrono::steady_clock::now();
            if (heightWorkerCount <= 1u) {
                const auto workerStart = std::chrono::steady_clock::now();
                for (const PendingHeightGeneration& item : pendingHeight) {
                    GenerateTile(item.slot, policy);
                }
                const float workerMs =
                    ElapsedMs(workerStart, std::chrono::steady_clock::now());
                m_heightPumpWorkerMaxMsLastFrame = workerMs;
            } else {
                std::vector<std::thread> heightWorkers;
                std::vector<float> heightWorkerElapsedMs(heightWorkerCount, 0.0f);
                heightWorkers.reserve(heightWorkerCount);
                // WORK-STEALING distribution (atomic cursor), not contiguous
                // count-chunks: per-tile cost skews ~50x across rings, so a
                // static partition made the join wait on the unluckiest worker
                // (the measured pumpHeight join wall) while the rest sat idle.
                // Same fix the mid-mesh extractor's workStealExtract proved.
                std::atomic<size_t> heightWorkCursor{0};
                const auto dispatchStart = std::chrono::steady_clock::now();
                for (uint32_t worker = 0u; worker < heightWorkerCount; ++worker) {
                    heightWorkers.emplace_back([this,
                                                &pendingHeight,
                                                &policy,
                                                &heightWorkerElapsedMs,
                                                &heightWorkCursor,
                                                worker]() {
                        const auto workerStart = std::chrono::steady_clock::now();
                        for (;;) {
                            const size_t index =
                                heightWorkCursor.fetch_add(1, std::memory_order_relaxed);
                            if (index >= pendingHeight.size()) {
                                break;
                            }
                            GenerateTile(pendingHeight[index].slot, policy);
                        }
                        heightWorkerElapsedMs[worker] =
                            ElapsedMs(workerStart, std::chrono::steady_clock::now());
                    });
                }
                m_heightPumpDispatchMsLastFrame =
                    ElapsedMs(dispatchStart, std::chrono::steady_clock::now());
                const uint64_t waitStartTicks = SDL_GetPerformanceCounter();
                const auto joinStart = std::chrono::steady_clock::now();
                for (std::thread& worker : heightWorkers) {
                    worker.join();
                }
                const float joinMs = ElapsedMs(joinStart, std::chrono::steady_clock::now());
                m_heightPumpJoinMsLastFrame = joinMs;
                m_persistentVoxelPumpWaitMsLastFrame += WaitTicksToMs(waitStartTicks);
                for (float workerMs : heightWorkerElapsedMs) {
                    m_heightPumpWorkerMaxMsLastFrame =
                        std::max(m_heightPumpWorkerMaxMsLastFrame, workerMs);
                }
            }
            m_heightPumpGenerateMsLastFrame =
                ElapsedMs(heightGenerateStart, std::chrono::steady_clock::now());
            // Single-threaded commit: publish slots + dirty marks in queue order.
            const auto heightCommitStart = std::chrono::steady_clock::now();
            for (const PendingHeightGeneration& item : pendingHeight) {
                m_slotByCoord[item.coord] = item.slot;
                ++m_midMeshResidencyEpoch;  // residency changed -> invalidate per-tile LOD cache
                ++m_dirtySerial;
                ++m_heightDirtySerial;
                MarkHeightSlotDirty(item.slot);
                // Oscillator trace (Loop 110).
                static const bool s_heightSerialTraceP =
                    std::getenv("VENPOD_HEIGHT_SERIAL_TRACE") != nullptr;
                if (s_heightSerialTraceP) {
                    spdlog::info(
                        "HEIGHT_SERIAL_TRACE site=parallelSerial coord=({},{},{}) slot={}",
                        item.coord.ring, item.coord.x, item.coord.z, item.slot);
                }
            }
            m_heightPumpCommitMsLastFrame =
                ElapsedMs(heightCommitStart, std::chrono::steady_clock::now());
            if (pumpHardBudgetActive && !m_generationQueue.empty()) {
                const float elapsedMs =
                    ElapsedMs(heightPumpStart, std::chrono::steady_clock::now());
                if (elapsedMs >= pumpHardBudgetMs) {
                    m_pumpBudgetHitLastFrame = 1;
                }
            }
        }
    } else {
        auto heightQueueStart = std::chrono::steady_clock::now();
        while (policy.Config().heightClipmapEnabled &&
               !m_generationQueue.empty() &&
               generated < effectiveMaxHeightTiles) {
            const SparseClipmapTileCoord coord = m_generationQueue.front();
            m_generationQueue.pop_front();
            m_queuedSet.erase(coord);

            if (!m_interestSet.empty() && m_interestSet.find(coord) == m_interestSet.end()) {
                continue;
            }

            if (m_slotByCoord.find(coord) != m_slotByCoord.end()) {
                continue;
            }

            const bool wasFull = m_slotByCoord.size() >= m_tiles.size() && m_freeSlots.empty();
            const uint32_t slot = AllocateSlot(coord, frameIndex);
            if (slot == UINT32_MAX) {
                m_heightPumpQueueMsLastFrame +=
                    ElapsedMs(heightQueueStart, std::chrono::steady_clock::now());
                break;
            }
            evicted += wasFull ? 1u : 0u;
            m_tiles[slot].record.coord = coord;
            m_tiles[slot].record.slot = slot;
            m_tiles[slot].record.lastTouchedFrame = frameIndex;
            const auto beforeGenerate = std::chrono::steady_clock::now();
            m_heightPumpQueueMsLastFrame +=
                ElapsedMs(heightQueueStart, beforeGenerate);
            ++m_heightPumpPendingTilesLastFrame;
            m_heightPumpWorkersLastFrame = 1u;
            const auto heightGenerateStart = std::chrono::steady_clock::now();
            GenerateTile(slot, policy);
            const float generatedTileMs =
                ElapsedMs(heightGenerateStart, std::chrono::steady_clock::now());
            m_heightPumpGenerateMsLastFrame += generatedTileMs;
            m_heightPumpWorkerMaxMsLastFrame =
                std::max(m_heightPumpWorkerMaxMsLastFrame, generatedTileMs);
            const auto heightCommitStart = std::chrono::steady_clock::now();
            m_slotByCoord[coord] = slot;
            ++m_midMeshResidencyEpoch;  // residency changed -> invalidate per-tile LOD cache
            ++generated;
            ++m_dirtySerial;
            ++m_heightDirtySerial;
            MarkHeightSlotDirty(slot);
            // Oscillator trace (Loop 110): name the tiles that keep regenerating.
            static const bool s_heightSerialTrace =
                std::getenv("VENPOD_HEIGHT_SERIAL_TRACE") != nullptr;
            if (s_heightSerialTrace) {
                spdlog::info(
                    "HEIGHT_SERIAL_TRACE site=pumpSerial coord=({},{},{}) slot={}",
                    coord.ring, coord.x, coord.z, slot);
            }
            m_heightPumpCommitMsLastFrame +=
                ElapsedMs(heightCommitStart, std::chrono::steady_clock::now());
            if (pumpHardBudgetActive && !m_generationQueue.empty()) {
                const float elapsedMs =
                    ElapsedMs(heightPumpStart, std::chrono::steady_clock::now());
                if (elapsedMs >= pumpHardBudgetMs) {
                    m_pumpBudgetHitLastFrame = 1;
                    break;
                }
            }
            heightQueueStart = std::chrono::steady_clock::now();
        }
        if (generated == 0u) {
            m_heightPumpQueueMsLastFrame +=
                ElapsedMs(heightQueueStart, std::chrono::steady_clock::now());
        }
    }
    const auto heightPumpEnd = std::chrono::steady_clock::now();
    const float heightPumpMsLastFrame = ElapsedMs(heightPumpStart, heightPumpEnd);
    if (generated != 0u &&
        std::isfinite(heightPumpMsLastFrame) &&
        heightPumpMsLastFrame > 0.0f) {
        m_heightPumpLastNonzeroMsPerTile =
            heightPumpMsLastFrame / static_cast<float>(generated);
    }
    if (pumpHardBudgetActive &&
        effectiveMaxHeightTiles < maxHeightTiles &&
        !m_generationQueue.empty()) {
        m_pumpBudgetHitLastFrame = 1;
    }

    const auto voxelPumpStart = std::chrono::steady_clock::now();
    uint32_t generatedVoxel = 0;
    uint32_t evictedVoxel = 0;
    const bool voxelPumpBudgetActive =
        policy.Config().backlogAwarePump &&
        policy.Config().pumpBudgetMs > 0.0f;
    const bool editOverlaysActive = m_edits && m_edits->EditedBrickCount() != 0u;
    const auto asyncGenerationPending = [this](const SparseVoxelClipmapCoord& coord) {
        std::lock_guard<std::mutex> lock(m_asyncNoncriticalGenerationMutex);
        return m_asyncNoncriticalGenerationPending.find(coord) !=
            m_asyncNoncriticalGenerationPending.end();
    };
    const bool parallelVoxelPumpAllowed =
        policy.Config().parallelVoxelPump &&
        !policy.Config().sharedVoxelColumnCache &&
        !editOverlaysActive &&
        maxVoxelBricks >= policy.Config().parallelVoxelPumpMinBricks;
    if (parallelVoxelPumpAllowed && !m_voxelGenerationQueue.empty()) {
        struct PendingVoxelGeneration {
            SparseVoxelClipmapCoord coord;
            uint32_t slot = UINT32_MAX;
            bool evicted = false;
        };

        const uint32_t parallelVoxelPumpLimit = voxelPumpBudgetActive
            ? std::min(maxVoxelBricks, policy.Config().parallelVoxelPumpMinBricks)
            : maxVoxelBricks;
        std::vector<PendingVoxelGeneration> pending;
        pending.reserve(parallelVoxelPumpLimit);
        while (!m_voxelGenerationQueue.empty() &&
               pending.size() < static_cast<size_t>(parallelVoxelPumpLimit)) {
            const SparseVoxelClipmapCoord coord = m_voxelGenerationQueue.front();
            m_voxelGenerationQueue.pop_front();
            m_queuedVoxelSet.erase(coord);
            m_voxelBacklogFirstFrame.erase(coord);

            if (!m_voxelInterestSet.empty() && m_voxelInterestSet.find(coord) == m_voxelInterestSet.end()) {
                continue;
            }
            if (m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end()) {
                ++m_backlogVoxelResidentSkipLastFrame;
                continue;
            }

            const bool wasFull =
                m_voxelSlotByCoord.size() >= m_voxelBricks.size() && m_freeVoxelSlots.empty();
            const uint32_t slot = AllocateVoxelSlot(coord, frameIndex);
            if (slot == UINT32_MAX) {
                break;
            }
            m_voxelBricks[slot].coord = coord;
            m_voxelBricks[slot].slot = slot;
            m_voxelBricks[slot].lastTouchedFrame = frameIndex;
            pending.push_back({coord, slot, wasFull});
        }

        if (!pending.empty()) {
            std::vector<float> elapsedMs(pending.size(), 0.0f);
            const bool useWorkerThreads =
                pending.size() >= static_cast<size_t>(policy.Config().parallelVoxelPumpMinBricks) &&
                policy.Config().parallelVoxelPumpMaxWorkers > 1u;
            const uint32_t workerCount = useWorkerThreads
                ? std::min<uint32_t>(
                    static_cast<uint32_t>(pending.size()),
                    policy.Config().parallelVoxelPumpMaxWorkers)
                : 1u;
            const bool useWorkerColumnCache =
                policy.Config().parallelWorkerColumnCache &&
                !policy.Config().sharedVoxelColumnCache &&
                !policy.Config().directVoxelFootprintColumns;
            const auto parallelStart = std::chrono::steady_clock::now();
            if (workerCount <= 1u) {
                std::unordered_map<uint64_t, VoxelColumnSample> workerColumnCache;
                VoxelColumnCacheCounters workerColumnCounters;
                std::unordered_map<uint64_t, VoxelColumnSample>* workerColumnCachePtr =
                    useWorkerColumnCache ? &workerColumnCache : nullptr;
                VoxelColumnCacheCounters* workerColumnCountersPtr =
                    useWorkerColumnCache ? &workerColumnCounters : nullptr;
                for (size_t index = 0; index < pending.size(); ++index) {
                    const auto generateStart = std::chrono::steady_clock::now();
                    GenerateVoxelBrick(
                        pending[index].slot,
                        policy,
                        workerColumnCachePtr,
                        workerColumnCountersPtr);
                    elapsedMs[index] = ElapsedMs(generateStart, std::chrono::steady_clock::now());
                }
                if (useWorkerColumnCache) {
                    m_parallelWorkerColumnCacheEntriesLastFrame += static_cast<uint32_t>(
                        std::min<size_t>(workerColumnCache.size(), std::numeric_limits<uint32_t>::max()));
                    m_parallelWorkerColumnHeightHitsLastFrame += workerColumnCounters.heightHits;
                    m_parallelWorkerColumnHeightMissesLastFrame += workerColumnCounters.heightMisses;
                    m_parallelWorkerColumnReliefHitsLastFrame += workerColumnCounters.reliefHits;
                    m_parallelWorkerColumnReliefMissesLastFrame += workerColumnCounters.reliefMisses;
                }
            } else {
                std::vector<VoxelColumnCacheCounters> workerColumnCounters(workerCount);
                std::vector<uint32_t> workerColumnEntries(workerCount, 0u);
                std::vector<uint32_t> pendingSlots;
                bool generatedWithPersistentWorkers = false;
                if (policy.Config().parallelVoxelPumpPersistentWorkers) {
                    pendingSlots.reserve(pending.size());
                    for (const PendingVoxelGeneration& item : pending) {
                        pendingSlots.push_back(item.slot);
                    }
                    generatedWithPersistentWorkers =
                        GenerateVoxelBricksWithPersistentWorkers(
                            pendingSlots,
                            policy,
                            useWorkerColumnCache,
                            elapsedMs,
                            workerColumnCounters,
                            workerColumnEntries,
                            workerCount);
                }
                if (!generatedWithPersistentWorkers) {
                    std::vector<std::thread> workers;
                    workers.reserve(workerCount);
                    for (uint32_t worker = 0u; worker < workerCount; ++worker) {
                        workers.emplace_back([this,
                                              &pending,
                                              &elapsedMs,
                                              &policy,
                                              worker,
                                              workerCount,
                                              useWorkerColumnCache,
                                              &workerColumnCounters,
                                              &workerColumnEntries]() {
                            std::unordered_map<uint64_t, VoxelColumnSample> workerColumnCache;
                            std::unordered_map<uint64_t, VoxelColumnSample>* workerColumnCachePtr =
                                useWorkerColumnCache ? &workerColumnCache : nullptr;
                            VoxelColumnCacheCounters* workerColumnCountersPtr =
                                useWorkerColumnCache ? &workerColumnCounters[worker] : nullptr;
                            const size_t begin =
                                (pending.size() * static_cast<size_t>(worker)) /
                                static_cast<size_t>(workerCount);
                            const size_t end =
                                (pending.size() * static_cast<size_t>(worker + 1u)) /
                                static_cast<size_t>(workerCount);
                            for (size_t index = begin; index < end; ++index) {
                                const auto generateStart = std::chrono::steady_clock::now();
                                GenerateVoxelBrick(
                                    pending[index].slot,
                                    policy,
                                    workerColumnCachePtr,
                                    workerColumnCountersPtr);
                                elapsedMs[index] = ElapsedMs(generateStart, std::chrono::steady_clock::now());
                            }
                            if (useWorkerColumnCache) {
                                workerColumnEntries[worker] = static_cast<uint32_t>(
                                    std::min<size_t>(
                                        workerColumnCache.size(),
                                        std::numeric_limits<uint32_t>::max()));
                            }
                        });
                    }
                    const uint64_t waitStartTicks = SDL_GetPerformanceCounter();
                    for (std::thread& worker : workers) {
                        worker.join();
                    }
                    m_persistentVoxelPumpWaitMsLastFrame += WaitTicksToMs(waitStartTicks);
                }
                if (useWorkerColumnCache) {
                    for (uint32_t worker = 0u; worker < workerCount; ++worker) {
                        m_parallelWorkerColumnCacheEntriesLastFrame += workerColumnEntries[worker];
                        m_parallelWorkerColumnHeightHitsLastFrame += workerColumnCounters[worker].heightHits;
                        m_parallelWorkerColumnHeightMissesLastFrame += workerColumnCounters[worker].heightMisses;
                        m_parallelWorkerColumnReliefHitsLastFrame += workerColumnCounters[worker].reliefHits;
                        m_parallelWorkerColumnReliefMissesLastFrame += workerColumnCounters[worker].reliefMisses;
                    }
                }
            }
            m_parallelVoxelPumpBricksLastFrame =
                static_cast<uint32_t>(
                    std::min<size_t>(pending.size(), static_cast<size_t>(std::numeric_limits<uint32_t>::max())));
            m_parallelVoxelPumpWorkersLastFrame = workerCount;
            m_parallelVoxelPumpWallMsLastFrame =
                ElapsedMs(parallelStart, std::chrono::steady_clock::now());
            if (voxelPumpBudgetActive &&
                !m_voxelGenerationQueue.empty() &&
                m_parallelVoxelPumpWallMsLastFrame >= policy.Config().pumpBudgetMs) {
                m_pumpBudgetHitLastFrame = 1;
            }

            for (size_t index = 0; index < pending.size(); ++index) {
                const PendingVoxelGeneration& item = pending[index];
                evictedVoxel += item.evicted ? 1u : 0u;
                RecordVoxelGenerationTiming(item.coord, elapsedMs[index]);
                m_voxelSlotByCoord[item.coord] = item.slot;
                ++generatedVoxel;
                ++m_backlogVoxelPumpedLastFrame;
                ++m_dirtySerial;
                ++m_voxelDirtySerial;
                MarkVoxelSlotDirty(item.slot);
            }
        }
    }
    while (!m_voxelGenerationQueue.empty() && generatedVoxel < maxVoxelBricks) {
        const SparseVoxelClipmapCoord coord = m_voxelGenerationQueue.front();
        m_voxelGenerationQueue.pop_front();
        m_queuedVoxelSet.erase(coord);
        m_voxelBacklogFirstFrame.erase(coord);

        if (!m_voxelInterestSet.empty() && m_voxelInterestSet.find(coord) == m_voxelInterestSet.end()) {
            continue;
        }
        if (m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end()) {
            ++m_backlogVoxelResidentSkipLastFrame;
            continue;
        }

        const bool wasFull = m_voxelSlotByCoord.size() >= m_voxelBricks.size() && m_freeVoxelSlots.empty();
        const uint32_t slot = AllocateVoxelSlot(coord, frameIndex);
        if (slot == UINT32_MAX) {
            break;
        }
        evictedVoxel += wasFull ? 1u : 0u;
        m_voxelBricks[slot].coord = coord;
        m_voxelBricks[slot].slot = slot;
        m_voxelBricks[slot].lastTouchedFrame = frameIndex;
        const auto generateStart = std::chrono::steady_clock::now();
        GenerateVoxelBrick(slot, policy);
        RecordVoxelGenerationTiming(
            coord,
            ElapsedMs(generateStart, std::chrono::steady_clock::now()));
        m_voxelSlotByCoord[coord] = slot;
        ++generatedVoxel;
        ++m_backlogVoxelPumpedLastFrame;
        ++m_dirtySerial;
        ++m_voxelDirtySerial;
        MarkVoxelSlotDirty(slot);
        if (pumpHardBudgetActive && !m_voxelGenerationQueue.empty()) {
            const float elapsedMs =
                ElapsedMs(voxelPumpStart, std::chrono::steady_clock::now());
            if (elapsedMs >= pumpHardBudgetMs) {
                m_pumpBudgetHitLastFrame = 1;
                break;
            }
        }
        if (voxelPumpBudgetActive &&
            generatedVoxel < maxVoxelBricks &&
            !m_voxelGenerationQueue.empty()) {
            const float elapsedMs =
                ElapsedMs(voxelPumpStart, std::chrono::steady_clock::now());
            if (elapsedMs >= policy.Config().pumpBudgetMs) {
                m_pumpBudgetHitLastFrame = 1;
                break;
            }
        }
    }

    const auto voxelPumpEnd = std::chrono::steady_clock::now();

    RefreshStats(generated, evicted, generatedVoxel, evictedVoxel);
    m_stats.pumpHeightMsLastFrame = heightPumpMsLastFrame;
    m_stats.pumpVoxelMsLastFrame = ElapsedMs(voxelPumpStart, voxelPumpEnd);
    return generated + generatedVoxel;
}

uint32_t SparseClipmapTileCache::PumpGenerationSplitVisiblePriority(
    uint32_t maxHeightTiles,
    uint32_t maxVisibleVoxelBricks,
    uint32_t maxCacheVoxelBricks,
    uint32_t frameIndex,
    const SparseClipmapPolicy& policy)
{
    const uint32_t generatedHeight =
        PumpGeneration(maxHeightTiles, 0u, frameIndex, policy);
    const uint32_t evictedHeight = m_stats.evictedTilesLastFrame;
    const float heightPumpMs = m_stats.pumpHeightMsLastFrame;

    const bool asyncQueueAllowed =
        (policy.Config().asyncNoncriticalGeneration ||
         policy.Config().asyncVisibleCriticalGeneration) &&
        policy.Config().asyncNoncriticalGenerationQueueMax != 0u;
    if (!policy.IsEnabled() ||
        (maxVisibleVoxelBricks == 0u && maxCacheVoxelBricks == 0u && !asyncQueueAllowed) ||
        m_voxelGenerationQueue.empty()) {
        m_stats.pumpHeightMsLastFrame = heightPumpMs;
        m_stats.pumpVoxelMsLastFrame = 0.0f;
        return generatedHeight;
    }

    const auto voxelPumpStart = std::chrono::steady_clock::now();
    uint32_t evictedVoxel = 0u;
    const uint32_t generatedVisible =
        PumpVoxelGenerationMatchingPriority(
            true,
            maxVisibleVoxelBricks,
            frameIndex,
            policy,
            evictedVoxel);
    const uint32_t generatedCache =
        PumpVoxelGenerationMatchingPriority(
            false,
            maxCacheVoxelBricks,
            frameIndex,
            policy,
            evictedVoxel);
    const auto voxelPumpEnd = std::chrono::steady_clock::now();

    const uint32_t generatedVoxel = generatedVisible + generatedCache;
    RefreshStats(generatedHeight, evictedHeight, generatedVoxel, evictedVoxel);
    m_stats.pumpHeightMsLastFrame = heightPumpMs;
    m_stats.pumpVoxelMsLastFrame = ElapsedMs(voxelPumpStart, voxelPumpEnd);
    return generatedHeight + generatedVoxel;
}

uint32_t SparseClipmapTileCache::PumpVoxelGenerationMatchingPriority(
    bool requireVisiblePriority,
    uint32_t maxVoxelBricks,
    uint32_t frameIndex,
    const SparseClipmapPolicy& policy,
    uint32_t& evictedVoxel)
{
    if (!policy.IsEnabled() || m_voxelGenerationQueue.empty()) {
        return 0u;
    }
    const bool asyncQueueAllowed =
        (requireVisiblePriority
             ? policy.Config().asyncVisibleCriticalGeneration
             : policy.Config().asyncNoncriticalGeneration) &&
        policy.Config().asyncNoncriticalGenerationQueueMax != 0u;
    if (maxVoxelBricks == 0u && !asyncQueueAllowed) {
        return 0u;
    }

    struct PendingVoxelGeneration {
        SparseVoxelClipmapCoord coord;
        uint32_t slot = UINT32_MAX;
        bool evicted = false;
    };

    const bool editOverlaysActive = m_edits && m_edits->EditedBrickCount() != 0u;
    // Async queueing runs even with edits active: TryQueueAsyncVoxelGeneration
    // filters edit-overlapping coords per brick, so pristine streaming continues
    // world-wide while only the edited neighborhood stays sync.
    if (asyncQueueAllowed && !requireVisiblePriority) {
        QueueAsyncVoxelGenerationMatchingPriority(false, frameIndex, policy);
        if (maxVoxelBricks == 0u) {
            return 0u;
        }
    } else if (asyncQueueAllowed && requireVisiblePriority && maxVoxelBricks == 0u) {
        QueueAsyncVoxelGenerationMatchingPriority(true, frameIndex, policy);
        return 0u;
    }

    const auto asyncGenerationPending = [this](const SparseVoxelClipmapCoord& coord) {
        std::lock_guard<std::mutex> lock(m_asyncNoncriticalGenerationMutex);
        return m_asyncNoncriticalGenerationPending.find(coord) !=
            m_asyncNoncriticalGenerationPending.end();
    };
    const bool parallelVoxelPumpAllowed =
        policy.Config().parallelVoxelPump &&
        !policy.Config().sharedVoxelColumnCache &&
        !editOverlaysActive &&
        maxVoxelBricks >= policy.Config().parallelVoxelPumpMinBricks;
    if (parallelVoxelPumpAllowed) {
        std::vector<PendingVoxelGeneration> pending;
        pending.reserve(maxVoxelBricks);
        for (auto it = m_voxelGenerationQueue.begin();
             it != m_voxelGenerationQueue.end() &&
                 pending.size() < static_cast<size_t>(maxVoxelBricks);) {
            const SparseVoxelClipmapCoord coord = *it;
            const bool visiblePriority =
                m_visiblePriorityVoxelSet.find(coord) != m_visiblePriorityVoxelSet.end() ||
                m_asyncVisibleReservations.find(coord) != m_asyncVisibleReservations.end();
            if (visiblePriority != requireVisiblePriority) {
                ++it;
                continue;
            }
            if (!requireVisiblePriority && asyncGenerationPending(coord)) {
                ++it;
                continue;
            }

            const bool visibleReservation =
                m_asyncVisibleReservations.find(coord) != m_asyncVisibleReservations.end();
            if (!visibleReservation &&
                !m_voxelInterestSet.empty() &&
                m_voxelInterestSet.find(coord) == m_voxelInterestSet.end()) {
                it = m_voxelGenerationQueue.erase(it);
                m_queuedVoxelSet.erase(coord);
                m_voxelBacklogFirstFrame.erase(coord);
                m_visiblePriorityVoxelSet.erase(coord);
                continue;
            }
            if (m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end()) {
                it = m_voxelGenerationQueue.erase(it);
                m_queuedVoxelSet.erase(coord);
                m_voxelBacklogFirstFrame.erase(coord);
                m_visiblePriorityVoxelSet.erase(coord);
                ++m_backlogVoxelResidentSkipLastFrame;
                continue;
            }

            const bool wasFull = m_voxelSlotByCoord.size() >= m_voxelBricks.size() && m_freeVoxelSlots.empty();
            const uint32_t slot = AllocateVoxelSlot(coord, frameIndex);
            if (slot == UINT32_MAX) {
                break;
            }

            it = m_voxelGenerationQueue.erase(it);
            m_queuedVoxelSet.erase(coord);
            m_voxelBacklogFirstFrame.erase(coord);
            m_voxelBricks[slot].coord = coord;
            m_voxelBricks[slot].slot = slot;
            m_voxelBricks[slot].lastTouchedFrame = frameIndex;
            pending.push_back({coord, slot, wasFull});
        }

        if (!pending.empty()) {
            std::vector<float> elapsedMs(pending.size(), 0.0f);
            const bool useWorkerThreads =
                pending.size() >= static_cast<size_t>(policy.Config().parallelVoxelPumpMinBricks) &&
                policy.Config().parallelVoxelPumpMaxWorkers > 1u;
            const uint32_t workerCount = useWorkerThreads
                ? std::min<uint32_t>(
                    static_cast<uint32_t>(pending.size()),
                    policy.Config().parallelVoxelPumpMaxWorkers)
                : 1u;
            const bool useWorkerColumnCache =
                policy.Config().parallelWorkerColumnCache &&
                !policy.Config().sharedVoxelColumnCache &&
                !policy.Config().directVoxelFootprintColumns;
            const auto parallelStart = std::chrono::steady_clock::now();
            if (workerCount <= 1u) {
                std::unordered_map<uint64_t, VoxelColumnSample> workerColumnCache;
                VoxelColumnCacheCounters workerColumnCounters;
                std::unordered_map<uint64_t, VoxelColumnSample>* workerColumnCachePtr =
                    useWorkerColumnCache ? &workerColumnCache : nullptr;
                VoxelColumnCacheCounters* workerColumnCountersPtr =
                    useWorkerColumnCache ? &workerColumnCounters : nullptr;
                for (size_t index = 0; index < pending.size(); ++index) {
                    const auto generateStart = std::chrono::steady_clock::now();
                    GenerateVoxelBrick(
                        pending[index].slot,
                        policy,
                        workerColumnCachePtr,
                        workerColumnCountersPtr);
                    elapsedMs[index] = ElapsedMs(generateStart, std::chrono::steady_clock::now());
                }
                if (useWorkerColumnCache) {
                    m_parallelWorkerColumnCacheEntriesLastFrame += static_cast<uint32_t>(
                        std::min<size_t>(workerColumnCache.size(), std::numeric_limits<uint32_t>::max()));
                    m_parallelWorkerColumnHeightHitsLastFrame += workerColumnCounters.heightHits;
                    m_parallelWorkerColumnHeightMissesLastFrame += workerColumnCounters.heightMisses;
                    m_parallelWorkerColumnReliefHitsLastFrame += workerColumnCounters.reliefHits;
                    m_parallelWorkerColumnReliefMissesLastFrame += workerColumnCounters.reliefMisses;
                }
            } else {
                std::vector<VoxelColumnCacheCounters> workerColumnCounters(workerCount);
                std::vector<uint32_t> workerColumnEntries(workerCount, 0u);
                std::vector<uint32_t> pendingSlots;
                bool generatedWithPersistentWorkers = false;
                if (policy.Config().parallelVoxelPumpPersistentWorkers) {
                    pendingSlots.reserve(pending.size());
                    for (const PendingVoxelGeneration& item : pending) {
                        pendingSlots.push_back(item.slot);
                    }
                    generatedWithPersistentWorkers =
                        GenerateVoxelBricksWithPersistentWorkers(
                            pendingSlots,
                            policy,
                            useWorkerColumnCache,
                            elapsedMs,
                            workerColumnCounters,
                            workerColumnEntries,
                            workerCount);
                }
                if (!generatedWithPersistentWorkers) {
                    std::vector<std::thread> workers;
                    workers.reserve(workerCount);
                    for (uint32_t worker = 0u; worker < workerCount; ++worker) {
                        workers.emplace_back([this,
                                              &pending,
                                              &elapsedMs,
                                              &policy,
                                              worker,
                                              workerCount,
                                              useWorkerColumnCache,
                                              &workerColumnCounters,
                                              &workerColumnEntries]() {
                            std::unordered_map<uint64_t, VoxelColumnSample> workerColumnCache;
                            std::unordered_map<uint64_t, VoxelColumnSample>* workerColumnCachePtr =
                                useWorkerColumnCache ? &workerColumnCache : nullptr;
                            VoxelColumnCacheCounters* workerColumnCountersPtr =
                                useWorkerColumnCache ? &workerColumnCounters[worker] : nullptr;
                            const size_t begin =
                                (pending.size() * static_cast<size_t>(worker)) /
                                static_cast<size_t>(workerCount);
                            const size_t end =
                                (pending.size() * static_cast<size_t>(worker + 1u)) /
                                static_cast<size_t>(workerCount);
                            for (size_t index = begin; index < end; ++index) {
                                const auto generateStart = std::chrono::steady_clock::now();
                                GenerateVoxelBrick(
                                    pending[index].slot,
                                    policy,
                                    workerColumnCachePtr,
                                    workerColumnCountersPtr);
                                elapsedMs[index] = ElapsedMs(generateStart, std::chrono::steady_clock::now());
                            }
                            if (useWorkerColumnCache) {
                                workerColumnEntries[worker] = static_cast<uint32_t>(
                                    std::min<size_t>(
                                        workerColumnCache.size(),
                                        std::numeric_limits<uint32_t>::max()));
                            }
                        });
                    }
                    for (std::thread& worker : workers) {
                        worker.join();
                    }
                }
                if (useWorkerColumnCache) {
                    for (uint32_t worker = 0u; worker < workerCount; ++worker) {
                        m_parallelWorkerColumnCacheEntriesLastFrame += workerColumnEntries[worker];
                        m_parallelWorkerColumnHeightHitsLastFrame += workerColumnCounters[worker].heightHits;
                        m_parallelWorkerColumnHeightMissesLastFrame += workerColumnCounters[worker].heightMisses;
                        m_parallelWorkerColumnReliefHitsLastFrame += workerColumnCounters[worker].reliefHits;
                        m_parallelWorkerColumnReliefMissesLastFrame += workerColumnCounters[worker].reliefMisses;
                    }
                }
            }

            m_parallelVoxelPumpBricksLastFrame +=
                static_cast<uint32_t>(
                    std::min<size_t>(pending.size(), static_cast<size_t>(std::numeric_limits<uint32_t>::max())));
            m_parallelVoxelPumpWorkersLastFrame = std::max(m_parallelVoxelPumpWorkersLastFrame, workerCount);
            m_parallelVoxelPumpWallMsLastFrame +=
                ElapsedMs(parallelStart, std::chrono::steady_clock::now());

            uint32_t generatedVoxel = 0u;
            for (size_t index = 0; index < pending.size(); ++index) {
                const PendingVoxelGeneration& item = pending[index];
                evictedVoxel += item.evicted ? 1u : 0u;
                RecordVoxelGenerationTiming(item.coord, elapsedMs[index]);
                m_voxelSlotByCoord[item.coord] = item.slot;
                ++generatedVoxel;
                ++m_backlogVoxelPumpedLastFrame;
                ++m_dirtySerial;
                ++m_voxelDirtySerial;
                MarkVoxelSlotDirty(item.slot);
            }
            if (requireVisiblePriority) {
                QueueAsyncVoxelGenerationMatchingPriority(true, frameIndex, policy);
            }
            return generatedVoxel;
        }
    }

    uint32_t generatedVoxel = 0u;
    for (auto it = m_voxelGenerationQueue.begin();
         it != m_voxelGenerationQueue.end() && generatedVoxel < maxVoxelBricks;) {
        const SparseVoxelClipmapCoord coord = *it;
        const bool visiblePriority =
            m_visiblePriorityVoxelSet.find(coord) != m_visiblePriorityVoxelSet.end() ||
            m_asyncVisibleReservations.find(coord) != m_asyncVisibleReservations.end();
        if (visiblePriority != requireVisiblePriority) {
            ++it;
            continue;
        }
        if (!requireVisiblePriority && asyncGenerationPending(coord)) {
            ++it;
            continue;
        }

        const bool visibleReservation =
            m_asyncVisibleReservations.find(coord) != m_asyncVisibleReservations.end();
        if (!visibleReservation &&
            !m_voxelInterestSet.empty() &&
            m_voxelInterestSet.find(coord) == m_voxelInterestSet.end()) {
            it = m_voxelGenerationQueue.erase(it);
            m_queuedVoxelSet.erase(coord);
            m_voxelBacklogFirstFrame.erase(coord);
            m_visiblePriorityVoxelSet.erase(coord);
            continue;
        }
        if (m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end()) {
            it = m_voxelGenerationQueue.erase(it);
            m_queuedVoxelSet.erase(coord);
            m_voxelBacklogFirstFrame.erase(coord);
            m_visiblePriorityVoxelSet.erase(coord);
            ++m_backlogVoxelResidentSkipLastFrame;
            continue;
        }

        const bool wasFull = m_voxelSlotByCoord.size() >= m_voxelBricks.size() && m_freeVoxelSlots.empty();
        const uint32_t slot = AllocateVoxelSlot(coord, frameIndex);
        if (slot == UINT32_MAX) {
            break;
        }

        it = m_voxelGenerationQueue.erase(it);
        m_queuedVoxelSet.erase(coord);
        m_voxelBacklogFirstFrame.erase(coord);
        evictedVoxel += wasFull ? 1u : 0u;
        m_voxelBricks[slot].coord = coord;
        m_voxelBricks[slot].slot = slot;
        m_voxelBricks[slot].lastTouchedFrame = frameIndex;
        const auto generateStart = std::chrono::steady_clock::now();
        GenerateVoxelBrick(slot, policy);
        RecordVoxelGenerationTiming(
            coord,
            ElapsedMs(generateStart, std::chrono::steady_clock::now()));
        m_voxelSlotByCoord[coord] = slot;
        ++generatedVoxel;
        ++m_backlogVoxelPumpedLastFrame;
        ++m_dirtySerial;
        ++m_voxelDirtySerial;
        MarkVoxelSlotDirty(slot);
    }

    if (requireVisiblePriority) {
        QueueAsyncVoxelGenerationMatchingPriority(true, frameIndex, policy);
    }
    return generatedVoxel;
}

uint32_t SparseClipmapTileCache::PumpVoxelGenerationForRing(
    uint32_t ring,
    uint32_t maxVoxelBricks,
    uint32_t frameIndex,
    const SparseClipmapPolicy& policy,
    uint32_t minEvictRing)
{
    m_lastStatsFrame = frameIndex;
    if (!policy.IsEnabled() || maxVoxelBricks == 0 || m_voxelGenerationQueue.empty()) {
        return 0;
    }
    if (minEvictRing == UINT32_MAX) {
        minEvictRing = ring;
    }

    const auto voxelPumpStart = std::chrono::steady_clock::now();
    uint32_t generatedVoxel = 0;
    uint32_t evictedVoxel = 0;
    for (auto it = m_voxelGenerationQueue.begin();
         it != m_voxelGenerationQueue.end() && generatedVoxel < maxVoxelBricks;) {
        const SparseVoxelClipmapCoord coord = *it;
        if (coord.ring < 0 || static_cast<uint32_t>(coord.ring) != ring) {
            ++it;
            continue;
        }

        if (!m_voxelInterestSet.empty() && m_voxelInterestSet.find(coord) == m_voxelInterestSet.end()) {
            it = m_voxelGenerationQueue.erase(it);
            m_queuedVoxelSet.erase(coord);
            m_voxelBacklogFirstFrame.erase(coord);
            continue;
        }
        if (m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end()) {
            it = m_voxelGenerationQueue.erase(it);
            m_queuedVoxelSet.erase(coord);
            m_voxelBacklogFirstFrame.erase(coord);
            ++m_backlogVoxelResidentSkipLastFrame;
            continue;
        }

        const bool wasFull = m_voxelSlotByCoord.size() >= m_voxelBricks.size() && m_freeVoxelSlots.empty();
        const uint32_t slot = AllocateVoxelSlotForMinRing(coord, frameIndex, minEvictRing);
        if (slot == UINT32_MAX) {
            break;
        }
        it = m_voxelGenerationQueue.erase(it);
        m_queuedVoxelSet.erase(coord);
        m_voxelBacklogFirstFrame.erase(coord);
        evictedVoxel += wasFull ? 1u : 0u;
        m_voxelBricks[slot].coord = coord;
        m_voxelBricks[slot].slot = slot;
        m_voxelBricks[slot].lastTouchedFrame = frameIndex;
        const auto generateStart = std::chrono::steady_clock::now();
        GenerateVoxelBrick(slot, policy);
        RecordVoxelGenerationTiming(
            coord,
            ElapsedMs(generateStart, std::chrono::steady_clock::now()));
        m_voxelSlotByCoord[coord] = slot;
        ++generatedVoxel;
        ++m_backlogVoxelPumpedLastFrame;
        ++m_dirtySerial;
        ++m_voxelDirtySerial;
        MarkVoxelSlotDirty(slot);
    }
    const auto voxelPumpEnd = std::chrono::steady_clock::now();

    const uint32_t generatedHeight = m_stats.generatedTilesLastFrame;
    const uint32_t evictedHeight = m_stats.evictedTilesLastFrame;
    const uint32_t generatedVoxelTotal = m_stats.generatedVoxelBricksLastFrame + generatedVoxel;
    const uint32_t evictedVoxelTotal = m_stats.evictedVoxelBricksLastFrame + evictedVoxel;
    const float previousVoxelMs = m_stats.pumpVoxelMsLastFrame;
    RefreshStats(generatedHeight, evictedHeight, generatedVoxelTotal, evictedVoxelTotal);
    m_stats.pumpVoxelMsLastFrame = previousVoxelMs + ElapsedMs(voxelPumpStart, voxelPumpEnd);
    return generatedVoxel;
}

bool SparseClipmapTileCache::QueueVoxelRenderFeedbackCoord(
    const SparseVoxelClipmapCoord& coord,
    uint32_t frameIndex)
{
    if (!m_config.enabled ||
        !m_config.voxelClipmapEnabled ||
        coord.ring < 0 ||
        static_cast<uint32_t>(coord.ring) >= m_config.ringCount) {
        return false;
    }

    m_voxelInterestSet.insert(coord);

    const auto resident = m_voxelSlotByCoord.find(coord);
    if (resident != m_voxelSlotByCoord.end()) {
        if (resident->second < m_voxelBricks.size()) {
            m_voxelBricks[resident->second].lastTouchedFrame = frameIndex;
        }
        RefreshStats();
        return false;
    }

    if (m_queuedVoxelSet.insert(coord).second) {
        m_voxelGenerationQueue.push_front(coord);
        if (m_config.backlogAwarePump) {
            m_voxelBacklogFirstFrame.emplace(coord, frameIndex);
        }
        RefreshStats();
        return true;
    }

    RefreshStats();
    return false;
}

bool SparseClipmapTileCache::IsVoxelCoordResident(const SparseVoxelClipmapCoord& coord) const
{
    return m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end();
}

bool SparseClipmapTileCache::HasCoarserVoxelParentForCoord(const SparseVoxelClipmapCoord& coord) const
{
    return HasCoarserVoxelParent(coord);
}

void SparseClipmapTileCache::CollectMissingVoxelInterest(
    std::vector<SparseVoxelClipmapCoord>& outCoords,
    uint32_t maxCoords) const
{
    outCoords.clear();
    if (maxCoords == 0u) {
        return;
    }
    outCoords.reserve(std::min<size_t>(
        static_cast<size_t>(maxCoords),
        m_voxelInterestSet.size()));
    for (const SparseVoxelClipmapCoord& coord : m_voxelInterestSet) {
        if (m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end()) {
            continue;
        }
        outCoords.push_back(coord);
        if (outCoords.size() >= static_cast<size_t>(maxCoords)) {
            break;
        }
    }
}

uint32_t SparseClipmapTileCache::SetVisiblePriorityVoxelCoords(
    const std::vector<SparseVoxelClipmapCoord>& priorityCoords,
    uint32_t frameIndex,
    bool prioritizeQueue)
{
    m_lastStatsFrame = frameIndex;
    m_visiblePriorityTaggedLastFrame = 0;
    m_visiblePriorityPrioritizedLastFrame = 0;
    m_visiblePriorityVoxelSet.clear();
    PruneAsyncVisibleReservations(frameIndex);
    if (priorityCoords.empty()) {
        return 0u;
    }

    m_visiblePriorityVoxelSet.reserve(priorityCoords.size());
    for (const SparseVoxelClipmapCoord& coord : priorityCoords) {
        if (!m_voxelInterestSet.empty() &&
            m_voxelInterestSet.find(coord) == m_voxelInterestSet.end()) {
            continue;
        }
        if (m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end()) {
            continue;
        }
        if (m_queuedVoxelSet.find(coord) == m_queuedVoxelSet.end()) {
            continue;
        }
        if (m_visiblePriorityVoxelSet.insert(coord).second) {
            ++m_visiblePriorityTaggedLastFrame;
        }
    }

    if (prioritizeQueue && m_visiblePriorityTaggedLastFrame != 0u) {
        m_visiblePriorityPrioritizedLastFrame =
            PrioritizeVoxelGenerationCoords(priorityCoords);
    }
    if (m_visiblePriorityTaggedLastFrame != 0u) {
        PrioritizeAsyncVoxelGenerationQueue();
    }

    return m_visiblePriorityPrioritizedLastFrame;
}

uint32_t SparseClipmapTileCache::QueuePredictedVisibleVoxelInterest(
    float cameraX,
    float cameraY,
    float cameraZ,
    float forwardX,
    float forwardY,
    float forwardZ,
    float rightX,
    float rightY,
    float rightZ,
    float upX,
    float upY,
    float upZ,
    float fovYRadians,
    float aspectRatio,
    uint32_t frameIndex,
    const SparseClipmapPolicy& policy,
    uint32_t maxCoords,
    uint32_t sampleSide,
    float maxDistance,
    uint32_t deadlineFrame,
    uint32_t sampleIndex)
{
    if (maxCoords == 0u ||
        !policy.IsEnabled() ||
        !policy.Config().voxelClipmapEnabled ||
        m_voxelBricks.empty()) {
        return 0u;
    }
    (void)rightX;
    (void)rightY;
    (void)rightZ;
    (void)upX;
    (void)upY;
    (void)upZ;
    (void)fovYRadians;
    (void)aspectRatio;
    (void)sampleSide;
    (void)maxDistance;

    const SparseClipmapConfig& config = policy.Config();
    cameraX = FiniteOr(cameraX, 0.0f);
    cameraY = FiniteOr(cameraY, 0.0f);
    cameraZ = FiniteOr(cameraZ, 0.0f);
    forwardX = FiniteOr(forwardX, 0.0f);
    forwardY = FiniteOr(forwardY, 0.0f);
    forwardZ = FiniteOr(forwardZ, 0.0f);

    const auto normalize3 = [](float& x, float& y, float& z) {
        const float len = std::sqrt(x * x + y * y + z * z);
        if (len <= 0.001f) {
            return false;
        }
        const float invLen = 1.0f / len;
        x *= invLen;
        y *= invLen;
        z *= invLen;
        return true;
    };
    if (!normalize3(forwardX, forwardY, forwardZ)) {
        return 0u;
    }

    const bool phaseDetail = true;
    if (m_predictedVisibleAdmissionStatsFrame != frameIndex) {
        m_predictedVisibleAdmissionStatsFrame = frameIndex;
        m_predictedVisibleAdmissionSamplesLastFrame = 0u;
        m_predictedVisibleAdmissionSnapshotMsLastFrame = 0.0f;
        m_predictedVisibleAdmissionRebuildMsLastFrame = 0.0f;
        m_predictedVisibleAdmissionRestoreMsLastFrame = 0.0f;
        m_predictedVisibleAdmissionQueueMsLastFrame = 0.0f;
    }
    ++m_predictedVisibleAdmissionSamplesLastFrame;

    const auto snapshotStart = phaseDetail
        ? std::chrono::steady_clock::now()
        : std::chrono::steady_clock::time_point{};
    const std::deque<SparseVoxelClipmapCoord> liveVoxelGenerationQueue = m_voxelGenerationQueue;
    const std::unordered_set<SparseVoxelClipmapCoord, SparseVoxelClipmapCoordHash> liveQueuedVoxelSet =
        m_queuedVoxelSet;
    std::unordered_map<SparseVoxelClipmapCoord, uint32_t, SparseVoxelClipmapCoordHash>
        liveVoxelBacklogFirstFrame = m_voxelBacklogFirstFrame;
    const std::unordered_set<SparseVoxelClipmapCoord, SparseVoxelClipmapCoordHash> liveVoxelInterestSet =
        m_voxelInterestSet;
    const std::unordered_set<SparseVoxelClipmapCoord, SparseVoxelClipmapCoordHash> liveVisiblePriorityVoxelSet =
        m_visiblePriorityVoxelSet;
    const SparseClipmapCacheStats liveStats = m_stats;
    const uint32_t liveLastStatsFrame = m_lastStatsFrame;
    const uint32_t liveVisiblePriorityTaggedLastFrame = m_visiblePriorityTaggedLastFrame;
    const uint32_t liveVisiblePriorityPrioritizedLastFrame = m_visiblePriorityPrioritizedLastFrame;
    const uint32_t liveBacklogVoxelEnqueuedLastFrame = m_backlogVoxelEnqueuedLastFrame;
    const uint32_t liveBacklogVoxelCarriedLastFrame = m_backlogVoxelCarriedLastFrame;
    const uint32_t livePrunedVoxelBacklogLastFrame = m_prunedVoxelBacklogLastFrame;
    const uint32_t liveBacklogVoxelResidentSkipLastFrame = m_backlogVoxelResidentSkipLastFrame;
    if (phaseDetail) {
        m_predictedVisibleAdmissionSnapshotMsLastFrame +=
            ElapsedMs(snapshotStart, std::chrono::steady_clock::now());
    }

    const auto predictedRebuildStart = phaseDetail
        ? std::chrono::steady_clock::now()
        : std::chrono::steady_clock::time_point{};
    UpdateVoxelInterest(
        cameraX,
        cameraY,
        cameraZ,
        frameIndex,
        policy,
        forwardX,
        forwardY,
        forwardZ,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        false);
    const std::deque<SparseVoxelClipmapCoord> predictedVoxelGenerationQueue = m_voxelGenerationQueue;
    if (phaseDetail) {
        m_predictedVisibleAdmissionRebuildMsLastFrame +=
            ElapsedMs(predictedRebuildStart, std::chrono::steady_clock::now());
    }

    const auto restoreStart = phaseDetail
        ? std::chrono::steady_clock::now()
        : std::chrono::steady_clock::time_point{};
    m_voxelGenerationQueue = liveVoxelGenerationQueue;
    m_queuedVoxelSet = liveQueuedVoxelSet;
    m_voxelBacklogFirstFrame = liveVoxelBacklogFirstFrame;
    m_voxelInterestSet = liveVoxelInterestSet;
    m_visiblePriorityVoxelSet = liveVisiblePriorityVoxelSet;
    m_stats = liveStats;
    m_lastStatsFrame = liveLastStatsFrame;
    m_visiblePriorityTaggedLastFrame = liveVisiblePriorityTaggedLastFrame;
    m_visiblePriorityPrioritizedLastFrame = liveVisiblePriorityPrioritizedLastFrame;
    m_backlogVoxelEnqueuedLastFrame = liveBacklogVoxelEnqueuedLastFrame;
    m_backlogVoxelCarriedLastFrame = liveBacklogVoxelCarriedLastFrame;
    m_prunedVoxelBacklogLastFrame = livePrunedVoxelBacklogLastFrame;
    m_backlogVoxelResidentSkipLastFrame = liveBacklogVoxelResidentSkipLastFrame;
    if (phaseDetail) {
        m_predictedVisibleAdmissionRestoreMsLastFrame +=
            ElapsedMs(restoreStart, std::chrono::steady_clock::now());
    }

    const auto queueStart = phaseDetail
        ? std::chrono::steady_clock::now()
        : std::chrono::steady_clock::time_point{};
    uint32_t queued = 0u;
    std::unordered_set<SparseVoxelClipmapCoord, SparseVoxelClipmapCoordHash> emitted;
    std::vector<SparseVoxelClipmapCoord> emittedOrder;
    emitted.reserve(maxCoords);
    emittedOrder.reserve(maxCoords);
    const auto queuePredictedCoord = [&](const SparseVoxelClipmapCoord& coord) {
        if (queued >= maxCoords ||
            coord.ring < 0 ||
            static_cast<uint32_t>(coord.ring) >= config.ringCount ||
            !emitted.insert(coord).second) {
            return;
        }

        if (m_visiblePriorityVoxelSet.insert(coord).second) {
            ++m_visiblePriorityTaggedLastFrame;
        }
        auto& reservation = m_asyncVisibleReservations[coord];
        const uint32_t effectiveDeadlineFrame =
            deadlineFrame != 0u ? deadlineFrame : frameIndex + 12u;
        if (reservation.firstFrame == 0u) {
            reservation.firstFrame = frameIndex;
            reservation.deadlineFrame = effectiveDeadlineFrame;
            reservation.sampleIndex = sampleIndex;
        } else {
            reservation.deadlineFrame = std::min(
                reservation.deadlineFrame,
                effectiveDeadlineFrame);
            reservation.sampleIndex = std::min(reservation.sampleIndex, sampleIndex);
        }
        reservation.lastSeenFrame = frameIndex;
        emittedOrder.push_back(coord);

        const auto resident = m_voxelSlotByCoord.find(coord);
        if (resident != m_voxelSlotByCoord.end()) {
            if (resident->second < m_voxelBricks.size()) {
                m_voxelBricks[resident->second].lastTouchedFrame = frameIndex;
            }
            return;
        }

        if (m_queuedVoxelSet.insert(coord).second) {
            m_voxelGenerationQueue.push_back(coord);
            if (config.backlogAwarePump) {
                m_voxelBacklogFirstFrame.emplace(coord, frameIndex);
            }
            ++queued;
        }
    };
    for (const SparseVoxelClipmapCoord& coord : predictedVoxelGenerationQueue) {
        queuePredictedCoord(coord);
        if (queued >= maxCoords) {
            break;
        }
    }
    if (phaseDetail) {
        m_predictedVisibleAdmissionQueueMsLastFrame +=
            ElapsedMs(queueStart, std::chrono::steady_clock::now());
    }

    if (queued != 0u) {
        (void)PrioritizeVoxelGenerationCoords(emittedOrder);
    }
    if (!emittedOrder.empty()) {
        PrioritizeAsyncVoxelGenerationQueue();
    }
    RefreshStats();
    return queued;
}

uint32_t SparseClipmapTileCache::CollectPredictedVisibleVoxelInterestForDebug(
    std::vector<SparseVoxelClipmapCoord>& outCoords,
    float cameraX,
    float cameraY,
    float cameraZ,
    float forwardX,
    float forwardY,
    float forwardZ,
    uint32_t frameIndex,
    const SparseClipmapPolicy& policy,
    uint32_t maxCoords)
{
    outCoords.clear();
    if (maxCoords == 0u ||
        !policy.IsEnabled() ||
        !policy.Config().voxelClipmapEnabled ||
        m_voxelBricks.empty()) {
        return 0u;
    }

    cameraX = FiniteOr(cameraX, 0.0f);
    cameraY = FiniteOr(cameraY, 0.0f);
    cameraZ = FiniteOr(cameraZ, 0.0f);
    forwardX = FiniteOr(forwardX, 0.0f);
    forwardY = FiniteOr(forwardY, 0.0f);
    forwardZ = FiniteOr(forwardZ, 0.0f);
    const float forwardLen = std::sqrt(forwardX * forwardX + forwardY * forwardY + forwardZ * forwardZ);
    if (forwardLen <= 0.001f) {
        return 0u;
    }
    const float invForwardLen = 1.0f / forwardLen;
    forwardX *= invForwardLen;
    forwardY *= invForwardLen;
    forwardZ *= invForwardLen;

    const std::deque<SparseVoxelClipmapCoord> liveVoxelGenerationQueue = m_voxelGenerationQueue;
    const std::unordered_set<SparseVoxelClipmapCoord, SparseVoxelClipmapCoordHash> liveQueuedVoxelSet =
        m_queuedVoxelSet;
    const std::unordered_map<SparseVoxelClipmapCoord, uint32_t, SparseVoxelClipmapCoordHash>
        liveVoxelBacklogFirstFrame = m_voxelBacklogFirstFrame;
    const std::unordered_set<SparseVoxelClipmapCoord, SparseVoxelClipmapCoordHash> liveVoxelInterestSet =
        m_voxelInterestSet;
    const std::unordered_set<SparseVoxelClipmapCoord, SparseVoxelClipmapCoordHash> liveVisiblePriorityVoxelSet =
        m_visiblePriorityVoxelSet;
    const SparseClipmapCacheStats liveStats = m_stats;
    const uint32_t liveLastStatsFrame = m_lastStatsFrame;
    const uint32_t liveVisiblePriorityTaggedLastFrame = m_visiblePriorityTaggedLastFrame;
    const uint32_t liveVisiblePriorityPrioritizedLastFrame = m_visiblePriorityPrioritizedLastFrame;
    const uint32_t liveBacklogVoxelEnqueuedLastFrame = m_backlogVoxelEnqueuedLastFrame;
    const uint32_t liveBacklogVoxelCarriedLastFrame = m_backlogVoxelCarriedLastFrame;
    const uint32_t livePrunedVoxelBacklogLastFrame = m_prunedVoxelBacklogLastFrame;
    const uint32_t liveBacklogVoxelResidentSkipLastFrame = m_backlogVoxelResidentSkipLastFrame;

    UpdateVoxelInterest(
        cameraX,
        cameraY,
        cameraZ,
        frameIndex,
        policy,
        forwardX,
        forwardY,
        forwardZ,
        0.0f,
        0.0f,
        0.0f,
        0.0f,
        false);

    outCoords.reserve(std::min<size_t>(
        static_cast<size_t>(maxCoords),
        m_voxelGenerationQueue.size()));
    std::unordered_set<SparseVoxelClipmapCoord, SparseVoxelClipmapCoordHash> emitted;
    emitted.reserve(maxCoords);
    for (const SparseVoxelClipmapCoord& coord : m_voxelGenerationQueue) {
        if (outCoords.size() >= static_cast<size_t>(maxCoords)) {
            break;
        }
        if (coord.ring < 0 ||
            static_cast<uint32_t>(coord.ring) >= policy.Config().ringCount ||
            !emitted.insert(coord).second) {
            continue;
        }
        outCoords.push_back(coord);
    }

    m_voxelGenerationQueue = liveVoxelGenerationQueue;
    m_queuedVoxelSet = liveQueuedVoxelSet;
    m_voxelBacklogFirstFrame = liveVoxelBacklogFirstFrame;
    m_voxelInterestSet = liveVoxelInterestSet;
    m_visiblePriorityVoxelSet = liveVisiblePriorityVoxelSet;
    m_stats = liveStats;
    m_lastStatsFrame = liveLastStatsFrame;
    m_visiblePriorityTaggedLastFrame = liveVisiblePriorityTaggedLastFrame;
    m_visiblePriorityPrioritizedLastFrame = liveVisiblePriorityPrioritizedLastFrame;
    m_backlogVoxelEnqueuedLastFrame = liveBacklogVoxelEnqueuedLastFrame;
    m_backlogVoxelCarriedLastFrame = liveBacklogVoxelCarriedLastFrame;
    m_prunedVoxelBacklogLastFrame = livePrunedVoxelBacklogLastFrame;
    m_backlogVoxelResidentSkipLastFrame = liveBacklogVoxelResidentSkipLastFrame;
    return static_cast<uint32_t>(std::min<size_t>(
        outCoords.size(),
        static_cast<size_t>(std::numeric_limits<uint32_t>::max())));
}

uint32_t SparseClipmapTileCache::CollectPredictedVisibleVoxelInterestPureForDebug(
    std::vector<SparseVoxelClipmapCoord>& outCoords,
    float cameraX,
    float cameraY,
    float cameraZ,
    float forwardX,
    float forwardY,
    float forwardZ,
    uint32_t frameIndex,
    const SparseClipmapPolicy& policy,
    uint32_t maxCoords,
    std::vector<SparseVoxelClipmapCoord>* outResidentTouchCoords) const
{
    (void)frameIndex;
    outCoords.clear();
    if (outResidentTouchCoords) {
        outResidentTouchCoords->clear();
    }
    if (maxCoords == 0u ||
        !policy.IsEnabled() ||
        !policy.Config().voxelClipmapEnabled ||
        m_voxelBricks.empty()) {
        return 0u;
    }

    cameraX = FiniteOr(cameraX, 0.0f);
    cameraY = FiniteOr(cameraY, 0.0f);
    cameraZ = FiniteOr(cameraZ, 0.0f);
    forwardX = FiniteOr(forwardX, 0.0f);
    forwardY = FiniteOr(forwardY, 0.0f);
    forwardZ = FiniteOr(forwardZ, 0.0f);
    const float forwardLen = std::sqrt(forwardX * forwardX + forwardY * forwardY + forwardZ * forwardZ);
    if (forwardLen <= 0.001f) {
        return 0u;
    }
    const float invForwardLen = 1.0f / forwardLen;
    forwardX *= invForwardLen;
    forwardY *= invForwardLen;
    forwardZ *= invForwardLen;

    struct VoxelInterestCandidate {
        SparseVoxelClipmapCoord coord;
        int32_t dx = 0;
        int32_t dy = 0;
        int32_t dz = 0;
        uint32_t distanceScore = 0;
    };
    struct VoxelInterestAnchor {
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
        uint32_t baseScore = 0;
        int32_t radiusBias = 0;
        int32_t radiusYBonus = 0;
    };

    const SparseClipmapConfig& config = policy.Config();
    const auto rings = policy.BuildRings();
    const int32_t radiusXz = static_cast<int32_t>(config.voxelBrickRadiusXz);
    const int32_t radiusY = static_cast<int32_t>(config.voxelBrickRadiusY);
    const uint32_t ringCount = std::max(1u, static_cast<uint32_t>(rings.size()));
    const uint32_t maxResidentInterest = std::max<uint32_t>(
        ringCount,
        static_cast<uint32_t>(
            (static_cast<uint64_t>(m_voxelBricks.size()) *
             static_cast<uint64_t>(config.voxelInterestCapacityPercent)) / 100u));
    std::vector<uint32_t> ringQuotas(ringCount, 1u);
    uint64_t ringWeightSum = 0;
    for (uint32_t ring = 0; ring < ringCount; ++ring) {
        ringWeightSum += static_cast<uint64_t>((ringCount - ring) + ringCount);
    }
    uint32_t assignedRingQuota = 0;
    for (uint32_t ring = 0; ring < ringCount; ++ring) {
        const uint32_t weight = (ringCount - ring) + ringCount;
        ringQuotas[ring] = std::max<uint32_t>(
            1u,
            static_cast<uint32_t>(
                (static_cast<uint64_t>(maxResidentInterest) * weight) /
                std::max<uint64_t>(1ull, ringWeightSum)));
        assignedRingQuota += ringQuotas[ring];
    }
    for (uint32_t ring = 0;
         assignedRingQuota < maxResidentInterest && ring < ringCount;
         ring = (ring + 1u) % ringCount) {
        ++ringQuotas[ring];
        ++assignedRingQuota;
    }
    for (uint32_t ring = ringCount;
         assignedRingQuota > maxResidentInterest && ring > 0u;
         --ring) {
        const uint32_t idx = ring - 1u;
        if (ringQuotas[idx] > 1u) {
            --ringQuotas[idx];
            --assignedRingQuota;
        }
    }

    const float forwardNormX = forwardX;
    const float forwardNormY = forwardY;
    const float forwardNormZ = forwardZ;
    const float predictedX = cameraX;
    const float predictedY = cameraY;
    const float predictedZ = cameraZ;
    const size_t reserveHint = std::min<size_t>(
        static_cast<size_t>(maxCoords),
        static_cast<size_t>(maxResidentInterest) + m_voxelGenerationQueue.size());
    outCoords.reserve(reserveHint);
    if (outResidentTouchCoords) {
        outResidentTouchCoords->reserve(maxResidentInterest);
    }
    std::unordered_set<SparseVoxelClipmapCoord, SparseVoxelClipmapCoordHash> queuedSet;
    std::unordered_set<SparseVoxelClipmapCoord, SparseVoxelClipmapCoordHash> interestSet;
    queuedSet.reserve(reserveHint);
    interestSet.reserve(maxResidentInterest);

    const auto compareCandidate =
        [](const VoxelInterestCandidate& a, const VoxelInterestCandidate& b) {
            if (a.distanceScore != b.distanceScore) {
                return a.distanceScore < b.distanceScore;
            }
            if (a.dy != b.dy) {
                return std::abs(a.dy) < std::abs(b.dy);
            }
            if (a.dz != b.dz) {
                return std::abs(a.dz) < std::abs(b.dz);
            }
            return std::abs(a.dx) < std::abs(b.dx);
        };

    for (uint32_t ring = 0; ring < rings.size(); ++ring) {
        const float brickWorldSize = std::max(1.0f, rings[ring].cellSize * static_cast<float>(SPARSE_BRICK_SIZE));
        std::vector<VoxelInterestAnchor> anchors;
        anchors.reserve(3u + config.motionLookaheadSteps);
        anchors.push_back({cameraX, cameraY, cameraZ, 0u, 0});
        anchors.push_back(
            {
                cameraX + forwardNormX * brickWorldSize * static_cast<float>(std::max<int32_t>(2, radiusXz)),
                cameraY + forwardNormY * brickWorldSize * 0.5f,
                cameraZ + forwardNormZ * brickWorldSize * static_cast<float>(std::max<int32_t>(2, radiusXz)),
                650u,
                -std::max(1, radiusXz / 2)
            });
        const int32_t predictedAnchorRadiusBias = -std::max(1, radiusXz / 2);
        const int32_t predictedAnchorRadiusXz = std::max(1, radiusXz + predictedAnchorRadiusBias);
        const int32_t cameraAnchorCenterX = FloorToGridCoordClamped(cameraX, brickWorldSize, radiusXz + 2);
        const int32_t cameraAnchorCenterY = FloorToGridCoordClamped(cameraY, brickWorldSize, radiusY + 2);
        const int32_t cameraAnchorCenterZ = FloorToGridCoordClamped(cameraZ, brickWorldSize, radiusXz + 2);
        const int32_t predictedAnchorCenterX =
            FloorToGridCoordClamped(predictedX, brickWorldSize, predictedAnchorRadiusXz + 2);
        const int32_t predictedAnchorCenterY = FloorToGridCoordClamped(predictedY, brickWorldSize, radiusY + 2);
        const int32_t predictedAnchorCenterZ =
            FloorToGridCoordClamped(predictedZ, brickWorldSize, predictedAnchorRadiusXz + 2);
        if (predictedAnchorCenterX != cameraAnchorCenterX ||
            predictedAnchorCenterY != cameraAnchorCenterY ||
            predictedAnchorCenterZ != cameraAnchorCenterZ) {
            anchors.push_back({predictedX, predictedY, predictedZ, 900u, predictedAnchorRadiusBias});
        }
        const float forwardLenXzForRingAnchor =
            std::sqrt(forwardNormX * forwardNormX + forwardNormZ * forwardNormZ);
        if (cameraY <= 384.0f && forwardLenXzForRingAnchor > 0.001f) {
            anchors.push_back({
                cameraX + forwardNormX * rings[ring].endDistance,
                cameraY + forwardNormY * brickWorldSize * 0.5f,
                cameraZ + forwardNormZ * rings[ring].endDistance,
                8u,
                -1,
                2
            });
            if (ring == 0u) {
                const float rightX = forwardNormZ / forwardLenXzForRingAnchor;
                const float rightZ = -forwardNormX / forwardLenXzForRingAnchor;
                constexpr float kFineRingAnchorHalfWidth = 0.52f;
                constexpr float kFineRingSideMidDistance = 0.74f;
                constexpr float kFineRingSideMidHalfWidth = 0.72f;
                for (int32_t fan = -2; fan <= 2; ++fan) {
                    if (fan == 0) {
                        continue;
                    }
                    const float fanScale = static_cast<float>(fan) * 0.5f;
                    anchors.push_back({
                        cameraX + forwardNormX * rings[ring].endDistance +
                            rightX * rings[ring].endDistance * kFineRingAnchorHalfWidth * fanScale,
                        cameraY + forwardNormY * brickWorldSize * 0.5f,
                        cameraZ + forwardNormZ * rings[ring].endDistance +
                            rightZ * rings[ring].endDistance * kFineRingAnchorHalfWidth * fanScale,
                        10u + static_cast<uint32_t>(std::abs(fan)) * 3u,
                        -3,
                        2
                    });
                    const float sideMidDistance = rings[ring].endDistance * kFineRingSideMidDistance;
                    anchors.push_back({
                        cameraX + forwardNormX * sideMidDistance +
                            rightX * sideMidDistance * kFineRingSideMidHalfWidth * fanScale,
                        cameraY + forwardNormY * brickWorldSize * 0.5f,
                        cameraZ + forwardNormZ * sideMidDistance +
                            rightZ * sideMidDistance * kFineRingSideMidHalfWidth * fanScale,
                        6u + static_cast<uint32_t>(std::abs(fan)) * 2u,
                        -4,
                        2
                    });
                }
            }
        }

        std::vector<VoxelInterestCandidate> candidates;
        std::unordered_map<SparseVoxelClipmapCoord, size_t, SparseVoxelClipmapCoordHash> candidateIndexByCoord;
        candidates.reserve(
            static_cast<size_t>(radiusXz * 2 + 1) *
            static_cast<size_t>(radiusY * 2 + 1) *
            static_cast<size_t>(radiusXz * 2 + 1) *
            anchors.size() *
            2u);

        const auto addCandidate = [&](
            int32_t x,
            int32_t y,
            int32_t z,
            int32_t dx,
            int32_t dy,
            int32_t dz,
            uint32_t baseScore) {
            const SparseVoxelClipmapCoord coord{
                static_cast<int32_t>(ring),
                x,
                y,
                z
            };
            const uint32_t score =
                baseScore +
                static_cast<uint32_t>(dx * dx * 4 + dy * dy * 9 + dz * dz * 4);
            auto existing = candidateIndexByCoord.find(coord);
            if (existing != candidateIndexByCoord.end()) {
                VoxelInterestCandidate& candidate = candidates[existing->second];
                if (score < candidate.distanceScore) {
                    candidate.dx = dx;
                    candidate.dy = dy;
                    candidate.dz = dz;
                    candidate.distanceScore = score;
                }
                return;
            }
            candidateIndexByCoord.emplace(coord, candidates.size());
            candidates.push_back(VoxelInterestCandidate{coord, dx, dy, dz, score});
        };

        const auto addTerrainCenterlineCandidates = [&](
            float startX,
            float startZ,
            float endX,
            float endZ,
            uint32_t baseScore) {
            const uint32_t maxLineCoords = std::max<uint32_t>(
                2u,
                config.motionLookaheadSteps * 3u + 4u);
            const std::vector<SparseClipmapTileCoord> lineCoords = BuildTileLine2D(
                static_cast<int32_t>(ring),
                startX,
                startZ,
                endX,
                endZ,
                brickWorldSize,
                maxLineCoords);
            std::vector<int32_t> terrainCenterYs;
            terrainCenterYs.reserve(lineCoords.size());
            for (const SparseClipmapTileCoord& lineCoord : lineCoords) {
                const int32_t sampleX = FloorToInt32Clamped(
                    (static_cast<double>(lineCoord.x) + 0.5) * static_cast<double>(brickWorldSize));
                const int32_t sampleZ = FloorToInt32Clamped(
                    (static_cast<double>(lineCoord.z) + 0.5) * static_cast<double>(brickWorldSize));
                const float terrainY = m_terrain.HeightAt(sampleX, sampleZ);
                terrainCenterYs.push_back(FloorToGridCoordClamped(terrainY, brickWorldSize, radiusY + 2));
            }
            for (size_t i = 0; i < lineCoords.size(); ++i) {
                addCandidate(
                    lineCoords[i].x,
                    terrainCenterYs[i],
                    lineCoords[i].z,
                    0,
                    0,
                    0,
                    baseScore + static_cast<uint32_t>(i) * 2u);
            }
            for (size_t i = 0; i < lineCoords.size(); ++i) {
                const SparseClipmapTileCoord& lineCoord = lineCoords[i];
                const int32_t terrainCenterY = terrainCenterYs[i];
                for (int32_t dy = -radiusY; dy <= radiusY; ++dy) {
                    if (dy == 0) {
                        continue;
                    }
                    addCandidate(
                        lineCoord.x,
                        SaturatingAddInt32(terrainCenterY, dy),
                        lineCoord.z,
                        0,
                        dy,
                        0,
                        baseScore + 10u + static_cast<uint32_t>(i) * 2u);
                }
            }
        };

        if (cameraY > 384.0f) {
            const float highViewDistance = std::max(
                brickWorldSize * static_cast<float>(std::max<int32_t>(2, radiusXz)),
                rings[ring].endDistance);
            addTerrainCenterlineCandidates(
                cameraX,
                cameraZ,
                cameraX + forwardNormX * highViewDistance,
                cameraZ + forwardNormZ * highViewDistance,
                12u);
            const float highForwardLenXz =
                std::sqrt(forwardNormX * forwardNormX + forwardNormZ * forwardNormZ);
            if (highForwardLenXz > 0.001f) {
                const float rightX = forwardNormZ / highForwardLenXz;
                const float rightZ = -forwardNormX / highForwardLenXz;
                constexpr float kHighViewFanHalfWidth = 0.42f;
                for (int32_t fan = -1; fan <= 1; fan += 2) {
                    const float fanEndX =
                        cameraX + forwardNormX * highViewDistance +
                        rightX * highViewDistance * kHighViewFanHalfWidth * static_cast<float>(fan);
                    const float fanEndZ =
                        cameraZ + forwardNormZ * highViewDistance +
                        rightZ * highViewDistance * kHighViewFanHalfWidth * static_cast<float>(fan);
                    addTerrainCenterlineCandidates(
                        cameraX,
                        cameraZ,
                        fanEndX,
                        fanEndZ,
                        18u);
                }
            }
        }
        addTerrainCenterlineCandidates(
            cameraX,
            cameraZ,
            cameraX + forwardNormX * brickWorldSize * static_cast<float>(std::max<int32_t>(2, radiusXz)),
            cameraZ + forwardNormZ * brickWorldSize * static_cast<float>(std::max<int32_t>(2, radiusXz)),
            45u);
        const float forwardLenXz = std::sqrt(forwardNormX * forwardNormX + forwardNormZ * forwardNormZ);
        if (forwardLenXz > 0.001f) {
            const float rightX = forwardNormZ;
            const float rightZ = -forwardNormX;
            const float fanDistance =
                brickWorldSize * static_cast<float>(std::max<int32_t>(2, radiusXz));
            constexpr float kViewFanHalfWidth = 0.72f;
            for (int32_t fan = -2; fan <= 2; ++fan) {
                if (fan == 0) {
                    continue;
                }
                const float fanScale = static_cast<float>(fan) * 0.5f;
                const float fanEndX =
                    cameraX + forwardNormX * fanDistance + rightX * fanDistance * kViewFanHalfWidth * fanScale;
                const float fanEndZ =
                    cameraZ + forwardNormZ * fanDistance + rightZ * fanDistance * kViewFanHalfWidth * fanScale;
                addTerrainCenterlineCandidates(
                    cameraX,
                    cameraZ,
                    fanEndX,
                    fanEndZ,
                    35u + static_cast<uint32_t>(std::abs(fan)) * 8u);
            }
        }
        for (const VoxelInterestAnchor& anchor : anchors) {
            const int32_t anchorRadiusXz = std::max(1, radiusXz + anchor.radiusBias);
            const int32_t anchorRadiusY = std::max(1, radiusY + anchor.radiusYBonus);
            const int32_t centerX = FloorToGridCoordClamped(anchor.x, brickWorldSize, anchorRadiusXz + 2);
            const int32_t centerY = FloorToGridCoordClamped(anchor.y, brickWorldSize, anchorRadiusY + 2);
            const int32_t centerZ = FloorToGridCoordClamped(anchor.z, brickWorldSize, anchorRadiusXz + 2);
            for (int32_t dz = -anchorRadiusXz; dz <= anchorRadiusXz; ++dz) {
                for (int32_t dx = -anchorRadiusXz; dx <= anchorRadiusXz; ++dx) {
                    const int32_t brickX = SaturatingAddInt32(centerX, dx);
                    const int32_t brickZ = SaturatingAddInt32(centerZ, dz);
                    const int32_t sampleX = FloorToInt32Clamped(
                        (static_cast<double>(brickX) + 0.5) * static_cast<double>(brickWorldSize));
                    const int32_t sampleZ = FloorToInt32Clamped(
                        (static_cast<double>(brickZ) + 0.5) * static_cast<double>(brickWorldSize));
                    const float terrainY = m_terrain.HeightAt(sampleX, sampleZ);
                    const int32_t terrainCenterY = FloorToGridCoordClamped(terrainY, brickWorldSize, anchorRadiusY + 2);
                    int32_t footprintCenterY = terrainCenterY;
                    if (anchor.radiusYBonus > 0) {
                        float maxFootprintY = terrainY;
                        for (int32_t oz = -1; oz <= 1; ++oz) {
                            for (int32_t ox = -1; ox <= 1; ++ox) {
                                if (ox == 0 && oz == 0) {
                                    continue;
                                }
                                const int32_t neighborX = FloorToInt32Clamped(
                                    static_cast<double>(sampleX) +
                                    static_cast<double>(ox) * static_cast<double>(brickWorldSize));
                                const int32_t neighborZ = FloorToInt32Clamped(
                                    static_cast<double>(sampleZ) +
                                    static_cast<double>(oz) * static_cast<double>(brickWorldSize));
                                maxFootprintY = std::max(
                                    maxFootprintY,
                                    m_terrain.HeightAt(neighborX, neighborZ));
                            }
                        }
                        footprintCenterY = FloorToGridCoordClamped(
                            maxFootprintY,
                            brickWorldSize,
                            anchorRadiusY + 2);
                    }
                    const auto addVerticalBand = [&](
                        int32_t verticalCenterY,
                        uint32_t scoreBias) {
                        for (int32_t dy = -anchorRadiusY; dy <= anchorRadiusY; ++dy) {
                            addCandidate(
                                brickX,
                                SaturatingAddInt32(verticalCenterY, dy),
                                brickZ,
                                dx,
                                dy,
                                dz,
                                anchor.baseScore + scoreBias);
                        }
                    };
                    addVerticalBand(terrainCenterY, 0u);
                    if (footprintCenterY != terrainCenterY) {
                        addVerticalBand(footprintCenterY, 6u);
                    }
                    const auto yInsideVerticalBand = [&](int32_t y, int32_t verticalCenterY) {
                        return y >= SaturatingAddInt32(verticalCenterY, -anchorRadiusY) &&
                            y <= SaturatingAddInt32(verticalCenterY, anchorRadiusY);
                    };
                    for (int32_t dy = -anchorRadiusY; dy <= anchorRadiusY; ++dy) {
                        const int32_t cameraBandY = SaturatingAddInt32(centerY, dy);
                        if (
                            yInsideVerticalBand(cameraBandY, terrainCenterY) ||
                            (footprintCenterY != terrainCenterY &&
                                yInsideVerticalBand(cameraBandY, footprintCenterY))) {
                            continue;
                        }
                        addCandidate(
                            brickX,
                            cameraBandY,
                            brickZ,
                            dx,
                            dy,
                            dz,
                            anchor.baseScore + 5000u);
                    }
                }
            }
        }

        const uint32_t ringQuota = ringQuotas[ring];
        const uint32_t emitCount = std::min<uint32_t>(ringQuota, static_cast<uint32_t>(candidates.size()));
        if (emitCount < candidates.size()) {
            std::nth_element(
                candidates.begin(),
                candidates.begin() + emitCount,
                candidates.end(),
                compareCandidate);
            std::sort(
                candidates.begin(),
                candidates.begin() + emitCount,
                compareCandidate);
        } else {
            std::sort(candidates.begin(), candidates.end(), compareCandidate);
        }
        for (uint32_t i = 0; i < emitCount; ++i) {
            const SparseVoxelClipmapCoord& coord = candidates[i].coord;
            interestSet.insert(coord);
            if (m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end()) {
                if (outResidentTouchCoords) {
                    outResidentTouchCoords->push_back(coord);
                }
                continue;
            }
            if (queuedSet.insert(coord).second) {
                outCoords.push_back(coord);
            }
        }
    }

    if (config.backlogAwarePump) {
        for (const SparseVoxelClipmapCoord& coord : m_voxelGenerationQueue) {
            if (m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end()) {
                continue;
            }
            if (interestSet.find(coord) == interestSet.end()) {
                continue;
            }
            if (queuedSet.insert(coord).second) {
                outCoords.push_back(coord);
            }
        }
    }

    if (outCoords.size() > static_cast<size_t>(maxCoords)) {
        outCoords.resize(maxCoords);
    }
    return static_cast<uint32_t>(std::min<size_t>(
        outCoords.size(),
        static_cast<size_t>(std::numeric_limits<uint32_t>::max())));
}

uint32_t SparseClipmapTileCache::QueueAsyncVisibleReservationVoxelCoords(
    const std::vector<SparseVoxelClipmapCoord>& reservationCoords,
    uint32_t frameIndex,
    const SparseClipmapPolicy& policy,
    uint32_t deadlineFrame,
    uint32_t sampleIndex,
    uint32_t staleFrames)
{
    PruneAsyncVisibleReservations(frameIndex, staleFrames);
    if (reservationCoords.empty() ||
        !policy.Config().asyncVisibleCriticalGeneration ||
        policy.Config().asyncNoncriticalGenerationQueueMax == 0u) {
        return 0u;
    }

    const uint32_t effectiveDeadlineFrame =
        deadlineFrame != 0u ? deadlineFrame : frameIndex;
    m_asyncVisibleReservations.reserve(
        m_asyncVisibleReservations.size() + reservationCoords.size());
    for (const SparseVoxelClipmapCoord& coord : reservationCoords) {
        if (!m_voxelInterestSet.empty() &&
            m_voxelInterestSet.find(coord) == m_voxelInterestSet.end()) {
            continue;
        }
        // Edit-overlapping bricks stay on the edit-aware sync path (per-coord
        // gate, matching TryQueueAsyncVoxelGeneration).
        if (VoxelBrickCoordIntersectsEditOverlays(coord, policy)) {
            continue;
        }
        if (m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end()) {
            continue;
        }
        if (m_queuedVoxelSet.find(coord) == m_queuedVoxelSet.end()) {
            continue;
        }
        AsyncVisibleReservation& reservation = m_asyncVisibleReservations[coord];
        if (reservation.firstFrame == 0u) {
            reservation.firstFrame = frameIndex;
            reservation.deadlineFrame = effectiveDeadlineFrame;
            reservation.sampleIndex = sampleIndex;
        } else {
            reservation.deadlineFrame = std::min(
                reservation.deadlineFrame,
                effectiveDeadlineFrame);
            reservation.sampleIndex = std::min(reservation.sampleIndex, sampleIndex);
        }
        reservation.lastSeenFrame = frameIndex;
    }

    struct ReservationCandidate {
        SparseVoxelClipmapCoord coord;
        uint32_t deadlineFrame = 0;
        uint32_t sampleIndex = 0;
        uint32_t firstFrame = 0;
    };
    std::vector<ReservationCandidate> candidates;
    candidates.reserve(m_asyncVisibleReservations.size());
    for (const auto& [coord, reservation] : m_asyncVisibleReservations) {
        candidates.push_back({
            coord,
            reservation.deadlineFrame,
            reservation.sampleIndex,
            reservation.firstFrame
        });
    }
    std::sort(
        candidates.begin(),
        candidates.end(),
        [](const ReservationCandidate& a, const ReservationCandidate& b) {
            if (a.deadlineFrame != b.deadlineFrame) {
                return a.deadlineFrame < b.deadlineFrame;
            }
            if (a.sampleIndex != b.sampleIndex) {
                return a.sampleIndex < b.sampleIndex;
            }
            if (a.firstFrame != b.firstFrame) {
                return a.firstFrame < b.firstFrame;
            }
            if (a.coord.ring != b.coord.ring) {
                return a.coord.ring < b.coord.ring;
            }
            if (a.coord.y != b.coord.y) {
                return a.coord.y < b.coord.y;
            }
            if (a.coord.x != b.coord.x) {
                return a.coord.x < b.coord.x;
            }
            return a.coord.z < b.coord.z;
        });

    uint32_t queued = 0u;
    for (const ReservationCandidate& candidate : candidates) {
        const uint32_t enqueuedBefore =
            m_asyncVisibleCriticalGenerationEnqueuedLastFrame;
        if (TryQueueAsyncVoxelGeneration(
                candidate.coord,
                frameIndex,
                policy,
                true,
                true)) {
            queued +=
                m_asyncVisibleCriticalGenerationEnqueuedLastFrame -
                enqueuedBefore;
        }
    }
    if (!reservationCoords.empty()) {
        PrioritizeAsyncVoxelGenerationQueue();
    }
    return queued;
}

uint32_t SparseClipmapTileCache::CountAsyncVisibleReservationMatches(
    const std::vector<SparseVoxelClipmapCoord>& coords) const
{
    uint32_t matches = 0u;
    for (const SparseVoxelClipmapCoord& coord : coords) {
        if (m_asyncVisibleReservations.find(coord) !=
            m_asyncVisibleReservations.end()) {
            ++matches;
        }
    }
    return matches;
}

uint32_t SparseClipmapTileCache::CountVisiblePriorityMatches(
    const std::vector<SparseVoxelClipmapCoord>& coords) const
{
    uint32_t matches = 0u;
    for (const SparseVoxelClipmapCoord& coord : coords) {
        if (m_visiblePriorityVoxelSet.find(coord) !=
            m_visiblePriorityVoxelSet.end()) {
            ++matches;
        }
    }
    return matches;
}

uint32_t SparseClipmapTileCache::PrioritizeVoxelGenerationCoords(
    const std::vector<SparseVoxelClipmapCoord>& priorityCoords)
{
    if (priorityCoords.empty() || m_voxelGenerationQueue.size() <= 1) {
        return 0u;
    }

    std::unordered_set<SparseVoxelClipmapCoord, SparseVoxelClipmapCoordHash> prioritySet;
    prioritySet.reserve(priorityCoords.size());
    for (const SparseVoxelClipmapCoord& coord : priorityCoords) {
        prioritySet.insert(coord);
    }

    std::deque<SparseVoxelClipmapCoord> priorityQueue;
    std::deque<SparseVoxelClipmapCoord> remainingQueue;
    uint32_t prioritized = 0u;
    for (const SparseVoxelClipmapCoord& coord : m_voxelGenerationQueue) {
        if (prioritySet.find(coord) != prioritySet.end() &&
            m_voxelSlotByCoord.find(coord) == m_voxelSlotByCoord.end()) {
            priorityQueue.push_back(coord);
            ++prioritized;
        } else {
            remainingQueue.push_back(coord);
        }
    }

    if (prioritized == 0u) {
        return 0u;
    }

    priorityQueue.insert(
        priorityQueue.end(),
        std::make_move_iterator(remainingQueue.begin()),
        std::make_move_iterator(remainingQueue.end()));
    m_voxelGenerationQueue.swap(priorityQueue);
    return prioritized;
}

void SparseClipmapTileCache::RecordVoxelGenerationTiming(
    const SparseVoxelClipmapCoord& coord,
    float elapsedMs)
{
    elapsedMs = std::max(0.0f, FiniteOr(elapsedMs, 0.0f));
    m_generatedVoxelMsAccumLastFrame += elapsedMs;
    m_generatedVoxelMaxMsLastFrame = std::max(m_generatedVoxelMaxMsLastFrame, elapsedMs);
    ++m_generatedVoxelTimingCountLastFrame;
    if (coord.ring >= 0 &&
        static_cast<uint32_t>(coord.ring) < SPARSE_CLIPMAP_MAX_STATS_RINGS) {
        ++m_generatedVoxelBricksByRingLastFrame[static_cast<uint32_t>(coord.ring)];
    }
}

void SparseClipmapTileCache::GenerateTile(uint32_t slot, const SparseClipmapPolicy& policy) {
    HEIGHTAT_SCOPE("ClipmapGenerateTile");
    if (slot >= m_tiles.size()) {
        return;
    }

    const auto rings = policy.BuildRings();
    TilePayload& tile = m_tiles[slot];
    if (tile.record.coord.ring < 0 ||
        static_cast<uint32_t>(tile.record.coord.ring) >= rings.size()) {
        return;
    }

    const SparseClipmapRing& ring = rings[static_cast<uint32_t>(tile.record.coord.ring)];
    const uint32_t side = policy.Config().tileSampleSide;
    const float tileWorldSize = ring.cellSize * static_cast<float>(side - 1u);
    tile.record.cellSize = ring.cellSize;
    tile.record.originX =
        FloorToInt32Clamped(static_cast<double>(tile.record.coord.x) * static_cast<double>(tileWorldSize));
    tile.record.originZ =
        FloorToInt32Clamped(static_cast<double>(tile.record.coord.z) * static_cast<double>(tileWorldSize));
    tile.packedSamples.resize(static_cast<size_t>(side) * static_cast<size_t>(side));
    // This tile's content is being regenerated (initial stream-in, edit-driven
    // regen, or eviction+reuse) - bump the version so the incremental mid-mesh
    // re-emits ONLY this tile instead of the whole monolith.
    tile.meshContentVersion = ++m_midMeshContentSerial;

    // The mid-height mesh is PROCEDURAL BACKGROUND ONLY. It is a 2.5D heightfield
    // and cannot represent a 3D brush edit (overhang, carve, floating voxel) - an
    // earlier attempt to make it edit-aware collapsed each edited column to one
    // top height, which the mesh then stitched into vertical walls/sheets, and it
    // also re-rastered solid ground over erased voxels. Edited regions are owned
    // by the 3D voxel layers instead (the mid-voxel raymarch + near exact
    // surface); the mesh is masked out over edit footprints downstream.
    for (uint32_t z = 0; z < side; ++z) {
        for (uint32_t x = 0; x < side; ++x) {
            const int32_t worldX = RoundToInt32Clamped(
                static_cast<double>(tile.record.originX) +
                static_cast<double>(x) * static_cast<double>(ring.cellSize));
            const int32_t worldZ = RoundToInt32Clamped(
                static_cast<double>(tile.record.originZ) +
                static_cast<double>(z) * static_cast<double>(ring.cellSize));
            const float height = m_terrain.HeightAt(worldX, worldZ);
            tile.packedSamples[x + z * side] = PackSample(worldX, worldZ, height);
        }
    }
}

void SparseClipmapTileCache::UpdateVoxelInterest(
    float cameraX,
    float cameraY,
    float cameraZ,
    uint32_t frameIndex,
    const SparseClipmapPolicy& policy,
    float forwardX,
    float forwardY,
    float forwardZ,
    float velocityX,
    float velocityY,
    float velocityZ,
    float predictionSeconds,
    bool allowSignatureReuse)
{
    HEIGHTAT_SCOPE("UpdateVoxelInterest");
    m_lastStatsFrame = frameIndex;
    if (!policy.IsEnabled() || !policy.Config().voxelClipmapEnabled || m_voxelBricks.empty()) {
        m_voxelInterestSet.clear();
        m_voxelGenerationQueue.clear();
        m_queuedVoxelSet.clear();
        m_voxelBacklogFirstFrame.clear();
        m_visiblePriorityVoxelSet.clear();
        m_lastVoxelInterestSignatureValid = false;
        m_voxelInterestRebuildRingCursor = 0u;
        m_voxelInterestRebuildInProgress = false;
        RefreshStats();
        m_stats.voxelInterestAnchors = 0;
        return;
    }

    cameraX = FiniteOr(cameraX, 0.0f);
    cameraY = FiniteOr(cameraY, 0.0f);
    cameraZ = FiniteOr(cameraZ, 0.0f);
    forwardX = FiniteOr(forwardX, 0.0f);
    forwardY = FiniteOr(forwardY, 0.0f);
    forwardZ = FiniteOr(forwardZ, 0.0f);
    velocityX = FiniteOr(velocityX, 0.0f);
    velocityY = FiniteOr(velocityY, 0.0f);
    velocityZ = FiniteOr(velocityZ, 0.0f);
    predictionSeconds = std::max(0.0f, FiniteOr(predictionSeconds, 0.0f));

    const bool backlogAwarePump = policy.Config().backlogAwarePump;
    const bool voxelInterestDetail = policy.Config().voxelInterestDetail;
    const auto rings = policy.BuildRings();
    const int32_t radiusXz = static_cast<int32_t>(policy.Config().voxelBrickRadiusXz);
    const int32_t radiusY = static_cast<int32_t>(policy.Config().voxelBrickRadiusY);
    const uint32_t ringCount = std::max(1u, static_cast<uint32_t>(rings.size()));
    const uint32_t maxResidentInterest = std::max<uint32_t>(
        ringCount,
        static_cast<uint32_t>(
            (static_cast<uint64_t>(m_voxelBricks.size()) *
             static_cast<uint64_t>(policy.Config().voxelInterestCapacityPercent)) / 100u));
    // TANDEM (fine-mid): when the fine voxel bubble is grown large (radiusXz>12),
    // ring 0 (cell-4) needs the lion's share of the budget to actually FILL out to
    // ~1.5-2k (e.g. radius 24 -> ~21.6k of 49k). The original gentle near-bias
    // (~31% to ring 0) starves it -> the fine bubble can't cover and the visible
    // mid stays coarse. So in fine-mid mode use a strong cubic ring-0 bias; the
    // outer rings (coarse, few bricks) still get enough for the far silhouettes.
    // The DEFAULT config (small radius) keeps the original gentle bias unchanged.
    const bool fineMidMode = radiusXz > 12;
    auto ringWeight = [&](uint32_t ring) -> uint64_t {
        const uint32_t near = (ringCount - ring);
        return fineMidMode
            ? static_cast<uint64_t>(near) * near * near    // strong ring-0 bias
            : static_cast<uint64_t>(near) + ringCount;     // original gentle bias
    };
    std::vector<uint32_t> ringQuotas(ringCount, 1u);
    uint64_t ringWeightSum = 0;
    for (uint32_t ring = 0; ring < ringCount; ++ring) {
        ringWeightSum += ringWeight(ring);
    }
    uint32_t assignedRingQuota = 0;
    for (uint32_t ring = 0; ring < ringCount; ++ring) {
        const uint32_t weight = static_cast<uint32_t>(ringWeight(ring));
        ringQuotas[ring] = std::max<uint32_t>(
            1u,
            static_cast<uint32_t>(
                (static_cast<uint64_t>(maxResidentInterest) * weight) /
                std::max<uint64_t>(1ull, ringWeightSum)));
        assignedRingQuota += ringQuotas[ring];
    }
    for (uint32_t ring = 0;
         assignedRingQuota < maxResidentInterest && ring < ringCount;
         ring = (ring + 1u) % ringCount) {
        ++ringQuotas[ring];
        ++assignedRingQuota;
    }
    for (uint32_t ring = ringCount;
         assignedRingQuota > maxResidentInterest && ring > 0u;
         --ring) {
        const uint32_t idx = ring - 1u;
        if (ringQuotas[idx] > 1u) {
            --ringQuotas[idx];
            --assignedRingQuota;
        }
    }

    struct VoxelInterestCandidate {
        SparseVoxelClipmapCoord coord;
        int32_t dx = 0;
        int32_t dy = 0;
        int32_t dz = 0;
        uint32_t distanceScore = 0;
    };
    struct VoxelInterestAnchor {
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
        uint32_t baseScore = 0;
        int32_t radiusBias = 0;
        int32_t radiusYBonus = 0;
    };

    const float forwardLen = std::sqrt(forwardX * forwardX + forwardY * forwardY + forwardZ * forwardZ);
    const float invForwardLen = forwardLen > 0.001f ? 1.0f / forwardLen : 0.0f;
    const float forwardNormX = forwardX * invForwardLen;
    const float forwardNormY = forwardY * invForwardLen;
    const float forwardNormZ = forwardZ * invForwardLen;
    const float predictedX = FiniteOr(cameraX + velocityX * predictionSeconds, cameraX);
    const float predictedY = FiniteOr(cameraY + velocityY * predictionSeconds, cameraY);
    const float predictedZ = FiniteOr(cameraZ + velocityZ * predictionSeconds, cameraZ);
    const float velocityLen = std::sqrt(velocityX * velocityX + velocityY * velocityY + velocityZ * velocityZ);
    const bool useMotionLookahead =
        predictionSeconds > 0.0f &&
        velocityLen >= policy.Config().motionLookaheadMinSpeed;
    // Stationary look-around fix: below the motion threshold, drop the forward-biased
    // anchors/fan so the resident voxel set is a radial surround (loads once, no holes
    // behind when you turn). The signature also ignores forward when stationary, so
    // the single moving->stationary transition builds this radial set and pure yaw
    // afterwards reuses it with zero new generation. Forward bias returns on motion.
    const bool stationaryRadialInterest =
        StationaryViewIndependentInterestEnabled() &&
        velocityLen < policy.Config().motionLookaheadMinSpeed;
    const bool applyViewBias = !stationaryRadialInterest;
    uint32_t voxelAnchorCount = 0;

    const InterestSignature voxelInterestSignature = BuildVoxelInterestSignature(
        cameraX,
        cameraY,
        cameraZ,
        policy,
        forwardX,
        forwardY,
        forwardZ,
        velocityX,
        velocityY,
        velocityZ,
        predictionSeconds);
    const uint32_t voxelInterestReuseAge =
        frameIndex >= m_lastVoxelInterestBuildFrame
            ? frameIndex - m_lastVoxelInterestBuildFrame
            : 0u;
    const auto staticVoxelInterestSignatureMatches = [](
        InterestSignature a,
        InterestSignature b) {
        a.cameraX = b.cameraX;
        a.cameraY = b.cameraY;
        a.cameraZ = b.cameraZ;
        a.forwardX = b.forwardX;
        a.forwardY = b.forwardY;
        a.forwardZ = b.forwardZ;
        a.velocityX = b.velocityX;
        a.velocityY = b.velocityY;
        a.velocityZ = b.velocityZ;
        a.predictionMillis = b.predictionMillis;
        return a == b;
    };
    const bool voxelInterestReuseConfigCompatible =
        m_lastVoxelInterestSignatureValid &&
        staticVoxelInterestSignatureMatches(
            voxelInterestSignature,
            m_lastVoxelInterestSignature);
    const bool voxelInterestSignatureReuse =
        allowSignatureReuse &&
        policy.Config().voxelInterestSignatureReuse &&
        m_lastVoxelInterestSignatureValid &&
        !m_voxelInterestSet.empty() &&
        voxelInterestReuseConfigCompatible &&
        // Never short-circuit a budgeted rebuild that is still mid-sweep -- the
        // remaining rings must keep getting refreshed instead of frozen as carried.
        !m_voxelInterestRebuildInProgress &&
        voxelInterestReuseAge <= policy.Config().voxelInterestSignatureReuseMaxAgeFrames;
    if (voxelInterestSignatureReuse) {
        m_voxelInterestReusedLastFrame = 1u;
        m_voxelInterestReuseAgeLastFrame = voxelInterestReuseAge;

        std::deque<SparseVoxelClipmapCoord> retainedQueue;
        std::unordered_set<SparseVoxelClipmapCoord, SparseVoxelClipmapCoordHash> retainedQueuedSet;
        retainedQueue.swap(m_voxelGenerationQueue);
        m_queuedVoxelSet.clear();
        for (const SparseVoxelClipmapCoord& coord : retainedQueue) {
            if (m_voxelInterestSet.find(coord) == m_voxelInterestSet.end()) {
                m_voxelBacklogFirstFrame.erase(coord);
                ++m_prunedVoxelBacklogLastFrame;
                continue;
            }
            if (m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end()) {
                m_voxelBacklogFirstFrame.erase(coord);
                ++m_backlogVoxelResidentSkipLastFrame;
                continue;
            }
            if (retainedQueuedSet.insert(coord).second) {
                m_voxelGenerationQueue.push_back(coord);
            }
        }
        for (const SparseVoxelClipmapCoord& coord : m_voxelInterestSet) {
            auto resident = m_voxelSlotByCoord.find(coord);
            if (resident != m_voxelSlotByCoord.end()) {
                m_voxelBricks[resident->second].lastTouchedFrame = frameIndex;
                ++m_reusedInterestedVoxelBricksLastFrame;
                ++m_residentInterestedVoxelBricksLastFrame;
                continue;
            }
            if (retainedQueuedSet.insert(coord).second) {
                m_voxelGenerationQueue.push_back(coord);
                ++m_backlogVoxelCarriedLastFrame;
                if (policy.Config().backlogAwarePump) {
                    m_voxelBacklogFirstFrame.emplace(coord, frameIndex);
                }
            }
        }
        m_queuedVoxelSet = std::move(retainedQueuedSet);
        RefreshStats();
        m_stats.voxelInterestAnchors = 0u;
        return;
    }

    // Frame-budgeted (incremental) rebuild scheduling. On a footprint-cell cross the
    // signature reuse fast path above is bypassed and we fall through to the full
    // per-ring candidate scan, which spikes 'clip' to 20-75ms. Rather than rebuild
    // every ring this frame, refresh only a budgeted subset and carry the remaining
    // rings' coords from the prior interest set (the camera moved at most ~1 cell, so
    // those carried rings are a strict superset-minus-edge of the correct set and
    // stay fully covered). This converts the spike into a few small frames without
    // ever dropping coverage. Disabled when: knob is 0, there is no prior set to carry
    // (cold build), backlog-aware pump is on (its queue carry semantics differ), or
    // the ring count is too small for budgeting to help.
    const uint32_t voxelInterestRebuildRingsPerFrame =
        policy.Config().voxelInterestRebuildRingsPerFrame;
    const bool budgetedVoxelInterestRebuild =
        voxelInterestRebuildRingsPerFrame > 0u &&
        !backlogAwarePump &&
        allowSignatureReuse &&
        !m_voxelInterestSet.empty() &&
        ringCount > voxelInterestRebuildRingsPerFrame;

    // Pick the contiguous (wrapping) block of rings to rebuild this frame. The cursor
    // persists across frames so successive crosses sweep every ring in turn; while the
    // cursor has not yet covered the whole clipmap the rebuild is "in progress" and the
    // signature must not be committed (so the next frame keeps finishing the spread).
    std::vector<uint8_t> rebuildThisRing(ringCount, budgetedVoxelInterestRebuild ? 0u : 1u);
    uint32_t ringsRebuiltThisFrame = ringCount;
    if (budgetedVoxelInterestRebuild) {
        if (m_voxelInterestRebuildRingCursor >= ringCount) {
            m_voxelInterestRebuildRingCursor = 0u;
        }
        const uint32_t budget = std::min(voxelInterestRebuildRingsPerFrame, ringCount);
        for (uint32_t i = 0; i < budget; ++i) {
            const uint32_t ringIdx =
                (m_voxelInterestRebuildRingCursor + i) % ringCount;
            rebuildThisRing[ringIdx] = 1u;
        }
        ringsRebuiltThisFrame = budget;
        m_voxelInterestRebuildRingCursor =
            (m_voxelInterestRebuildRingCursor + budget) % ringCount;
        // "In progress" until the cursor wraps back to ring 0 (a full sweep done).
        m_voxelInterestRebuildInProgress = (m_voxelInterestRebuildRingCursor != 0u);
        ++m_voxelInterestBudgetedRebuildsLastFrame;
    } else {
        m_voxelInterestRebuildRingCursor = 0u;
        m_voxelInterestRebuildInProgress = false;
    }
    m_voxelInterestRingsRebuiltLastFrame = ringsRebuiltThisFrame;

    std::deque<SparseVoxelClipmapCoord> previousVoxelQueue;
    std::unordered_set<SparseVoxelClipmapCoord, SparseVoxelClipmapCoordHash> previousVoxelInterestSet;
    if (policy.Config().drainReuseDiagnostics) {
        previousVoxelInterestSet = m_voxelInterestSet;
    }
    if (backlogAwarePump) {
        previousVoxelQueue.swap(m_voxelGenerationQueue);
        m_queuedVoxelSet.clear();
    }
    if (budgetedVoxelInterestRebuild) {
        for (auto it = m_voxelInterestSet.begin(); it != m_voxelInterestSet.end();) {
            const uint32_t coordRing =
                it->ring >= 0 ? static_cast<uint32_t>(it->ring) : 0u;
            if (coordRing < rebuildThisRing.size() && rebuildThisRing[coordRing] != 0u) {
                it = m_voxelInterestSet.erase(it);
            } else {
                ++it;
            }
        }
    } else {
        m_voxelInterestSet.clear();
    }
    if (!backlogAwarePump) {
        m_voxelGenerationQueue.clear();
        m_queuedVoxelSet.clear();
        m_voxelBacklogFirstFrame.clear();
    }
    if (budgetedVoxelInterestRebuild) {
        for (const SparseVoxelClipmapCoord& coord : m_voxelInterestSet) {
            auto existing = m_voxelSlotByCoord.find(coord);
            if (existing != m_voxelSlotByCoord.end()) {
                m_voxelBricks[existing->second].lastTouchedFrame = frameIndex;
                continue;
            }
            if (m_queuedVoxelSet.insert(coord).second) {
                m_voxelGenerationQueue.push_back(coord);
                ++m_backlogVoxelEnqueuedLastFrame;
                if (backlogAwarePump) {
                    m_voxelBacklogFirstFrame.emplace(coord, frameIndex);
                }
            }
        }
    }

    for (uint32_t ring = 0; ring < rings.size(); ++ring) {
        if (ring < rebuildThisRing.size() && rebuildThisRing[ring] == 0u) {
            // Carried ring: its coords stayed in m_voxelInterestSet above. Skip the
            // expensive candidate scan entirely.
            continue;
        }
        const float brickWorldSize = std::max(1.0f, rings[ring].cellSize * static_cast<float>(SPARSE_BRICK_SIZE));
        std::vector<VoxelInterestAnchor> anchors;
        anchors.reserve(3u + policy.Config().motionLookaheadSteps);
        anchors.push_back({cameraX, cameraY, cameraZ, 0u, 0});
        if (useMotionLookahead) {
            const uint32_t steps = std::max(1u, policy.Config().motionLookaheadSteps);
            for (uint32_t step = 1u; step <= steps; ++step) {
                const float t = static_cast<float>(step) / static_cast<float>(steps);
                anchors.push_back({
                    cameraX + (predictedX - cameraX) * t,
                    cameraY + (predictedY - cameraY) * t,
                    cameraZ + (predictedZ - cameraZ) * t,
                    120u + step * 25u,
                    -radiusXz
                });
            }
        }
        if (applyViewBias) {
            anchors.push_back(
                {
                    cameraX + forwardNormX * brickWorldSize * static_cast<float>(std::max<int32_t>(2, radiusXz)),
                    cameraY + forwardNormY * brickWorldSize * 0.5f,
                    cameraZ + forwardNormZ * brickWorldSize * static_cast<float>(std::max<int32_t>(2, radiusXz)),
                    650u,
                    -std::max(1, radiusXz / 2)
                });
        }
        const int32_t predictedAnchorRadiusBias = -std::max(1, radiusXz / 2);
        const int32_t predictedAnchorRadiusXz = std::max(1, radiusXz + predictedAnchorRadiusBias);
        const int32_t cameraAnchorCenterX = FloorToGridCoordClamped(cameraX, brickWorldSize, radiusXz + 2);
        const int32_t cameraAnchorCenterY = FloorToGridCoordClamped(cameraY, brickWorldSize, radiusY + 2);
        const int32_t cameraAnchorCenterZ = FloorToGridCoordClamped(cameraZ, brickWorldSize, radiusXz + 2);
        const int32_t predictedAnchorCenterX =
            FloorToGridCoordClamped(predictedX, brickWorldSize, predictedAnchorRadiusXz + 2);
        const int32_t predictedAnchorCenterY = FloorToGridCoordClamped(predictedY, brickWorldSize, radiusY + 2);
        const int32_t predictedAnchorCenterZ =
            FloorToGridCoordClamped(predictedZ, brickWorldSize, predictedAnchorRadiusXz + 2);
        if (predictedAnchorCenterX != cameraAnchorCenterX ||
            predictedAnchorCenterY != cameraAnchorCenterY ||
            predictedAnchorCenterZ != cameraAnchorCenterZ) {
            anchors.push_back({predictedX, predictedY, predictedZ, 900u, predictedAnchorRadiusBias});
        }
        const float forwardLenXzForRingAnchor =
            std::sqrt(forwardNormX * forwardNormX + forwardNormZ * forwardNormZ);
        if (applyViewBias && cameraY <= 384.0f && forwardLenXzForRingAnchor > 0.001f) {
            anchors.push_back({
                cameraX + forwardNormX * rings[ring].endDistance,
                cameraY + forwardNormY * brickWorldSize * 0.5f,
                cameraZ + forwardNormZ * rings[ring].endDistance,
                8u,
                -1,
                2
            });
            if (ring == 0u) {
                const float rightX = forwardNormZ / forwardLenXzForRingAnchor;
                const float rightZ = -forwardNormX / forwardLenXzForRingAnchor;
                constexpr float kFineRingAnchorHalfWidth = 0.52f;
                constexpr float kFineRingSideMidDistance = 0.74f;
                constexpr float kFineRingSideMidHalfWidth = 0.72f;
                for (int32_t fan = -2; fan <= 2; ++fan) {
                    if (fan == 0) {
                        continue;
                    }
                    const float fanScale = static_cast<float>(fan) * 0.5f;
                    anchors.push_back({
                        cameraX + forwardNormX * rings[ring].endDistance +
                            rightX * rings[ring].endDistance * kFineRingAnchorHalfWidth * fanScale,
                        cameraY + forwardNormY * brickWorldSize * 0.5f,
                        cameraZ + forwardNormZ * rings[ring].endDistance +
                            rightZ * rings[ring].endDistance * kFineRingAnchorHalfWidth * fanScale,
                        10u + static_cast<uint32_t>(std::abs(fan)) * 3u,
                        -3,
                        2
                    });
                    const float sideMidDistance = rings[ring].endDistance * kFineRingSideMidDistance;
                    anchors.push_back({
                        cameraX + forwardNormX * sideMidDistance +
                            rightX * sideMidDistance * kFineRingSideMidHalfWidth * fanScale,
                        cameraY + forwardNormY * brickWorldSize * 0.5f,
                        cameraZ + forwardNormZ * sideMidDistance +
                            rightZ * sideMidDistance * kFineRingSideMidHalfWidth * fanScale,
                        6u + static_cast<uint32_t>(std::abs(fan)) * 2u,
                        -4,
                        2
                    });
                }
            }
        }
        enum class VoxelInterestCandidateSource : uint8_t {
            Line,
            AnchorTerrain,
            AnchorFootprint,
            AnchorCamera
        };
        std::vector<VoxelInterestCandidate> candidates;
        std::unordered_map<SparseVoxelClipmapCoord, size_t, SparseVoxelClipmapCoordHash> candidateIndexByCoord;
        const size_t estimatedCandidateCapacity =
            static_cast<size_t>(radiusXz * 2 + 1) *
            static_cast<size_t>(radiusY * 2 + 1) *
            static_cast<size_t>(radiusXz * 2 + 1) *
            anchors.size() *
            2u;
        candidates.reserve(estimatedCandidateCapacity);
        candidateIndexByCoord.reserve(estimatedCandidateCapacity);
        uint32_t ringCandidateAttempts = 0;
        std::unordered_map<uint64_t, float> terrainHeightByBrickCoord;
        terrainHeightByBrickCoord.reserve(
            static_cast<size_t>(radiusXz * 2 + 1) *
            static_cast<size_t>(radiusXz * 2 + 1) *
            std::max<size_t>(anchors.size(), 8u) *
            2u);

        const auto terrainCacheKey = [](int32_t x, int32_t z) {
            return (static_cast<uint64_t>(static_cast<uint32_t>(x)) << 32u) ^
                static_cast<uint32_t>(z);
        };
        const auto terrainHeightForBrick = [&](
            int32_t brickX,
            int32_t brickZ) {
            const uint64_t key = terrainCacheKey(brickX, brickZ);
            const auto cached = terrainHeightByBrickCoord.find(key);
            if (cached != terrainHeightByBrickCoord.end()) {
                return cached->second;
            }
            const int32_t sampleX = FloorToInt32Clamped(
                (static_cast<double>(brickX) + 0.5) * static_cast<double>(brickWorldSize));
            const int32_t sampleZ = FloorToInt32Clamped(
                (static_cast<double>(brickZ) + 0.5) * static_cast<double>(brickWorldSize));
            const float terrainY = m_terrain.HeightAt(sampleX, sampleZ);
            terrainHeightByBrickCoord.emplace(key, terrainY);
            return terrainY;
        };
        const auto terrainCenterYForBrick = [&](
            int32_t brickX,
            int32_t brickZ,
            int32_t coordMargin) {
            return FloorToGridCoordClamped(
                terrainHeightForBrick(brickX, brickZ),
                brickWorldSize,
                coordMargin);
        };

        const auto noteCandidateAttempt = [&](VoxelInterestCandidateSource source) {
            switch (source) {
            case VoxelInterestCandidateSource::Line:
                ++m_voxelInterestLineCandidateAttemptsLastFrame;
                break;
            case VoxelInterestCandidateSource::AnchorTerrain:
                ++m_voxelInterestAnchorTerrainCandidateAttemptsLastFrame;
                break;
            case VoxelInterestCandidateSource::AnchorFootprint:
                ++m_voxelInterestAnchorFootprintCandidateAttemptsLastFrame;
                break;
            case VoxelInterestCandidateSource::AnchorCamera:
                ++m_voxelInterestAnchorCameraCandidateAttemptsLastFrame;
                break;
            }
        };
        const auto noteCandidateDuplicate = [&](VoxelInterestCandidateSource source) {
            switch (source) {
            case VoxelInterestCandidateSource::Line:
                ++m_voxelInterestLineCandidateDuplicateHitsLastFrame;
                break;
            case VoxelInterestCandidateSource::AnchorTerrain:
                ++m_voxelInterestAnchorTerrainCandidateDuplicateHitsLastFrame;
                break;
            case VoxelInterestCandidateSource::AnchorFootprint:
                ++m_voxelInterestAnchorFootprintCandidateDuplicateHitsLastFrame;
                break;
            case VoxelInterestCandidateSource::AnchorCamera:
                ++m_voxelInterestAnchorCameraCandidateDuplicateHitsLastFrame;
                break;
            }
        };
        const auto noteCandidateScoreUpdate = [&](VoxelInterestCandidateSource source) {
            switch (source) {
            case VoxelInterestCandidateSource::Line:
                ++m_voxelInterestLineCandidateScoreUpdatesLastFrame;
                break;
            case VoxelInterestCandidateSource::AnchorTerrain:
                ++m_voxelInterestAnchorTerrainCandidateScoreUpdatesLastFrame;
                break;
            case VoxelInterestCandidateSource::AnchorFootprint:
                ++m_voxelInterestAnchorFootprintCandidateScoreUpdatesLastFrame;
                break;
            case VoxelInterestCandidateSource::AnchorCamera:
                ++m_voxelInterestAnchorCameraCandidateScoreUpdatesLastFrame;
                break;
            }
        };

        const auto addCandidate = [&](
            int32_t x,
            int32_t y,
            int32_t z,
            int32_t dx,
            int32_t dy,
            int32_t dz,
            uint32_t baseScore,
            VoxelInterestCandidateSource source) {
            const SparseVoxelClipmapCoord coord{
                static_cast<int32_t>(ring),
                x,
                y,
                z
            };
            const uint32_t score =
                baseScore +
                static_cast<uint32_t>(dx * dx * 4 + dy * dy * 9 + dz * dz * 4);
            if (voxelInterestDetail) {
                ++ringCandidateAttempts;
                ++m_voxelInterestCandidateAttemptsLastFrame;
                noteCandidateAttempt(source);
            }
            auto existing = candidateIndexByCoord.find(coord);
            if (existing != candidateIndexByCoord.end()) {
                if (voxelInterestDetail) {
                    ++m_voxelInterestCandidateDuplicateHitsLastFrame;
                    noteCandidateDuplicate(source);
                }
                VoxelInterestCandidate& candidate = candidates[existing->second];
                if (score < candidate.distanceScore) {
                    candidate.dx = dx;
                    candidate.dy = dy;
                    candidate.dz = dz;
                    candidate.distanceScore = score;
                    if (voxelInterestDetail) {
                        ++m_voxelInterestCandidateScoreUpdatesLastFrame;
                        noteCandidateScoreUpdate(source);
                    }
                }
                return;
            }
            candidateIndexByCoord.emplace(coord, candidates.size());
            candidates.push_back(VoxelInterestCandidate{coord, dx, dy, dz, score});
        };
        const auto addTerrainCenterlineCandidates = [&](
            float startX,
            float startZ,
            float endX,
            float endZ,
            uint32_t baseScore) {
            const auto lineStart = voxelInterestDetail
                ? std::chrono::steady_clock::now()
                : std::chrono::steady_clock::time_point{};
            const uint32_t maxLineCoords = std::max<uint32_t>(
                2u,
                policy.Config().motionLookaheadSteps * 3u + 4u);
            const std::vector<SparseClipmapTileCoord> lineCoords = BuildTileLine2D(
                static_cast<int32_t>(ring),
                startX,
                startZ,
                endX,
                endZ,
                brickWorldSize,
                maxLineCoords);
            std::vector<int32_t> terrainCenterYs;
            terrainCenterYs.reserve(lineCoords.size());
            for (const SparseClipmapTileCoord& lineCoord : lineCoords) {
                terrainCenterYs.push_back(terrainCenterYForBrick(
                    lineCoord.x,
                    lineCoord.z,
                    radiusY + 2));
            }
            for (size_t i = 0; i < lineCoords.size(); ++i) {
                addCandidate(
                    lineCoords[i].x,
                    terrainCenterYs[i],
                    lineCoords[i].z,
                    0,
                    0,
                    0,
                    baseScore + static_cast<uint32_t>(i) * 2u,
                    VoxelInterestCandidateSource::Line);
            }
            for (size_t i = 0; i < lineCoords.size(); ++i) {
                const SparseClipmapTileCoord& lineCoord = lineCoords[i];
                const int32_t terrainCenterY = terrainCenterYs[i];
                for (int32_t dy = -radiusY; dy <= radiusY; ++dy) {
                    if (dy == 0) {
                        continue;
                    }
                    addCandidate(
                        lineCoord.x,
                        SaturatingAddInt32(terrainCenterY, dy),
                        lineCoord.z,
                        0,
                        dy,
                        0,
                    baseScore + 10u + static_cast<uint32_t>(i) * 2u,
                    VoxelInterestCandidateSource::Line);
                }
            }
            if (voxelInterestDetail) {
                m_voxelInterestLineMsLastFrame +=
                    ElapsedMs(lineStart, std::chrono::steady_clock::now());
            }
        };

        if (useMotionLookahead) {
            addTerrainCenterlineCandidates(
                cameraX,
                cameraZ,
                predictedX,
                predictedZ,
                20u);
        }
        if (cameraY > 384.0f) {
            const float highViewDistance = std::max(
                brickWorldSize * static_cast<float>(std::max<int32_t>(2, radiusXz)),
                rings[ring].endDistance);
            addTerrainCenterlineCandidates(
                cameraX,
                cameraZ,
                cameraX + forwardNormX * highViewDistance,
                cameraZ + forwardNormZ * highViewDistance,
                12u);
            const float highForwardLenXz =
                std::sqrt(forwardNormX * forwardNormX + forwardNormZ * forwardNormZ);
            if (highForwardLenXz > 0.001f) {
                const float rightX = forwardNormZ / highForwardLenXz;
                const float rightZ = -forwardNormX / highForwardLenXz;
                constexpr float kHighViewFanHalfWidth = 0.42f;
                for (int32_t fan = -1; fan <= 1; fan += 2) {
                    const float fanEndX =
                        cameraX + forwardNormX * highViewDistance +
                        rightX * highViewDistance * kHighViewFanHalfWidth * static_cast<float>(fan);
                    const float fanEndZ =
                        cameraZ + forwardNormZ * highViewDistance +
                        rightZ * highViewDistance * kHighViewFanHalfWidth * static_cast<float>(fan);
                    addTerrainCenterlineCandidates(
                        cameraX,
                        cameraZ,
                        fanEndX,
                        fanEndZ,
                        18u);
                }
            }
        }
        if (applyViewBias) {
            addTerrainCenterlineCandidates(
                cameraX,
                cameraZ,
                cameraX + forwardNormX * brickWorldSize * static_cast<float>(std::max<int32_t>(2, radiusXz)),
                cameraZ + forwardNormZ * brickWorldSize * static_cast<float>(std::max<int32_t>(2, radiusXz)),
                45u);
        }
        // Add a small horizontal view fan at terrain height. The existing local
        // shell can spend the full quota near the camera, while the centerline
        // alone misses visible side valleys. These fan lines are bounded by the
        // same line-coordinate cap and resident-interest quota as every other
        // mid-voxel target. Skipped when stationary (radial interest) so pure yaw
        // does not re-target generation; the local shell covers the surround.
        const float forwardLenXz = std::sqrt(forwardNormX * forwardNormX + forwardNormZ * forwardNormZ);
        if (applyViewBias && forwardLenXz > 0.001f) {
            const float rightX = forwardNormZ;
            const float rightZ = -forwardNormX;
            const float fanDistance =
                brickWorldSize * static_cast<float>(std::max<int32_t>(2, radiusXz));
            constexpr float kViewFanHalfWidth = 0.72f;
            for (int32_t fan = -2; fan <= 2; ++fan) {
                if (fan == 0) {
                    continue;
                }
                const float fanScale = static_cast<float>(fan) * 0.5f;
                const float fanEndX =
                    cameraX + forwardNormX * fanDistance + rightX * fanDistance * kViewFanHalfWidth * fanScale;
                const float fanEndZ =
                    cameraZ + forwardNormZ * fanDistance + rightZ * fanDistance * kViewFanHalfWidth * fanScale;
                addTerrainCenterlineCandidates(
                    cameraX,
                    cameraZ,
                    fanEndX,
                    fanEndZ,
                    35u + static_cast<uint32_t>(std::abs(fan)) * 8u);
            }
        }
        for (const VoxelInterestAnchor& anchor : anchors) {
            const auto anchorStart = voxelInterestDetail
                ? std::chrono::steady_clock::now()
                : std::chrono::steady_clock::time_point{};
            const int32_t anchorRadiusXz = std::max(1, radiusXz + anchor.radiusBias);
            const int32_t anchorRadiusY = std::max(1, radiusY + anchor.radiusYBonus);
            const int32_t centerX = FloorToGridCoordClamped(anchor.x, brickWorldSize, anchorRadiusXz + 2);
            const int32_t centerY = FloorToGridCoordClamped(anchor.y, brickWorldSize, anchorRadiusY + 2);
            const int32_t centerZ = FloorToGridCoordClamped(anchor.z, brickWorldSize, anchorRadiusXz + 2);
            ++voxelAnchorCount;
            for (int32_t dz = -anchorRadiusXz; dz <= anchorRadiusXz; ++dz) {
                for (int32_t dx = -anchorRadiusXz; dx <= anchorRadiusXz; ++dx) {
                    const int32_t brickX = SaturatingAddInt32(centerX, dx);
                    const int32_t brickZ = SaturatingAddInt32(centerZ, dz);
                    const float terrainY = terrainHeightForBrick(brickX, brickZ);
                    const int32_t terrainCenterY = FloorToGridCoordClamped(terrainY, brickWorldSize, anchorRadiusY + 2);
                    int32_t footprintCenterY = terrainCenterY;
                    if (anchor.radiusYBonus > 0) {
                        float maxFootprintY = terrainY;
                        for (int32_t oz = -1; oz <= 1; ++oz) {
                            for (int32_t ox = -1; ox <= 1; ++ox) {
                                if (ox == 0 && oz == 0) {
                                    continue;
                                }
                                maxFootprintY = std::max(
                                    maxFootprintY,
                                    terrainHeightForBrick(
                                        SaturatingAddInt32(brickX, ox),
                                        SaturatingAddInt32(brickZ, oz)));
                            }
                        }
                        footprintCenterY = FloorToGridCoordClamped(
                            maxFootprintY,
                            brickWorldSize,
                            anchorRadiusY + 2);
                    }
                    const auto addVerticalBand = [&](
                        int32_t verticalCenterY,
                        uint32_t scoreBias,
                        VoxelInterestCandidateSource source) {
                        for (int32_t dy = -anchorRadiusY; dy <= anchorRadiusY; ++dy) {
                            // The mid voxel clipmap is primarily distant terrain
                            // context. Anchor the vertical interest around generated
                            // terrain height, not camera height, so high/flying cameras
                            // stream terrain below them instead of empty air.
                            addCandidate(
                                brickX,
                                SaturatingAddInt32(verticalCenterY, dy),
                                brickZ,
                                dx,
                                dy,
                                dz,
                                anchor.baseScore + scoreBias,
                                source);
                        }
                    };
                    addVerticalBand(
                        terrainCenterY,
                        0u,
                        VoxelInterestCandidateSource::AnchorTerrain);
                    if (footprintCenterY != terrainCenterY) {
                        addVerticalBand(
                            footprintCenterY,
                            6u,
                            VoxelInterestCandidateSource::AnchorFootprint);
                    }
                    const auto yInsideVerticalBand = [&](int32_t y, int32_t verticalCenterY) {
                        return y >= SaturatingAddInt32(verticalCenterY, -anchorRadiusY) &&
                            y <= SaturatingAddInt32(verticalCenterY, anchorRadiusY);
                    };
                    for (int32_t dy = -anchorRadiusY; dy <= anchorRadiusY; ++dy) {
                        const int32_t cameraBandY = SaturatingAddInt32(centerY, dy);
                        if (
                            yInsideVerticalBand(cameraBandY, terrainCenterY) ||
                            (footprintCenterY != terrainCenterY &&
                                yInsideVerticalBand(cameraBandY, footprintCenterY))) {
                            continue;
                        }
                        // Keep a lower-priority camera-height band for cases where
                        // the camera is inside tall/vertical formations.
                        addCandidate(
                            brickX,
                            cameraBandY,
                            brickZ,
                            dx,
                            dy,
                            dz,
                            anchor.baseScore + 5000u,
                            VoxelInterestCandidateSource::AnchorCamera);
                    }
                }
            }
            if (voxelInterestDetail) {
                m_voxelInterestAnchorMsLastFrame +=
                    ElapsedMs(anchorStart, std::chrono::steady_clock::now());
            }
        }
        const auto compareCandidate =
            [](const VoxelInterestCandidate& a, const VoxelInterestCandidate& b) {
                if (a.distanceScore != b.distanceScore) {
                    return a.distanceScore < b.distanceScore;
                }
                if (a.dy != b.dy) {
                    return std::abs(a.dy) < std::abs(b.dy);
                }
            if (a.dz != b.dz) {
                return std::abs(a.dz) < std::abs(b.dz);
            }
            return std::abs(a.dx) < std::abs(b.dx);
        };

        const uint32_t ringQuota = ringQuotas[ring];
        const uint32_t emitCount = std::min<uint32_t>(ringQuota, static_cast<uint32_t>(candidates.size()));
        const auto sortEmitStart = voxelInterestDetail
            ? std::chrono::steady_clock::now()
            : std::chrono::steady_clock::time_point{};
        if (voxelInterestDetail) {
            const uint32_t remainingCandidateCount =
                std::numeric_limits<uint32_t>::max() - m_voxelInterestCandidatesLastFrame;
            m_voxelInterestCandidatesLastFrame += static_cast<uint32_t>(
                std::min<size_t>(candidates.size(), remainingCandidateCount));
            m_voxelInterestEmittedLastFrame += emitCount;
        }
        if (emitCount < candidates.size()) {
            std::nth_element(
                candidates.begin(),
                candidates.begin() + emitCount,
                candidates.end(),
                compareCandidate);
            std::sort(
                candidates.begin(),
                candidates.begin() + emitCount,
                compareCandidate);
        } else {
            std::sort(candidates.begin(), candidates.end(), compareCandidate);
        }
        for (uint32_t i = 0; i < emitCount; ++i) {
            const SparseVoxelClipmapCoord& coord = candidates[i].coord;
            m_voxelInterestSet.insert(coord);

            auto existing = m_voxelSlotByCoord.find(coord);
            if (existing != m_voxelSlotByCoord.end()) {
                m_voxelBricks[existing->second].lastTouchedFrame = frameIndex;
                continue;
            }
            if (m_queuedVoxelSet.insert(coord).second) {
                m_voxelGenerationQueue.push_back(coord);
                ++m_backlogVoxelEnqueuedLastFrame;
                if (backlogAwarePump) {
                    m_voxelBacklogFirstFrame.emplace(coord, frameIndex);
                }
            }
        }
        if (voxelInterestDetail) {
            m_voxelInterestSortEmitMsLastFrame +=
                ElapsedMs(sortEmitStart, std::chrono::steady_clock::now());
        }
        if (voxelInterestDetail) {
            m_voxelInterestCandidateMaxRingUniqueLastFrame = std::max(
                m_voxelInterestCandidateMaxRingUniqueLastFrame,
                static_cast<uint32_t>(std::min<size_t>(
                    candidates.size(),
                    static_cast<size_t>(std::numeric_limits<uint32_t>::max()))));
            m_voxelInterestCandidateMaxRingAttemptsLastFrame = std::max(
                m_voxelInterestCandidateMaxRingAttemptsLastFrame,
                ringCandidateAttempts);
        }
    }

    if (backlogAwarePump) {
        const auto backlogStart = voxelInterestDetail
            ? std::chrono::steady_clock::now()
            : std::chrono::steady_clock::time_point{};
        for (const SparseVoxelClipmapCoord& coord : previousVoxelQueue) {
            if (m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end()) {
                m_voxelBacklogFirstFrame.erase(coord);
                continue;
            }
            if (m_voxelInterestSet.find(coord) == m_voxelInterestSet.end()) {
                m_voxelBacklogFirstFrame.erase(coord);
                ++m_prunedVoxelBacklogLastFrame;
                continue;
            }
            if (m_queuedVoxelSet.insert(coord).second) {
                m_voxelGenerationQueue.push_back(coord);
                ++m_backlogVoxelCarriedLastFrame;
                m_voxelBacklogFirstFrame.emplace(coord, frameIndex);
            }
        }
        if (voxelInterestDetail) {
            m_voxelInterestBacklogMsLastFrame +=
                ElapsedMs(backlogStart, std::chrono::steady_clock::now());
        }
    }

    if (policy.Config().drainReuseDiagnostics) {
        const auto diagnosticsStart = voxelInterestDetail
            ? std::chrono::steady_clock::now()
            : std::chrono::steady_clock::time_point{};
        for (const SparseVoxelClipmapCoord& coord : m_voxelInterestSet) {
            const bool wasPreviouslyInterested = previousVoxelInterestSet.erase(coord) != 0u;
            const bool resident = m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end();
            if (!wasPreviouslyInterested) {
                ++m_newlyInterestedVoxelBricksLastFrame;
            } else if (resident) {
                ++m_reusedInterestedVoxelBricksLastFrame;
            }
            if (resident) {
                ++m_residentInterestedVoxelBricksLastFrame;
            }
        }
        m_noLongerInterestedVoxelBricksLastFrame += static_cast<uint32_t>(std::min<size_t>(
            previousVoxelInterestSet.size(),
            static_cast<size_t>(
                std::numeric_limits<uint32_t>::max() - m_noLongerInterestedVoxelBricksLastFrame)));
        if (voxelInterestDetail) {
            m_voxelInterestDiagnosticsMsLastFrame +=
                ElapsedMs(diagnosticsStart, std::chrono::steady_clock::now());
        }
    }

    RefreshStats();
    m_stats.voxelInterestAnchors = voxelAnchorCount;
    if (allowSignatureReuse) {
        // While a budgeted rebuild is still sweeping the remaining rings we must NOT
        // commit the new footprint signature: leaving the prior (now-stale) signature
        // in place forces the next frame back onto the rebuild path so the sweep
        // finishes, instead of being short-circuited by the reuse fast path with rings
        // still carried. Only commit once the whole clipmap has been refreshed at the
        // current footprint (cursor wrapped, in-progress cleared).
        if (!m_voxelInterestRebuildInProgress) {
            m_lastVoxelInterestSignature = voxelInterestSignature;
            m_lastVoxelInterestSignatureValid = true;
            m_lastVoxelInterestBuildFrame = frameIndex;
        }
    }
}

uint32_t SparseClipmapTileCache::AllocateVoxelSlot(
    const SparseVoxelClipmapCoord& coord,
    uint32_t frameIndex)
{
    if (!m_freeVoxelSlots.empty()) {
        const uint32_t slot = m_freeVoxelSlots.back();
        m_freeVoxelSlots.pop_back();
        return slot;
    }

    uint32_t bestSlot = UINT32_MAX;
    uint32_t oldestFrame = std::numeric_limits<uint32_t>::max();
    for (uint32_t slot = 0; slot < m_voxelBricks.size(); ++slot) {
        const VoxelBrickPayload& brick = m_voxelBricks[slot];
        if (brick.slot == UINT32_MAX) {
            bestSlot = slot;
            break;
        }
        if (brick.lastTouchedFrame < oldestFrame) {
            oldestFrame = brick.lastTouchedFrame;
            bestSlot = slot;
        }
    }
    if (bestSlot == UINT32_MAX) {
        return UINT32_MAX;
    }

    VoxelBrickPayload& brick = m_voxelBricks[bestSlot];
    m_voxelSlotByCoord.erase(brick.coord);
    brick.coord = coord;
    brick.slot = bestSlot;
    brick.lastTouchedFrame = frameIndex;
    brick.cellSize = 16.0f;
    brick.originX = 0;
    brick.originY = 0;
    brick.originZ = 0;
    brick.nonAirSamples = 0;
    brick.surfaceSamples = 0;
    ++m_dirtySerial;
    ++m_voxelDirtySerial;
    MarkVoxelSlotDirty(bestSlot);
    return bestSlot;
}

uint32_t SparseClipmapTileCache::AllocateVoxelSlotForMinRing(
    const SparseVoxelClipmapCoord& coord,
    uint32_t frameIndex,
    uint32_t minEvictRing)
{
    if (!m_freeVoxelSlots.empty()) {
        const uint32_t slot = m_freeVoxelSlots.back();
        m_freeVoxelSlots.pop_back();
        return slot;
    }

    uint32_t bestSlot = UINT32_MAX;
    uint32_t oldestFrame = std::numeric_limits<uint32_t>::max();
    for (uint32_t slot = 0; slot < m_voxelBricks.size(); ++slot) {
        const VoxelBrickPayload& brick = m_voxelBricks[slot];
        if (brick.slot == UINT32_MAX) {
            bestSlot = slot;
            break;
        }
        if (brick.coord.ring < 0 || static_cast<uint32_t>(brick.coord.ring) < minEvictRing) {
            continue;
        }
        if (brick.lastTouchedFrame < oldestFrame) {
            oldestFrame = brick.lastTouchedFrame;
            bestSlot = slot;
        }
    }
    if (bestSlot == UINT32_MAX) {
        return UINT32_MAX;
    }

    VoxelBrickPayload& brick = m_voxelBricks[bestSlot];
    m_voxelSlotByCoord.erase(brick.coord);
    brick.coord = coord;
    brick.slot = bestSlot;
    brick.lastTouchedFrame = frameIndex;
    brick.cellSize = 16.0f;
    brick.originX = 0;
    brick.originY = 0;
    brick.originZ = 0;
    brick.nonAirSamples = 0;
    brick.surfaceSamples = 0;
    ++m_dirtySerial;
    ++m_voxelDirtySerial;
    MarkVoxelSlotDirty(bestSlot);
    return bestSlot;
}

void SparseClipmapTileCache::GenerateVoxelBrick(
    uint32_t slot,
    const SparseClipmapPolicy& policy,
    std::unordered_map<uint64_t, VoxelColumnSample>* externalColumnCache,
    VoxelColumnCacheCounters* externalColumnCacheCounters)
{
    if (slot >= m_voxelBricks.size()) {
        return;
    }
    GenerateVoxelBrickPayload(
        m_voxelBricks[slot],
        policy,
        externalColumnCache,
        externalColumnCacheCounters);
}

void SparseClipmapTileCache::GenerateVoxelBrickPayload(
    VoxelBrickPayload& brick,
    const SparseClipmapPolicy& policy,
    std::unordered_map<uint64_t, VoxelColumnSample>* externalColumnCache,
    VoxelColumnCacheCounters* externalColumnCacheCounters)
{
    HEIGHTAT_SCOPE("ClipmapVoxelBrickPayload");

    const auto rings = policy.BuildRings();
    if (brick.coord.ring < 0 || static_cast<uint32_t>(brick.coord.ring) >= rings.size()) {
        return;
    }

    const SparseClipmapRing& ring = rings[static_cast<uint32_t>(brick.coord.ring)];
    const int32_t brickWorldSize = std::max(1, RoundToInt32Clamped(
        static_cast<double>(ring.cellSize) * static_cast<double>(SPARSE_BRICK_SIZE)));
    brick.cellSize = ring.cellSize;
    brick.originX = FloorToInt32Clamped(
        static_cast<double>(brick.coord.x) * static_cast<double>(brickWorldSize));
    brick.originY = FloorToInt32Clamped(
        static_cast<double>(brick.coord.y) * static_cast<double>(brickWorldSize));
    brick.originZ = FloorToInt32Clamped(
        static_cast<double>(brick.coord.z) * static_cast<double>(brickWorldSize));

    // ---- Phase 1: GPU mid-voxel generation skip ----
    // Edited bricks stay on the CPU path (the GPU generator doesn't know edit
    // overlays), but the check is PER BRICK: the old global "any edit anywhere
    // disables GPU-gen for every brick" gate meant one brush stroke permanently
    // dropped ALL streaming generation to the ~10x CPU fill — the measured
    // 17ms/frame edit hitch that never recovered. Only bricks whose world AABB
    // (plus a one-cell halo, matching the generator's sampling halo) overlaps an
    // edit overlay pay the CPU path now.
    if (m_config.enableGpuMidVoxelGeneration) {
        const bool editedBrick = BrickIntersectsEditOverlays(
            brick.originX, brick.originY, brick.originZ,
            brickWorldSize,
            std::max(1, RoundToInt32Clamped(ring.cellSize)));
        // Phase B: edited bricks ALSO go GPU-gen (pristine) + carry cheap resolved
        // edit overrides scattered in by CS_ApplyMidEditCellsToClipmap, instead of
        // the ~8ms CPU full regen. When the bake is OFF, edited bricks fall through
        // to the CPU regen below (the A/B baseline / fallback).
        if (!editedBrick || m_config.enableGpuMidEditBake) {
            brick.gpuGenerated = true;
            brick.voxels.clear();
            brick.nonAirSamples = 0;
            brick.surfaceSamples = 0;
            brick.editOverrides.clear();
            if (editedBrick) {
                BuildMidEditOverridesForBrick(brick, ring);
            }
            return;
        }
    }
    brick.gpuGenerated = false;
    brick.editOverrides.clear();

    brick.voxels.resize(SPARSE_BRICK_VOXEL_COUNT);
    brick.nonAirSamples = 0;
    brick.surfaceSamples = 0;
    const int32_t sampleStep = std::max(1, RoundToInt32Clamped(ring.cellSize));

    constexpr uint32_t airVoxel = Utils::Material::Air;
    if (brick.originY > TERRAIN_MAX_Y && brick.originY > SEA_LEVEL_Y) {
        std::fill(brick.voxels.begin(), brick.voxels.end(), airVoxel);
        return;
    }
    constexpr uint32_t haloSide = SPARSE_BRICK_SIZE + 2u;

    using ColumnSample = VoxelColumnSample;
    struct EditedCellSummary {
        uint32_t solidVoxel = Utils::PackVoxel(Utils::Material::Air, 0, 0, 0);
        uint32_t solidCount = 0;
        uint32_t airCount = 0;
        bool foundSolid = false;
        bool foundAir = false;
    };
    std::unordered_map<uint32_t, EditedCellSummary> editedCellSummaries;
    constexpr int32_t editHaloSide = SPARSE_BRICK_SIZE + 2;
    auto editCellIndex = [&](int32_t worldCoord, int32_t origin) {
        const double cellSize = std::max(1.0, static_cast<double>(ring.cellSize));
        const int32_t raw = FloorToInt32Clamped(
            (static_cast<double>(worldCoord) - static_cast<double>(origin)) / cellSize) + 1;
        return std::clamp(raw, 0, editHaloSide - 1);
    };
    auto editCellKey = [](int32_t x, int32_t y, int32_t z) {
        return static_cast<uint32_t>(
            x +
            y * editHaloSide +
            z * editHaloSide * editHaloSide);
    };
    auto columnKey = [](int32_t worldX, int32_t worldZ) {
        return (static_cast<uint64_t>(static_cast<uint32_t>(worldX)) << 32u) |
            static_cast<uint32_t>(worldZ);
    };
    std::unordered_map<uint64_t, ColumnSample> localColumnCache;
    const bool useGlobalSharedColumnCache =
        policy.Config().sharedVoxelColumnCache && externalColumnCache == nullptr;
    const bool useExternalColumnCache = externalColumnCache != nullptr;
    auto& columnCache = useGlobalSharedColumnCache
        ? m_sharedVoxelColumnCache
        : (useExternalColumnCache ? *externalColumnCache : localColumnCache);
    const uint32_t coarseFootprintSamplesPerCell = ring.cellSize > 1.5f ? 25u : 0u;
    const size_t localColumnReserve =
        static_cast<size_t>(SPARSE_BRICK_SIZE + 2u) *
            static_cast<size_t>(SPARSE_BRICK_SIZE + 2u) +
        static_cast<size_t>(SPARSE_BRICK_SIZE) *
            static_cast<size_t>(SPARSE_BRICK_SIZE) *
            static_cast<size_t>(9u + coarseFootprintSamplesPerCell);
    if (!useGlobalSharedColumnCache && !useExternalColumnCache) {
        columnCache.reserve(localColumnReserve);
    } else if (columnCache.bucket_count() == 0u) {
        columnCache.reserve(localColumnReserve);
    }
    auto buildColumn = [this,
                        &columnCache,
                        &columnKey,
                        useGlobalSharedColumnCache,
                        useExternalColumnCache,
                        externalColumnCacheCounters](int32_t worldX, int32_t worldZ) {
        const uint64_t key = columnKey(worldX, worldZ);
        auto cached = columnCache.find(key);
        if (cached != columnCache.end()) {
            if (useGlobalSharedColumnCache) {
                ++m_sharedVoxelColumnHeightHitsLastFrame;
            } else if (useExternalColumnCache && externalColumnCacheCounters) {
                ++externalColumnCacheCounters->heightHits;
            }
            return cached->second;
        }
        if (useGlobalSharedColumnCache) {
            ++m_sharedVoxelColumnHeightMissesLastFrame;
        } else if (useExternalColumnCache && externalColumnCacheCounters) {
            ++externalColumnCacheCounters->heightMisses;
        }
        ColumnSample column;
        column.worldX = worldX;
        column.worldZ = worldZ;
        column.height = m_terrain.HeightAt(worldX, worldZ);
        columnCache.emplace(key, column);
        return column;
    };
    const bool useDirectFootprintColumns =
        policy.Config().directVoxelFootprintColumns &&
        !useGlobalSharedColumnCache &&
        !useExternalColumnCache;
    auto buildDirectColumn = [this](int32_t worldX, int32_t worldZ) {
        ColumnSample column;
        column.worldX = worldX;
        column.worldZ = worldZ;
        column.height = m_terrain.HeightAt(worldX, worldZ);
        return column;
    };
    auto ensureColumnRelief = [this,
                               &columnCache,
                               &columnKey,
                               useGlobalSharedColumnCache,
                               useExternalColumnCache,
                               externalColumnCacheCounters](ColumnSample& column) {
        if (column.reliefValid) {
            return;
        }
        const uint64_t key = columnKey(column.worldX, column.worldZ);
        auto cached = columnCache.find(key);
        if (cached != columnCache.end() && cached->second.reliefValid) {
            if (useGlobalSharedColumnCache) {
                ++m_sharedVoxelColumnReliefHitsLastFrame;
            } else if (useExternalColumnCache && externalColumnCacheCounters) {
                ++externalColumnCacheCounters->reliefHits;
            }
            column.relief = cached->second.relief;
            column.reliefValid = true;
            return;
        }
        if (useGlobalSharedColumnCache) {
            ++m_sharedVoxelColumnReliefMissesLastFrame;
        } else if (useExternalColumnCache && externalColumnCacheCounters) {
            ++externalColumnCacheCounters->reliefMisses;
        }

        column.relief =
            m_terrain.SurfaceReliefAtWithCenter(column.worldX, column.worldZ, column.height, 4);
        column.reliefValid = true;
        if (cached != columnCache.end()) {
            cached->second = column;
        } else {
            columnCache.emplace(key, column);
        }
    };
    auto tryEditedCellVoxel = [&, this](
        int32_t minWorldX,
        int32_t maxWorldX,
        int32_t minWorldY,
        int32_t maxWorldY,
        int32_t minWorldZ,
        int32_t maxWorldZ,
        uint32_t* outVoxel) {
        if (!outVoxel || editedCellSummaries.empty()) {
            return false;
        }
        if (minWorldX > maxWorldX) {
            std::swap(minWorldX, maxWorldX);
        }
        if (minWorldY > maxWorldY) {
            std::swap(minWorldY, maxWorldY);
        }
        if (minWorldZ > maxWorldZ) {
            std::swap(minWorldZ, maxWorldZ);
        }

        const int32_t minCellX = editCellIndex(minWorldX, brick.originX);
        const int32_t maxCellX = editCellIndex(maxWorldX, brick.originX);
        const int32_t minCellY = editCellIndex(minWorldY, brick.originY);
        const int32_t maxCellY = editCellIndex(maxWorldY, brick.originY);
        const int32_t minCellZ = editCellIndex(minWorldZ, brick.originZ);
        const int32_t maxCellZ = editCellIndex(maxWorldZ, brick.originZ);
        bool foundAir = false;
        bool foundSolid = false;
        uint32_t airCount = 0;
        uint32_t solidCount = 0;
        uint32_t solidVoxel = Utils::PackVoxel(Utils::Material::Air, 0, 0, 0);
        for (int32_t z = minCellZ; z <= maxCellZ; ++z) {
            for (int32_t y = minCellY; y <= maxCellY; ++y) {
                for (int32_t x = minCellX; x <= maxCellX; ++x) {
                    auto summaryIt = editedCellSummaries.find(editCellKey(x, y, z));
                    if (summaryIt == editedCellSummaries.end()) {
                        continue;
                    }
                    const EditedCellSummary& summary = summaryIt->second;
                    airCount += summary.airCount;
                    solidCount += summary.solidCount;
                    if (summary.foundSolid) {
                        solidVoxel = summary.solidVoxel;
                        foundSolid = true;
                        break;
                    }
                    foundAir = foundAir || summary.foundAir;
                }
                if (foundSolid) {
                    break;
                }
            }
            if (foundSolid) {
                break;
            }
        }

        if (foundSolid) {
            *outVoxel = solidVoxel;
            return true;
        }
        // Coarse mid-clipmap cells cover many authoritative voxels. On the FINE
        // rings the user actually carves into (the mid-voxel raymarch owns the
        // near/mid ground), any air edit with no solid edit in the cell must show
        // the carve — the old max(8,cellSize) threshold swallowed thin surface
        // erases (a shallow crater rarely fills 8 air voxels in a cellSize-4
        // cell), which read to the user as "deleting does nothing". Coarse FAR
        // rings keep the high threshold so one sparse stray edit can't punch a
        // huge distant hole; the exact near-surface layer refines the rim up
        // close. Solid edits always punch through so additions stay visible.
        const uint32_t coarseAirClusterThreshold =
            ring.cellSize <= 16.0f
                ? 1u
                : std::max<uint32_t>(
                      8u,
                      static_cast<uint32_t>(std::ceil(std::max(1.0f, ring.cellSize))));
        const bool localAirEdit = foundAir && ring.cellSize <= 1.5f;
        const bool clusteredCoarseAirEdit =
            foundAir &&
            ring.cellSize > 1.5f &&
            solidCount == 0u &&
            airCount >= coarseAirClusterThreshold;
        if (localAirEdit || clusteredCoarseAirEdit) {
            *outVoxel = Utils::PackVoxel(Utils::Material::Air, 0, 0, 0);
            return true;
        }
        return false;
    };
    auto addEditedVoxelToCell = [&](int32_t worldX, int32_t worldY, int32_t worldZ, uint32_t packedVoxel) {
        const uint32_t key = editCellKey(
            editCellIndex(worldX, brick.originX),
            editCellIndex(worldY, brick.originY),
            editCellIndex(worldZ, brick.originZ));
        EditedCellSummary& summary = editedCellSummaries[key];
        if (Utils::UnpackMaterial(packedVoxel) == Utils::Material::Air) {
            summary.foundAir = true;
            ++summary.airCount;
        } else {
            summary.solidVoxel = packedVoxel;
            summary.foundSolid = true;
            ++summary.solidCount;
        }
    };
    const bool hasEditedOverlays = m_edits && m_edits->EditedBrickCount() != 0u;
    auto sampleColumnVoxel = [this, &ensureColumnRelief](
        ColumnSample& column,
        int32_t worldY) {
        if (worldY > TERRAIN_MIN_Y + 2 &&
            static_cast<float>(worldY) <= column.height &&
            !column.reliefValid) {
            ensureColumnRelief(column);
        }
        return m_terrain.SampleGeneratedVoxelWithColumn(
            column.worldX,
            worldY,
            column.worldZ,
            column.height,
            column.relief);
    };
    auto classifyColumnCellMaterial = [&tryEditedCellVoxel](
        const ColumnSample& column,
        int32_t minWorldX,
        int32_t maxWorldX,
        int32_t minWorldY,
        int32_t maxWorldY,
        int32_t minWorldZ,
        int32_t maxWorldZ) {
        uint32_t editedVoxel = 0;
        if (tryEditedCellVoxel(
                minWorldX,
                maxWorldX,
                minWorldY,
                maxWorldY,
                minWorldZ,
                maxWorldZ,
                &editedVoxel)) {
            return Utils::UnpackMaterial(editedVoxel);
        }
        if (maxWorldY <= TERRAIN_MIN_Y + 2) {
            return Utils::Material::Bedrock;
        }
        const int32_t terrainTopY = FloorToInt32Clamped(column.height);
        if (column.height < static_cast<float>(SEA_LEVEL_Y) &&
            minWorldY <= SEA_LEVEL_Y &&
            maxWorldY > terrainTopY) {
            return Utils::Material::Water;
        }
        if (static_cast<float>(minWorldY) <= column.height) {
            return Utils::Material::Stone;
        }
        return Utils::Material::Air;
    };
    auto sampleColumnCellVoxel = [this, &sampleColumnVoxel, &tryEditedCellVoxel](
        ColumnSample& column,
        int32_t minWorldX,
        int32_t maxWorldX,
        int32_t minWorldY,
        int32_t maxWorldY,
        int32_t minWorldZ,
        int32_t maxWorldZ,
        int32_t preferredWorldY) {
        uint32_t editedVoxel = 0;
        if (tryEditedCellVoxel(
                minWorldX,
                maxWorldX,
                minWorldY,
                maxWorldY,
                minWorldZ,
                maxWorldZ,
                &editedVoxel)) {
            return editedVoxel;
        }
        if (maxWorldY <= TERRAIN_MIN_Y + 2) {
            const int32_t sampleY = std::clamp(
                preferredWorldY,
                minWorldY,
                maxWorldY);
            return m_terrain.SampleGeneratedVoxelWithColumn(
                column.worldX,
                sampleY,
                column.worldZ,
                column.height,
                column.relief);
        }

        const int32_t terrainTopY = FloorToInt32Clamped(column.height);
        const bool submergedColumn = column.height < static_cast<float>(SEA_LEVEL_Y);
        const bool overlapsWater =
            submergedColumn &&
            minWorldY <= SEA_LEVEL_Y &&
            maxWorldY > terrainTopY;
        if (overlapsWater) {
            const int32_t waterMinY = std::max(minWorldY, SaturatingAddInt32(terrainTopY, 1));
            const int32_t waterMaxY = std::min(maxWorldY, SEA_LEVEL_Y);
            const int32_t sampleY = std::clamp(preferredWorldY, waterMinY, waterMaxY);
            return m_terrain.SampleGeneratedVoxelWithColumn(
                column.worldX,
                sampleY,
                column.worldZ,
                column.height,
                column.relief);
        }

        if (static_cast<float>(minWorldY) <= column.height) {
            const int32_t solidMaxY = std::min(maxWorldY, terrainTopY);
            const bool cellContainsTerrainTop = maxWorldY >= terrainTopY;
            const int32_t representativeY = cellContainsTerrainTop
                ? terrainTopY
                : preferredWorldY;
            const int32_t sampleY = std::clamp(representativeY, minWorldY, solidMaxY);
            return sampleColumnVoxel(column, sampleY);
        }

        return Utils::PackVoxel(Utils::Material::Air, 0, 0, 0);
    };
    auto isSurfaceNeighbor = [](uint8_t material, uint8_t neighborMaterial) {
        if (neighborMaterial == Utils::Material::Air) {
            return true;
        }
        if (material == Utils::Material::Water && neighborMaterial != Utils::Material::Water) {
            return true;
        }
        return false;
    };

    int32_t worldXByLocal[SPARSE_BRICK_SIZE] = {};
    int32_t worldXMinByLocal[SPARSE_BRICK_SIZE] = {};
    int32_t worldXMaxByLocal[SPARSE_BRICK_SIZE] = {};
    int32_t worldYByLocal[SPARSE_BRICK_SIZE] = {};
    int32_t worldYMinByLocal[SPARSE_BRICK_SIZE] = {};
    int32_t worldYMaxByLocal[SPARSE_BRICK_SIZE] = {};
    int32_t worldZByLocal[SPARSE_BRICK_SIZE] = {};
    int32_t worldZMinByLocal[SPARSE_BRICK_SIZE] = {};
    int32_t worldZMaxByLocal[SPARSE_BRICK_SIZE] = {};
    for (uint8_t i = 0; i < SPARSE_BRICK_SIZE; ++i) {
        const int32_t sampleOffset = RoundToInt32Clamped(
            (static_cast<double>(i) + 0.5) * static_cast<double>(ring.cellSize));
        worldXByLocal[i] = SaturatingAddInt32(brick.originX, sampleOffset);
        worldYByLocal[i] = SaturatingAddInt32(brick.originY, sampleOffset);
        worldZByLocal[i] = SaturatingAddInt32(brick.originZ, sampleOffset);
        const int32_t cellMinOffset = FloorToInt32Clamped(
            static_cast<double>(i) * static_cast<double>(ring.cellSize));
        const int32_t cellMaxOffset = SaturatingAddInt32(
            CeilToInt32Clamped(static_cast<double>(i + 1u) * static_cast<double>(ring.cellSize)),
            -1);
        worldXMinByLocal[i] = SaturatingAddInt32(brick.originX, cellMinOffset);
        worldXMaxByLocal[i] = std::max(
            worldXMinByLocal[i],
            SaturatingAddInt32(brick.originX, cellMaxOffset));
        worldYMinByLocal[i] = SaturatingAddInt32(brick.originY, cellMinOffset);
        worldYMaxByLocal[i] = std::max(
            worldYMinByLocal[i],
            SaturatingAddInt32(brick.originY, cellMaxOffset));
        worldZMinByLocal[i] = SaturatingAddInt32(brick.originZ, cellMinOffset);
        worldZMaxByLocal[i] = std::max(
            worldZMinByLocal[i],
            SaturatingAddInt32(brick.originZ, cellMaxOffset));
    }

    int32_t worldXByHalo[haloSide] = {};
    int32_t worldXMinByHalo[haloSide] = {};
    int32_t worldXMaxByHalo[haloSide] = {};
    int32_t worldZByHalo[haloSide] = {};
    int32_t worldZMinByHalo[haloSide] = {};
    int32_t worldZMaxByHalo[haloSide] = {};
    worldXByHalo[0] = SaturatingAddInt32(worldXByLocal[0], -sampleStep);
    worldZByHalo[0] = SaturatingAddInt32(worldZByLocal[0], -sampleStep);
    worldXMinByHalo[0] = SaturatingAddInt32(worldXMinByLocal[0], -sampleStep);
    worldXMaxByHalo[0] = SaturatingAddInt32(worldXMinByLocal[0], -1);
    worldZMinByHalo[0] = SaturatingAddInt32(worldZMinByLocal[0], -sampleStep);
    worldZMaxByHalo[0] = SaturatingAddInt32(worldZMinByLocal[0], -1);
    for (uint8_t i = 0; i < SPARSE_BRICK_SIZE; ++i) {
        worldXByHalo[i + 1u] = worldXByLocal[i];
        worldZByHalo[i + 1u] = worldZByLocal[i];
        worldXMinByHalo[i + 1u] = worldXMinByLocal[i];
        worldXMaxByHalo[i + 1u] = worldXMaxByLocal[i];
        worldZMinByHalo[i + 1u] = worldZMinByLocal[i];
        worldZMaxByHalo[i + 1u] = worldZMaxByLocal[i];
    }
    worldXByHalo[haloSide - 1u] =
        SaturatingAddInt32(worldXByLocal[SPARSE_BRICK_SIZE - 1u], sampleStep);
    worldZByHalo[haloSide - 1u] =
        SaturatingAddInt32(worldZByLocal[SPARSE_BRICK_SIZE - 1u], sampleStep);
    worldXMinByHalo[haloSide - 1u] =
        SaturatingAddInt32(worldXMaxByLocal[SPARSE_BRICK_SIZE - 1u], 1);
    worldXMaxByHalo[haloSide - 1u] =
        SaturatingAddInt32(worldXMaxByLocal[SPARSE_BRICK_SIZE - 1u], sampleStep);
    worldZMinByHalo[haloSide - 1u] =
        SaturatingAddInt32(worldZMaxByLocal[SPARSE_BRICK_SIZE - 1u], 1);
    worldZMaxByHalo[haloSide - 1u] =
        SaturatingAddInt32(worldZMaxByLocal[SPARSE_BRICK_SIZE - 1u], sampleStep);

    auto buildEditedCellSummaries = [&]() {
        if (!hasEditedOverlays) {
            return;
        }
        const int32_t minEditX = worldXMinByHalo[0];
        const int32_t maxEditX = worldXMaxByHalo[haloSide - 1u];
        const int32_t minEditY = SaturatingAddInt32(worldYMinByLocal[0], -sampleStep);
        const int32_t maxEditY = SaturatingAddInt32(worldYMaxByLocal[SPARSE_BRICK_SIZE - 1u], sampleStep);
        const int32_t minEditZ = worldZMinByHalo[0];
        const int32_t maxEditZ = worldZMaxByHalo[haloSide - 1u];

        m_edits->ForEachOverlay([&](const BrickEditOverlay& overlay) {
            int32_t overlayMinX = 0;
            int32_t overlayMinY = 0;
            int32_t overlayMinZ = 0;
            int32_t overlayMaxX = 0;
            int32_t overlayMaxY = 0;
            int32_t overlayMaxZ = 0;
            if (!TryWorldVoxelFromBrickLocal(overlay.coord.x, 0, &overlayMinX) ||
                !TryWorldVoxelFromBrickLocal(overlay.coord.y, 0, &overlayMinY) ||
                !TryWorldVoxelFromBrickLocal(overlay.coord.z, 0, &overlayMinZ) ||
                !TryWorldVoxelFromBrickLocal(overlay.coord.x, SPARSE_BRICK_SIZE - 1u, &overlayMaxX) ||
                !TryWorldVoxelFromBrickLocal(overlay.coord.y, SPARSE_BRICK_SIZE - 1u, &overlayMaxY) ||
                !TryWorldVoxelFromBrickLocal(overlay.coord.z, SPARSE_BRICK_SIZE - 1u, &overlayMaxZ)) {
                return;
            }
            const bool overlaps =
                overlayMinX <= maxEditX && overlayMaxX >= minEditX &&
                overlayMinY <= maxEditY && overlayMaxY >= minEditY &&
                overlayMinZ <= maxEditZ && overlayMaxZ >= minEditZ;
            if (!overlaps) {
                return;
            }

            for (const auto& [localIndex, packedVoxel] : overlay.voxels) {
                const LocalVoxelCoord local = LocalVoxelFromIndex(localIndex);
                int32_t worldX = 0;
                int32_t worldY = 0;
                int32_t worldZ = 0;
                if (!TryWorldVoxelFromBrickLocal(overlay.coord.x, local.x, &worldX) ||
                    !TryWorldVoxelFromBrickLocal(overlay.coord.y, local.y, &worldY) ||
                    !TryWorldVoxelFromBrickLocal(overlay.coord.z, local.z, &worldZ)) {
                    continue;
                }
                if (worldX < minEditX || worldX > maxEditX ||
                    worldY < minEditY || worldY > maxEditY ||
                    worldZ < minEditZ || worldZ > maxEditZ) {
                    continue;
                }
                addEditedVoxelToCell(worldX, worldY, worldZ, packedVoxel);
            }
        });
    };
    buildEditedCellSummaries();

    ColumnSample columns[haloSide][haloSide] = {};
    float minColumnHeight = static_cast<float>(TERRAIN_MAX_Y);
    float maxColumnHeight = static_cast<float>(TERRAIN_MIN_Y);
    for (uint32_t z = 0; z < haloSide; ++z) {
        for (uint32_t x = 0; x < haloSide; ++x) {
            columns[z][x] = buildColumn(worldXByHalo[x], worldZByHalo[z]);
            minColumnHeight = std::min(minColumnHeight, columns[z][x].height);
            maxColumnHeight = std::max(maxColumnHeight, columns[z][x].height);
        }
    }

    const int32_t minWorldY = worldYByLocal[0];
    if (editedCellSummaries.empty() &&
        minWorldY > SEA_LEVEL_Y &&
        static_cast<float>(minWorldY) > maxColumnHeight) {
        std::fill(brick.voxels.begin(), brick.voxels.end(), airVoxel);
        return;
    }

    const int32_t surfaceBandDepth = std::max(sampleStep * 2, 2);
    const bool hasEditedCells = !editedCellSummaries.empty();
    const int32_t maxWorldY = worldYMaxByLocal[SPARSE_BRICK_SIZE - 1u];
    if (!hasEditedCells &&
        maxWorldY > TERRAIN_MIN_Y + 2 &&
        static_cast<float>(SaturatingAddInt32(maxWorldY, surfaceBandDepth)) < minColumnHeight) {
        const uint32_t stoneVoxel =
            Utils::PackVoxel(Utils::Material::Stone, 0, 0, Utils::StateFlags::IsStatic);
        std::fill(brick.voxels.begin(), brick.voxels.end(), stoneVoxel);
        brick.nonAirSamples = SPARSE_BRICK_VOXEL_COUNT;
        return;
    }

    for (uint8_t z = 0; z < SPARSE_BRICK_SIZE; ++z) {
        for (uint8_t x = 0; x < SPARSE_BRICK_SIZE; ++x) {
            ColumnSample& centerColumn = columns[z + 1u][x + 1u];
            ColumnSample& posXColumn = columns[z + 1u][x + 2u];
            ColumnSample& negXColumn = columns[z + 1u][x];
            ColumnSample& posZColumn = columns[z + 2u][x + 1u];
            ColumnSample& negZColumn = columns[z][x + 1u];
            ColumnSample cellFootprintColumns[25] = {};
            const bool sampleCoarseCellCorners = ring.cellSize > 1.5f;
            if (sampleCoarseCellCorners) {
                uint32_t footprintIndex = 0u;
                for (uint32_t sampleZIndex = 0u; sampleZIndex < 5u; ++sampleZIndex) {
                    const int32_t sampleZ = worldZMinByLocal[z] +
                        static_cast<int32_t>(
                            (static_cast<int64_t>(worldZMaxByLocal[z] - worldZMinByLocal[z]) *
                             static_cast<int64_t>(sampleZIndex) + 2) / 4);
                    for (uint32_t sampleXIndex = 0u; sampleXIndex < 5u; ++sampleXIndex) {
                        const int32_t sampleX = worldXMinByLocal[x] +
                            static_cast<int32_t>(
                                (static_cast<int64_t>(worldXMaxByLocal[x] - worldXMinByLocal[x]) *
                                 static_cast<int64_t>(sampleXIndex) + 2) / 4);
                        cellFootprintColumns[footprintIndex++] = useDirectFootprintColumns
                            ? buildDirectColumn(sampleX, sampleZ)
                            : buildColumn(sampleX, sampleZ);
                    }
                }
            }
            ColumnSample* footprintColumns[] = {
                &centerColumn,
                &posXColumn,
                &negXColumn,
                &posZColumn,
                &negZColumn,
                &columns[z][x],
                &columns[z][x + 2u],
                &columns[z + 2u][x],
                &columns[z + 2u][x + 2u],
                sampleCoarseCellCorners ? &cellFootprintColumns[0] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[1] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[2] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[3] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[4] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[5] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[6] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[7] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[8] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[9] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[10] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[11] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[12] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[13] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[14] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[15] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[16] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[17] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[18] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[19] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[20] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[21] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[22] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[23] : nullptr,
                sampleCoarseCellCorners ? &cellFootprintColumns[24] : nullptr,
            };
            const float minHorizontalColumnHeight = std::min(
                std::min(std::min(centerColumn.height, posXColumn.height), negXColumn.height),
                std::min(posZColumn.height, negZColumn.height));
            ColumnSample* maxFootprintColumn = &centerColumn;
            float maxFootprintColumnHeight = centerColumn.height;
            // MIN column + submerged fraction (Loop 96): backs the LOD-consistent
            // water rule below. Same candidate array/order as max; strict '<'
            // keeps the first on ties (GPU port mirrors this exactly).
            ColumnSample* minFootprintColumn = &centerColumn;
            float minFootprintColumnHeight = centerColumn.height;
            uint32_t footprintColumnCount = 0u;
            uint32_t footprintSubmergedCount = 0u;
            for (ColumnSample* candidate : footprintColumns) {
                if (!candidate) {
                    continue;
                }
                ++footprintColumnCount;
                if (candidate->height < static_cast<float>(SEA_LEVEL_Y)) {
                    ++footprintSubmergedCount;
                }
                if (candidate->height > maxFootprintColumnHeight) {
                    maxFootprintColumn = candidate;
                    maxFootprintColumnHeight = candidate->height;
                }
                if (candidate->height < minFootprintColumnHeight) {
                    minFootprintColumn = candidate;
                    minFootprintColumnHeight = candidate->height;
                }
            }
            const bool footprintMajoritySubmerged =
                footprintSubmergedCount != 0u &&
                footprintSubmergedCount * 2u >= footprintColumnCount;

            for (uint8_t y = 0; y < SPARSE_BRICK_SIZE; ++y) {
                const int32_t worldY = worldYByLocal[y];
                const int32_t cellMinWorldY = worldYMinByLocal[y];
                const int32_t cellMaxWorldY = worldYMaxByLocal[y];

                if (!hasEditedCells &&
                    cellMaxWorldY > TERRAIN_MIN_Y + 2 &&
                    static_cast<float>(SaturatingAddInt32(cellMaxWorldY, surfaceBandDepth)) <
                        minHorizontalColumnHeight) {
                    brick.voxels[LocalVoxelIndex({x, y, z})] =
                        Utils::PackVoxel(Utils::Material::Stone, 0, 0, Utils::StateFlags::IsStatic);
                    ++brick.nonAirSamples;
                    continue;
                }

                uint32_t voxel = sampleColumnCellVoxel(
                    centerColumn,
                    worldXMinByLocal[x],
                    worldXMaxByLocal[x],
                    cellMinWorldY,
                    cellMaxWorldY,
                    worldZMinByLocal[z],
                    worldZMaxByLocal[z],
                    worldY);
                uint8_t material = Utils::UnpackMaterial(voxel);
                bool clusteredCoarseAirEditForCell = false;
                if (hasEditedCells && ring.cellSize > 1.5f) {
                    const uint32_t cellKey = editCellKey(
                        static_cast<int32_t>(x) + 1,
                        static_cast<int32_t>(y) + 1,
                        static_cast<int32_t>(z) + 1);
                    auto summaryIt = editedCellSummaries.find(cellKey);
                    if (summaryIt != editedCellSummaries.end()) {
                        // Must match tryEditedCellVoxel's threshold exactly: fine
                        // rings honor any air edit (carve shows), coarse far rings
                        // require a cluster. A mismatch here would let the rescue
                        // below re-solidify a cell the sampler just cleared.
                        const uint32_t coarseAirClusterThreshold =
                            ring.cellSize <= 16.0f
                                ? 1u
                                : std::max<uint32_t>(
                                      8u,
                                      static_cast<uint32_t>(std::ceil(std::max(1.0f, ring.cellSize))));
                        const EditedCellSummary& summary = summaryIt->second;
                        clusteredCoarseAirEditForCell =
                            summary.foundAir &&
                            summary.solidCount == 0u &&
                            summary.airCount >= coarseAirClusterThreshold;
                    }
                }
                if (!clusteredCoarseAirEditForCell &&
                    material == Utils::Material::Air &&
                    ring.cellSize > 1.5f) {
                    // Coarse mid-voxel cells cover an area, not a single terrain
                    // column. Center-only sampling punched holes through steep
                    // slopes and spires even when the resident brick was fully
                    // generated. Treat generated cells as occupied if any
                    // footprint column intersects the cell volume.
                    const bool footprintTouchesTerrain =
                        static_cast<float>(cellMinWorldY) <= maxFootprintColumnHeight;
                    if (footprintTouchesTerrain) {
                        voxel = sampleColumnCellVoxel(
                            *maxFootprintColumn,
                            worldXMinByLocal[x],
                            worldXMaxByLocal[x],
                            cellMinWorldY,
                            cellMaxWorldY,
                            worldZMinByLocal[z],
                            worldZMaxByLocal[z],
                            std::min(worldY, FloorToInt32Clamped(maxFootprintColumnHeight)));
                        material = Utils::UnpackMaterial(voxel);
                    }
                }
                // LOD-consistent water EXISTENCE (Loop 96): pools narrower than a
                // coarse cell render water at fine rings but the coarse center
                // sample misses the pit -> water pops in/out at ring transitions
                // during motion (user-visible blue flickers). Resample from the
                // MINIMUM footprint column, but ONLY when submerged columns are
                // the MAJORITY of the footprint — that bound is what separates
                // this from the rejected any-neighbor-dip rule (see below): a
                // majority-submerged cell is mostly water at fine resolution, so
                // coarse water is the more faithful LOD, and the worst-case
                // water-over-land error is under half a cell.
                if (!clusteredCoarseAirEditForCell &&
                    ring.cellSize > 1.5f &&
                    material != Utils::Material::Water &&
                    footprintMajoritySubmerged &&
                    cellMinWorldY <= SEA_LEVEL_Y &&
                    cellMaxWorldY > FloorToInt32Clamped(minFootprintColumnHeight)) {
                    voxel = sampleColumnCellVoxel(
                        *minFootprintColumn,
                        worldXMinByLocal[x],
                        worldXMaxByLocal[x],
                        cellMinWorldY,
                        cellMaxWorldY,
                        worldZMinByLocal[z],
                        worldZMaxByLocal[z],
                        std::clamp(
                            worldY,
                            SaturatingAddInt32(
                                FloorToInt32Clamped(minFootprintColumnHeight), 1),
                            static_cast<int32_t>(SEA_LEVEL_Y)));
                    material = Utils::UnpackMaterial(voxel);
                }
                // Preserve generated shoreline land in mixed coarse cells.
                // The water volume case is already handled in sampleColumnCellVoxel()
                // when the sampled column is actually submerged. Converting sand to
                // water just because a neighboring footprint column dips below sea
                // level makes the lower LOD draw water over land until exact sparse
                // surface pages stream in. (The majority-submerged rule above is
                // the deliberate, bounded exception to this.)
                if (!hasEditedCells &&
                    ring.cellSize > 1.5f &&
                    material == Utils::Material::Stone) {
                    const int32_t terrainTopY = FloorToInt32Clamped(centerColumn.height);
                    const bool nearGeneratedSurfaceSkin =
                        cellMaxWorldY >= SaturatingAddInt32(terrainTopY, -surfaceBandDepth) &&
                        cellMinWorldY <= SaturatingAddInt32(terrainTopY, std::max(1, sampleStep));
                    if (nearGeneratedSurfaceSkin &&
                        centerColumn.height < 160.0f) {
                        if (!centerColumn.reliefValid) {
                            ensureColumnRelief(centerColumn);
                        }
                        if (centerColumn.relief < 10.0f) {
                            const uint8_t variant = static_cast<uint8_t>(
                                Utils::UnpackVariant(voxel));
                            voxel = Utils::PackVoxel(
                                Utils::Material::Dirt,
                                variant,
                                0,
                                Utils::StateFlags::IsStatic);
                            material = Utils::Material::Dirt;
                        }
                    }
                }
                if (material != Utils::Material::Air) {
                    const int32_t terrainTopY = FloorToInt32Clamped(centerColumn.height);
                    const int32_t proceduralSurfaceY =
                        material == Utils::Material::Water ? SEA_LEVEL_Y : terrainTopY;
                    const bool nearProceduralSurface =
                        cellMaxWorldY >= SaturatingAddInt32(proceduralSurfaceY, -surfaceBandDepth) &&
                        cellMinWorldY <= proceduralSurfaceY;
                    const bool coarseSlopeEnvelopeSurface =
                        ring.cellSize > 1.5f &&
                        (maxFootprintColumnHeight - minHorizontalColumnHeight) >=
                            static_cast<float>(std::max(2, sampleStep)) * 0.75f &&
                        static_cast<float>(cellMinWorldY) <= maxFootprintColumnHeight &&
                        static_cast<float>(cellMaxWorldY) >= minHorizontalColumnHeight;
                    const uint8_t neighborMaterials[] = {
                        classifyColumnCellMaterial(
                            posXColumn,
                            worldXMinByHalo[x + 2u],
                            worldXMaxByHalo[x + 2u],
                            cellMinWorldY,
                            cellMaxWorldY,
                            worldZMinByLocal[z],
                            worldZMaxByLocal[z]),
                        classifyColumnCellMaterial(
                            negXColumn,
                            worldXMinByHalo[x],
                            worldXMaxByHalo[x],
                            cellMinWorldY,
                            cellMaxWorldY,
                            worldZMinByLocal[z],
                            worldZMaxByLocal[z]),
                        classifyColumnCellMaterial(
                            centerColumn,
                            worldXMinByLocal[x],
                            worldXMaxByLocal[x],
                            SaturatingAddInt32(cellMinWorldY, sampleStep),
                            SaturatingAddInt32(cellMaxWorldY, sampleStep),
                            worldZMinByLocal[z],
                            worldZMaxByLocal[z]),
                        classifyColumnCellMaterial(
                            centerColumn,
                            worldXMinByLocal[x],
                            worldXMaxByLocal[x],
                            SaturatingAddInt32(cellMinWorldY, -sampleStep),
                            SaturatingAddInt32(cellMaxWorldY, -sampleStep),
                            worldZMinByLocal[z],
                            worldZMaxByLocal[z]),
                        classifyColumnCellMaterial(
                            posZColumn,
                            worldXMinByLocal[x],
                            worldXMaxByLocal[x],
                            cellMinWorldY,
                            cellMaxWorldY,
                            worldZMinByHalo[z + 2u],
                            worldZMaxByHalo[z + 2u]),
                        classifyColumnCellMaterial(
                            negZColumn,
                            worldXMinByLocal[x],
                            worldXMaxByLocal[x],
                            cellMinWorldY,
                            cellMaxWorldY,
                            worldZMinByHalo[z],
                            worldZMaxByHalo[z]),
                    };
                    bool visualSurface = nearProceduralSurface || coarseSlopeEnvelopeSurface;
                    for (uint8_t neighborMaterial : neighborMaterials) {
                        if (isSurfaceNeighbor(material, neighborMaterial)) {
                            visualSurface = true;
                            break;
                        }
                    }
                    if (visualSurface) {
                        voxel |= static_cast<uint32_t>(Utils::StateFlags::VisualSurface) << 24u;
                        ++brick.surfaceSamples;
                    }
                    ++brick.nonAirSamples;
                } else {
                    voxel = airVoxel;
                }
                brick.voxels[LocalVoxelIndex({x, y, z})] = voxel;
            }
        }
    }
}

void SparseClipmapTileCache::BuildMidEditOverridesForBrick(
    VoxelBrickPayload& brick, const SparseClipmapRing& ring)
{
    brick.editOverrides.clear();
    if (!m_edits || m_edits->EditedBrickCount() == 0) {
        return;
    }

    const double cellSize = std::max(1.0, static_cast<double>(ring.cellSize));
    const int32_t brickWorldSize = std::max(1, RoundToInt32Clamped(
        cellSize * static_cast<double>(SPARSE_BRICK_SIZE)));
    // Owned world region (the 16^3 mid cells; halo EXCLUDED). Halo edits only feed
    // neighbor classification, which the GPU path does NOT reproduce -- the raymarch
    // recomputes neighbor exposure live from the edited sample pool (Fork 2).
    const int32_t minWorldX = brick.originX;
    const int32_t minWorldY = brick.originY;
    const int32_t minWorldZ = brick.originZ;
    const int32_t maxWorldX = SaturatingAddInt32(brick.originX, brickWorldSize - 1);
    const int32_t maxWorldY = SaturatingAddInt32(brick.originY, brickWorldSize - 1);
    const int32_t maxWorldZ = SaturatingAddInt32(brick.originZ, brickWorldSize - 1);

    // Per-owned-cell aggregation keyed by local voxel index (0..4095). This mirrors
    // EditedCellSummary built by addEditedVoxelToCell: each edited world voxel is
    // assigned to cell editCellIndex(world)-1 == floor((world-origin)/cellSize),
    // identical to the per-cell single-cell tryEditedCellVoxel range (minCell==maxCell).
    struct CellAgg {
        uint32_t solidVoxel = 0;
        uint32_t solidCount = 0;
        uint32_t airCount = 0;
        bool foundSolid = false;
        bool foundAir = false;
    };
    std::unordered_map<uint32_t, CellAgg> cells;

    m_edits->ForEachOverlay([&](const BrickEditOverlay& overlay) {
        int32_t oMinX = 0, oMinY = 0, oMinZ = 0, oMaxX = 0, oMaxY = 0, oMaxZ = 0;
        if (!TryWorldVoxelFromBrickLocal(overlay.coord.x, 0, &oMinX) ||
            !TryWorldVoxelFromBrickLocal(overlay.coord.y, 0, &oMinY) ||
            !TryWorldVoxelFromBrickLocal(overlay.coord.z, 0, &oMinZ) ||
            !TryWorldVoxelFromBrickLocal(overlay.coord.x, SPARSE_BRICK_SIZE - 1u, &oMaxX) ||
            !TryWorldVoxelFromBrickLocal(overlay.coord.y, SPARSE_BRICK_SIZE - 1u, &oMaxY) ||
            !TryWorldVoxelFromBrickLocal(overlay.coord.z, SPARSE_BRICK_SIZE - 1u, &oMaxZ)) {
            return;
        }
        if (oMinX > maxWorldX || oMaxX < minWorldX ||
            oMinY > maxWorldY || oMaxY < minWorldY ||
            oMinZ > maxWorldZ || oMaxZ < minWorldZ) {
            return;
        }
        for (const auto& [localIndex, packedVoxel] : overlay.voxels) {
            const LocalVoxelCoord local = LocalVoxelFromIndex(localIndex);
            int32_t wx = 0, wy = 0, wz = 0;
            if (!TryWorldVoxelFromBrickLocal(overlay.coord.x, local.x, &wx) ||
                !TryWorldVoxelFromBrickLocal(overlay.coord.y, local.y, &wy) ||
                !TryWorldVoxelFromBrickLocal(overlay.coord.z, local.z, &wz)) {
                continue;
            }
            if (wx < minWorldX || wx > maxWorldX ||
                wy < minWorldY || wy > maxWorldY ||
                wz < minWorldZ || wz > maxWorldZ) {
                continue;  // halo / outside owned region
            }
            const int32_t cx = std::clamp(
                FloorToInt32Clamped(
                    (static_cast<double>(wx) - static_cast<double>(brick.originX)) / cellSize),
                0, static_cast<int32_t>(SPARSE_BRICK_SIZE) - 1);
            const int32_t cy = std::clamp(
                FloorToInt32Clamped(
                    (static_cast<double>(wy) - static_cast<double>(brick.originY)) / cellSize),
                0, static_cast<int32_t>(SPARSE_BRICK_SIZE) - 1);
            const int32_t cz = std::clamp(
                FloorToInt32Clamped(
                    (static_cast<double>(wz) - static_cast<double>(brick.originZ)) / cellSize),
                0, static_cast<int32_t>(SPARSE_BRICK_SIZE) - 1);
            const uint32_t li = static_cast<uint32_t>(
                cx + cy * SPARSE_BRICK_SIZE + cz * SPARSE_BRICK_SIZE * SPARSE_BRICK_SIZE);
            CellAgg& agg = cells[li];
            if (Utils::UnpackMaterial(packedVoxel) == Utils::Material::Air) {
                agg.foundAir = true;
                ++agg.airCount;
            } else {
                agg.solidVoxel = packedVoxel;
                agg.foundSolid = true;
                ++agg.solidCount;
            }
        }
    });

    if (cells.empty()) {
        return;
    }

    // Resolve each cell with tryEditedCellVoxel's single-cell rule (SparseClipmap.cpp
    // ~5594-5622): solid always wins; else air wins if a fine-ring air edit OR a
    // clustered coarse-ring air edit. Otherwise no override (pristine base is kept).
    const uint32_t airVoxel = Utils::PackVoxel(Utils::Material::Air, 0, 0, 0);
    const uint32_t coarseAirClusterThreshold =
        ring.cellSize <= 16.0f
            ? 1u
            : std::max<uint32_t>(
                  8u,
                  static_cast<uint32_t>(std::ceil(std::max(1.0f, ring.cellSize))));
    brick.editOverrides.reserve(cells.size());
    for (const auto& [li, agg] : cells) {
        uint32_t overrideVoxel = 0;
        bool hasOverride = false;
        if (agg.foundSolid) {
            // Tag the solid override as a VisualSurface. The mid raymarch
            // (PS_Raymarch IsResidentMidVoxelTaggedSurface / accept-or-skip at
            // ~2085) renders a solid mid voxel only if it is exposed OR tagged OR
            // ray-entry. The CPU GenerateVoxelBrickPayload tags edited surface cells
            // (incl. coarse slope-envelope cells that are NOT 6-neighbor-exposed),
            // so omitting the tag here skipped those cells -> lattice/holey gaps
            // around the edit (caught by Codex's pixel-diff). Tagging ALL edited
            // solids is visually exact: an interior (buried) edited solid is occluded
            // by the front surface cell the ray hits first, so its tag never draws;
            // surface cells now always render, matching the CPU regen.
            overrideVoxel = agg.solidVoxel |
                (static_cast<uint32_t>(Utils::StateFlags::VisualSurface) << 24u);
            hasOverride = true;
        } else {
            const bool localAirEdit = agg.foundAir && ring.cellSize <= 1.5f;
            const bool clusteredCoarseAirEdit =
                agg.foundAir &&
                ring.cellSize > 1.5f &&
                agg.solidCount == 0u &&
                agg.airCount >= coarseAirClusterThreshold;
            if (localAirEdit || clusteredCoarseAirEdit) {
                overrideVoxel = airVoxel;
                hasOverride = true;
            }
        }
        if (hasOverride) {
            brick.editOverrides.emplace_back(li, overrideVoxel);
        }
    }
}

bool SparseClipmapTileCache::GenerateEditedBrickCpuReferenceForSlot(
    uint32_t slot, const SparseClipmapPolicy& policy,
    std::vector<uint32_t>& outVoxels)
{
    if (slot >= m_voxelBricks.size() || m_voxelBricks[slot].slot == UINT32_MAX) {
        return false;
    }
    const SparseVoxelClipmapCoord coord = m_voxelBricks[slot].coord;
    // Force the CPU regen path (with edits) so we get the authoritative reference
    // the GPU bake must reproduce. Restore the flags afterward.
    const bool savedGen = m_config.enableGpuMidVoxelGeneration;
    const bool savedBake = m_config.enableGpuMidEditBake;
    m_config.enableGpuMidVoxelGeneration = false;
    m_config.enableGpuMidEditBake = false;
    VoxelBrickPayload ref;
    ref.coord = coord;
    GenerateVoxelBrickPayload(ref, policy, nullptr, nullptr);
    m_config.enableGpuMidVoxelGeneration = savedGen;
    m_config.enableGpuMidEditBake = savedBake;
    if (ref.voxels.size() != static_cast<size_t>(SPARSE_BRICK_VOXEL_COUNT)) {
        return false;
    }
    outVoxels = std::move(ref.voxels);
    return true;
}

uint32_t SparseClipmapTileCache::CollectMidEditBakeVerifyData(
    const SparseClipmapPolicy& policy,
    uint32_t maxBricks,
    std::vector<SparseMidVoxelGpuGenRequest>& outRequests,
    std::vector<SparseMidVoxelEditOverride>& outOverrides,
    std::vector<std::vector<uint32_t>>& outCpuBricks)
{
    outRequests.clear();
    outOverrides.clear();
    outCpuBricks.clear();
    uint32_t collected = 0;
    for (uint32_t slot = 0; slot < static_cast<uint32_t>(m_voxelBricks.size()); ++slot) {
        if (collected >= maxBricks) {
            break;
        }
        const VoxelBrickPayload& brick = m_voxelBricks[slot];
        if (brick.slot == UINT32_MAX || !brick.gpuGenerated || brick.editOverrides.empty()) {
            continue;
        }
        std::vector<uint32_t> cpuRef;
        if (!GenerateEditedBrickCpuReferenceForSlot(slot, policy, cpuRef)) {
            continue;
        }
        SparseMidVoxelGpuGenRequest req;
        req.originX = brick.originX;
        req.originY = brick.originY;
        req.originZ = brick.originZ;
        req.cellSize = std::max(1, RoundToInt32Clamped(
            static_cast<double>(brick.cellSize)));
        req.destSlot = slot;
        outRequests.push_back(req);
        for (const auto& entry : brick.editOverrides) {
            SparseMidVoxelEditOverride ov;
            ov.destSlot = slot;
            ov.localIndex = entry.first;
            ov.voxel = entry.second;
            outOverrides.push_back(ov);
        }
        outCpuBricks.push_back(std::move(cpuRef));
        ++collected;
    }
    return collected;
}

bool SparseClipmapTileCache::GenerateVoxelBrickPayloadForTest(
    const SparseVoxelClipmapCoord& coord,
    const SparseClipmapPolicy& policy,
    std::vector<uint32_t>& outVoxels,
    int32_t& outOriginX,
    int32_t& outOriginY,
    int32_t& outOriginZ,
    int32_t& outCellSize)
{
    // Pristine path only: this cache has no edit store, so GenerateVoxelBrickPayload's
    // edited-overlay branches are inert (hasEditedOverlays == false).
    VoxelBrickPayload brick;
    brick.coord = coord;
    GenerateVoxelBrickPayload(brick, policy, nullptr, nullptr);
    if (brick.voxels.size() != static_cast<size_t>(SPARSE_BRICK_VOXEL_COUNT)) {
        return false;
    }
    outVoxels = brick.voxels;
    outOriginX = brick.originX;
    outOriginY = brick.originY;
    outOriginZ = brick.originZ;
    outCellSize = std::max(1, RoundToInt32Clamped(static_cast<double>(brick.cellSize)));
    return true;
}

uint32_t SparseClipmapTileCache::PackSample(int32_t worldX, int32_t worldZ, float height) const {
    int32_t roundedHeight = FloorToInt32Clamped(height);
    uint32_t material = 0u;
    if (height < static_cast<float>(SEA_LEVEL_Y)) {
        roundedHeight = SEA_LEVEL_Y;
        material = static_cast<uint32_t>(Utils::Material::Water);
    } else {
        const float relief = m_terrain.SurfaceReliefAtWithCenter(worldX, worldZ, height, 4);
        const uint32_t voxel =
            m_terrain.SampleGeneratedVoxelWithColumn(worldX, roundedHeight, worldZ, height, relief);
        material = static_cast<uint32_t>(Utils::UnpackMaterial(voxel)) & 0xFFu;
    }
    const uint32_t biasedHeight = static_cast<uint32_t>(
        std::clamp<int64_t>(static_cast<int64_t>(roundedHeight) + 32768ll, 0ll, 65535ll));
    return biasedHeight | (material << 16);
}

bool SparseClipmapTileCache::BuildGpuSnapshot(
    SparseClipmapGpuSnapshot& outSnapshot,
    bool includeHeightLayer,
    bool includeVoxelLayer) const
{
    outSnapshot = {};
    if (!includeHeightLayer && !includeVoxelLayer) {
        return false;
    }
    if ((includeHeightLayer && m_tiles.empty()) ||
        (includeVoxelLayer && m_voxelBricks.empty())) {
        return false;
    }

    const uint32_t side = m_config.tileSampleSide;
    const uint32_t sampleCountPerTile = side * side;
    const uint32_t maxTiles = static_cast<uint32_t>(m_tiles.size());
    const uint32_t lookupCapacity = NextPowerOfTwo(std::max(16u, maxTiles * 4u));
    const uint32_t maxVoxelBricks = static_cast<uint32_t>(m_voxelBricks.size());
    const uint32_t voxelLookupCapacity = NextPowerOfTwo(std::max(16u, maxVoxelBricks * 4u));
    if (includeHeightLayer) {
        outSnapshot.heightSampleRanges = BuildCoalescedSampleRanges(
            m_dirtyHeightSlots,
            maxTiles,
            m_dirtyHeightStartSlot,
            m_dirtyHeightEndSlot);
        const uint32_t heightPayloadSlotCount =
            CountSampleRangeSlots(outSnapshot.heightSampleRanges);
        outSnapshot.metadata.assign(static_cast<size_t>(maxTiles + 1u) * 4u, 0u);
        outSnapshot.lookup.assign(static_cast<size_t>(lookupCapacity) * 4u, 0u);
        outSnapshot.samples.assign(static_cast<size_t>(heightPayloadSlotCount) * sampleCountPerTile, 0u);
        outSnapshot.metadata[0] = 0x56434C50u; // "VCLP"
        outSnapshot.metadata[1] = side;
        outSnapshot.metadata[2] = maxTiles;
        outSnapshot.metadata[3] = (lookupCapacity & 0x00FFFFFFu) |
            ((m_config.ringCount & 0xFFu) << 24u);
        outSnapshot.heightSamplePayloadStartSlot = outSnapshot.heightSampleRanges.empty()
            ? 0u
            : outSnapshot.heightSampleRanges.front().startSlot;
    }
    // Phase 1: with GPU mid-voxel generation, samples are produced by the compute
    // dispatch (not staged/uploaded), so emit NO CPU sample copy ranges. The
    // metadata+lookup are still CPU-built and uploaded as usual.
    const bool gpuVoxelGen = m_config.enableGpuMidVoxelGeneration;
    if (includeVoxelLayer) {
        outSnapshot.voxelSampleRanges = gpuVoxelGen
            ? std::vector<SparseClipmapSampleRange>{}
            : BuildCoalescedSampleRanges(
                m_dirtyVoxelSlots,
                maxVoxelBricks,
                m_dirtyVoxelStartSlot,
                m_dirtyVoxelEndSlot);
        const uint32_t voxelPayloadSlotCount =
            CountSampleRangeSlots(outSnapshot.voxelSampleRanges);
        outSnapshot.voxelMetadata.assign(static_cast<size_t>(maxVoxelBricks + 1u) * 4u, 0u);
        outSnapshot.voxelLookup.assign(static_cast<size_t>(voxelLookupCapacity) * 4u, 0u);
        outSnapshot.voxelSamples.assign(
            static_cast<size_t>(voxelPayloadSlotCount) * SPARSE_BRICK_VOXEL_COUNT,
            0u);
        outSnapshot.voxelMetadata[0] = 0x56435658u; // "VCVX"
        outSnapshot.voxelMetadata[1] = SPARSE_BRICK_SIZE;
        outSnapshot.voxelMetadata[2] = maxVoxelBricks;
        outSnapshot.voxelMetadata[3] = (voxelLookupCapacity & 0x00FFFFFFu) |
            ((m_config.ringCount & 0xFFu) << 24u);
        outSnapshot.voxelSamplePayloadStartSlot = outSnapshot.voxelSampleRanges.empty()
            ? 0u
            : outSnapshot.voxelSampleRanges.front().startSlot;
    }

    uint32_t residentHeightEntries = 0;
    uint32_t maxUsedTileSlot = 0;
    if (includeHeightLayer) {
        for (uint32_t tileSlot = 0; tileSlot < static_cast<uint32_t>(m_tiles.size()); ++tileSlot) {
            const TilePayload& tile = m_tiles[tileSlot];
            if (tile.record.slot == UINT32_MAX || tile.packedSamples.empty()) {
                continue;
            }
            if (tileSlot >= maxTiles) {
                break;
            }
            maxUsedTileSlot = std::max(maxUsedTileSlot, tileSlot);
            ++residentHeightEntries;

            const size_t metadataBase = static_cast<size_t>(tileSlot + 1u) * 4u;
            outSnapshot.metadata[metadataBase + 0u] = static_cast<uint32_t>(tile.record.originX);
            outSnapshot.metadata[metadataBase + 1u] = static_cast<uint32_t>(tile.record.originZ);
            outSnapshot.metadata[metadataBase + 2u] = static_cast<uint32_t>(tile.record.coord.ring & 0xFF) |
                (static_cast<uint32_t>(tile.record.cellSize) << 8);
            outSnapshot.metadata[metadataBase + 3u] = 1u;

            uint32_t payloadSlotBase = 0;
            for (const SparseClipmapSampleRange& range : outSnapshot.heightSampleRanges) {
                if (tileSlot >= range.startSlot && tileSlot < range.startSlot + range.slotCount) {
                    const uint32_t payloadSlot = payloadSlotBase + (tileSlot - range.startSlot);
                    const size_t sampleBase = static_cast<size_t>(payloadSlot) * sampleCountPerTile;
                    if (sampleBase + tile.packedSamples.size() <= outSnapshot.samples.size()) {
                        std::copy(
                            tile.packedSamples.begin(),
                            tile.packedSamples.end(),
                            outSnapshot.samples.begin() + sampleBase);
                    }
                    break;
                }
                payloadSlotBase += range.slotCount;
            }

            const uint32_t lookupMask = lookupCapacity - 1u;
            uint32_t lookupSlot = HashClipmapTileCoord(tile.record.coord) & lookupMask;
            for (uint32_t probe = 0; probe < lookupCapacity; ++probe) {
                const size_t lookupBase = static_cast<size_t>(lookupSlot) * 4u;
                if (outSnapshot.lookup[lookupBase + 3u] == 0u) {
                    outSnapshot.lookup[lookupBase + 0u] = static_cast<uint32_t>(tile.record.coord.ring);
                    outSnapshot.lookup[lookupBase + 1u] = static_cast<uint32_t>(tile.record.coord.x);
                    outSnapshot.lookup[lookupBase + 2u] = static_cast<uint32_t>(tile.record.coord.z);
                    outSnapshot.lookup[lookupBase + 3u] = tileSlot + 1u;
                    break;
                }
                lookupSlot = (lookupSlot + 1u) & lookupMask;
            }
        }
    }

    outSnapshot.tileCount = residentHeightEntries == 0 ? 0u : maxUsedTileSlot + 1u;
    outSnapshot.tileSampleSide = side;
    outSnapshot.lookupCapacity = lookupCapacity;
    if (includeHeightLayer &&
        m_dirtyHeightStartSlot != UINT32_MAX &&
        m_dirtyHeightStartSlot <= m_dirtyHeightEndSlot) {
        outSnapshot.heightDirtyStartSlot = m_dirtyHeightStartSlot;
        outSnapshot.heightDirtySlotCount = m_dirtyHeightEndSlot - m_dirtyHeightStartSlot + 1u;
    }

    uint32_t residentVoxelEntries = 0;
    uint32_t maxUsedVoxelSlot = 0;
    if (includeVoxelLayer) {
        for (uint32_t voxelSlot = 0; voxelSlot < static_cast<uint32_t>(m_voxelBricks.size()); ++voxelSlot) {
            const VoxelBrickPayload& brick = m_voxelBricks[voxelSlot];
            // GPU-generated bricks are resident with EMPTY voxels (samples come
            // from the compute dispatch), so don't treat empty voxels as absent
            // for them. CPU bricks still require non-empty voxels.
            const bool brickResident =
                brick.slot != UINT32_MAX &&
                (brick.gpuGenerated || !brick.voxels.empty());
            if (!brickResident) {
                continue;
            }
            if (voxelSlot >= maxVoxelBricks) {
                break;
            }
            maxUsedVoxelSlot = std::max(maxUsedVoxelSlot, voxelSlot);
            ++residentVoxelEntries;

            // Phase 1: emit a GPU gen request for this resident slot. destSlot is
            // the CPU-allocated voxelSlot, which MUST equal the metadata/lookup
            // slot below (same loop variable) so the raymarch reads the brick the
            // CS wrote.
            // PERF: only (re)dispatch GPU gen for bricks whose samples are NOT already
            // valid in the pool (new bricks, or bricks invalidated via MarkVoxelSlotDirty).
            // Re-genning every resident brick on each metadata upload was a full ~12k-brick
            // re-dispatch per frame during streaming -- it starved new-terrain generation
            // ("air before the renderer catches up") and dropped fps. GPU gen is
            // deterministic from coord and the sample pool is slot-indexed, so unchanged
            // bricks keep correct samples and must not be re-dispatched.
            if (gpuVoxelGen && brick.gpuGenerated && !brick.gpuGenSamplesUploaded) {
                SparseMidVoxelGpuGenRequest req;
                req.originX = brick.originX;
                req.originY = brick.originY;
                req.originZ = brick.originZ;
                req.cellSize = std::max(1, RoundToInt32Clamped(
                    static_cast<double>(brick.cellSize)));
                req.destSlot = voxelSlot;
                outSnapshot.voxelGpuGenRequests.push_back(req);
                // Phase B: emit this brick's resolved edit overrides (empty for
                // pristine bricks). They are scattered into this same destSlot by
                // CS_ApplyMidEditCellsToClipmap AFTER the pristine gen dispatch, so
                // the gen+apply are always paired for an edited brick.
                for (const auto& entry : brick.editOverrides) {
                    SparseMidVoxelEditOverride ov;
                    ov.destSlot = voxelSlot;
                    ov.localIndex = entry.first;
                    ov.voxel = entry.second;
                    outSnapshot.voxelEditOverrides.push_back(ov);
                }
                // NOTE: the gpuGenSamplesUploaded flag is set by MarkVoxelGpuSamplesUploaded
                // AFTER the upload+dispatch actually succeeds (not here) -- if the upload is
                // rejected (ring overflow), the brick stays un-flagged + dirty and retries
                // next frame, so we never leave a brick permanently un-generated.
            }

            const size_t metadataBase = static_cast<size_t>(voxelSlot + 1u) * 4u;
            outSnapshot.voxelMetadata[metadataBase + 0u] = static_cast<uint32_t>(brick.originX);
            outSnapshot.voxelMetadata[metadataBase + 1u] = static_cast<uint32_t>(brick.originY);
            outSnapshot.voxelMetadata[metadataBase + 2u] = static_cast<uint32_t>(brick.originZ);
            outSnapshot.voxelMetadata[metadataBase + 3u] = static_cast<uint32_t>(brick.coord.ring & 0xFF) |
                (static_cast<uint32_t>(brick.cellSize) << 8);

            uint32_t payloadSlotBase = 0;
            for (const SparseClipmapSampleRange& range : outSnapshot.voxelSampleRanges) {
                if (voxelSlot >= range.startSlot && voxelSlot < range.startSlot + range.slotCount) {
                    const uint32_t payloadSlot = payloadSlotBase + (voxelSlot - range.startSlot);
                    const size_t sampleBase = static_cast<size_t>(payloadSlot) * SPARSE_BRICK_VOXEL_COUNT;
                    if (sampleBase + brick.voxels.size() <= outSnapshot.voxelSamples.size()) {
                        std::copy(
                            brick.voxels.begin(),
                            brick.voxels.end(),
                            outSnapshot.voxelSamples.begin() + sampleBase);
                    }
                    break;
                }
                payloadSlotBase += range.slotCount;
            }

            const uint32_t lookupMask = voxelLookupCapacity - 1u;
            uint32_t lookupSlot = HashVoxelClipmapCoord(brick.coord) & lookupMask;
            for (uint32_t probe = 0; probe < voxelLookupCapacity; ++probe) {
                const size_t lookupBase = static_cast<size_t>(lookupSlot) * 4u;
                if (outSnapshot.voxelLookup[lookupBase + 3u] == 0u) {
                    outSnapshot.voxelLookup[lookupBase + 0u] = static_cast<uint32_t>(brick.coord.x);
                    outSnapshot.voxelLookup[lookupBase + 1u] = static_cast<uint32_t>(brick.coord.y);
                    outSnapshot.voxelLookup[lookupBase + 2u] = static_cast<uint32_t>(brick.coord.z);
                    outSnapshot.voxelLookup[lookupBase + 3u] =
                        ((static_cast<uint32_t>(brick.coord.ring) & 0xFFu) << 24u) |
                        ((voxelSlot + 1u) & 0x00FFFFFFu);
                    break;
                }
                lookupSlot = (lookupSlot + 1u) & lookupMask;
            }
        }
    }
    outSnapshot.voxelBrickCount = residentVoxelEntries == 0 ? 0u : maxUsedVoxelSlot + 1u;
    outSnapshot.voxelLookupCapacity = voxelLookupCapacity;
    if (includeVoxelLayer &&
        m_dirtyVoxelStartSlot != UINT32_MAX &&
        m_dirtyVoxelStartSlot <= m_dirtyVoxelEndSlot) {
        outSnapshot.voxelDirtyStartSlot = m_dirtyVoxelStartSlot;
        outSnapshot.voxelDirtySlotCount = m_dirtyVoxelEndSlot - m_dirtyVoxelStartSlot + 1u;
    }
    if (includeVoxelLayer) {
        outSnapshot.voxelMetadata[2] = outSnapshot.voxelBrickCount;
    }
    outSnapshot.frameIndex = m_dirtySerial;
    if (includeHeightLayer) {
        outSnapshot.metadata[2] = outSnapshot.tileCount;
    }
    return residentHeightEntries > 0 || residentVoxelEntries > 0;
}

bool SparseClipmapTileCache::BuildMidHeightSurfaceSnapshot(
    SparseSurfaceGpuSnapshot& outSnapshot,
    const SparseMidHeightSurfaceBuildConfig& buildConfig)
{
    HEIGHTAT_SCOPE("BuildMidHeightSurfaceSnapshot");
    outSnapshot = {};
    m_lastMidMeshDeferredTiles = 0;
    m_lastMidMeshNeighborStitchPendingTiles = 0;
    m_lastMidMeshVisibleSuppressedNewCoords.clear();
    m_lastMidMeshVisibleSuppressedDirtyCoords.clear();
    m_lastMidMeshHeldChildCoords.clear();
    if (buildConfig.emitDirtyPayload) {
        ++m_midMeshBuildCounter;
    }
    const uint32_t side = m_config.tileSampleSide;
    if (!m_config.enabled ||
        !m_config.heightClipmapEnabled ||
        side < 2u ||
        m_tiles.empty()) {
        return false;
    }

    const uint32_t effectiveMaxFaces =
        buildConfig.maxFaces == 0u ? std::numeric_limits<uint32_t>::max() : buildConfig.maxFaces;
    const uint32_t effectiveMaxTiles =
        buildConfig.maxTiles == 0u ? std::numeric_limits<uint32_t>::max() : buildConfig.maxTiles;
    const uint32_t cellCount = side - 1u;
    const uint32_t sampleCount = side * side;
    const uint32_t splitLimit = kSparseSurfaceQuadExtentMask + 1u;
    const uint32_t terraceStep = std::max(1u, buildConfig.terraceStep);
    const uint32_t lodBaseMerge = std::max(1u, buildConfig.lodBaseMerge);
    const uint32_t lodMaxMerge = std::max(lodBaseMerge, buildConfig.lodMaxMerge);
    // ALTITUDE-CORRECTED MIN (round-3 band fix): buildConfig.minDistance is the near
    // contract's SLANT radius, but this builder culls in XZ. At an elevated camera the
    // near raster's GROUND footprint shrinks (sqrt(min^2 - camY^2)) while an XZ min
    // stayed fixed -> an annular no-man's gap that rendered as a giant dark band of
    // missing terrain (grows with altitude; invisible at ground level). Project the
    // slant radius onto the ground, minus a seam margin; high cameras get min 0 (the
    // mesh becomes the floor under them), ground cameras keep the fine near zone.
    const float camAboveGround = std::max(0.0f, buildConfig.cameraHeightAboveTerrain);
    const float configuredMin = std::max(0.0f, buildConfig.minDistance);
    const float minDistance =
        camAboveGround >= configuredMin
            ? 0.0f
            : std::max(
                  0.0f,
                  std::sqrt(configuredMin * configuredMin - camAboveGround * camAboveGround) - 96.0f);
    const float maxDistance = std::max(minDistance + 1.0f, buildConfig.maxDistance);
    const float cullPadding = std::max(0.0f, buildConfig.cullPadding);
    const float tanHalfFov = std::tan(std::clamp(buildConfig.fovYRadians, 0.1f, 3.0f) * 0.5f);
    // EFFECTIVE distance-cull params the cull lambdas read. Default to the current build's values;
    // the dirty-region splice transiently overrides them to a tile's FROZEN (cached) cull params
    // so an in-rect re-extract shares the same cull basis as the kept out-of-rect cache faces
    // (see drrKeysOk note). Mutated only in the single-threaded main loop (pre-pass already
    // joined), always restored immediately after the region/validator extract -> never seen by
    // the parallel pre-pass workers, which only ever observe the build defaults.
    bool effCullDistanceEnabled = buildConfig.distanceCull;
    float effCullCameraX = buildConfig.cameraX;
    float effCullCameraZ = buildConfig.cameraZ;
    float effCullMinDistance = minDistance;
    float effCullMaxDistance = maxDistance;
    float effCullPadding = cullPadding;
    uint32_t emittedTiles = 0;
    const uint32_t maxRebuildTiles = buildConfig.maxRebuildTiles;
    uint32_t rebuiltThisBuild = 0;
    // P1.5: once the GPU is primed (a prior build emitted tiles), the dirty upload path
    // reads each tile's PERSISTENT meshCacheFaces via drawBatch.faces and never touches
    // outSnapshot.faces - so skip the full faces RE-ASSEMBLY (the per-build ~1M-face
    // memcpy that is the actual mid-mesh spike). The first build (emitted set empty) still
    // assembles so the full StageSnapshot can prime the GPU mirrors.
    const bool skipFullAssembly =
        buildConfig.emitDirtyPayload && !m_midMeshEmittedCoords.empty();
    // Cache-miss cause counters (instrument the re-extraction churn source): NEW tile,
    // RECENTER (slot's world origin/ring changed), LOD (mergeCells flip at same world
    // location), CONTENT (edit/stream regen), CHILD (finer-ring residency), BUILDVER.
    uint32_t missNew = 0, missRecenter = 0, missLod = 0, missContent = 0, missChild = 0, missBuildVer = 0;
    // Granular build self-time split (the 48ms build's composition): per-tile re-emission
    // (extract) vs the full-snapshot faces concat (assembly). Pinpoints whether
    // skipFullAssembly (removing the concat) or extraction is the dominant build cost.
    double extractMsAccum = 0.0;
    double assemblyMsAccum = 0.0;
    // Loop 1 (FPS tail) attribution: direct time spent in computeTileLod across BOTH the
    // pre-pass and the main loop (~2x m_tiles.size() calls). Confirms/refutes whether the LOD +
    // childResident scan is the dominant buildMs cost (vs inferring it from extract/assembly~0).
    double lodScanMsAccum = 0.0;
    uint32_t lodScanCalls = 0;
    // Pre-pass parallel-extraction wall time (spawn + extract misses + join). This is the only
    // heavy build operation NOT covered by extractMs (main-loop) / assemblyMs / lodScanMs, so on
    // slow builds (buildMs 76ms with all those ~0) the cost must be here. Measure it directly.
    double preExtractMsAccum = 0.0;
    uint32_t preExtractTileCount = 0;
    // Loop A: region-routing reason histogram (only counted for tiles that DO re-extract).
    // 0 used / 1 keyMismatch / 2 noEditBox / 3 noIntersect / 4 touchesBoundary / 5 tooLarge.
    uint32_t drrUsed = 0, drrKeyMismatch = 0, drrNoEditBox = 0, drrNoIntersect = 0,
             drrBoundary = 0, drrTooLarge = 0, drrCullMiss = 0;
    double drrUsedMs = 0.0, drrFullMs = 0.0;
    // Same-process region-vs-full timing (validate runs): time the region splice extract and the
    // validator's full-ref extract of the SAME tiles separately, so their ratio is a drift-immune
    // measure of the extractMs reduction region delivers (the editing-tail cost). Sum per build.
    double drrRegionTimeMs = 0.0, drrFullRefTimeMs = 0.0;

    struct MidMeshWaveTraceBin {
        uint32_t resident = 0;
        uint32_t emitted = 0;
        uint64_t faces = 0;
        uint32_t dirty = 0;
        uint32_t removed = 0;
        uint32_t culled = 0;
        uint32_t preExtract = 0;
        uint32_t reExtract = 0;
        uint32_t deferred = 0;
        uint32_t lodMerged = 0;
        uint32_t childSuppressed = 0;
        uint32_t missNew = 0;
        uint32_t missRecenter = 0;
        uint32_t missLod = 0;
        uint32_t missContent = 0;
        uint32_t missChild = 0;
        uint32_t missBuildVer = 0;
    };
    const bool traceWave = buildConfig.debugWaveTrace;
    const uint32_t traceBinSize = std::max(32u, buildConfig.debugWaveTraceBinSize);
    const uint32_t traceMaxBins = std::clamp(buildConfig.debugWaveTraceMaxBins, 1u, 128u);
    std::vector<MidMeshWaveTraceBin> traceBins(traceWave ? traceMaxBins : 0u);
    std::unordered_map<BrickCoord, uint32_t, BrickCoordHash> traceCurrentBins;
    if (traceWave) {
        traceCurrentBins.reserve(m_midMeshEmittedCoords.size() + 32u);
    }
    auto traceDistanceBinForTile = [&](const TilePayload& tile, uint32_t cellSizeForTile) -> uint32_t {
        if (!traceWave && !buildConfig.debugDrawTrace) {
            return 0u;
        }
        const uint32_t tileWorldSize = cellSizeForTile * cellCount;
        const float tileCenterX =
            static_cast<float>(tile.record.originX) + static_cast<float>(tileWorldSize) * 0.5f;
        const float tileCenterZ =
            static_cast<float>(tile.record.originZ) + static_cast<float>(tileWorldSize) * 0.5f;
        const float dx = tileCenterX - buildConfig.cameraX;
        const float dz = tileCenterZ - buildConfig.cameraZ;
        const float edgeDistance = std::max(
            0.0f,
            std::sqrt(dx * dx + dz * dz) - static_cast<float>(tileWorldSize) * 0.70711f);
        return std::min(traceMaxBins - 1u, static_cast<uint32_t>(edgeDistance / static_cast<float>(traceBinSize)));
    };
    auto edgeDistanceForTile = [&](const TilePayload& tile, uint32_t cellSizeForTile) -> float {
        const uint32_t tileWorldSize = cellSizeForTile * cellCount;
        const float tileCenterX =
            static_cast<float>(tile.record.originX) + static_cast<float>(tileWorldSize) * 0.5f;
        const float tileCenterZ =
            static_cast<float>(tile.record.originZ) + static_cast<float>(tileWorldSize) * 0.5f;
        const float dx = tileCenterX - buildConfig.cameraX;
        const float dz = tileCenterZ - buildConfig.cameraZ;
        return std::max(
            0.0f,
            std::sqrt(dx * dx + dz * dz) - static_cast<float>(tileWorldSize) * 0.70711f);
    };
    auto tileVisibleInCameraView = [&](const TilePayload& tile, uint32_t cellSizeForTile) -> bool {
        const uint32_t tileWorldSize = cellSizeForTile * cellCount;
        const float centerX =
            static_cast<float>(tile.record.originX) + static_cast<float>(tileWorldSize) * 0.5f;
        const float centerZ =
            static_cast<float>(tile.record.originZ) + static_cast<float>(tileWorldSize) * 0.5f;
        const float radius =
            std::sqrt(static_cast<float>(tileWorldSize) * static_cast<float>(tileWorldSize) * 2.0f) * 0.5f +
            std::max(0.0f, buildConfig.suppressVisibleDirtyUploadPadding);
        const float verticalRadius =
            radius + std::max(256.0f, buildConfig.cameraHeightAboveTerrain + 128.0f);
        const float relX = centerX - buildConfig.cameraX;
        const float relY = -buildConfig.cameraY;
        const float relZ = centerZ - buildConfig.cameraZ;
        const float viewX =
            relX * buildConfig.rightX + relY * buildConfig.rightY + relZ * buildConfig.rightZ;
        const float viewY =
            relX * buildConfig.upX + relY * buildConfig.upY + relZ * buildConfig.upZ;
        const float viewZ =
            relX * buildConfig.forwardX + relY * buildConfig.forwardY + relZ * buildConfig.forwardZ;
        if (viewZ < -radius) {
            return false;
        }
        const float z = std::max(viewZ, 1.0f);
        const float xLimit = z * tanHalfFov * std::max(0.1f, buildConfig.aspectRatio) + radius;
        const float yLimit = z * tanHalfFov + verticalRadius;
        return std::abs(viewX) <= xLimit && std::abs(viewY) <= yLimit;
    };
    auto suppressDirtyRedrawForTile = [&](const TilePayload& tile, uint32_t cellSizeForTile) -> bool {
        return buildConfig.debugDisableDirtyRedraw ||
            (buildConfig.debugSuppressNearDirtyUpload &&
             buildConfig.debugSuppressNearDirtyUploadDistance > 0.0f &&
             edgeDistanceForTile(tile, cellSizeForTile) < buildConfig.debugSuppressNearDirtyUploadDistance);
    };
    enum MidMeshTraceCause : uint32_t {
        kMidMeshTraceCauseNone = 0u,
        kMidMeshTraceCauseNew = 1u,
        kMidMeshTraceCauseRecenter = 2u,
        kMidMeshTraceCauseContent = 3u,
        kMidMeshTraceCauseLod = 4u,
        kMidMeshTraceCauseChild = 5u,
        kMidMeshTraceCauseBuildVer = 6u,
        kMidMeshTraceCauseGpuNew = 7u,
        kMidMeshTraceCausePending = 8u
    };
    auto traceCauseName = [](uint32_t cause) -> const char* {
        switch (cause) {
        case kMidMeshTraceCauseNew: return "new";
        case kMidMeshTraceCauseRecenter: return "recenter";
        case kMidMeshTraceCauseContent: return "content";
        case kMidMeshTraceCauseLod: return "lod";
        case kMidMeshTraceCauseChild: return "child";
        case kMidMeshTraceCauseBuildVer: return "buildver";
        case kMidMeshTraceCauseGpuNew: return "gpu-new";
        case kMidMeshTraceCausePending: return "pending";
        default: return "none";
        }
    };
    const bool traceDraw = buildConfig.debugDrawTrace;
    const uint32_t traceDrawMaxRows =
        std::clamp(buildConfig.debugDrawTraceMaxRows, 16u, 4096u);
    std::unordered_map<BrickCoord, uint32_t, BrickCoordHash> traceDirtyCauseByCoord;
    if (traceDraw) {
        traceDirtyCauseByCoord.reserve(128u);
    }
    std::unordered_set<BrickCoord, BrickCoordHash> visibleSuppressedDirtyCoords;
    if (buildConfig.emitDirtyPayload && buildConfig.suppressVisibleDirtyUpload) {
        visibleSuppressedDirtyCoords.reserve(128u);
    }
    std::unordered_set<BrickCoord, BrickCoordHash>
        neighborClosureSuppressedDirtyCoords;
    if (buildConfig.emitDirtyPayload &&
        buildConfig.debugNeighborStitchAtomicClosure) {
        neighborClosureSuppressedDirtyCoords.reserve(128u);
    }
    uint32_t visibleSuppressedNewUploads = 0;
    uint32_t visibleSuppressedDirtyUploads = 0;
    struct MidMeshDrawTraceEntry {
        BrickCoord coord{};
        uint32_t bin = 0;
        uint64_t signature = 0;
        uint32_t faceCount = 0;
        uint32_t mergeCells = 0;
        uint32_t childMask = 0;
        uint32_t directionMask = 0;
    };
    std::vector<MidMeshDrawTraceEntry> traceDrawEntries;
    if (traceDraw) {
        traceDrawEntries.reserve(m_tiles.size());
    }

    struct SurfaceBlock {
        bool present = false;
        bool solid = false;
        bool water = false;
        int32_t height = 0;
        uint8_t material = Utils::Material::Air;
    };

    struct NeighborStitchTileState {
        const TilePayload* tile = nullptr;
        uint32_t cellSize = 0;
        uint32_t mergeCells = 1;
        uint32_t childMask = 0;
        bool childResident[4] = { false, false, false, false };
        bool shouldEmit = false;
        bool tileDrawable = false;
        bool gpuDrawable = false;
    };
    std::unordered_map<
        SparseClipmapTileCoord,
        NeighborStitchTileState,
        SparseClipmapTileCoordHash> neighborStitchStateByCoord;
    std::unordered_map<
        BrickCoord,
        MidMeshNeighborDrawableIdentity,
        BrickCoordHash> neighborStitchGpuDrawableIdentities;
    if (buildConfig.debugNeighborStitch &&
        buildConfig.debugNeighborStitchDrawableIdentities) {
        neighborStitchGpuDrawableIdentities.reserve(
            buildConfig.debugNeighborStitchDrawableIdentities->size());
        for (const MidMeshNeighborDrawableIdentity& identity :
             *buildConfig.debugNeighborStitchDrawableIdentities) {
            neighborStitchGpuDrawableIdentities.emplace(
                identity.coord,
                identity);
        }
    }

    auto distanceCullBounds = [&](float centerX, float centerZ, float radius) -> bool {
        if (!effCullDistanceEnabled) {
            return false;
        }
        const float dx = centerX - effCullCameraX;
        const float dz = centerZ - effCullCameraZ;
        const float distance = std::sqrt(dx * dx + dz * dz);
        return distance - radius > effCullMaxDistance || distance + radius < effCullMinDistance;
    };

    auto frustumCullBounds = [&](float centerX, float centerZ, float radius) -> bool {
        if (!buildConfig.frustumCull) {
            return false;
        }
        const float relX = centerX - buildConfig.cameraX;
        const float relY = -buildConfig.cameraY;
        const float relZ = centerZ - buildConfig.cameraZ;
        const float viewX =
            relX * buildConfig.rightX + relY * buildConfig.rightY + relZ * buildConfig.rightZ;
        const float viewY =
            relX * buildConfig.upX + relY * buildConfig.upY + relZ * buildConfig.upZ;
        const float viewZ =
            relX * buildConfig.forwardX + relY * buildConfig.forwardY + relZ * buildConfig.forwardZ;
        const float conservativeRadius = radius + cullPadding + 512.0f;
        if (viewZ < -conservativeRadius) {
            return true;
        }
        const float z = std::max(viewZ, 1.0f);
        const float xLimit = z * tanHalfFov * std::max(0.1f, buildConfig.aspectRatio) + conservativeRadius;
        const float yLimit = z * tanHalfFov + conservativeRadius;
        return std::abs(viewX) > xLimit || std::abs(viewY) > yLimit;
    };

    auto blockCullBounds = [&](int32_t x0, int32_t z0, uint32_t width, uint32_t depth) -> bool {
        if (!effCullDistanceEnabled && !buildConfig.frustumCull) {
            return false;
        }
        const float centerX = static_cast<float>(x0) + static_cast<float>(width) * 0.5f;
        const float centerZ = static_cast<float>(z0) + static_cast<float>(depth) * 0.5f;
        const float radius =
            std::sqrt(static_cast<float>(width) * static_cast<float>(width) +
                      static_cast<float>(depth) * static_cast<float>(depth)) * 0.5f +
            effCullPadding;
        return distanceCullBounds(centerX, centerZ, radius) ||
            frustumCullBounds(centerX, centerZ, radius);
    };

    auto addFace = [&](
        std::vector<SparseSurfaceFace>& faces,
        SparseFaceDirection direction,
        int32_t worldX,
        int32_t worldY,
        int32_t worldZ,
        uint32_t width,
        uint32_t height,
        uint32_t voxel) -> bool
    {
        if (width == 0u || height == 0u) {
            return true;
        }
        const uint32_t directionValue = static_cast<uint32_t>(direction);
        for (uint32_t hOff = 0; hOff < height; hOff += splitLimit) {
            const uint32_t hChunk = std::min(splitLimit, height - hOff);
            for (uint32_t wOff = 0; wOff < width; wOff += splitLimit) {
                const uint32_t wChunk = std::min(splitLimit, width - wOff);
                if (outSnapshot.faces.size() + faces.size() >= effectiveMaxFaces) {
                    return false;
                }

                SparseSurfaceFace face;
                face.worldX = worldX;
                face.worldY = worldY;
                face.worldZ = worldZ;
                switch (direction) {
                case SparseFaceDirection::NegX:
                case SparseFaceDirection::PosX:
                    face.worldY = SaturatingAddInt32(worldY, static_cast<int32_t>(hOff));
                    face.worldZ = SaturatingAddInt32(worldZ, static_cast<int32_t>(wOff));
                    break;
                case SparseFaceDirection::NegY:
                case SparseFaceDirection::PosY:
                    face.worldX = SaturatingAddInt32(worldX, static_cast<int32_t>(wOff));
                    face.worldZ = SaturatingAddInt32(worldZ, static_cast<int32_t>(hOff));
                    break;
                case SparseFaceDirection::NegZ:
                case SparseFaceDirection::PosZ:
                default:
                    face.worldX = SaturatingAddInt32(worldX, static_cast<int32_t>(wOff));
                    face.worldY = SaturatingAddInt32(worldY, static_cast<int32_t>(hOff));
                    break;
                }
                face.payload = PackSparseSurfacePayload(directionValue, voxel, wChunk, hChunk);
                faces.push_back(face);
            }
        }
        return true;
    };

    auto addRiser = [&](
        std::vector<SparseSurfaceFace>& faces,
        SparseFaceDirection direction,
        int32_t boundaryX,
        int32_t boundaryZ,
        int32_t lowTopY,
        uint32_t span,
        uint32_t height,
        uint32_t voxel) -> bool
    {
        if (height == 0u) {
            return true;
        }
        int32_t faceX = boundaryX;
        int32_t faceZ = boundaryZ;
        if (direction == SparseFaceDirection::PosX) {
            faceX = SaturatingAddInt32(boundaryX, -1);
        } else if (direction == SparseFaceDirection::PosZ) {
            faceZ = SaturatingAddInt32(boundaryZ, -1);
        }
        return addFace(faces, direction, faceX, lowTopY, faceZ, span, height, voxel);
    };

    // EDIT FOOTPRINT SUPPRESSION: the mid-height mesh is a 2.5D raster that draws
    // first and writes stencil, blocking the fullscreen voxel raymarch (which DOES
    // render the live carved/painted voxels) from those pixels. Over brush-edited
    // XZ regions we therefore emit NO mesh cells, so the raymarch owns them and the
    // edit renders crisply from the same voxel data the brush wrote (the legacy
    // clean-edit invariant), instead of the mesh drawing torn/stale surface on top.
    struct EditXzBox { int32_t minX, minZ, maxX, maxZ; int32_t minY, maxY; };
    std::vector<EditXzBox> editXzBoxes;
    if (m_edits && m_edits->EditedBrickCount() != 0u) {
        editXzBoxes.reserve(m_edits->EditedBrickCount());
        m_edits->ForEachOverlay([&](const BrickEditOverlay& overlay) {
            if (overlay.voxels.empty()) {
                return;
            }
            // Tight footprint: the XZ bounds of the ACTUAL edited voxels, not the
            // whole 16^3 brick. A brush that touches a few voxels then suppresses
            // only its real footprint, so the mesh hole hugs the carve and the
            // raymarch/mesh seam sits at the carve rim instead of a brick edge
            // (which left ragged slivers of stale terrain around the carve).
            // The Y bounds are tracked too: suppression must be Y-AWARE (an edit
            // floating in the air must not delete the terrain mesh below it).
            uint8_t minLocalX = SPARSE_BRICK_SIZE - 1u, minLocalZ = SPARSE_BRICK_SIZE - 1u;
            uint8_t maxLocalX = 0u, maxLocalZ = 0u;
            uint8_t minLocalY = SPARSE_BRICK_SIZE - 1u, maxLocalY = 0u;
            for (const auto& [localIndex, packedVoxel] : overlay.voxels) {
                (void)packedVoxel;
                const LocalVoxelCoord local = LocalVoxelFromIndex(localIndex);
                minLocalX = std::min(minLocalX, local.x);
                maxLocalX = std::max(maxLocalX, local.x);
                minLocalZ = std::min(minLocalZ, local.z);
                maxLocalZ = std::max(maxLocalZ, local.z);
                minLocalY = std::min(minLocalY, local.y);
                maxLocalY = std::max(maxLocalY, local.y);
            }
            EditXzBox box{};
            if (TryWorldVoxelFromBrickLocal(overlay.coord.x, minLocalX, &box.minX) &&
                TryWorldVoxelFromBrickLocal(overlay.coord.z, minLocalZ, &box.minZ) &&
                TryWorldVoxelFromBrickLocal(overlay.coord.x, maxLocalX, &box.maxX) &&
                TryWorldVoxelFromBrickLocal(overlay.coord.z, maxLocalZ, &box.maxZ) &&
                TryWorldVoxelFromBrickLocal(overlay.coord.y, minLocalY, &box.minY) &&
                TryWorldVoxelFromBrickLocal(overlay.coord.y, maxLocalY, &box.maxY)) {
                editXzBoxes.push_back(box);
            }
        });
    }
    // Y-AWARE footprint test: an edit suppresses a mesh cell only when its Y range
    // intersects the cell's SURFACE band [surfY0, surfY1]. XZ-only suppression
    // (the old rule) punched permanent holes in the ground mesh below mid-air
    // brush strokes -- holes the voxel layers never backfill beyond the mid-voxel
    // ring, which rendered as corrupted/broken terrain under every air edit.
    auto cellInEditFootprint = [&](
        int32_t x0, int32_t z0, int32_t x1, int32_t z1,
        int32_t surfY0, int32_t surfY1) -> bool {
        for (const EditXzBox& b : editXzBoxes) {
            if (b.minX <= x1 && b.maxX >= x0 && b.minZ <= z1 && b.maxZ >= z0 &&
                b.minY <= surfY1 && b.maxY >= surfY0) {
                return true;
            }
        }
        return false;
    };

    // Build-config fingerprint for the per-tile mesh cache: anything (besides the
    // per-tile content/LOD/child-residency keys) that changes a tile's emitted
    // faces. Constant per session in practice, but keying on it keeps the cache
    // correct if water/terrace/LOD config is toggled at runtime.
    const uint32_t childHandoffMode = std::min(2u, buildConfig.childHandoffMode);
    const bool childHandoffGate = childHandoffMode != 0u;
    const uint32_t midMeshBuildVersion = (
        (side & 0xFFu) |
        ((terraceStep & 0xFFu) << 8) |
        ((lodBaseMerge & 0x3Fu) << 16) |
        ((lodMaxMerge & 0x3Fu) << 22) |
        (buildConfig.lodEnabled ? (1u << 28) : 0u) |
        (buildConfig.emitWater ? (1u << 29) : 0u) |
        ((childHandoffMode & 0x3u) << 30)) ^
        (buildConfig.debugNeighborStitch ? 0x13579BDFu : 0u);

    const bool finerSuppressionValid =
        std::abs(m_config.ringGrowthFactor - 2.0f) < 0.01f;
    auto tileWouldEmitForCurrentCull = [&](const TilePayload& tile) -> bool {
        if (tile.record.slot == UINT32_MAX ||
            tile.packedSamples.size() < sampleCount ||
            tile.record.cellSize <= 0.0f) {
            return false;
        }
        const uint32_t tileCellSize = static_cast<uint32_t>(std::max(
            1,
            RoundToInt32Clamped(tile.record.cellSize)));
        const uint32_t tileWorldSize = tileCellSize * cellCount;
        return !blockCullBounds(
            tile.record.originX,
            tile.record.originZ,
            tileWorldSize,
            tileWorldSize);
    };
    auto tileHasRenderReadyMidMesh = [&](const TilePayload& tile, const SparseClipmapTileCoord& coord) -> bool {
        return
            tile.record.slot != UINT32_MAX &&
            tile.record.coord == coord &&
            tile.record.cellSize > 0.0f &&
            tile.packedSamples.size() >= sampleCount &&
            tile.meshCacheValid &&
            !tile.meshCacheFaces.empty() &&
            tile.meshCacheContentVersion == tile.meshContentVersion &&
            tile.meshCacheBuildVersion == midMeshBuildVersion &&
            tile.meshCacheOriginX == tile.record.originX &&
            tile.meshCacheOriginZ == tile.record.originZ &&
            tile.meshCacheRing == tile.record.coord.ring;
    };

    std::unordered_set<SparseClipmapTileCoord, SparseClipmapTileCoordHash> childHandoffParentOwners;
    std::unordered_map<SparseClipmapTileCoord, uint32_t, SparseClipmapTileCoordHash> childHandoffMaskByParentCoord;
    if (childHandoffGate && finerSuppressionValid) {
        childHandoffParentOwners.reserve(m_tiles.size());
        childHandoffMaskByParentCoord.reserve(m_tiles.size());
        for (const TilePayload& parentTile : m_tiles) {
            if (parentTile.record.coord.ring <= 0 ||
                !tileWouldEmitForCurrentCull(parentTile)) {
                continue;
            }
            const SparseClipmapTileCoord parentCoord = parentTile.record.coord;
            childHandoffParentOwners.insert(parentCoord);

            uint32_t readyMask = 0u;
            for (int32_t dz = 0; dz <= 1; ++dz) {
                for (int32_t dx = 0; dx <= 1; ++dx) {
                    const SparseClipmapTileCoord childCoord{
                        parentCoord.ring - 1,
                        SaturatingAddInt32(parentCoord.x, parentCoord.x) + dx,
                        SaturatingAddInt32(parentCoord.z, parentCoord.z) + dz
                    };
                    const auto childIt = m_slotByCoord.find(childCoord);
                    if (childIt == m_slotByCoord.end() ||
                        childIt->second >= m_tiles.size()) {
                        continue;
                    }
                    const TilePayload& childTile = m_tiles[childIt->second];
                    if (tileHasRenderReadyMidMesh(childTile, childCoord)) {
                        readyMask |= 1u << static_cast<uint32_t>(dz * 2 + dx);
                    }
                }
            }
            if (childHandoffMode == 2u && readyMask != 0xFu) {
                readyMask = 0u;
            }
            if (readyMask != 0u) {
                childHandoffMaskByParentCoord.emplace(parentCoord, readyMask);
            }
        }
    }
    auto childHeldByCoarserParent = [&](const TilePayload& tile) -> bool {
        if (!childHandoffGate ||
            !finerSuppressionValid ||
            tile.record.coord.ring < 0 ||
            static_cast<uint32_t>(tile.record.coord.ring + 1) >= std::max<uint32_t>(1u, m_config.ringCount)) {
            return false;
        }
        const SparseClipmapTileCoord parentCoord{
            tile.record.coord.ring + 1,
            FloorDiv2Int32(tile.record.coord.x),
            FloorDiv2Int32(tile.record.coord.z)
        };
        if (childHandoffParentOwners.find(parentCoord) == childHandoffParentOwners.end()) {
            return false;
        }
        const int32_t baseX = SaturatingAddInt32(parentCoord.x, parentCoord.x);
        const int32_t baseZ = SaturatingAddInt32(parentCoord.z, parentCoord.z);
        const int32_t childDx = tile.record.coord.x - baseX;
        const int32_t childDz = tile.record.coord.z - baseZ;
        if (childDx < 0 || childDx > 1 || childDz < 0 || childDz > 1) {
            return false;
        }
        const uint32_t childBit =
            1u << static_cast<uint32_t>(childDz * 2 + childDx);
        const auto maskIt = childHandoffMaskByParentCoord.find(parentCoord);
        const uint32_t yieldedMask =
            maskIt != childHandoffMaskByParentCoord.end() ? maskIt->second : 0u;
        return (yieldedMask & childBit) == 0u;
    };
    auto traceMix = [](uint64_t h, uint64_t v) -> uint64_t {
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        return h;
    };
    auto drawTraceSignature = [&](const TilePayload& tile, uint32_t faceCount, uint32_t directionMask) -> uint64_t {
        uint64_t h = 1469598103934665603ull;
        h = traceMix(h, tile.meshCacheContentVersion);
        h = traceMix(h, tile.meshCacheMergeCells);
        h = traceMix(h, tile.meshCacheChildMask);
        h = traceMix(h, tile.meshCacheBuildVersion);
        h = traceMix(h, faceCount);
        h = traceMix(h, directionMask);
        h = traceMix(h, static_cast<uint32_t>(tile.meshCacheMinX));
        h = traceMix(h, static_cast<uint32_t>(tile.meshCacheMinY));
        h = traceMix(h, static_cast<uint32_t>(tile.meshCacheMinZ));
        h = traceMix(h, static_cast<uint32_t>(tile.meshCacheMaxX));
        h = traceMix(h, static_cast<uint32_t>(tile.meshCacheMaxY));
        h = traceMix(h, static_cast<uint32_t>(tile.meshCacheMaxZ));
        return h;
    };

    // Loop 2C (FPS tail): dirty-region extraction. An edit dirties a few cells but the extractor
    // re-meshes the WHOLE tile (~all cellCount^2 blocks). When emRegionOut != nullptr, the extractor
    // re-meshes ONLY blocks overlapping the cell range [emRegionX0,emRegionX1) x [emRegionZ0,emRegionZ1)
    // into *emRegionOut WITHOUT touching the cache; the caller splices it over the (unchanged) cached
    // faces. A multiset validator (gated) compares the splice to a full re-extract and DISABLES the
    // path on any mismatch, so an imperfect splice boundary falls back to full extraction and never
    // ships a hole. Region calls are serial (per dirty tile), so these capture vars are race-free.
    uint32_t emRegionX0 = 0u, emRegionX1 = cellCount, emRegionZ0 = 0u, emRegionZ1 = cellCount;
    std::vector<SparseSurfaceFace>* emRegionOut = nullptr;

    // ===== PER-TILE EXTRACTION (factored for parallelism) =====
    // Re-extract one tile's mid-mesh faces into its persistent meshCacheFaces. Reads
    // only `tile.packedSamples` + shared read-only build config; writes only this
    // tile's meshCache* fields. Returns the face-budget OK flag (false => the global
    // face cap was hit mid-tile, an abort signal). This is the dominant residual cost
    // (~3.75ms for a fine/near tile), so the primed-dirty pre-pass runs it across
    // worker threads (distinct tiles => no shared writes). The per-tile LOD lambdas
    // (sampleAt/cellWorldX/cellWorldZ/aggregateSamples) live INSIDE so each invocation
    // is self-contained and thread-safe. The extract TIMER + dirty/defer bookkeeping
    // stay in the CALLER (they touch per-build accumulators, not per-tile state).
    auto extractTileMesh = [&](
        TilePayload& tile,
        uint32_t mergeCells,
        uint32_t childMask,
        bool anyChildResident,
        const bool* childResident,
        uint32_t cellSize,
        uint64_t neighborSignature) -> bool
    {
        // Loop E (extraction parallel-scaling): the pre-pass workers each reserve+move a face
        // vector per tile -> per-tile malloc/free on the GLOBAL heap, which serializes 14 workers
        // (measured negative scaling: 16 workers slower than 4 = contention, not bandwidth). With
        // extractScratch, reuse a per-WORKER (thread_local) retained buffer + capacity-reuse assign
        // into the persistent meshCacheFaces -> zero steady-state heap ops, no global-lock contention.
        // Behavior-identical (same faces). OFF => per-call local vector + move (current behavior).
        static thread_local std::vector<SparseSurfaceFace> s_extractScratch;
        std::vector<SparseSurfaceFace> localTileFaces;
        std::vector<SparseSurfaceFace>& tileFaces =
            buildConfig.extractScratch ? s_extractScratch : localTileFaces;
        if (buildConfig.extractScratch) {
            tileFaces.clear();  // retains capacity across this worker's tiles
        }
        const uint32_t blockCountPerAxis = (cellCount + mergeCells - 1u) / mergeCells;
        tileFaces.reserve(static_cast<size_t>(blockCountPerAxis) * static_cast<size_t>(blockCountPerAxis) * 3u);

        auto sampleAt = [&](
            const TilePayload& source,
            uint32_t x,
            uint32_t z) -> uint32_t {
            return source.packedSamples[
                std::min(x, side - 1u) +
                std::min(z, side - 1u) * side];
        };
        auto cellWorldX = [&](uint32_t x) -> int32_t {
            return SaturatingAddInt32(
                tile.record.originX,
                static_cast<int32_t>(static_cast<int64_t>(x) * static_cast<int64_t>(cellSize)));
        };
        auto cellWorldZ = [&](uint32_t z) -> int32_t {
            return SaturatingAddInt32(
                tile.record.originZ,
                static_cast<int32_t>(static_cast<int64_t>(z) * static_cast<int64_t>(cellSize)));
        };

        auto aggregateSamplesFrom = [&](
            const TilePayload& source,
            uint32_t x0,
            uint32_t z0,
            uint32_t x1,
            uint32_t z1) -> SurfaceBlock {
            SurfaceBlock block;
            x0 = std::min(x0, side - 1u);
            z0 = std::min(z0, side - 1u);
            x1 = std::max(x0 + 1u, std::min(x1, side));
            z1 = std::max(z0 + 1u, std::min(z1, side));
            uint32_t solidCount = 0;
            uint32_t waterCount = 0;
            int32_t waterHeight = 0;
            int32_t minSolidHeight = std::numeric_limits<int32_t>::max();
            uint8_t minSolidMaterial = 0;
            uint8_t waterMaterial = Utils::Material::Water;
            for (uint32_t z = z0; z < z1; ++z) {
                for (uint32_t x = x0; x < x1; ++x) {
                    const uint32_t sample = sampleAt(source, x, z);
                    const uint8_t material = UnpackMidHeightSurfaceSampleMaterial(sample);
                    if (!buildConfig.emitWater && material == Utils::Material::Water) {
                        continue;
                    }
                    const bool solid = IsMidHeightSurfaceSolidMaterial(material);
                    const bool water = material == Utils::Material::Water;
                    if (!solid && !water) {
                        continue;
                    }
                    const int32_t h =
                        QuantizeMidHeightSurfaceY(UnpackMidHeightSurfaceSampleY(sample), terraceStep);
                    if (solid) {
                        ++solidCount;
                        if (h < minSolidHeight) {
                            minSolidHeight = h;
                            minSolidMaterial = material;
                        }
                        if (!block.present || !block.solid || h >= block.height) {
                            block.present = true;
                            block.solid = true;
                            block.water = false;
                            block.height = h;
                            block.material = material;
                        }
                    } else {
                        ++waterCount;
                        waterHeight = h;
                        waterMaterial = material;
                        if (!block.present) {
                            block.present = true;
                            block.water = true;
                            block.height = h;
                            block.material = material;
                        }
                    }
                }
            }
            // SHOAL-HEIGHT FIX (3rd-iteration diagnosis; D7 close-range ground truth shows
            // the world itself is clean): the floating "detached strips" at shorelines are
            // a HEIGHT artifact, not an existence artifact — any-solid-wins placed mixed
            // (water+solid) merged footprints at the MAX solid sample, hoisting a shoal's
            // quad above the surrounding water (a floating rectangle at distance). Use the
            // LOWEST solid sample for mixed footprints instead: the quad hugs the water and
            // reads as a shoal/coastline. Pure-land footprints keep MAX (peaks preserved).
            // (An earlier <25%-solid -> demote-to-water attempt ATE the coastline into
            // skinny strands — judged FAIL; existence must be preserved, only height fixed.)
            if (block.present && block.solid && waterCount > 0u &&
                minSolidHeight != std::numeric_limits<int32_t>::max()) {
                block.height = minSolidHeight;
                block.material = minSolidMaterial;
            }
            return block;
        };
        auto aggregateSamples = [&](
            uint32_t x0,
            uint32_t z0,
            uint32_t x1,
            uint32_t z1) -> SurfaceBlock {
            return aggregateSamplesFrom(tile, x0, z0, x1, z1);
        };

        auto prepareNeighborBlock = [&](
            const NeighborStitchTileState& state,
            uint32_t x0,
            uint32_t z0,
            uint32_t x1,
            uint32_t z1,
            SurfaceBlock& outBlock) -> bool {
            const bool prospectiveDrawable =
                state.tileDrawable ||
                (buildConfig.debugNeighborStitchAtomicClosure &&
                 state.shouldEmit);
            if (!state.tile ||
                !prospectiveDrawable ||
                (!state.gpuDrawable &&
                 !buildConfig.debugNeighborStitchAtomicClosure)) {
                return false;
            }
            outBlock =
                aggregateSamplesFrom(*state.tile, x0, z0, x1, z1);
            const int32_t worldX = SaturatingAddInt32(
                state.tile->record.originX,
                static_cast<int32_t>(
                    static_cast<int64_t>(x0) * state.cellSize));
            const int32_t worldZ = SaturatingAddInt32(
                state.tile->record.originZ,
                static_cast<int32_t>(
                    static_cast<int64_t>(z0) * state.cellSize));
            const uint32_t width = (x1 - x0) * state.cellSize;
            const uint32_t depth = (z1 - z0) * state.cellSize;
            if (!outBlock.present) {
                if (!buildConfig.emitWater) {
                    return false;
                }
                outBlock.present = true;
                outBlock.solid = false;
                outBlock.water = true;
                outBlock.height =
                    QuantizeMidHeightSurfaceY(SEA_LEVEL_Y, terraceStep);
                outBlock.material = Utils::Material::Water;
            }
            // The neighbor's submitted mesh freezes its own extraction-time cull
            // basis. Applying the current owner's cull basis here can reject a
            // neighbor top that is already drawable, while the cache signature
            // still reports a hit on later camera frames. Stitch against the
            // neighbor's owned sample domain; the current block remains culled by
            // the normal block loop below.
            if ((state.childMask & 0xFu) != 0u) {
                const uint32_t midCell = x0 + (x1 - x0) / 2u;
                const uint32_t midCellZ = z0 + (z1 - z0) / 2u;
                const uint32_t qx =
                    (midCell * 2u >= cellCount) ? 1u : 0u;
                const uint32_t qz =
                    (midCellZ * 2u >= cellCount) ? 1u : 0u;
                if (state.childResident[qz * 2u + qx]) {
                    return false;
                }
            }
            bool cellWithinBackfillReach = true;
            if (!editXzBoxes.empty() &&
                buildConfig.editSuppressMaxDistance > 0.0f) {
                const float centerX =
                    static_cast<float>(worldX) +
                    static_cast<float>(width) * 0.5f;
                const float centerZ =
                    static_cast<float>(worldZ) +
                    static_cast<float>(depth) * 0.5f;
                const float dx = centerX - buildConfig.cameraX;
                const float dz = centerZ - buildConfig.cameraZ;
                const float maxD = buildConfig.editSuppressMaxDistance;
                cellWithinBackfillReach =
                    dx * dx + dz * dz <= maxD * maxD;
            }
            if (!editXzBoxes.empty() && cellWithinBackfillReach) {
                const bool yAware =
                    buildConfig.editSuppressYAware &&
                    !buildConfig.editStrokeLiveWindow;
                const int32_t editSurfBand =
                    static_cast<int32_t>(terraceStep) +
                    std::max(4, static_cast<int32_t>(state.cellSize));
                const int32_t surfY0 = yAware
                    ? SaturatingAddInt32(
                          outBlock.height,
                          -editSurfBand)
                    : std::numeric_limits<int32_t>::min() / 2;
                const int32_t surfY1 = yAware
                    ? SaturatingAddInt32(
                          outBlock.height,
                          editSurfBand)
                    : std::numeric_limits<int32_t>::max() / 2;
                if (cellInEditFootprint(
                        worldX,
                        worldZ,
                        SaturatingAddInt32(
                            worldX,
                            static_cast<int32_t>(width)),
                        SaturatingAddInt32(
                            worldZ,
                            static_cast<int32_t>(depth)),
                        surfY0,
                        surfY1)) {
                    return false;
                }
            }
            return true;
        };

        bool faceBudgetOk = true;
        auto blockOwnedByResidentChild = [&](
            uint32_t x0,
            uint32_t z0,
            uint32_t x1,
            uint32_t z1) -> bool {
            if (!anyChildResident) {
                return false;
            }
            const uint32_t midCell = x0 + (x1 - x0) / 2u;
            const uint32_t midCellZ = z0 + (z1 - z0) / 2u;
            const uint32_t qx =
                (midCell * 2u >= cellCount) ? 1u : 0u;
            const uint32_t qz =
                (midCellZ * 2u >= cellCount) ? 1u : 0u;
            return childResident[qz * 2u + qx];
        };
        for (uint32_t z = 0; z < cellCount && faceBudgetOk; z += mergeCells) {
            const uint32_t zEnd = std::min(cellCount, z + mergeCells);
            for (uint32_t x = 0; x < cellCount && faceBudgetOk; x += mergeCells) {
                const uint32_t xEnd = std::min(cellCount, x + mergeCells);
                // Dirty-region mode: re-mesh only blocks overlapping the requested cell range.
                if (emRegionOut &&
                    (x >= emRegionX1 || xEnd <= emRegionX0 ||
                     z >= emRegionZ1 || zEnd <= emRegionZ0)) {
                    continue;
                }
                SurfaceBlock block = aggregateSamples(x, z, xEnd, zEnd);
                // Skip mid-mesh cells over brush edits: emit no top, no riser, no
                // all-air fill, so the voxel raymarch renders the live edit there.
                // Y-AWARE: only cells whose SURFACE band the edit actually touches
                // are suppressed; an edit floating above (or buried far below) the
                // surface leaves the terrain mesh intact. The band widens with the
                // ring cell size (a coarse cell aggregates sloped terrain) plus the
                // terrace quantization step. All-air cells (no surface) keep the
                // old any-XZ-overlap rule -- there is no terrain there to protect.
                // Backfill bound: only yield cells to the raymarch where an
                // edit-aware renderer exists to own them (near-exact + mid-
                // voxel reach). Beyond it, keep the procedural mesh -- a
                // stale-solid surface at range beats a ghost hole showing
                // the far fallback (the "translucent ribbon" artifact).
                bool cellWithinBackfillReach = true;
                if (!editXzBoxes.empty() &&
                    buildConfig.editSuppressMaxDistance > 0.0f) {
                    const float cellCenterX =
                        0.5f * (static_cast<float>(cellWorldX(x)) +
                                static_cast<float>(cellWorldX(xEnd)));
                    const float cellCenterZ =
                        0.5f * (static_cast<float>(cellWorldZ(z)) +
                                static_cast<float>(cellWorldZ(zEnd)));
                    const float dx = cellCenterX - buildConfig.cameraX;
                    const float dz = cellCenterZ - buildConfig.cameraZ;
                    const float maxD = buildConfig.editSuppressMaxDistance;
                    cellWithinBackfillReach = dx * dx + dz * dz <= maxD * maxD;
                }
                if (!editXzBoxes.empty() && cellWithinBackfillReach) {
                    // Live stroke window: while the brush is active, suppress the
                    // whole column (permissive) so the raymarch shows the live
                    // stroke; the Y-aware rule heals the mesh after the window.
                    const bool yAware = buildConfig.editSuppressYAware &&
                        !buildConfig.editStrokeLiveWindow &&
                        block.present;
                    const int32_t editSurfBand =
                        static_cast<int32_t>(terraceStep) +
                        std::max(4, static_cast<int32_t>(cellSize));
                    const int32_t surfY0 = yAware
                        ? SaturatingAddInt32(block.height, -editSurfBand)
                        : std::numeric_limits<int32_t>::min() / 2;
                    const int32_t surfY1 = yAware
                        ? SaturatingAddInt32(block.height, editSurfBand)
                        : std::numeric_limits<int32_t>::max() / 2;
                    if (cellInEditFootprint(
                            cellWorldX(x), cellWorldZ(z),
                            cellWorldX(xEnd), cellWorldZ(zEnd),
                            surfY0, surfY1)) {
                        continue;
                    }
                }
                if (!block.present) {
                    // ALL-AIR FOOTPRINT FILL (Codex-traced #1 hole mechanism): a merged
                    // footprint whose samples are all Air used to emit NOTHING — no top,
                    // and neighbors emit no risers toward a missing block — leaving a
                    // clean dark rectangular hole at shoreline contacts (judge-flagged
                    // across D3-D9). Air samples legitimately occur (PackSample can
                    // classify above-sea notch columns as Air). Fill with a sea-level
                    // water top when water emission is on: it seals the hole AND makes
                    // the footprint `present`, so adjacent land seals risers against it.
                    // Inland all-Air (rare) yields a hidden underground quad — harmless.
                    if (!buildConfig.emitWater) {
                        continue;
                    }
                    block.present = true;
                    block.solid = false;
                    block.water = true;
                    block.height = QuantizeMidHeightSurfaceY(SEA_LEVEL_Y, terraceStep);
                    block.material = Utils::Material::Water;
                }
                const int32_t worldX = cellWorldX(x);
                const int32_t worldZ = cellWorldZ(z);
                const uint32_t width = (xEnd - x) * cellSize;
                const uint32_t depth = (zEnd - z) * cellSize;
                if (blockCullBounds(worldX, worldZ, width, depth)) {
                    continue;
                }
                // L7 finer-coverage suppression: this footprint's quadrant of the tile —
                // if the finer child tile there is resident, IT renders this area at
                // higher detail; emitting the coarse block too plants a monolith/wall
                // over it. (Border skirts on the child tile seal the seam.)
                if (blockOwnedByResidentChild(x, z, xEnd, zEnd)) {
                    continue;
                }
                const uint32_t voxel =
                    PackMidHeightSurfaceVoxel(block.material, worldX, block.height, worldZ);

                faceBudgetOk = addFace(
                    tileFaces,
                    SparseFaceDirection::PosY,
                    worldX,
                    block.height,
                    worldZ,
                    width,
                    depth,
                    voxel);
                if (!faceBudgetOk) {
                    break;
                }

                // TILE-BORDER SKIRTS (shoreline-tearing fix, two-judge verified at native
                // res): aggregateSamples CLAMPS reads to this tile, so a border footprint
                // sees itself as its neighbor -> equal heights -> NO riser is ever emitted
                // across tile (and LOD ring) boundaries. At grazing angles those open seams
                // read as torn shorelines / venetian-blind gaps with the dark far field
                // showing through. Seal them with fixed-depth outward skirts on border
                // footprints (the standard clipmap crack fix; the extra quads sit against
                // or inside neighboring terrain and are invisible head-on).
                if (!block.water &&
                    !buildConfig.debugDisableSkirts &&
                    !buildConfig.debugNeighborStitch) {
                    // Water tops all sit at the (globally uniform) sea level, so water-water
                    // borders can't crack — and a water skirt hangs below the surface as a
                    // visible dark wall (judge-flagged). Skirts are for SOLID blocks only.
                    // Depth: at least 8 (ring-boundary steps), but a shoreline LEDGE at a tile
                    // border can drop ALL the way to sea level — a fixed-depth skirt leaves a
                    // black rectangular cut between its bottom and the water (judge-flagged on
                    // D8). Extend the skirt down to below sea level whenever the block sits
                    // above it, so border ledges always meet the water.
                    const uint32_t skirtDepth = std::max(8u, terraceStep * 6u);
                    int32_t skirtLowTopY = block.height + 1 - static_cast<int32_t>(skirtDepth);
                    if (block.height > SEA_LEVEL_Y && skirtLowTopY > SEA_LEVEL_Y - 2) {
                        skirtLowTopY = SEA_LEVEL_Y - 2;
                    }
                    const uint32_t skirtHeight =
                        static_cast<uint32_t>(std::max(1, block.height + 1 - skirtLowTopY));
                    if (x == 0u) {
                        faceBudgetOk = addRiser(
                            tileFaces, SparseFaceDirection::NegX,
                            worldX, worldZ, skirtLowTopY, depth, skirtHeight, voxel);
                        if (!faceBudgetOk) { break; }
                    }
                    if (xEnd >= cellCount) {
                        faceBudgetOk = addRiser(
                            tileFaces, SparseFaceDirection::PosX,
                            SaturatingAddInt32(worldX, static_cast<int32_t>(width)),
                            worldZ, skirtLowTopY, depth, skirtHeight, voxel);
                        if (!faceBudgetOk) { break; }
                    }
                    if (z == 0u) {
                        faceBudgetOk = addRiser(
                            tileFaces, SparseFaceDirection::NegZ,
                            worldX, worldZ, skirtLowTopY, width, skirtHeight, voxel);
                        if (!faceBudgetOk) { break; }
                    }
                    if (zEnd >= cellCount) {
                        faceBudgetOk = addRiser(
                            tileFaces, SparseFaceDirection::PosZ,
                            worldX, SaturatingAddInt32(worldZ, static_cast<int32_t>(depth)),
                            skirtLowTopY, width, skirtHeight, voxel);
                        if (!faceBudgetOk) { break; }
                    }
                }

                // CLIFF-RISER SLICING (judge-flagged flat wall panels): a near-vertical
                // cliff between adjacent footprints used to emit ONE riser quad spanning
                // the full height with a single baked color variant — geometrically AND
                // texturally a giant flat panel at distance (the near surface gets
                // per-voxel variation instead). Emit tall risers in <=24u vertical
                // segments, each hashed at its own segment Y -> per-segment variant ->
                // the cliff reads as stratified voxel rock. Short risers stay one quad.
                auto emitRiser = [&](
                    SparseFaceDirection direction,
                    int32_t riserX,
                    int32_t riserZ,
                    int32_t lowTopY,
                    uint32_t span,
                    uint32_t riserHeight,
                    uint8_t riserMaterial) -> bool {
                    if (riserHeight <= 32u) {
                        const uint32_t riserVoxel = PackMidHeightSurfaceVoxel(
                            riserMaterial, riserX, lowTopY + static_cast<int32_t>(riserHeight), riserZ);
                        return addRiser(tileFaces, direction, riserX, riserZ, lowTopY, span, riserHeight, riserVoxel);
                    }
                    uint32_t emitted = 0u;
                    while (emitted < riserHeight) {
                        const uint32_t segHeight = std::min(24u, riserHeight - emitted);
                        const int32_t segLowTopY = lowTopY + static_cast<int32_t>(emitted);
                        const uint32_t segVoxel = PackMidHeightSurfaceVoxel(
                            riserMaterial, riserX, segLowTopY + static_cast<int32_t>(segHeight), riserZ);
                        if (!addRiser(tileFaces, direction, riserX, riserZ, segLowTopY, span, segHeight, segVoxel)) {
                            return false;
                        }
                        emitted += segHeight;
                    }
                    return true;
                };

                auto emitNeighborStitch = [&](
                    bool positiveX,
                    uint32_t segmentStart,
                    uint32_t segmentEnd) -> bool {
                    const int32_t boundaryPlane = positiveX
                        ? SaturatingAddInt32(
                              tile.record.originX,
                              static_cast<int32_t>(
                                  static_cast<uint64_t>(cellCount) *
                                  cellSize))
                        : SaturatingAddInt32(
                              tile.record.originZ,
                              static_cast<int32_t>(
                                  static_cast<uint64_t>(cellCount) *
                                  cellSize));
                    const int32_t segmentWorldStart =
                        SaturatingAddInt32(
                            positiveX
                                ? tile.record.originZ
                                : tile.record.originX,
                            static_cast<int32_t>(
                                static_cast<uint64_t>(segmentStart) *
                                cellSize));
                    const int32_t segmentWorldEnd =
                        SaturatingAddInt32(
                            positiveX
                                ? tile.record.originZ
                                : tile.record.originX,
                            static_cast<int32_t>(
                                static_cast<uint64_t>(segmentEnd) *
                                cellSize));
                    for (const auto& [neighborCoord, state] :
                         neighborStitchStateByCoord) {
                        if (!state.tile ||
                            state.tile == &tile ||
                            state.cellSize == 0u ||
                            state.cellSize != cellSize ||
                            state.mergeCells == 0u) {
                            continue;
                        }
                        const int32_t neighborOrigin =
                            positiveX
                            ? state.tile->record.originZ
                            : state.tile->record.originX;
                        const int32_t neighborBoundaryOrigin =
                            positiveX
                            ? state.tile->record.originX
                            : state.tile->record.originZ;
                        if (neighborBoundaryOrigin != boundaryPlane) {
                            continue;
                        }
                        const int32_t neighborWorldEnd =
                            SaturatingAddInt32(
                                neighborOrigin,
                                static_cast<int32_t>(
                                    static_cast<uint64_t>(cellCount) *
                                    state.cellSize));
                        int32_t cursor = std::max(
                            segmentWorldStart,
                            neighborOrigin);
                        const int32_t overlapEnd = std::min(
                            segmentWorldEnd,
                            neighborWorldEnd);
                        while (cursor < overlapEnd) {
                            const uint32_t neighborCell =
                                static_cast<uint32_t>(
                                    static_cast<uint64_t>(
                                        cursor - neighborOrigin) /
                                    state.cellSize);
                        const uint32_t neighborBlockStart =
                            (neighborCell / state.mergeCells) *
                            state.mergeCells;
                        const uint32_t neighborBlockEnd = std::min(
                            cellCount,
                            neighborBlockStart + state.mergeCells);
                            const int32_t neighborBlockWorldEnd =
                                SaturatingAddInt32(
                                    neighborOrigin,
                                    static_cast<int32_t>(
                                        static_cast<uint64_t>(
                                            neighborBlockEnd) *
                                        state.cellSize));
                            const int32_t pieceEnd =
                                std::min(
                                    overlapEnd,
                                    neighborBlockWorldEnd);
                            if (pieceEnd <= cursor) {
                                return false;
                            }
                        SurfaceBlock neighborBlock;
                        const bool neighborEmits = positiveX
                            ? prepareNeighborBlock(
                                  state,
                                  0u,
                                  neighborBlockStart,
                                  std::min(
                                      cellCount,
                                      state.mergeCells),
                                  neighborBlockEnd,
                                  neighborBlock)
                            : prepareNeighborBlock(
                                  state,
                                  neighborBlockStart,
                                  0u,
                                  neighborBlockEnd,
                                  std::min(
                                      cellCount,
                                  state.mergeCells),
                                  neighborBlock);
                        if (neighborEmits &&
                            block.height != neighborBlock.height) {
                            const int32_t lowTopY =
                                std::min(
                                    block.height,
                                    neighborBlock.height) + 1;
                            const uint32_t riserHeight =
                                static_cast<uint32_t>(
                                    std::abs(
                                        block.height -
                                        neighborBlock.height));
                            const bool currentHigher =
                                block.height > neighborBlock.height;
                            const int32_t pieceOffset =
                                cursor;
                            const uint32_t pieceSpan =
                                static_cast<uint32_t>(
                                    pieceEnd - cursor);
                            const SparseFaceDirection direction =
                                positiveX
                                ? (currentHigher
                                    ? SparseFaceDirection::PosX
                                    : SparseFaceDirection::NegX)
                                : (currentHigher
                                    ? SparseFaceDirection::PosZ
                                    : SparseFaceDirection::NegZ);
                            const int32_t riserX = positiveX
                                ? boundaryPlane
                                : pieceOffset;
                            const int32_t riserZ = positiveX
                                ? pieceOffset
                                : boundaryPlane;
                            if (!emitRiser(
                                    direction,
                                    riserX,
                                    riserZ,
                                    lowTopY,
                                    pieceSpan,
                                    riserHeight,
                                    currentHigher
                                        ? block.material
                                        : neighborBlock.material)) {
                                return false;
                            }
                        }
                        cursor = pieceEnd;
                    }
                    }
                    return true;
                };

                auto emitCoarserNeighborStitch = [&](
                    bool axisX,
                    bool positiveSide,
                    uint32_t segmentStart,
                    uint32_t segmentEnd) -> bool {
                    const int32_t boundaryPlane =
                        axisX
                        ? (positiveSide
                            ? SaturatingAddInt32(
                                  tile.record.originX,
                                  static_cast<int32_t>(
                                      static_cast<uint64_t>(cellCount) *
                                      cellSize))
                            : tile.record.originX)
                        : (positiveSide
                            ? SaturatingAddInt32(
                                  tile.record.originZ,
                                  static_cast<int32_t>(
                                      static_cast<uint64_t>(cellCount) *
                                      cellSize))
                            : tile.record.originZ);
                    const int32_t segmentWorldStart =
                        SaturatingAddInt32(
                            axisX
                                ? tile.record.originZ
                                : tile.record.originX,
                            static_cast<int32_t>(
                                static_cast<uint64_t>(segmentStart) *
                                cellSize));
                    const int32_t segmentWorldEnd =
                        SaturatingAddInt32(
                            axisX
                                ? tile.record.originZ
                                : tile.record.originX,
                            static_cast<int32_t>(
                                static_cast<uint64_t>(segmentEnd) *
                                cellSize));
                    int32_t cursor = segmentWorldStart;
                    while (cursor < segmentWorldEnd) {
                        const NeighborStitchTileState* bestState = nullptr;
                        SurfaceBlock bestBlock;
                        int32_t bestPieceEnd = segmentWorldEnd;
                        for (const auto& [neighborCoord, state] :
                             neighborStitchStateByCoord) {
                            (void)neighborCoord;
                            if (!state.tile ||
                                state.tile == &tile ||
                                state.cellSize <= cellSize ||
                                state.mergeCells == 0u) {
                                continue;
                            }
                            const int32_t axisOrigin =
                                axisX
                                ? state.tile->record.originX
                                : state.tile->record.originZ;
                            const int32_t axisEnd =
                                SaturatingAddInt32(
                                    axisOrigin,
                                    static_cast<int32_t>(
                                        static_cast<uint64_t>(cellCount) *
                                        state.cellSize));
                            const int32_t outsideCoordinate =
                                positiveSide
                                ? boundaryPlane
                                : SaturatingAddInt32(boundaryPlane, -1);
                            if (outsideCoordinate < axisOrigin ||
                                outsideCoordinate >= axisEnd) {
                                continue;
                            }
                            const uint32_t axisCell =
                                static_cast<uint32_t>(
                                    static_cast<uint64_t>(
                                        outsideCoordinate - axisOrigin) /
                                    state.cellSize);
                            const uint32_t axisBlockStart =
                                (axisCell / state.mergeCells) *
                                state.mergeCells;
                            const uint32_t axisBlockEnd =
                                std::min(
                                    cellCount,
                                    axisBlockStart + state.mergeCells);
                            const int32_t axisBlockWorldStart =
                                SaturatingAddInt32(
                                    axisOrigin,
                                    static_cast<int32_t>(
                                        static_cast<uint64_t>(
                                            axisBlockStart) *
                                        state.cellSize));
                            const int32_t axisBlockWorldEnd =
                                SaturatingAddInt32(
                                    axisOrigin,
                                    static_cast<int32_t>(
                                        static_cast<uint64_t>(
                                            axisBlockEnd) *
                                        state.cellSize));
                            if ((positiveSide &&
                                 axisBlockWorldStart != boundaryPlane) ||
                                (!positiveSide &&
                                 axisBlockWorldEnd != boundaryPlane)) {
                                continue;
                            }

                            const int32_t perpendicularOrigin =
                                axisX
                                ? state.tile->record.originZ
                                : state.tile->record.originX;
                            const int32_t perpendicularEnd =
                                SaturatingAddInt32(
                                    perpendicularOrigin,
                                    static_cast<int32_t>(
                                        static_cast<uint64_t>(cellCount) *
                                        state.cellSize));
                            if (cursor < perpendicularOrigin ||
                                cursor >= perpendicularEnd) {
                                continue;
                            }
                            const uint32_t perpendicularCell =
                                static_cast<uint32_t>(
                                    static_cast<uint64_t>(
                                        cursor - perpendicularOrigin) /
                                    state.cellSize);
                            const uint32_t perpendicularBlockStart =
                                (perpendicularCell /
                                 state.mergeCells) *
                                state.mergeCells;
                            const uint32_t perpendicularBlockEnd =
                                std::min(
                                    cellCount,
                                    perpendicularBlockStart +
                                        state.mergeCells);
                            const int32_t perpendicularBlockWorldEnd =
                                SaturatingAddInt32(
                                    perpendicularOrigin,
                                    static_cast<int32_t>(
                                        static_cast<uint64_t>(
                                            perpendicularBlockEnd) *
                                        state.cellSize));
                            const int32_t pieceEnd =
                                std::min(
                                    segmentWorldEnd,
                                    perpendicularBlockWorldEnd);
                            if (pieceEnd <= cursor) {
                                continue;
                            }
                            SurfaceBlock neighborBlock;
                            const bool neighborEmits =
                                axisX
                                ? prepareNeighborBlock(
                                      state,
                                      axisBlockStart,
                                      perpendicularBlockStart,
                                      axisBlockEnd,
                                      perpendicularBlockEnd,
                                      neighborBlock)
                                : prepareNeighborBlock(
                                      state,
                                      perpendicularBlockStart,
                                      axisBlockStart,
                                      perpendicularBlockEnd,
                                      axisBlockEnd,
                                      neighborBlock);
                            if (!neighborEmits ||
                                (bestState &&
                                 bestState->cellSize <=
                                     state.cellSize)) {
                                continue;
                            }
                            bestState = &state;
                            bestBlock = neighborBlock;
                            bestPieceEnd = pieceEnd;
                        }
                        if (!bestState) {
                            break;
                        }
                        if (block.height != bestBlock.height) {
                            const int32_t lowTopY =
                                std::min(
                                    block.height,
                                    bestBlock.height) + 1;
                            const uint32_t riserHeight =
                                static_cast<uint32_t>(
                                    std::abs(
                                        block.height -
                                        bestBlock.height));
                            const bool currentHigher =
                                block.height > bestBlock.height;
                            SparseFaceDirection direction;
                            if (axisX) {
                                direction =
                                    currentHigher == positiveSide
                                    ? SparseFaceDirection::PosX
                                    : SparseFaceDirection::NegX;
                            } else {
                                direction =
                                    currentHigher == positiveSide
                                    ? SparseFaceDirection::PosZ
                                    : SparseFaceDirection::NegZ;
                            }
                            const int32_t riserX =
                                axisX ? boundaryPlane : cursor;
                            const int32_t riserZ =
                                axisX ? cursor : boundaryPlane;
                            if (!emitRiser(
                                    direction,
                                    riserX,
                                    riserZ,
                                    lowTopY,
                                    static_cast<uint32_t>(
                                        bestPieceEnd - cursor),
                                    riserHeight,
                                    currentHigher
                                        ? block.material
                                        : bestBlock.material)) {
                                return false;
                            }
                        }
                        cursor = bestPieceEnd;
                    }
                    return true;
                };

                if (buildConfig.debugNeighborStitch &&
                    xEnd >= cellCount &&
                    !emitNeighborStitch(true, z, zEnd)) {
                    faceBudgetOk = false;
                    break;
                }
                if (buildConfig.debugNeighborStitch &&
                    x == 0u &&
                    !emitCoarserNeighborStitch(
                        true,
                        false,
                        z,
                        zEnd)) {
                    faceBudgetOk = false;
                    break;
                }
                if (buildConfig.debugNeighborStitch &&
                    xEnd >= cellCount &&
                    !emitCoarserNeighborStitch(
                        true,
                        true,
                        z,
                        zEnd)) {
                    faceBudgetOk = false;
                    break;
                }
                if (buildConfig.debugNeighborStitch &&
                    z == 0u &&
                    !emitCoarserNeighborStitch(
                        false,
                        false,
                        x,
                        xEnd)) {
                    faceBudgetOk = false;
                    break;
                }
                if (buildConfig.debugNeighborStitch &&
                    zEnd >= cellCount &&
                    !emitCoarserNeighborStitch(
                        false,
                        true,
                        x,
                        xEnd)) {
                    faceBudgetOk = false;
                    break;
                }
                if (buildConfig.debugNeighborStitch &&
                    zEnd >= cellCount &&
                    !emitNeighborStitch(false, x, xEnd)) {
                    faceBudgetOk = false;
                    break;
                }

                const SurfaceBlock rightBlock = aggregateSamples(xEnd, z, xEnd + mergeCells, zEnd);
                if (xEnd < cellCount &&
                    !(buildConfig.debugNeighborStitch &&
                      blockOwnedByResidentChild(
                          xEnd,
                          z,
                          std::min(cellCount, xEnd + mergeCells),
                          zEnd)) &&
                    rightBlock.present &&
                    block.height != rightBlock.height) {
                    const int32_t lowTopY = std::min(block.height, rightBlock.height) + 1;
                    const uint32_t riserHeight =
                        static_cast<uint32_t>(std::abs(block.height - rightBlock.height));
                    const bool currentHigher = block.height > rightBlock.height;
                    faceBudgetOk = emitRiser(
                        currentHigher ? SparseFaceDirection::PosX : SparseFaceDirection::NegX,
                        SaturatingAddInt32(worldX, static_cast<int32_t>(width)),
                        worldZ,
                        lowTopY,
                        depth,
                        riserHeight,
                        currentHigher ? block.material : rightBlock.material);
                    if (!faceBudgetOk) {
                        break;
                    }
                }

                const SurfaceBlock forwardBlock = aggregateSamples(x, zEnd, xEnd, zEnd + mergeCells);
                if (zEnd < cellCount &&
                    !(buildConfig.debugNeighborStitch &&
                      blockOwnedByResidentChild(
                          x,
                          zEnd,
                          xEnd,
                          std::min(cellCount, zEnd + mergeCells))) &&
                    forwardBlock.present &&
                    block.height != forwardBlock.height) {
                    const int32_t lowTopY = std::min(block.height, forwardBlock.height) + 1;
                    const uint32_t riserHeight =
                        static_cast<uint32_t>(std::abs(block.height - forwardBlock.height));
                    const bool currentHigher = block.height > forwardBlock.height;
                    faceBudgetOk = emitRiser(
                        currentHigher ? SparseFaceDirection::PosZ : SparseFaceDirection::NegZ,
                        worldX,
                        SaturatingAddInt32(worldZ, static_cast<int32_t>(depth)),
                        lowTopY,
                        width,
                        riserHeight,
                        currentHigher ? block.material : forwardBlock.material);
                }
            }
        }

        // Store this tile's freshly emitted faces in its cache, keyed by what they
        // depend on, so subsequent frames reuse them until the tile actually changes.
        // MOVE (not copy) - tileFaces is not needed after this; downstream reads the
        // persistent meshCacheFaces via emittedFaces.
        if (faceBudgetOk && emRegionOut) {
            // Dirty-region mode: hand the region faces to the caller for splicing; do NOT touch
            // the persistent cache or its version keys (the caller owns the merged result).
            if (buildConfig.extractScratch) {
                emRegionOut->assign(tileFaces.begin(), tileFaces.end());
            } else {
                *emRegionOut = std::move(tileFaces);
            }
            return true;
        }
        if (faceBudgetOk) {
            // Compute the direction mask + face AABB ONCE here (faces just changed), so the
            // per-build emission below can reuse them instead of rescanning every tile's
            // faces every build.
            tile.meshCacheDirectionMask = BuildSparseSurfaceDirectionMask(tileFaces);
            ComputeSparseSurfaceFaceBounds(
                tileFaces.data(),
                static_cast<uint32_t>(tileFaces.size()),
                &tile.meshCacheMinX, &tile.meshCacheMinY, &tile.meshCacheMinZ,
                &tile.meshCacheMaxX, &tile.meshCacheMaxY, &tile.meshCacheMaxZ);
            if (buildConfig.extractScratch) {
                tile.meshCacheFaces.assign(tileFaces.begin(), tileFaces.end());
            } else {
                tile.meshCacheFaces = std::move(tileFaces);
            }
            ++tile.meshCacheRevision;
            tile.meshCacheContentVersion = tile.meshContentVersion;
            tile.meshCacheMergeCells = mergeCells;
            tile.meshCacheChildMask = childMask;
            tile.meshCacheBuildVersion = midMeshBuildVersion;
            tile.meshCacheNeighborSignature = neighborSignature;
            tile.meshCacheOriginX = tile.record.originX;
            tile.meshCacheOriginZ = tile.record.originZ;
            tile.meshCacheRing = tile.record.coord.ring;
            tile.meshCacheValid = true;
            // B1.3f-c: pin the cull parameters this extraction used (read-only annotation; the
            // VALUES already drove the per-block blockCullBounds skip above - this only RECORDS
            // them so the GPU-parity accessor reproduces the EXACT same float decision later).
            tile.meshCacheCullDistanceEnabled = buildConfig.distanceCull;
            tile.meshCacheCullFrustumEnabled = buildConfig.frustumCull;
            tile.meshCacheCullCameraX = buildConfig.cameraX;
            tile.meshCacheCullCameraZ = buildConfig.cameraZ;
            tile.meshCacheCullMinDistance = minDistance; // the ALTITUDE-CORRECTED min (line ~6727)
            tile.meshCacheCullMaxDistance = maxDistance;
            tile.meshCacheCullPadding = cullPadding;
        }
        return faceBudgetOk;
    };

    // ===== PER-TILE LOD/CHILD DECISION (factored so the parallel pre-pass and the main
    // loop agree by construction on cellSize/mergeCells/childMask) =====
    // Computes the camera-distance LOD merge (incl. the cached slope scan that WRITES the
    // tile's meshCacheRange* fields) and the finer-ring child residency mask. Pure decision
    // -> writes only the tile's slope-scan cache; reads m_slotByCoord/m_tiles (other tiles)
    // read-only. Called SERIALLY from both the pre-pass and the main loop, so the slope-scan
    // write is never concurrent. (Non-const `tile` because the cached slope scan writes the
    // range cache; everything else is read-only.) Does NOT do the cull `continue` — that is
    // loop control and stays at each call site.
    auto computeTileLod = [&](
        TilePayload& tile,
        uint32_t& cellSize,
        uint32_t& mergeCells,
        uint32_t& childMask,
        bool& anyChildResident,
        bool childResident[4])
    {
        // ---- LOD cache fast path (Loop 1, FPS tail) ----
        // computeTileLod is called per tile in the pre-extract pre-pass AND the main loop, and
        // its childResident scan does up to 4 m_slotByCoord lookups/tile. The result depends only
        // on (camera XZ, content version, residency epoch); when none changed, reuse the cached
        // result. This is the measured editing build floor (buildMs 14-34ms, generated/extract~0).
        const bool lodCacheHit =
            buildConfig.lodCache &&
            tile.lodCacheValid &&
            tile.lodCacheCameraX == buildConfig.cameraX &&
            tile.lodCacheCameraZ == buildConfig.cameraZ &&
            tile.lodCacheContentVersion == tile.meshContentVersion &&
            tile.lodCacheResidencyEpoch == m_midMeshResidencyEpoch;
        if (lodCacheHit && !buildConfig.lodCacheValidate) {
            cellSize = tile.lodCacheCellSize;
            mergeCells = tile.lodCacheMergeCells;
            childMask = tile.lodCacheChildMask;
            anyChildResident = tile.lodCacheAnyChildResident;
            childResident[0] = tile.lodCacheChildResident[0];
            childResident[1] = tile.lodCacheChildResident[1];
            childResident[2] = tile.lodCacheChildResident[2];
            childResident[3] = tile.lodCacheChildResident[3];
            tile.meshDesiredBuildVersion = midMeshBuildVersion;
            tile.meshDesiredMergeCells = mergeCells;
            tile.meshDesiredChildMask = childMask;
            tile.meshDesiredValid = true;
            return;
        }
        cellSize = static_cast<uint32_t>(std::max(
            1,
            RoundToInt32Clamped(tile.record.cellSize)));
        const uint32_t tileWorldSize = cellSize * cellCount;
        // L7 GIANT-CUBE FIX part 1 — DISTANCE-based LOD merge (was ring-based): a
        // coarse-ring tile near the camera used to get merge 2-4 on 32-64u cells ->
        // 64-128u monolith quads right in the player's view (user-confirmed). Merge by
        // the tile's actual camera distance instead: full detail close, coarser only
        // where quads are small on screen. (Global merge-1 measured 1.4M faces / ~26fps
        // -> distance-scoped keeps the budget.)
        const float tileCenterX = static_cast<float>(tile.record.originX) + static_cast<float>(tileWorldSize) * 0.5f;
        const float tileCenterZ = static_cast<float>(tile.record.originZ) + static_cast<float>(tileWorldSize) * 0.5f;
        const float tileCamDx = tileCenterX - buildConfig.cameraX;
        const float tileCamDz = tileCenterZ - buildConfig.cameraZ;
        const float tileCamDist = std::sqrt(tileCamDx * tileCamDx + tileCamDz * tileCamDz) -
            static_cast<float>(tileWorldSize) * 0.70711f;
        // Unified rule: cap the merged QUAD'S WORLD SIZE by distance — that is the
        // actual visual criterion ("no giant cubes"). Coarse rings (32-64u cells)
        // therefore stop merging until far out (kills the far-waterline slab walls
        // the judge flagged at 3-7km), while fine rings merge MORE at distance
        // (4-8u cells -> up to 32-64u quads there), which pays the face bill back.
        mergeCells = 1u;
        if (buildConfig.lodEnabled) {
            const float maxQuadWorld =
                tileCamDist <= 2200.0f ? static_cast<float>(cellSize)
                : (tileCamDist <= 5000.0f ? 32.0f : 64.0f);
            mergeCells = static_cast<uint32_t>(std::max(
                1.0f, maxQuadWorld / static_cast<float>(cellSize)));
            // SLOPE-AWARE refinement (judge-flagged): the footprint cap bounds quad
            // WIDTH, but on a steep waterline cliff the terrace RISERS of merged
            // columns stack into one giant flat wall (64u x 200u slabs at 5-9km).
            // Tiles with a large height range get finer merge so far cliffs step
            // like voxel terraces; flat tiles keep the cheap coarse quads.
            if (mergeCells > 1u) {
                // The height range is a function of the tile's samples only, so cache it
                // keyed by content version - this scan ran on every LOD-merged tile every
                // build (a chunk of the per-tile-loop cost) though the result rarely changes.
                if (tile.meshCacheRangeVersion != tile.meshContentVersion) {
                    int32_t scanMinY = std::numeric_limits<int32_t>::max();
                    int32_t scanMaxY = std::numeric_limits<int32_t>::min();
                    for (uint32_t s = 0; s < sampleCount; s += 7u) {
                        const uint32_t sample = tile.packedSamples[s];
                        if (UnpackMidHeightSurfaceSampleMaterial(sample) == Utils::Material::Air) {
                            continue;
                        }
                        const int32_t sy = UnpackMidHeightSurfaceSampleY(sample);
                        scanMinY = std::min(scanMinY, sy);
                        scanMaxY = std::max(scanMaxY, sy);
                    }
                    tile.meshCacheRangeMinY = scanMinY;
                    tile.meshCacheRangeMaxY = scanMaxY;
                    tile.meshCacheRangeVersion = tile.meshContentVersion;
                }
                const int32_t tileMinY = tile.meshCacheRangeMinY;
                const int32_t tileMaxY = tile.meshCacheRangeMaxY;
                if (tileMinY <= tileMaxY) {
                    const int32_t tileRange = tileMaxY - tileMinY;
                    if (tileRange > 192) {
                        mergeCells = 1u;
                    } else if (tileRange > 96) {
                        mergeCells = std::max(1u, mergeCells / 2u);
                    }
                }
            }
        }
        mergeCells = std::clamp(mergeCells, 1u, cellCount);
        // TEST-ONLY (B1.3f-a A/B harness, default OFF): force the LOD merge to a fixed value,
        // overriding the camera-distance rule, so the per-BLOCK GPU extraction can be A/B'd in
        // scenes where the distance rule never fires. buildConfig.forceMergeCells==0 leaves the
        // production behavior byte-identical. extractTileMesh is UNTOUCHED - it runs its normal
        // merged path at this mergeCells, so the CPU merged mesh is the real A/B reference.
        if (buildConfig.forceMergeCells > 1u) {
            mergeCells = std::clamp(buildConfig.forceMergeCells, 1u, cellCount);
        }
        // L7 handoff fix: the legacy predicate treated "child samples are resident" as
        // enough proof that the child can visually own a quadrant. That makes moving
        // clipmap arrivals erase parent geometry before the child representation has a
        // coherent render mesh, which shows up as the propagation wave. In handoff mode,
        // childResident means "this child quadrant is selected to draw" from the
        // precomputed render-ready ownership mask. Legacy mode 0 keeps the old sample
        // residency behavior for A/B.
        childResident[0] = childResident[1] = childResident[2] = childResident[3] = false;
        anyChildResident = false;
        // The 2:1 child map is only valid when rings double (the default). With a
        // non-2 growth factor, skip suppression (correct but allows overlap again)
        // rather than suppress the wrong area (which would make holes).
        if (!buildConfig.debugDisableChildSuppression &&
            finerSuppressionValid &&
            tile.record.coord.ring > 0) {
            if (childHandoffGate) {
                const auto maskIt = childHandoffMaskByParentCoord.find(tile.record.coord);
                const uint32_t readyMask =
                    maskIt != childHandoffMaskByParentCoord.end() ? maskIt->second : 0u;
                for (uint32_t i = 0; i < 4u; ++i) {
                    if ((readyMask & (1u << i)) != 0u) {
                        childResident[i] = true;
                        anyChildResident = true;
                    }
                }
            } else {
                for (int32_t dz = 0; dz <= 1; ++dz) {
                    for (int32_t dx = 0; dx <= 1; ++dx) {
                        const SparseClipmapTileCoord childCoord{
                            tile.record.coord.ring - 1,
                            SaturatingAddInt32(tile.record.coord.x, tile.record.coord.x) + dx,
                            SaturatingAddInt32(tile.record.coord.z, tile.record.coord.z) + dz
                        };
                        const auto childIt = m_slotByCoord.find(childCoord);
                        if (childIt != m_slotByCoord.end() &&
                            childIt->second < m_tiles.size()) {
                            const TilePayload& childTile = m_tiles[childIt->second];
                            // Defensive slot validation: only trust the coord->slot mapping
                            // when the slot still holds THIS coord.
                            if (childTile.record.slot != UINT32_MAX &&
                                childTile.record.coord == childCoord &&
                                childTile.packedSamples.size() >= sampleCount) {
                                childResident[dz * 2 + dx] = true;
                                anyChildResident = true;
                            }
                        }
                    }
                }
            }
        }
        childMask =
            (childResident[0] ? 1u : 0u) | (childResident[1] ? 2u : 0u) |
            (childResident[2] ? 4u : 0u) | (childResident[3] ? 8u : 0u);
        // ---- shadow validator: when validating, compare what the cache WOULD have returned
        // against this fresh recompute, and log any drift (the cache key missed a dependency). ----
        if (buildConfig.lodCacheValidate && lodCacheHit) {
            const bool mismatch =
                tile.lodCacheCellSize != cellSize ||
                tile.lodCacheMergeCells != mergeCells ||
                tile.lodCacheChildMask != childMask ||
                tile.lodCacheAnyChildResident != anyChildResident ||
                tile.lodCacheChildResident[0] != childResident[0] ||
                tile.lodCacheChildResident[1] != childResident[1] ||
                tile.lodCacheChildResident[2] != childResident[2] ||
                tile.lodCacheChildResident[3] != childResident[3];
            if (mismatch) {
                ++m_midMeshLodCacheMismatches;
                spdlog::error(
                    "MIDMESH_LODCACHE_MISMATCH slot={} ring={} cachedMerge/mask={}/{} freshMerge/mask={}/{} epoch={} contentVer={}",
                    tile.record.slot, tile.record.coord.ring,
                    tile.lodCacheMergeCells, tile.lodCacheChildMask,
                    mergeCells, childMask, m_midMeshResidencyEpoch, tile.meshContentVersion);
            }
        }
        // ---- store result into the per-tile LOD cache ----
        if (buildConfig.lodCache) {
            tile.lodCacheValid = true;
            tile.lodCacheCameraX = buildConfig.cameraX;
            tile.lodCacheCameraZ = buildConfig.cameraZ;
            tile.lodCacheContentVersion = tile.meshContentVersion;
            tile.lodCacheResidencyEpoch = m_midMeshResidencyEpoch;
            tile.lodCacheCellSize = cellSize;
            tile.lodCacheMergeCells = mergeCells;
            tile.lodCacheChildMask = childMask;
            tile.lodCacheAnyChildResident = anyChildResident;
            tile.lodCacheChildResident[0] = childResident[0];
            tile.lodCacheChildResident[1] = childResident[1];
            tile.lodCacheChildResident[2] = childResident[2];
            tile.lodCacheChildResident[3] = childResident[3];
        }
        tile.meshDesiredBuildVersion = midMeshBuildVersion;
        tile.meshDesiredMergeCells = mergeCells;
        tile.meshDesiredChildMask = childMask;
        tile.meshDesiredValid = true;
    };

    if (buildConfig.debugNeighborStitch) {
        neighborStitchStateByCoord.reserve(m_slotByCoord.size());
        for (TilePayload& tile : m_tiles) {
            if (tile.record.slot == UINT32_MAX ||
                tile.packedSamples.size() < sampleCount ||
                tile.record.cellSize <= 0.0f) {
                continue;
            }
            NeighborStitchTileState state;
            state.tile = &tile;
            bool anyChildResident = false;
            computeTileLod(
                tile,
                state.cellSize,
                state.mergeCells,
                state.childMask,
                anyChildResident,
                state.childResident);
            const uint32_t tileWorldSize =
                state.cellSize * cellCount;
            const bool tileCulled = blockCullBounds(
                tile.record.originX,
                tile.record.originZ,
                tileWorldSize,
                tileWorldSize);
            const bool shouldEmit =
                !tileCulled &&
                !childHeldByCoarserParent(tile) &&
                (state.childMask & 0xFu) != 0xFu;
            state.shouldEmit = shouldEmit;
            state.tileDrawable =
                shouldEmit &&
                tileHasRenderReadyMidMesh(
                    tile,
                    tile.record.coord) &&
                tile.meshCacheMergeCells == state.mergeCells &&
                tile.meshCacheChildMask == state.childMask;
            const BrickCoord brickCoord{
                tile.record.coord.x,
                tile.record.coord.ring,
                tile.record.coord.z};
            const auto gpuIdentityIt =
                neighborStitchGpuDrawableIdentities.find(brickCoord);
            state.gpuDrawable =
                gpuIdentityIt !=
                    neighborStitchGpuDrawableIdentities.end() &&
                gpuIdentityIt->second.contentSerial ==
                    tile.meshCacheContentVersion &&
                gpuIdentityIt->second.cacheRevision ==
                    tile.meshCacheRevision &&
                gpuIdentityIt->second.buildVersion ==
                    tile.meshCacheBuildVersion &&
                gpuIdentityIt->second.mergeCells ==
                    tile.meshCacheMergeCells &&
                gpuIdentityIt->second.childMask ==
                    tile.meshCacheChildMask;
            if (shouldEmit &&
                (!state.tileDrawable || !state.gpuDrawable)) {
                ++m_lastMidMeshNeighborStitchPendingTiles;
            }
            neighborStitchStateByCoord.emplace(
                tile.record.coord,
                state);
        }
    }

    auto computeNeighborSignature = [&](
        const TilePayload& tile,
        const SparseClipmapTileCoord* forceDrawableCoord) -> uint64_t {
        if (!buildConfig.debugNeighborStitch) {
            return 0u;
        }
        uint64_t signature = 1469598103934665603ull;
        for (uint32_t axis = 0u; axis < 2u; ++axis) {
            signature = traceMix(signature, axis + 1u);
            const int32_t tileSpan =
                static_cast<int32_t>(
                    static_cast<uint64_t>(cellCount) *
                    static_cast<uint32_t>(
                        std::max(
                            1,
                            RoundToInt32Clamped(
                                tile.record.cellSize))));
            const int32_t plane = SaturatingAddInt32(
                axis == 0u
                    ? tile.record.originX
                    : tile.record.originZ,
                tileSpan);
            const int32_t perpendicularStart =
                axis == 0u
                ? tile.record.originZ
                : tile.record.originX;
            const int32_t perpendicularEnd =
                SaturatingAddInt32(
                    perpendicularStart,
                    tileSpan);
            std::vector<
                std::pair<
                    SparseClipmapTileCoord,
                    const NeighborStitchTileState*>>
                touching;
            touching.reserve(4u);
            for (const auto& [coord, state] :
                 neighborStitchStateByCoord) {
                if (!state.tile ||
                    state.tile == &tile ||
                    state.cellSize == 0u) {
                    continue;
                }
                const int32_t neighborPlane =
                    axis == 0u
                    ? state.tile->record.originX
                    : state.tile->record.originZ;
                if (neighborPlane != plane) {
                    continue;
                }
                const int32_t neighborStart =
                    axis == 0u
                    ? state.tile->record.originZ
                    : state.tile->record.originX;
                const int32_t neighborEnd =
                    SaturatingAddInt32(
                        neighborStart,
                        static_cast<int32_t>(
                            static_cast<uint64_t>(cellCount) *
                            state.cellSize));
                if (std::min(
                        perpendicularEnd,
                        neighborEnd) <=
                    std::max(
                        perpendicularStart,
                        neighborStart)) {
                    continue;
                }
                touching.push_back({coord, &state});
            }
            std::sort(
                touching.begin(),
                touching.end(),
                [](const auto& first, const auto& second) {
                    if (first.first.ring != second.first.ring) {
                        return first.first.ring < second.first.ring;
                    }
                    if (first.first.x != second.first.x) {
                        return first.first.x < second.first.x;
                    }
                    return first.first.z < second.first.z;
                });
            if (touching.empty()) {
                signature = traceMix(signature, UINT64_MAX);
                continue;
            }
            for (const auto& [coord, statePointer] : touching) {
                const NeighborStitchTileState& state =
                    *statePointer;
                const bool forceDrawable =
                    forceDrawableCoord &&
                    coord == *forceDrawableCoord;
                const bool prospectiveDrawable =
                    state.tileDrawable ||
                    forceDrawable ||
                    (buildConfig.debugNeighborStitchAtomicClosure &&
                     state.shouldEmit);
                signature = traceMix(
                    signature,
                    static_cast<uint32_t>(coord.x));
                signature = traceMix(
                    signature,
                    static_cast<uint32_t>(coord.ring));
                signature = traceMix(
                    signature,
                    static_cast<uint32_t>(coord.z));
                signature = traceMix(
                    signature,
                    state.tile
                        ? state.tile->meshContentVersion
                        : UINT64_MAX);
                signature = traceMix(signature, state.cellSize);
                signature = traceMix(signature, state.mergeCells);
                signature = traceMix(signature, state.childMask);
                signature = traceMix(
                    signature,
                    prospectiveDrawable ? 1u : 0u);
                signature = traceMix(
                    signature,
                    (buildConfig.debugNeighborStitchAtomicClosure
                         ? prospectiveDrawable
                         : state.gpuDrawable)
                        ? 1u
                        : 0u);
            }
        }
        const uint32_t tileCellSize =
            static_cast<uint32_t>(std::max(
                1,
                RoundToInt32Clamped(
                    tile.record.cellSize)));
        const int32_t tileSpan =
            static_cast<int32_t>(
                static_cast<uint64_t>(cellCount) *
                tileCellSize);
        const int32_t tileEndX =
            SaturatingAddInt32(
                tile.record.originX,
                tileSpan);
        const int32_t tileEndZ =
            SaturatingAddInt32(
                tile.record.originZ,
                tileSpan);
        std::vector<
            std::pair<
                SparseClipmapTileCoord,
                const NeighborStitchTileState*>>
            coarserOwners;
        for (const auto& [coord, state] :
             neighborStitchStateByCoord) {
            if (!state.tile ||
                state.tile == &tile ||
                state.cellSize <= tileCellSize) {
                continue;
            }
            const int32_t stateSpan =
                static_cast<int32_t>(
                    static_cast<uint64_t>(cellCount) *
                    state.cellSize);
            const int32_t stateEndX =
                SaturatingAddInt32(
                    state.tile->record.originX,
                    stateSpan);
            const int32_t stateEndZ =
                SaturatingAddInt32(
                    state.tile->record.originZ,
                    stateSpan);
            const bool overlapsX =
                std::min(tileEndX, stateEndX) >
                std::max(
                    tile.record.originX,
                    state.tile->record.originX);
            const bool overlapsZ =
                std::min(tileEndZ, stateEndZ) >
                std::max(
                    tile.record.originZ,
                    state.tile->record.originZ);
            const bool touchesX =
                (tileEndX == state.tile->record.originX ||
                 stateEndX == tile.record.originX) &&
                overlapsZ;
            const bool touchesZ =
                (tileEndZ == state.tile->record.originZ ||
                 stateEndZ == tile.record.originZ) &&
                overlapsX;
            if (!(overlapsX && overlapsZ) &&
                !touchesX &&
                !touchesZ) {
                continue;
            }
            coarserOwners.push_back({coord, &state});
        }
        std::sort(
            coarserOwners.begin(),
            coarserOwners.end(),
            [](const auto& first, const auto& second) {
                if (first.first.ring != second.first.ring) {
                    return first.first.ring < second.first.ring;
                }
                if (first.first.x != second.first.x) {
                    return first.first.x < second.first.x;
                }
                return first.first.z < second.first.z;
            });
        signature = traceMix(
            signature,
            static_cast<uint64_t>(
                coarserOwners.size()));
        for (const auto& [coord, statePointer] :
             coarserOwners) {
            const NeighborStitchTileState& state =
                *statePointer;
            const bool forceDrawable =
                forceDrawableCoord &&
                coord == *forceDrawableCoord;
            const bool prospectiveDrawable =
                state.tileDrawable ||
                forceDrawable ||
                (buildConfig.debugNeighborStitchAtomicClosure &&
                 state.shouldEmit);
            signature = traceMix(
                signature,
                static_cast<uint32_t>(coord.x));
            signature = traceMix(
                signature,
                static_cast<uint32_t>(coord.ring));
            signature = traceMix(
                signature,
                static_cast<uint32_t>(coord.z));
            signature = traceMix(
                signature,
                state.tile
                    ? state.tile->meshContentVersion
                    : UINT64_MAX);
            signature = traceMix(signature, state.cellSize);
            signature = traceMix(signature, state.mergeCells);
            signature = traceMix(signature, state.childMask);
            signature = traceMix(
                signature,
                prospectiveDrawable ? 1u : 0u);
            signature = traceMix(
                signature,
                (buildConfig.debugNeighborStitchAtomicClosure
                     ? prospectiveDrawable
                     : state.gpuDrawable)
                    ? 1u
                    : 0u);
        }
        return signature;
    };

    // ===== MESH-CACHE-HIT PREDICATE (factored so the pre-pass collects exactly the same
    // cache-MISS tiles the main loop would re-extract) =====
    auto computeMeshCacheHit = [&](
        const TilePayload& tile,
        uint32_t mergeCells,
        uint32_t childMask,
        uint64_t neighborSignature) -> bool
    {
        return
            tile.meshCacheValid &&
            tile.meshCacheContentVersion == tile.meshContentVersion &&
            tile.meshCacheMergeCells == mergeCells &&
            tile.meshCacheChildMask == childMask &&
            tile.meshCacheBuildVersion == midMeshBuildVersion &&
            tile.meshCacheNeighborSignature == neighborSignature &&
            tile.meshCacheOriginX == tile.record.originX &&
            tile.meshCacheOriginZ == tile.record.originZ &&
            tile.meshCacheRing == tile.record.coord.ring;
    };
    std::function<bool(
        const TilePayload&,
        std::unordered_set<
            SparseClipmapTileCoord,
            SparseClipmapTileCoordHash>&)>
        neighborClosureOwnersReadyRecursive;
    neighborClosureOwnersReadyRecursive =
        [&](const TilePayload& tile,
            std::unordered_set<
                SparseClipmapTileCoord,
                SparseClipmapTileCoordHash>& visited) {
        if (!buildConfig.debugNeighborStitchAtomicClosure) {
            return true;
        }
        if (!visited.insert(tile.record.coord).second) {
            return true;
        }
        for (uint32_t axis = 0u; axis < 2u; ++axis) {
            const int32_t tileSpan =
                static_cast<int32_t>(
                    static_cast<uint64_t>(cellCount) *
                    static_cast<uint32_t>(
                        std::max(
                            1,
                            RoundToInt32Clamped(
                                tile.record.cellSize))));
            const int32_t plane =
                axis == 0u
                ? tile.record.originX
                : tile.record.originZ;
            const int32_t perpendicularStart =
                axis == 0u
                ? tile.record.originZ
                : tile.record.originX;
            const int32_t perpendicularEnd =
                SaturatingAddInt32(
                    perpendicularStart,
                    tileSpan);
            for (const auto& [ownerCoord, ownerState] :
                 neighborStitchStateByCoord) {
                if (!ownerState.tile ||
                    ownerState.tile == &tile ||
                    !ownerState.shouldEmit ||
                    ownerState.cellSize == 0u) {
                    continue;
                }
                const int32_t ownerAxisStart =
                    axis == 0u
                    ? ownerState.tile->record.originX
                    : ownerState.tile->record.originZ;
                const int32_t ownerAxisEnd =
                    SaturatingAddInt32(
                        ownerAxisStart,
                        static_cast<int32_t>(
                            static_cast<uint64_t>(cellCount) *
                            ownerState.cellSize));
                if (ownerAxisEnd != plane) {
                    continue;
                }
                const int32_t ownerPerpendicularStart =
                    axis == 0u
                    ? ownerState.tile->record.originZ
                    : ownerState.tile->record.originX;
                const int32_t ownerPerpendicularEnd =
                    SaturatingAddInt32(
                        ownerPerpendicularStart,
                        static_cast<int32_t>(
                            static_cast<uint64_t>(cellCount) *
                            ownerState.cellSize));
                if (std::min(
                        perpendicularEnd,
                        ownerPerpendicularEnd) <=
                    std::max(
                        perpendicularStart,
                        ownerPerpendicularStart)) {
                    continue;
                }
                const uint64_t expectedSignature =
                    computeNeighborSignature(
                        *ownerState.tile,
                        nullptr);
                if (!computeMeshCacheHit(
                        *ownerState.tile,
                        ownerState.mergeCells,
                        ownerState.childMask,
                        expectedSignature)) {
                    return false;
                }
                if (!neighborClosureOwnersReadyRecursive(
                        *ownerState.tile,
                        visited)) {
                    return false;
                }
            }
        }
        return true;
    };
    auto neighborClosureOwnersReady = [&](const TilePayload& tile) {
        std::unordered_set<
            SparseClipmapTileCoord,
            SparseClipmapTileCoordHash> visited;
        visited.reserve(16u);
        return neighborClosureOwnersReadyRecursive(tile, visited);
    };
    auto childParentPublicationReady = [&](const TilePayload& child) {
        if (!childHandoffGate ||
            !finerSuppressionValid ||
            child.record.coord.ring < 0 ||
            static_cast<uint32_t>(child.record.coord.ring + 1) >=
                std::max<uint32_t>(1u, m_config.ringCount)) {
            return true;
        }
        const SparseClipmapTileCoord parentCoord{
            child.record.coord.ring + 1,
            FloorDiv2Int32(child.record.coord.x),
            FloorDiv2Int32(child.record.coord.z)
        };
        if (childHandoffParentOwners.find(parentCoord) ==
            childHandoffParentOwners.end()) {
            return true;
        }
        const int32_t baseX =
            SaturatingAddInt32(parentCoord.x, parentCoord.x);
        const int32_t baseZ =
            SaturatingAddInt32(parentCoord.z, parentCoord.z);
        const int32_t childDx = child.record.coord.x - baseX;
        const int32_t childDz = child.record.coord.z - baseZ;
        if (childDx < 0 || childDx > 1 ||
            childDz < 0 || childDz > 1) {
            return false;
        }
        const uint32_t childBit =
            1u << static_cast<uint32_t>(childDz * 2 + childDx);
        const auto maskIt =
            childHandoffMaskByParentCoord.find(parentCoord);
        const uint32_t yieldedMask =
            maskIt != childHandoffMaskByParentCoord.end()
            ? maskIt->second
            : 0u;
        if ((yieldedMask & childBit) == 0u) {
            return false;
        }
        const auto parentStateIt =
            neighborStitchStateByCoord.find(parentCoord);
        if (parentStateIt == neighborStitchStateByCoord.end() ||
            !parentStateIt->second.tile ||
            !parentStateIt->second.shouldEmit) {
            return false;
        }
        const NeighborStitchTileState& parentState =
            parentStateIt->second;
        const uint64_t expectedSignature =
            computeNeighborSignature(*parentState.tile, nullptr);
        return
            computeMeshCacheHit(
                *parentState.tile,
                parentState.mergeCells,
                parentState.childMask,
                expectedSignature) &&
            neighborClosureOwnersReady(*parentState.tile);
    };

    // ===== REGION-ELIGIBILITY PREDICATES (HYBRID) =====
    // A cache-MISS tile whose cache is still valid for the SAME location/LOD/childMask/buildVersion
    // (only the CONTENT changed = an edit) can be dirty-region spliced in the main loop instead of
    // fully re-extracted. The parallel pre-pass uses these to SKIP such tiles (leaving them for the
    // cheap region path) while still pre-extracting the genuinely-new/recentered/LOD-changed misses.
    // Frustum-on tiles are excluded (orientation cull not recoverable from the cache's frozen params).
    auto computeRegionKeysOk = [&](
        const TilePayload& tile,
        uint32_t mergeCells,
        uint32_t childMask,
        uint64_t neighborSignature) -> bool {
        return
            tile.meshCacheValid &&
            !buildConfig.frustumCull &&
            tile.meshCacheOriginX == tile.record.originX &&
            tile.meshCacheOriginZ == tile.record.originZ &&
            tile.meshCacheRing == tile.record.coord.ring &&
            tile.meshCacheMergeCells == mergeCells &&
            tile.meshCacheChildMask == childMask &&
            tile.meshCacheBuildVersion == midMeshBuildVersion &&
            tile.meshCacheNeighborSignature == neighborSignature;
    };
    // Compute the dirty-region splice rect [rx0,rx1)x[rz0,rz1) (cell units, +halo) for a tile from
    // the edit boxes. Shared by the pre-pass (to skip tiles it will splice) and the main loop (to
    // splice them) so both agree EXACTLY on which tiles take the region path. Returns:
    //   0 = no edit box intersects this tile (nothing to splice)
    //   1 = intersects but rect >= half the tile (full extract is as cheap -> NOT spliced)
    //   2 = spliceable (rect < half the tile); rx0/rx1/rz0/rz1 are written.
    auto computeRegionSpliceRect = [&](const TilePayload& tile, uint32_t cellSize, uint32_t mergeCells,
        uint32_t& rx0, uint32_t& rx1, uint32_t& rz0, uint32_t& rz1) -> int {
        const int32_t tileOX = tile.record.originX;
        const int32_t tileOZ = tile.record.originZ;
        const int64_t tileSpan = static_cast<int64_t>(cellCount) * static_cast<int64_t>(cellSize);
        int32_t dMinX = INT32_MAX, dMinZ = INT32_MAX, dMaxX = INT32_MIN, dMaxZ = INT32_MIN;
        for (const EditXzBox& b : editXzBoxes) {
            if (b.maxX < tileOX || b.minX > tileOX + tileSpan ||
                b.maxZ < tileOZ || b.minZ > tileOZ + tileSpan) {
                continue;
            }
            const int32_t lx0 = static_cast<int32_t>(std::max<int64_t>(0, (static_cast<int64_t>(b.minX) - tileOX - 1) / cellSize));
            const int32_t lx1 = static_cast<int32_t>(std::min<int64_t>(cellCount, (static_cast<int64_t>(b.maxX) - tileOX) / cellSize + 1));
            const int32_t lz0 = static_cast<int32_t>(std::max<int64_t>(0, (static_cast<int64_t>(b.minZ) - tileOZ - 1) / cellSize));
            const int32_t lz1 = static_cast<int32_t>(std::min<int64_t>(cellCount, (static_cast<int64_t>(b.maxZ) - tileOZ) / cellSize + 1));
            dMinX = std::min(dMinX, lx0); dMaxX = std::max(dMaxX, lx1);
            dMinZ = std::min(dMinZ, lz0); dMaxZ = std::max(dMaxZ, lz1);
        }
        if (!(dMaxX > dMinX && dMaxZ > dMinZ)) {
            return 0;
        }
        const uint32_t halo = mergeCells;
        rx0 = (static_cast<uint32_t>(dMinX) > halo) ? static_cast<uint32_t>(dMinX) - halo : 0u;
        rz0 = (static_cast<uint32_t>(dMinZ) > halo) ? static_cast<uint32_t>(dMinZ) - halo : 0u;
        rx1 = std::min(cellCount, static_cast<uint32_t>(dMaxX) + halo);
        rz1 = std::min(cellCount, static_cast<uint32_t>(dMaxZ) + halo);
        const bool small =
            static_cast<uint64_t>(rx1 - rx0) * (rz1 - rz0) * 2ull <
            static_cast<uint64_t>(cellCount) * cellCount;
        return small ? 2 : 1;
    };

    // ===== PARALLEL PRE-EXTRACTION PRE-PASS =====
    // On the primed-dirty incremental path, the dominant residual build cost is re-extracting
    // a handful of independent fine/near tiles SERIALLY (~3.75ms each, 4-17 per editing build).
    // Pre-extract every cache-MISS tile across worker threads BEFORE the main loop, so the loop
    // sees them as cache HITS and emits via the cheap hit path. Distinct tiles => no shared
    // writes between workers (extractTileMesh writes only its own tile). The LOD decision +
    // meshCacheHit predicate match the main loop EXACTLY (same lambdas), so the pre-pass and the
    // loop agree on which tiles are misses by construction.
    // HYBRID: the pre-pass runs even with dirtyRegionExtract on -- it pre-extracts the cache-MISS
    // tiles the region path CANNOT help (new/recenter/LOD), and skips region-eligible edited tiles
    // (below) so the cheap region splice handles them in the main loop. (Previously region-on
    // disabled the pre-pass entirely, which dropped new/recenter tiles to serial full extraction
    // and inflated the build count -- directive STEP 3.)
    if (buildConfig.parallelExtract && buildConfig.emitDirtyPayload && !m_midMeshEmittedCoords.empty()) {
        struct PreExtractTile {
            uint32_t slot;
            uint32_t cellSize;
            uint32_t mergeCells;
            uint32_t childMask;
            uint64_t neighborSignature;
            bool anyChildResident;
            bool childResident[4];
            uint32_t traceBin;
            uint32_t traceCause;
        };
        std::vector<PreExtractTile> preExtract;
        preExtract.reserve(m_tiles.size());
        // Loop D parallel-budget: cap reusable-cache (edited/LOD-stable) tiles pre-extracted in
        // parallel this build; the rest defer (main loop keeps stale faces, catchup drains them).
        uint32_t asyncPreExtractCount = 0;
        const uint32_t asyncBudgetTiles =
            (buildConfig.maxRebuildTiles != 0u) ? buildConfig.maxRebuildTiles : 8u;
        for (uint32_t tileSlot = 0; tileSlot < static_cast<uint32_t>(m_tiles.size()); ++tileSlot) {
            TilePayload& tile = m_tiles[tileSlot];
            // Same residency guard as the main loop (skip empty/uninitialized slots).
            if (tile.record.slot == UINT32_MAX ||
                tile.packedSamples.size() < sampleCount ||
                tile.record.cellSize <= 0.0f) {
                continue;
            }
            uint32_t cellSize = 0u;
            uint32_t mergeCells = 0u;
            uint32_t childMask = 0u;
            bool anyChildResident = false;
            bool childResident[4] = { false, false, false, false };
            {
                const auto lodT0 = std::chrono::steady_clock::now();
                computeTileLod(tile, cellSize, mergeCells, childMask, anyChildResident, childResident);
                lodScanMsAccum += ElapsedMs(lodT0, std::chrono::steady_clock::now());
                ++lodScanCalls;
            }
            const uint64_t neighborSignature =
                computeNeighborSignature(tile, nullptr);
            // Same cull as the main loop: a culled tile is never emitted/extracted there, so
            // it must NOT be pre-extracted here (would mark it dirty with no emission -> a
            // dangling dirty coord). tileWorldSize = cellSize * cellCount (matches the loop).
            const uint32_t tileWorldSize = cellSize * cellCount;
            if (blockCullBounds(
                    tile.record.originX,
                    tile.record.originZ,
                    tileWorldSize,
                    tileWorldSize)) {
                continue;
            }
            if (computeMeshCacheHit(
                    tile,
                    mergeCells,
                    childMask,
                    neighborSignature)) {
                continue;  // already cached -> the loop reuses it; nothing to pre-extract
            }
            // HYBRID: leave a tile for the main loop's cheap dirty-region splice ONLY if it will
            // actually be spliced -- cache valid for this location/LOD (keys ok), and the edit rect
            // is small (status 2). A too-large rect (status 1) or non-intersecting tile still gets
            // the PARALLEL full pre-pass here (skipping it would drop it to a serial full extract in
            // the main loop and inflate edit-frame cost -- the regression seen earlier).
            if (buildConfig.dirtyRegionExtract && !editXzBoxes.empty() &&
                computeRegionKeysOk(
                    tile,
                    mergeCells,
                    childMask,
                    neighborSignature)) {
                uint32_t prx0, prx1, prz0, prz1;
                if (computeRegionSpliceRect(tile, cellSize, mergeCells, prx0, prx1, prz0, prz1) == 2) {
                    continue;
                }
            }
            // Loop D: a miss tile with a reusable SAME-LOCATION cache can defer (the main loop
            // keeps drawing its stale faces under the maxRebuildMs budget = no hole). Skip
            // pre-extracting it so the budget bounds the synchronous edit-frame spike; only
            // new/recenter misses (no patch to hold) get the unbudgeted parallel pre-pass.
            if (buildConfig.asyncRemesh) {
                const bool cacheSameLocation =
                    tile.meshCacheValid &&
                    tile.meshCacheOriginX == tile.record.originX &&
                    tile.meshCacheOriginZ == tile.record.originZ &&
                    tile.meshCacheRing == tile.record.coord.ring;
                if (cacheSameLocation) {
                    // Pre-extract up to asyncBudgetTiles reusable-cache misses IN PARALLEL this
                    // build; defer the rest (the main loop force-defers same-location misses ->
                    // keeps stale faces, no hole; catchup drains over next builds in parallel).
                    if (asyncPreExtractCount >= asyncBudgetTiles) {
                        continue;
                    }
                    ++asyncPreExtractCount;
                }
            }
            const uint32_t entryTraceBin = traceDistanceBinForTile(tile, cellSize);
            uint32_t entryTraceCause = kMidMeshTraceCauseNone;
            if (traceWave) {
                MidMeshWaveTraceBin& bin = traceBins[entryTraceBin];
                const bool preCacheSameLocation =
                    tile.meshCacheValid &&
                    tile.meshCacheOriginX == tile.record.originX &&
                    tile.meshCacheOriginZ == tile.record.originZ &&
                    tile.meshCacheRing == tile.record.coord.ring;
                if (!tile.meshCacheValid) {
                    ++bin.missNew;
                    entryTraceCause = kMidMeshTraceCauseNew;
                } else if (!preCacheSameLocation) {
                    ++bin.missRecenter;
                    entryTraceCause = kMidMeshTraceCauseRecenter;
                } else if (tile.meshCacheContentVersion != tile.meshContentVersion) {
                    ++bin.missContent;
                    entryTraceCause = kMidMeshTraceCauseContent;
                } else if (tile.meshCacheMergeCells != mergeCells) {
                    ++bin.missLod;
                    entryTraceCause = kMidMeshTraceCauseLod;
                } else if (tile.meshCacheChildMask != childMask) {
                    ++bin.missChild;
                    entryTraceCause = kMidMeshTraceCauseChild;
                } else {
                    ++bin.missBuildVer;
                    entryTraceCause = kMidMeshTraceCauseBuildVer;
                }
            } else if (traceDraw) {
                const bool preCacheSameLocation =
                    tile.meshCacheValid &&
                    tile.meshCacheOriginX == tile.record.originX &&
                    tile.meshCacheOriginZ == tile.record.originZ &&
                    tile.meshCacheRing == tile.record.coord.ring;
                if (!tile.meshCacheValid) {
                    entryTraceCause = kMidMeshTraceCauseNew;
                } else if (!preCacheSameLocation) {
                    entryTraceCause = kMidMeshTraceCauseRecenter;
                } else if (tile.meshCacheContentVersion != tile.meshContentVersion) {
                    entryTraceCause = kMidMeshTraceCauseContent;
                } else if (tile.meshCacheMergeCells != mergeCells) {
                    entryTraceCause = kMidMeshTraceCauseLod;
                } else if (tile.meshCacheChildMask != childMask) {
                    entryTraceCause = kMidMeshTraceCauseChild;
                } else {
                    entryTraceCause = kMidMeshTraceCauseBuildVer;
                }
            }
            PreExtractTile entry;
            entry.slot = tileSlot;
            entry.cellSize = cellSize;
            entry.mergeCells = mergeCells;
            entry.childMask = childMask;
            entry.neighborSignature = neighborSignature;
            entry.anyChildResident = anyChildResident;
            entry.childResident[0] = childResident[0];
            entry.childResident[1] = childResident[1];
            entry.childResident[2] = childResident[2];
            entry.childResident[3] = childResident[3];
            entry.traceBin = entryTraceBin;
            entry.traceCause = entryTraceCause;
            if (traceWave) {
                ++traceBins[entry.traceBin].preExtract;
            }
            if (traceDraw) {
                const BrickCoord coord{
                    tile.record.coord.x, tile.record.coord.ring, tile.record.coord.z};
                traceDirtyCauseByCoord[coord] = entryTraceCause;
            }
            preExtract.push_back(entry);
        }
        if (!preExtract.empty()) {
            const auto preExtractT0 = std::chrono::steady_clock::now();
            preExtractTileCount += static_cast<uint32_t>(preExtract.size());
            // Extract every miss across workers. No per-build budget: parallelism bounds the
            // cost, so the floor is always fresh (no deferral on the parallel path). Each
            // worker touches distinct tiles -> only that tile's meshCache* is written. The
            // shared outSnapshot vectors are NOT touched here (extractTileMesh appends only to
            // its own local tileFaces, then moves into tile.meshCacheFaces).
            const uint32_t hw = std::max(1u, std::thread::hardware_concurrency());
            const uint32_t workerCap =
                buildConfig.preExtractMaxWorkers > 0u ? buildConfig.preExtractMaxWorkers : hw;
            const uint32_t workerCount =
                std::min(std::min(hw, workerCap), static_cast<uint32_t>(preExtract.size()));
            if (workerCount <= 1u) {
                for (const PreExtractTile& e : preExtract) {
                    TilePayload& tile = m_tiles[e.slot];
                    extractTileMesh(tile, e.mergeCells, e.childMask, e.anyChildResident,
                                    e.childResident, e.cellSize, e.neighborSignature);
                }
            } else if (buildConfig.workStealExtract) {
                // WORK-STEALING: per-tile extraction cost varies ~50x (fine near tile ~3.3ms vs
                // coarse far ~0.06ms). Contiguous count-based chunks give one worker the heavy
                // cluster (long pole), capping effective parallelism (~6.5x measured). A shared
                // atomic cursor lets idle workers grab the next tile, auto-balancing -> closer to
                // physical-core scaling. Each worker still touches only its own tile (no races).
                std::atomic<size_t> nextIndex{0};
                std::vector<std::thread> extractWorkers;
                extractWorkers.reserve(workerCount);
                for (uint32_t worker = 0u; worker < workerCount; ++worker) {
                    extractWorkers.emplace_back([this, &preExtract, &extractTileMesh, &nextIndex]() {
                        for (;;) {
                            const size_t index = nextIndex.fetch_add(1u, std::memory_order_relaxed);
                            if (index >= preExtract.size()) {
                                break;
                            }
                            const PreExtractTile& e = preExtract[index];
                            TilePayload& tile = m_tiles[e.slot];
                            extractTileMesh(tile, e.mergeCells, e.childMask, e.anyChildResident,
                                            e.childResident, e.cellSize, e.neighborSignature);
                        }
                    });
                }
                for (std::thread& w : extractWorkers) {
                    w.join();
                }
            } else {
                std::vector<std::thread> extractWorkers;
                extractWorkers.reserve(workerCount);
                for (uint32_t worker = 0u; worker < workerCount; ++worker) {
                    extractWorkers.emplace_back([this, &preExtract, &extractTileMesh, worker, workerCount]() {
                        const size_t begin =
                            (preExtract.size() * static_cast<size_t>(worker)) /
                            static_cast<size_t>(workerCount);
                        const size_t end =
                            (preExtract.size() * static_cast<size_t>(worker + 1u)) /
                            static_cast<size_t>(workerCount);
                        for (size_t index = begin; index < end; ++index) {
                            const PreExtractTile& e = preExtract[index];
                            TilePayload& tile = m_tiles[e.slot];
                            extractTileMesh(tile, e.mergeCells, e.childMask, e.anyChildResident,
                                            e.childResident, e.cellSize, e.neighborSignature);
                        }
                    });
                }
                for (std::thread& w : extractWorkers) {
                    w.join();
                }
            }
            preExtractMsAccum += ElapsedMs(preExtractT0, std::chrono::steady_clock::now());
            // CRITICAL no-hole step: a tile this pre-pass extracted now matches its cache, so
            // the main loop sees it as meshCacheHit and will NOT take its tileReEmitted path —
            // i.e. it would NOT mark the tile dirty, and its NEW faces would never upload
            // (stale GPU faces = HOLE). Explicitly mark each pre-extracted tile dirty (same
            // synthetic BrickCoord the loop's dirtyBricks uses) and clear any deferral, so the
            // loop's hit-path emission still pushes these tiles into outSnapshot.dirtyBricks.
            //
            // ONLY mark a tile whose extraction produced FACES. The main loop skips a tile with
            // empty meshCacheFaces (`if (emittedFaces.empty()) continue;`) BEFORE it reaches
            // drawBatches, so an empty-faces tile is never in emittedThisBuild — its dirty coord
            // would never intersect into dirtyBricks, never upload, never get acked, and would
            // sit in m_midMeshDirtyCoords forever. That keeps HasMidMeshDirtyPayload() true,
            // which re-fires a (now no-op) build EVERY frame (build-count explosion). An empty
            // tile has no geometry to show, so not marking it is also hole-free. This mirrors
            // the main loop's emission gate exactly.
            for (const PreExtractTile& e : preExtract) {
                const TilePayload& tile = m_tiles[e.slot];
                if (tile.meshCacheFaces.empty()) {
                    continue;
                }
                const BrickCoord coord{
                    tile.record.coord.x, tile.record.coord.ring, tile.record.coord.z};
                if (!suppressDirtyRedrawForTile(tile, e.cellSize)) {
                    m_midMeshDirtyCoords.insert(coord);
                }
                m_midMeshTileDeferredSince.erase(coord);
            }
        }
    }

    for (uint32_t tileSlot = 0; tileSlot < static_cast<uint32_t>(m_tiles.size()); ++tileSlot) {
        if (emittedTiles >= effectiveMaxTiles) {
            break;
        }
        TilePayload& tile = m_tiles[tileSlot];
        if (tile.record.slot == UINT32_MAX ||
            tile.packedSamples.size() < sampleCount ||
            tile.record.cellSize <= 0.0f) {
            continue;
        }

        uint32_t cellSize = 0u;
        uint32_t mergeCells = 0u;
        uint32_t childMask = 0u;
        bool anyChildResident = false;
        bool childResident[4] = { false, false, false, false };
        {
            const auto lodT0 = std::chrono::steady_clock::now();
            computeTileLod(tile, cellSize, mergeCells, childMask, anyChildResident, childResident);
            lodScanMsAccum += ElapsedMs(lodT0, std::chrono::steady_clock::now());
            ++lodScanCalls;
        }
        const uint64_t neighborSignature =
            computeNeighborSignature(tile, nullptr);
        const uint32_t tileWorldSize = cellSize * cellCount;
        const uint32_t traceBin = traceDistanceBinForTile(tile, cellSize);
        if (traceWave) {
            MidMeshWaveTraceBin& bin = traceBins[traceBin];
            ++bin.resident;
            if (mergeCells > 1u) {
                ++bin.lodMerged;
            }
            if (anyChildResident || childMask != 0u) {
                ++bin.childSuppressed;
            }
        }
        if (blockCullBounds(
                tile.record.originX,
                tile.record.originZ,
                tileWorldSize,
                tileWorldSize)) {
            if (traceWave) {
                ++traceBins[traceBin].culled;
            }
            continue;
        }

        // ===== INCREMENTAL MID-MESH: per-tile face cache =====
        // Reuse this tile's previously emitted faces unless something that affects
        // them changed: content (edit/stream/regen bump meshContentVersion), the
        // camera-distance LOD (mergeCells), finer-ring child residency (childMask),
        // the build config, or the tile slot being re-centered to a new coord. A hit
        // skips the expensive per-cell emission below - so only changed tiles cost
        // anything, instead of rebuilding the whole ~1.5M-face monolith every frame.
        // (The per-tile face vector now lives inside extractTileMesh; this scope only
        // carries the budget flag + the re-emit marker the caller bookkeeping reads.)
        bool faceBudgetOk = true;
        bool tileReEmitted = false;  // P1.5: this tile re-extracted (faces changed) this build
        // childMask + the cache-hit predicate now come from computeTileLod/computeMeshCacheHit
        // (the SAME lambdas the parallel pre-pass uses), so the pre-pass and this loop agree on
        // every tile's miss/hit status by construction.
        const bool meshCacheHit = computeMeshCacheHit(
            tile,
            mergeCells,
            childMask,
            neighborSignature);
        // A tile whose cached faces are for the SAME world location (origin/ring) but a
        // stale content/LOD key can safely reuse those faces for one more frame — the
        // mesh is just briefly behind. A re-centered/new tile cannot (its cache is for a
        // different location), so it must rebuild or be skipped (brief frontier hole).
        const bool cacheSameLocation =
            tile.meshCacheValid &&
            tile.meshCacheOriginX == tile.record.originX &&
            tile.meshCacheOriginZ == tile.record.originZ &&
            tile.meshCacheRing == tile.record.coord.ring;
        // Over budget when this build has spent its re-extraction tile OR time budget.
        // Time-based bounds the actual cost (a fine near tile costs ~3-5ms, a coarse far
        // tile ~0.1ms, so a tile count is a poor cost proxy).
        const bool overRebuildBudget =
            (maxRebuildTiles != 0u && rebuiltThisBuild >= maxRebuildTiles) ||
            (buildConfig.maxRebuildMs > 0.0f &&
             extractMsAccum >= static_cast<double>(buildConfig.maxRebuildMs));
        uint32_t traceMissCause = kMidMeshTraceCauseNone;
        if (!meshCacheHit) {
            // Categorize the miss by FIRST-priority cause (so we know what drives churn).
            if (!tile.meshCacheValid) {
                ++missNew;
                if (traceWave) { ++traceBins[traceBin].missNew; }
                traceMissCause = kMidMeshTraceCauseNew;
            } else if (!cacheSameLocation) {
                ++missRecenter;
                if (traceWave) { ++traceBins[traceBin].missRecenter; }
                traceMissCause = kMidMeshTraceCauseRecenter;
            } else if (tile.meshCacheContentVersion != tile.meshContentVersion) {
                ++missContent;
                if (traceWave) { ++traceBins[traceBin].missContent; }
                traceMissCause = kMidMeshTraceCauseContent;
            } else if (tile.meshCacheMergeCells != mergeCells) {
                ++missLod;
                if (traceWave) { ++traceBins[traceBin].missLod; }
                traceMissCause = kMidMeshTraceCauseLod;
            } else if (tile.meshCacheChildMask != childMask) {
                ++missChild;
                if (traceWave) { ++traceBins[traceBin].missChild; }
                traceMissCause = kMidMeshTraceCauseChild;
            } else {
                ++missBuildVer;
                if (traceWave) { ++traceBins[traceBin].missBuildVer; }
                traceMissCause = kMidMeshTraceCauseBuildVer;
            }
        }
        if (meshCacheHit) {
            // Reuse the persistent cached faces directly (emittedFaces below references
            // tile.meshCacheFaces) - do NOT copy them into a local vector. The dirty path
            // never assembles a global face vector, so copying ~4600 faces here per cached
            // tile, every build, was pure waste (the residual build spike).
        } else if ((overRebuildBudget || buildConfig.asyncRemesh) && cacheSameLocation) {
            // Loop D: with asyncRemesh, the parallel pre-pass already extracted up to the
            // per-build budget of reusable-cache misses (they are cache HITS here now); any
            // remaining same-location miss is DEFERRED rather than serially re-extracted (the
            // serial path was the measured regression). It keeps drawing its stale faces (no
            // hole) and the catchup drains it over subsequent builds in parallel.
            // NO-HOLE deferral: over the per-build budget AND this tile has a same-location
            // cached version -> keep drawing its stale faces (emittedFaces references them)
            // and defer the expensive re-emit to a later build. The floor never disappears;
            // it is at most one edit/LOD step behind for a few frames. Re-fired via
            // LastMidMeshDeferredTiles until caught up.
            ++m_lastMidMeshDeferredTiles;
            if (traceWave) {
                ++traceBins[traceBin].deferred;
            }
            // Track how long this tile has been drawing stale faces (stale age / edit lag).
            {
                const BrickCoord deferCoord{
                    tile.record.coord.x, tile.record.coord.ring, tile.record.coord.z};
                m_midMeshTileDeferredSince.emplace(deferCoord, m_midMeshBuildCounter);
            }
        } else {
            // Either under budget, OR a NEW tile with no reusable cache. A new tile must
            // NOT be deferred (skipping it would punch a hole - there is no old patch to
            // hold), so extract it immediately even if over budget. Only tiles that already
            // have a drawable version are budget-deferred (the branch above).
        ++rebuiltThisBuild;
        tileReEmitted = true;
        if (traceWave) {
            ++traceBins[traceBin].reExtract;
        }
        // This tile is re-extracting now: it is no longer pending/stale.
        {
            const BrickCoord reExtractCoord{
                tile.record.coord.x, tile.record.coord.ring, tile.record.coord.z};
            m_midMeshTileDeferredSince.erase(reExtractCoord);
        }
        const auto extractStart = std::chrono::steady_clock::now();
        bool didRegionExtract = false;
        // Loop 2C: dirty-region extraction. If only a small edit footprint changed and the tile's
        // cached faces are still valid for the SAME location/LOD/childMask, re-mesh just the dirty
        // cell rectangle (+1-block halo) and splice it over the unchanged cached faces, instead of
        // re-meshing all ~cellCount^2 blocks. A multiset validator (gated) compares to a full
        // re-extract and disables on any mismatch -> never ships a hole.
        // The extracted face SET is camera-cull-dependent (blockCullBounds skips culled cells at
        // emit, line ~7136), and the cache FREEZES the build-time cull (computeMeshCacheHit does
        // NOT re-check cull, so a moved camera reuses frozen-cull faces for the whole tile). A
        // region splice keeps frozen-cull cache faces OUTSIDE the rect, so to stay self-consistent
        // it must re-extract INSIDE the rect with the SAME frozen cull basis (the tile's cached
        // cull params), NOT the current camera -- otherwise the two cull bases disagree for any
        // out-of-rect cell whose cull flipped (the observed EXTRA-faces/missing=0 mismatch at
        // margin x border corners). The region extract + validator reference both override cull to
        // tile.meshCacheCull* below, so the spliced tile is bit-exact to a full extract done with
        // its own frozen cull -- which is exactly the face set production reuses for a cache HIT.
        // Frustum cull (camera ORIENTATION) is not recoverable from stored params, so the region
        // path requires it off (it is default-off); frustum-on tiles fall back to full extraction.
        const bool drrKeysOk = computeRegionKeysOk(
            tile,
            mergeCells,
            childMask,
            neighborSignature);
        if (buildConfig.dirtyRegionExtract && !drrKeysOk) {
            // frustum-on tiles can't use the region path (orientation cull not recoverable from
            // stored params); count them separately from true key changes (new/recenter/lod).
            if (tile.meshCacheValid && buildConfig.frustumCull) { ++drrCullMiss; }
            else { ++drrKeyMismatch; }
        } else if (buildConfig.dirtyRegionExtract && editXzBoxes.empty()) {
            ++drrNoEditBox;
        }
        if (buildConfig.dirtyRegionExtract && drrKeysOk && !editXzBoxes.empty()) {
            const int32_t tileOX = tile.record.originX;
            const int32_t tileOZ = tile.record.originZ;
            // Shared rect computation (identical to the pre-pass skip decision). Status:
            // 0 = no intersect, 1 = too large (full path), 2 = spliceable.
            uint32_t rx0 = 0u, rx1 = 0u, rz0 = 0u, rz1 = 0u;
            const int regionStatus = computeRegionSpliceRect(tile, cellSize, mergeCells, rx0, rx1, rz0, rz1);
            if (regionStatus == 0) { ++drrNoIntersect; }
            else if (regionStatus == 1) { ++drrTooLarge; }
            if (regionStatus == 2) {
                // Informational only: does the (bit-exact-validated) spliced rect touch a tile border?
                if (!(rx0 > 0u && rz0 > 0u && rx1 < cellCount && rz1 < cellCount)) { ++drrBoundary; }
                    std::vector<SparseSurfaceFace> regionFaces;
                    // Scan ONE block below the splice rect on each axis: faces are emitted at a
                    // block's +edge (forward risers at worldX+width / worldZ+depth), so the block
                    // just below the rect emits the riser ENTERING the rect's low edge. Scanning it
                    // (then clipping the region OUTPUT to the rect) makes the rect a clean partition:
                    // cached-outside-rect + region-inside-rect == full re-extract (rect blocks are
                    // edited; the 1-block scan margin is unchanged halo so its kept faces are exact).
                    emRegionX0 = (rx0 > 0u) ? rx0 - 1u : 0u;
                    emRegionZ0 = (rz0 > 0u) ? rz0 - 1u : 0u;
                    emRegionX1 = rx1; emRegionZ1 = rz1;
                    emRegionOut = &regionFaces;
                    // FROZEN-CULL OVERRIDE: re-extract the in-rect region against the tile's CACHED
                    // cull basis (the camera the kept out-of-rect faces were frozen at), not the
                    // current camera. When the camera hasn't moved this is a no-op; when it has,
                    // it keeps the whole spliced tile cull-consistent (no mixed-basis stale faces).
                    // Restored before the next tile / any full-extract fallback (single-threaded).
                    const bool savedCullEnabled = effCullDistanceEnabled;
                    const float savedCullCamX = effCullCameraX, savedCullCamZ = effCullCameraZ;
                    const float savedCullMinD = effCullMinDistance, savedCullMaxD = effCullMaxDistance;
                    const float savedCullPad = effCullPadding;
                    effCullDistanceEnabled = tile.meshCacheCullDistanceEnabled;
                    effCullCameraX = tile.meshCacheCullCameraX;
                    effCullCameraZ = tile.meshCacheCullCameraZ;
                    effCullMinDistance = tile.meshCacheCullMinDistance;
                    effCullMaxDistance = tile.meshCacheCullMaxDistance;
                    effCullPadding = tile.meshCacheCullPadding;
                    const auto drrRegionT0 = std::chrono::steady_clock::now();
                    faceBudgetOk = extractTileMesh(
                        tile,
                        mergeCells,
                        childMask,
                        anyChildResident,
                        childResident,
                        cellSize,
                        neighborSignature);
                    drrRegionTimeMs += std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - drrRegionT0).count();
                    emRegionOut = nullptr;
                    emRegionX0 = 0; emRegionX1 = cellCount; emRegionZ0 = 0; emRegionZ1 = cellCount;
                    if (faceBudgetOk) {
                        const int32_t rwx0 = tileOX + static_cast<int32_t>(rx0 * cellSize);
                        const int32_t rwz0 = tileOZ + static_cast<int32_t>(rz0 * cellSize);
                        // Upper bound is EXCLUSIVE for an interior edge (a forward riser at rwx1 is
                        // owned by the unchanged halo block beyond, kept from cache to avoid a dup),
                        // but INCLUSIVE at a true tile border (rx1==cellCount): the border SKIRT sits
                        // at worldX==cellWorld(cellCount) and there is no halo block beyond it, so an
                        // edited border cell's skirt must be re-meshed, not kept stale.
                        const int32_t rwx1 = tileOX + static_cast<int32_t>(rx1 * cellSize) +
                            ((rx1 == cellCount) ? 1 : 0);
                        const int32_t rwz1 = tileOZ + static_cast<int32_t>(rz1 * cellSize) +
                            ((rz1 == cellCount) ? 1 : 0);
                        std::vector<SparseSurfaceFace> merged;
                        merged.reserve(tile.meshCacheFaces.size() + regionFaces.size());
                        for (const SparseSurfaceFace& f : tile.meshCacheFaces) {
                            if (f.worldX >= rwx0 && f.worldX < rwx1 && f.worldZ >= rwz0 && f.worldZ < rwz1) {
                                continue;  // inside the re-meshed region -> region emits the fresh version
                            }
                            merged.push_back(f);
                        }
                        // Clip region faces to the splice rect [rwx0,rwx1)x[rwz0,rwz1): the
                        // scan margin (one block below) emits faces below the rect that the cache
                        // already owns; keeping only in-rect region faces makes the partition exact.
                        for (const SparseSurfaceFace& f : regionFaces) {
                            if (f.worldX >= rwx0 && f.worldX < rwx1 && f.worldZ >= rwz0 && f.worldZ < rwz1) {
                                merged.push_back(f);
                            }
                        }
                        if (buildConfig.dirtyRegionExtractValidate) {
                            std::vector<SparseSurfaceFace> fullRef;
                            emRegionX0 = 0; emRegionX1 = cellCount; emRegionZ0 = 0; emRegionZ1 = cellCount;
                            emRegionOut = &fullRef;
                            const auto drrFullRefT0 = std::chrono::steady_clock::now();
                            extractTileMesh(
                                tile,
                                mergeCells,
                                childMask,
                                anyChildResident,
                                childResident,
                                cellSize,
                                neighborSignature);
                            drrFullRefTimeMs += std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - drrFullRefT0).count();
                            emRegionOut = nullptr;
                            auto faceLess = [](const SparseSurfaceFace& a, const SparseSurfaceFace& b) {
                                return std::memcmp(&a, &b, sizeof(SparseSurfaceFace)) < 0;
                            };
                            std::vector<SparseSurfaceFace> ms = merged, fs = fullRef;
                            std::sort(ms.begin(), ms.end(), faceLess);
                            std::sort(fs.begin(), fs.end(), faceLess);
                            const bool equal = ms.size() == fs.size() &&
                                std::memcmp(ms.data(), fs.data(), ms.size() * sizeof(SparseSurfaceFace)) == 0;
                            if (!equal) {
                                spdlog::error(
                                    "MIDMESH_DIRTYREGION_MISMATCH frame={} slot={} ring={} merged={} full={} "
                                    "rect cell=[{},{})x[{},{}) world=[{},{})x[{},{}) cellCount={} cellSize={} mergeCells={} tileO=({},{})",
                                    m_lastStatsFrame, tile.record.slot, tile.record.coord.ring,
                                    merged.size(), fullRef.size(), rx0, rx1, rz0, rz1,
                                    rwx0, rwx1, rwz0, rwz1, cellCount, cellSize, mergeCells, tileOX, tileOZ);
                                spdlog::error(
                                    "  cull cache[en={} cam=({:.1f},{:.1f}) min={:.1f} max={:.1f} pad={:.1f}] "
                                    "build[en={} cam=({:.1f},{:.1f}) min={:.1f} max={:.1f} pad={:.1f}] eff[en={} cam=({:.1f},{:.1f}) min={:.1f} max={:.1f} pad={:.1f}] anyChild={} childMask={}",
                                    tile.meshCacheCullDistanceEnabled, tile.meshCacheCullCameraX, tile.meshCacheCullCameraZ,
                                    tile.meshCacheCullMinDistance, tile.meshCacheCullMaxDistance, tile.meshCacheCullPadding,
                                    buildConfig.distanceCull, buildConfig.cameraX, buildConfig.cameraZ, minDistance, maxDistance, cullPadding,
                                    effCullDistanceEnabled, effCullCameraX, effCullCameraZ, effCullMinDistance, effCullMaxDistance, effCullPadding,
                                    anyChildResident ? 1 : 0, childMask);
                                // Symmetric multiset difference (ms,fs are sorted copies). "extra" =
                                // in merged not full (dup/wrong-retain); "missing" = in full not merged.
                                static const char* kDirName[6] = {"NegX","PosX","NegY","PosY","NegZ","PosZ"};
                                std::vector<SparseSurfaceFace> extra, missing;
                                std::set_difference(ms.begin(), ms.end(), fs.begin(), fs.end(),
                                    std::back_inserter(extra), faceLess);
                                std::set_difference(fs.begin(), fs.end(), ms.begin(), ms.end(),
                                    std::back_inserter(missing), faceLess);
                                auto dumpFace = [&](const char* kind, const SparseSurfaceFace& f) {
                                    const uint32_t dir = SparseSurfacePayloadDirection(f.payload);
                                    const int32_t cx = (f.worldX - tileOX);
                                    const int32_t cz = (f.worldZ - tileOZ);
                                    const int32_t cellX = (cellSize > 0) ? cx / cellSize : -1;
                                    const int32_t cellZ = (cellSize > 0) ? cz / cellSize : -1;
                                    const bool inRect = (f.worldX >= rwx0 && f.worldX < rwx1 &&
                                                         f.worldZ >= rwz0 && f.worldZ < rwz1);
                                    const bool loBX = (cellX <= 0), hiBX = (cellX >= static_cast<int32_t>(cellCount) - 1);
                                    const bool loBZ = (cellZ <= 0), hiBZ = (cellZ >= static_cast<int32_t>(cellCount) - 1);
                                    // Does full-extract SKIP this cell as edit-footprint? (cellWorldX/Z = tileO + idx*cs)
                                    // Diagnostic uses the permissive (XZ-only) band.
                                    const int32_t cwx0 = tileOX + cellX * cellSize, cwx1 = tileOX + (cellX + 1) * cellSize;
                                    const int32_t cwz0 = tileOZ + cellZ * cellSize, cwz1 = tileOZ + (cellZ + 1) * cellSize;
                                    const bool inFoot = cellInEditFootprint(
                                        cwx0, cwz0, cwx1, cwz1,
                                        std::numeric_limits<int32_t>::min() / 2,
                                        std::numeric_limits<int32_t>::max() / 2);
                                    spdlog::error(
                                        "  {} dir={} w({},{},{}) wh={}x{} vox={} cell=({},{}) inRect={} inFoot={} "
                                        "edge[loX={} hiX={} loZ={} hiZ={}] corner={}",
                                        kind, kDirName[dir & 7u], f.worldX, f.worldY, f.worldZ,
                                        SparseSurfacePayloadWidth(f.payload), SparseSurfacePayloadHeight(f.payload),
                                        SparseSurfacePayloadVoxel(f.payload), cellX, cellZ, inRect ? 1 : 0, inFoot ? 1 : 0,
                                        loBX ? 1 : 0, hiBX ? 1 : 0, loBZ ? 1 : 0, hiBZ ? 1 : 0,
                                        ((loBX || hiBX) && (loBZ || hiBZ)) ? 1 : 0);
                                };
                                const size_t cap = 24;
                                spdlog::error("  extra={} missing={} (dumping up to {} each)", extra.size(), missing.size(), cap);
                                for (size_t i = 0; i < extra.size() && i < cap; ++i) dumpFace("EXTRA", extra[i]);
                                for (size_t i = 0; i < missing.size() && i < cap; ++i) dumpFace("MISSING", missing[i]);
                                merged = std::move(fullRef);  // safe fallback: ship the exact full mesh
                            }
                        }
                        tile.meshCacheDirectionMask = BuildSparseSurfaceDirectionMask(merged);
                        ComputeSparseSurfaceFaceBounds(
                            merged.data(), static_cast<uint32_t>(merged.size()),
                            &tile.meshCacheMinX, &tile.meshCacheMinY, &tile.meshCacheMinZ,
                            &tile.meshCacheMaxX, &tile.meshCacheMaxY, &tile.meshCacheMaxZ);
                        tile.meshCacheFaces = std::move(merged);
                        ++tile.meshCacheRevision;
                        tile.meshCacheContentVersion = tile.meshContentVersion;
                        tile.meshCacheMergeCells = mergeCells;
                        tile.meshCacheChildMask = childMask;
                        tile.meshCacheBuildVersion = midMeshBuildVersion;
                        tile.meshCacheNeighborSignature =
                            neighborSignature;
                        tile.meshCacheOriginX = tile.record.originX;
                        tile.meshCacheOriginZ = tile.record.originZ;
                        tile.meshCacheRing = tile.record.coord.ring;
                        tile.meshCacheValid = true;
                        // Faces were extracted against the FROZEN cull basis (the override above),
                        // so the cache's cull params stay the frozen ones (already these values) --
                        // NOT the current build's. Writing current params here would desync the
                        // cull mask from the actually-emitted faces. Re-assert the frozen values
                        // explicitly for clarity (they equal the pre-existing cached params).
                        tile.meshCacheCullDistanceEnabled = effCullDistanceEnabled;
                        tile.meshCacheCullFrustumEnabled =
                            buildConfig.frustumCull;
                        tile.meshCacheCullCameraX = effCullCameraX;
                        tile.meshCacheCullCameraZ = effCullCameraZ;
                        tile.meshCacheCullMinDistance = effCullMinDistance;
                        tile.meshCacheCullMaxDistance = effCullMaxDistance;
                        tile.meshCacheCullPadding = effCullPadding;
                        didRegionExtract = true;
                        ++drrUsed;
                    }
                    // Restore the build-default cull basis (covers both faceBudgetOk paths) before
                    // any full-extract fallback or the next tile -> the pre-pass/main loop only
                    // ever see build defaults outside this region splice.
                    effCullDistanceEnabled = savedCullEnabled;
                    effCullCameraX = savedCullCamX;
                    effCullCameraZ = savedCullCamZ;
                    effCullMinDistance = savedCullMinD;
                    effCullMaxDistance = savedCullMaxD;
                    effCullPadding = savedCullPad;
                }
        }
        if (!didRegionExtract) {
            faceBudgetOk = extractTileMesh(
                tile,
                mergeCells,
                childMask,
                anyChildResident,
                childResident,
                cellSize,
                neighborSignature);
        }
        const double drrThisMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - extractStart).count();
        extractMsAccum += drrThisMs;
        if (buildConfig.dirtyRegionExtract) {
            if (didRegionExtract) drrUsedMs += drrThisMs; else drrFullMs += drrThisMs;
        }
        } // end cache-miss emission (meshCacheHit ? reuse : emit)

        if (!faceBudgetOk) {
            return false;
        }
        if (childHeldByCoarserParent(tile) ||
            !childParentPublicationReady(tile)) {
            // Build/cache this child above, but do not publish it until the parent has a
            // matching ready-handoff mask. The deferred count re-fires the builder so the
            // next frame can atomically dirty-upload the parent yield + child draw.
            const BrickCoord heldCoord{
                tile.record.coord.x,
                tile.record.coord.ring,
                tile.record.coord.z
            };
            if (buildConfig.debugPublicationContract) {
                m_lastMidMeshHeldChildCoords.push_back(heldCoord);
            }
            const bool hadPendingDirty =
                m_midMeshDirtyCoords.erase(heldCoord) > 0u;
            const bool childReadyNow =
                tileHasRenderReadyMidMesh(tile, tile.record.coord);
            const bool childHasPendingCpuMesh =
                tileReEmitted ||
                hadPendingDirty;
            if (childReadyNow && childHasPendingCpuMesh &&
                m_midMeshHeldChildCatchupCoords.insert(heldCoord).second) {
                ++m_lastMidMeshDeferredTiles;
                if (traceWave) {
                    ++traceBins[traceBin].deferred;
                }
            }
            continue;
        }
        // emittedFaces references the tile's PERSISTENT cached faces (valid in every
        // non-continue branch above: cache-hit/deferred leave it as-is, re-emit moved the
        // fresh faces in). No per-tile copy. drawBatch.faces points at the same storage.
        const std::vector<SparseSurfaceFace>& emittedFaces = tile.meshCacheFaces;
        if (emittedFaces.empty()) {
            continue;
        }

        const BrickCoord coord{
            tile.record.coord.x,
            tile.record.coord.ring,
            tile.record.coord.z
        };
        m_midMeshHeldChildCatchupCoords.erase(coord);
        const bool knownToGpu =
            m_midMeshEmittedCoords.find(coord) != m_midMeshEmittedCoords.end();
        const bool dirtyUploadCandidate =
            buildConfig.emitDirtyPayload && (tileReEmitted || !knownToGpu);
        const bool dirtyAlreadyPending =
            buildConfig.emitDirtyPayload &&
            m_midMeshDirtyCoords.find(coord) != m_midMeshDirtyCoords.end();
        const bool neighborClosureHeld =
            buildConfig.emitDirtyPayload &&
            buildConfig.debugNeighborStitchAtomicClosure &&
            (dirtyUploadCandidate || dirtyAlreadyPending) &&
            !neighborClosureOwnersReady(tile);
        if (neighborClosureHeld) {
            ++m_lastMidMeshDeferredTiles;
            if (traceWave) {
                ++traceBins[traceBin].deferred;
            }
            if (!knownToGpu) {
                m_midMeshDirtyCoords.erase(coord);
                continue;
            }
            neighborClosureSuppressedDirtyCoords.insert(coord);
        }
        const bool tileVisibleForMidPublish =
            buildConfig.suppressVisibleDirtyUpload &&
            (dirtyUploadCandidate || dirtyAlreadyPending) &&
            tileVisibleInCameraView(tile, cellSize);
        const bool visibleNewUploadSuppressed =
            buildConfig.suppressVisibleNewUpload &&
            buildConfig.emitDirtyPayload &&
            !m_midMeshEmittedCoords.empty() &&
            !knownToGpu &&
            dirtyUploadCandidate &&
            tileVisibleForMidPublish;
        if (visibleNewUploadSuppressed) {
            ++visibleSuppressedNewUploads;
            if (buildConfig.debugPublicationContract) {
                m_lastMidMeshVisibleSuppressedNewCoords.push_back(coord);
            }
            if (traceWave) {
                ++traceBins[traceBin].deferred;
            }
            continue;
        }
        if (traceWave) {
            traceCurrentBins[coord] = traceBin;
        }
        const uint32_t firstFace = static_cast<uint32_t>(outSnapshot.faces.size());
        const uint32_t faceCount = static_cast<uint32_t>(emittedFaces.size());
        if (traceWave) {
            MidMeshWaveTraceBin& bin = traceBins[traceBin];
            ++bin.emitted;
            bin.faces += faceCount;
        }
        if (!skipFullAssembly) {
            // Full path: concatenate every tile's faces for StageSnapshot. Skipped on
            // primed dirty builds (drawBatch.faces points at the persistent cache instead).
            const auto assemblyStart = std::chrono::steady_clock::now();
            outSnapshot.faces.insert(outSnapshot.faces.end(), emittedFaces.begin(), emittedFaces.end());
            assemblyMsAccum +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - assemblyStart).count();
        }
        // Reuse the mask + AABB cached when these faces were last extracted (above, or a
        // prior build). emittedFaces is unchanged since then, so they are still exact.
        const uint32_t directionMask = tile.meshCacheDirectionMask;
        if (traceDraw) {
            MidMeshDrawTraceEntry entry;
            entry.coord = coord;
            entry.bin = traceBin;
            entry.signature = drawTraceSignature(tile, faceCount, directionMask);
            entry.faceCount = faceCount;
            entry.mergeCells = tile.meshCacheMergeCells;
            entry.childMask = tile.meshCacheChildMask;
            entry.directionMask = directionMask;
            traceDrawEntries.push_back(entry);
        }

        const bool visibleDirtyUploadSuppressed =
            knownToGpu &&
            tileVisibleForMidPublish;
        if (visibleDirtyUploadSuppressed) {
            ++visibleSuppressedDirtyUploads;
            visibleSuppressedDirtyCoords.insert(coord);
            if (buildConfig.debugPublicationContract) {
                m_lastMidMeshVisibleSuppressedDirtyCoords.push_back(coord);
            }
        }
        const bool dirtyUploadSuppressed =
            dirtyUploadCandidate && suppressDirtyRedrawForTile(tile, cellSize);
        const bool dirtyUploadsThisBuild =
            dirtyUploadCandidate &&
            !dirtyUploadSuppressed &&
            !visibleDirtyUploadSuppressed &&
            !neighborClosureHeld;
        const bool debugMarkWavePixel =
            buildConfig.debugWavePixelMode != 0u &&
            dirtyUploadsThisBuild &&
            (buildConfig.debugWavePixelMode >= 2u || (!tileReEmitted && !knownToGpu));
        uint32_t recordFlags =
            SparseSurfacePackRecordFlags(kSparseSurfaceRangeValid, directionMask);
        if (debugMarkWavePixel) {
            recordFlags |= kSparseSurfaceDebugWavePixel;
        }

        SparseSurfaceBrickRange range;
        range.coord = coord;
        range.firstFace = firstFace;
        range.faceCount = faceCount;
        range.flags = recordFlags;
        outSnapshot.brickFaceCounts.push_back({coord, faceCount});

        SparseSurfaceRecord record;
        record.coord = coord;
        record.firstFace = firstFace;
        record.faceCount = faceCount;
        record.flags = range.flags;
        record.generation = debugMarkWavePixel ? m_lastStatsFrame : m_heightDirtySerial;
        record.minX = tile.meshCacheMinX;
        record.minY = tile.meshCacheMinY;
        record.minZ = tile.meshCacheMinZ;
        record.maxX = tile.meshCacheMaxX;
        record.maxY = tile.meshCacheMaxY;
        record.maxZ = tile.meshCacheMaxZ;
        outSnapshot.surfaceRecords.push_back(record);

        SparseSurfaceDrawArgs args;
        args.indexCountPerInstance = faceCount * 6u;
        args.instanceCount = 1u;
        args.startIndexLocation = firstFace * 6u;
        args.baseVertexLocation = 0;
        args.startInstanceLocation = 0u;
        outSnapshot.drawArgs.push_back(args);

        SparseSurfaceDrawBatch batch;
        batch.coord = coord;
        batch.firstFace = firstFace;
        batch.faceCount = faceCount;
        // P1.5: point at this tile's PERSISTENT cached faces (valid until the next build /
        // tile mutation) so StageDirtyPayloadSnapshot can upload just this tile.
        batch.faces = tile.meshCacheFaces.data();
        outSnapshot.drawBatches.push_back(batch);
        if (buildConfig.emitDirtyPayload) {
            // Dirty if the tile re-extracted (faces changed) or is new to the GPU (not in
            // the previous build's emitted set). Accumulates until a successful upload
            // calls AckMidMeshDirtyUpload(); retry-safe across throttled/failed frames.
            if (dirtyUploadCandidate) {
                if (!dirtyUploadSuppressed) {
                    m_midMeshDirtyCoords.insert(coord);
                    if (traceDraw) {
                        traceDirtyCauseByCoord[coord] =
                            tileReEmitted ? traceMissCause : kMidMeshTraceCauseGpuNew;
                    }
                }
            }
        }
        ++emittedTiles;
    }

    // Nothing emitted -> no snapshot. Keyed on drawBatches (one per non-empty tile) so a
    // primed dirty build with skipped face assembly (empty faces) still succeeds.
    if (outSnapshot.drawBatches.empty()) {
        return false;
    }

    outSnapshot.rangeCount = static_cast<uint32_t>(outSnapshot.drawArgs.size());
    outSnapshot.visibleBricks = outSnapshot.rangeCount;
    outSnapshot.visibleFaceCount = static_cast<uint32_t>(outSnapshot.faces.size());
    outSnapshot.candidateBricks = outSnapshot.rangeCount;
    outSnapshot.drawCommandCount = static_cast<uint32_t>(outSnapshot.drawArgs.size());
    outSnapshot.serial = m_heightDirtySerial;
    outSnapshot.rangeTableCapacity = NextPowerOfTwo(std::max(1u, outSnapshot.rangeCount * 2u));
    outSnapshot.ranges.resize(outSnapshot.rangeTableCapacity);
    const uint32_t mask = outSnapshot.rangeTableCapacity - 1u;
    for (size_t i = 0; i < outSnapshot.surfaceRecords.size(); ++i) {
        SparseSurfaceBrickRange range;
        range.coord = outSnapshot.surfaceRecords[i].coord;
        range.firstFace = outSnapshot.surfaceRecords[i].firstFace;
        range.faceCount = outSnapshot.surfaceRecords[i].faceCount;
        range.flags = outSnapshot.surfaceRecords[i].flags;
        uint32_t slot = HashBrickCoord32(range.coord) & mask;
        for (uint32_t probe = 0; probe < outSnapshot.rangeTableCapacity; ++probe) {
            SparseSurfaceBrickRange& entry = outSnapshot.ranges[slot];
            if (entry.flags == 0u) {
                entry = range;
                break;
            }
            slot = (slot + 1u) & mask;
        }
    }

    if (buildConfig.emitDirtyPayload) {
        // Derive this build's emitted coords from the per-tile draw batches; removed =
        // previously-emitted minus now-emitted (evicted / re-centered tiles). dirty =
        // accumulated dirty set intersected with still-emitted tiles. The faces pointers
        // in drawBatches let StageDirtyPayloadSnapshot upload only these.
        std::unordered_set<BrickCoord, BrickCoordHash> emittedThisBuild;
        emittedThisBuild.reserve(outSnapshot.drawBatches.size());
        for (const SparseSurfaceDrawBatch& batch : outSnapshot.drawBatches) {
            emittedThisBuild.insert(batch.coord);
        }
        outSnapshot.removedBricks.clear();
        for (const BrickCoord& prev : m_midMeshEmittedCoords) {
            if (emittedThisBuild.find(prev) == emittedThisBuild.end()) {
                outSnapshot.removedBricks.push_back({prev, m_heightDirtySerial});
                if (traceWave) {
                    const auto binIt = m_midMeshTraceEmittedBinByCoord.find(prev);
                    const uint32_t bin =
                        binIt != m_midMeshTraceEmittedBinByCoord.end()
                            ? std::min(binIt->second, traceMaxBins - 1u)
                            : traceMaxBins - 1u;
                    ++traceBins[bin].removed;
                }
            }
        }
        outSnapshot.dirtyBricks.clear();
        outSnapshot.dirtyBricks.reserve(m_midMeshDirtyCoords.size());
        for (const BrickCoord& dirty : m_midMeshDirtyCoords) {
            if (emittedThisBuild.find(dirty) != emittedThisBuild.end()) {
                if (visibleSuppressedDirtyCoords.find(dirty) != visibleSuppressedDirtyCoords.end()) {
                    continue;
                }
                if (neighborClosureSuppressedDirtyCoords.find(dirty) !=
                    neighborClosureSuppressedDirtyCoords.end()) {
                    continue;
                }
                outSnapshot.dirtyBricks.push_back({dirty, m_heightDirtySerial});
                if (traceWave) {
                    const auto binIt = traceCurrentBins.find(dirty);
                    const uint32_t bin =
                        binIt != traceCurrentBins.end()
                            ? std::min(binIt->second, traceMaxBins - 1u)
                            : traceMaxBins - 1u;
                    ++traceBins[bin].dirty;
                }
            }
        }
        if (traceDraw) {
            std::unordered_set<BrickCoord, BrickCoordHash> dirtyThisBuild;
            dirtyThisBuild.reserve(outSnapshot.dirtyBricks.size());
            for (const SparseSurfaceDirtyBrick& dirty : outSnapshot.dirtyBricks) {
                dirtyThisBuild.insert(dirty.coord);
            }

            uint32_t rows = 0;
            uint32_t dropped = 0;
            uint32_t changed = 0;
            uint32_t newRows = 0;
            uint32_t signatureRows = 0;
            uint32_t dirtyOnlyRows = 0;
            uint32_t removedRows = 0;

            auto logDrawRow = [&](const char* change, const BrickCoord& coord, uint32_t bin,
                                  uint32_t cause, uint32_t faceCount, uint32_t oldFaceCount,
                                  uint32_t mergeCells, uint32_t childMask,
                                  uint64_t signature, uint64_t oldSignature) {
                ++changed;
                if (rows < traceDrawMaxRows) {
                    spdlog::info(
                        "MIDMESH_DRAW_CHANGE frame={} change={} cause={} coord=({}, {}, {}) bin={} "
                        "faces={}->{} merge={} childMask={} sig={:016x}->{:016x}",
                        m_lastStatsFrame, change, traceCauseName(cause),
                        coord.x, coord.y, coord.z, bin,
                        oldFaceCount, faceCount, mergeCells, childMask,
                        oldSignature, signature);
                    ++rows;
                } else {
                    ++dropped;
                }
            };

            for (const BrickCoord& prev : m_midMeshEmittedCoords) {
                if (emittedThisBuild.find(prev) != emittedThisBuild.end()) {
                    continue;
                }
                const auto oldIt = m_midMeshDrawTraceByCoord.find(prev);
                const uint32_t oldFaceCount =
                    oldIt != m_midMeshDrawTraceByCoord.end() ? oldIt->second.faceCount : 0u;
                const uint64_t oldSig =
                    oldIt != m_midMeshDrawTraceByCoord.end() ? oldIt->second.signature : 0u;
                logDrawRow(
                    "removed", prev, traceMaxBins - 1u, kMidMeshTraceCauseNone,
                    0u, oldFaceCount, 0u, 0u, 0u, oldSig);
                ++removedRows;
                m_midMeshDrawTraceByCoord.erase(prev);
            }

            for (const MidMeshDrawTraceEntry& entry : traceDrawEntries) {
                const bool isDirty =
                    dirtyThisBuild.find(entry.coord) != dirtyThisBuild.end();
                const auto oldIt = m_midMeshDrawTraceByCoord.find(entry.coord);
                const bool isNew = oldIt == m_midMeshDrawTraceByCoord.end();
                const bool signatureChanged =
                    !isNew && oldIt->second.signature != entry.signature;
                if (!isNew && !signatureChanged && !isDirty) {
                    continue;
                }

                const auto causeIt = traceDirtyCauseByCoord.find(entry.coord);
                const uint32_t cause =
                    causeIt != traceDirtyCauseByCoord.end()
                        ? causeIt->second
                        : (isDirty ? kMidMeshTraceCausePending : kMidMeshTraceCauseNone);
                const uint32_t oldFaceCount =
                    oldIt != m_midMeshDrawTraceByCoord.end() ? oldIt->second.faceCount : 0u;
                const uint64_t oldSig =
                    oldIt != m_midMeshDrawTraceByCoord.end() ? oldIt->second.signature : 0u;
                const char* change = isNew ? "new" : (signatureChanged ? "signature" : "dirty");
                if (isNew) {
                    ++newRows;
                } else if (signatureChanged) {
                    ++signatureRows;
                } else {
                    ++dirtyOnlyRows;
                }
                logDrawRow(
                    change, entry.coord, entry.bin, cause, entry.faceCount, oldFaceCount,
                    entry.mergeCells, entry.childMask, entry.signature, oldSig);
                m_midMeshDrawTraceByCoord[entry.coord] = {
                    entry.signature,
                    entry.faceCount,
                    entry.mergeCells,
                    entry.childMask,
                    entry.directionMask
                };
            }
            spdlog::info(
                "MIDMESH_DRAW_TRACE frame={} emitted={} dirty={} removed={} changes={} "
                "new={} signature={} dirtyOnly={} rows={} dropped={}",
                m_lastStatsFrame, static_cast<uint32_t>(traceDrawEntries.size()),
                static_cast<uint32_t>(outSnapshot.dirtyBricks.size()),
                static_cast<uint32_t>(outSnapshot.removedBricks.size()),
                changed, newRows, signatureRows, dirtyOnlyRows, rows, dropped);
        }
        m_midMeshEmittedCoords = std::move(emittedThisBuild);
        if (traceWave) {
            m_midMeshTraceEmittedBinByCoord = std::move(traceCurrentBins);
        }
    }
    // Stale-tile age + pending count (no-hole budget telemetry). A pending tile is one whose
    // re-extract was deferred and is still drawing stale faces; its age is builds since it was
    // first deferred (~= frames during a drain, where catchup forces a build per frame).
    {
        uint32_t maxStaleAge = 0;
        for (const auto& [coord, sinceBuild] : m_midMeshTileDeferredSince) {
            const uint64_t age =
                m_midMeshBuildCounter >= sinceBuild ? m_midMeshBuildCounter - sinceBuild : 0u;
            maxStaleAge = std::max(maxStaleAge, static_cast<uint32_t>(age));
        }
        m_lastMidMeshMaxStaleAge = maxStaleAge;
        m_lastMidMeshPendingCount = static_cast<uint32_t>(m_midMeshTileDeferredSince.size());
    }
    // Phase B1.3f-d (read-only): record this build's CPU extract attribution for the GPU-extract
    // corpus harness's CPU-displaced report. Set unconditionally (even when the miss-cause log
    // below is silent), so a steady frame that re-extracts nothing reports 0 ms / 0 tiles.
    m_lastMidMeshExtractMs = extractMsAccum;
    m_lastMidMeshReExtractTiles = rebuiltThisBuild;
    // Loop 1 attribution (unconditional, one line per actual build): split buildMs into the
    // computeTileLod scan vs extraction vs assembly, so the dominant cost is MEASURED not inferred.
    spdlog::info(
        "MIDMESH_BUILDSPLIT frame={} lodScanMs={:.2f} lodCalls={} preExtractMs={:.2f} preExtractTiles={} extractMs={:.2f} assemblyMs={:.2f} emitted={} reExtract={} lodCache={} visibleHold=new/dirty:{}/{} "
        "drr=used/keyMis/cullMis/noBox/noInt/bound/large:{}/{}/{}/{}/{}/{}/{} drrMs=used/full:{:.2f}/{:.2f} "
        "drrTime=region/fullRef:{:.3f}/{:.3f}",
        m_lastStatsFrame, lodScanMsAccum, lodScanCalls, preExtractMsAccum, preExtractTileCount, extractMsAccum, assemblyMsAccum,
        emittedTiles, rebuiltThisBuild, buildConfig.lodCache ? 1 : 0,
        visibleSuppressedNewUploads, visibleSuppressedDirtyUploads,
        drrUsed, drrKeyMismatch, drrCullMiss, drrNoEditBox, drrNoIntersect, drrBoundary, drrTooLarge, drrUsedMs, drrFullMs,
        drrRegionTimeMs, drrFullRefTimeMs);
    if (rebuiltThisBuild > 0u || missNew + missRecenter + missLod + missContent + missChild + missBuildVer > 0u) {
        spdlog::info(
            "MIDMESH_MISS_CAUSE frame={} emitted={} reExtract={} extractMs={:.2f} assemblyMs={:.2f} skipAssembly={} pending={} maxStaleAge={} miss=new/recenter/lod/content/child/buildver:{}/{}/{}/{}/{}/{}",
            m_lastStatsFrame, emittedTiles, rebuiltThisBuild, extractMsAccum, assemblyMsAccum, skipFullAssembly ? 1 : 0,
            m_lastMidMeshPendingCount, m_lastMidMeshMaxStaleAge,
            missNew, missRecenter, missLod, missContent, missChild, missBuildVer);
    }
    if (traceWave) {
        uint32_t totalResident = 0;
        uint32_t totalEmitted = 0;
        uint64_t totalFaces = 0;
        uint32_t totalDirty = 0;
        uint32_t totalRemoved = 0;
        uint32_t totalCulled = 0;
        uint32_t totalPreExtract = 0;
        uint32_t totalReExtract = 0;
        uint32_t totalDeferred = 0;
        uint32_t totalLodMerged = 0;
        uint32_t totalChildSuppressed = 0;
        uint32_t firstHotBin = UINT32_MAX;
        uint32_t lastHotBin = 0;
        for (uint32_t binIndex = 0; binIndex < static_cast<uint32_t>(traceBins.size()); ++binIndex) {
            const MidMeshWaveTraceBin& bin = traceBins[binIndex];
            totalResident += bin.resident;
            totalEmitted += bin.emitted;
            totalFaces += bin.faces;
            totalDirty += bin.dirty;
            totalRemoved += bin.removed;
            totalCulled += bin.culled;
            totalPreExtract += bin.preExtract;
            totalReExtract += bin.reExtract;
            totalDeferred += bin.deferred;
            totalLodMerged += bin.lodMerged;
            totalChildSuppressed += bin.childSuppressed;
            const bool hot =
                bin.dirty != 0u ||
                bin.removed != 0u ||
                bin.preExtract != 0u ||
                bin.reExtract != 0u ||
                bin.deferred != 0u ||
                bin.missNew != 0u ||
                bin.missRecenter != 0u ||
                bin.missLod != 0u ||
                bin.missContent != 0u ||
                bin.missChild != 0u ||
                bin.missBuildVer != 0u;
            if (hot) {
                firstHotBin = std::min(firstHotBin, binIndex);
                lastHotBin = std::max(lastHotBin, binIndex);
            }
        }
        spdlog::info(
            "MIDMESH_WAVE_TRACE frame={} build={} cam=({:.1f},{:.1f},{:.1f}) binSize={} bins={} minD={:.1f} maxD={:.1f} cull={} skipAssembly={} "
            "resident={} emitted={} faces={} dirty={} removed={} culled={} preExtract={} reExtract={} deferred={} lodMerged={} childSuppressed={} hotBin={}..{}",
            m_lastStatsFrame, m_midMeshBuildCounter,
            buildConfig.cameraX, buildConfig.cameraY, buildConfig.cameraZ,
            traceBinSize, traceMaxBins, minDistance, maxDistance,
            buildConfig.distanceCull ? 1 : 0, skipFullAssembly ? 1 : 0,
            totalResident, totalEmitted, totalFaces, totalDirty, totalRemoved, totalCulled,
            totalPreExtract, totalReExtract, totalDeferred, totalLodMerged, totalChildSuppressed,
            firstHotBin == UINT32_MAX ? 0u : firstHotBin,
            firstHotBin == UINT32_MAX ? 0u : lastHotBin);
        for (uint32_t binIndex = 0; binIndex < static_cast<uint32_t>(traceBins.size()); ++binIndex) {
            const MidMeshWaveTraceBin& bin = traceBins[binIndex];
            const bool hot =
                bin.dirty != 0u ||
                bin.removed != 0u ||
                bin.preExtract != 0u ||
                bin.reExtract != 0u ||
                bin.deferred != 0u ||
                bin.missNew != 0u ||
                bin.missRecenter != 0u ||
                bin.missLod != 0u ||
                bin.missContent != 0u ||
                bin.missChild != 0u ||
                bin.missBuildVer != 0u;
            if (!hot) {
                continue;
            }
            spdlog::info(
                "MIDMESH_WAVE_BIN frame={} bin={} range=[{},{}] resident={} emitted={} faces={} dirty={} removed={} culled={} "
                "preExtract={} reExtract={} deferred={} lodMerged={} childSuppressed={} miss=new/recenter/lod/content/child/buildver:{}/{}/{}/{}/{}/{}",
                m_lastStatsFrame, binIndex,
                binIndex * traceBinSize, (binIndex + 1u) * traceBinSize,
                bin.resident, bin.emitted, bin.faces, bin.dirty, bin.removed, bin.culled,
                bin.preExtract, bin.reExtract, bin.deferred, bin.lodMerged, bin.childSuppressed,
                bin.missNew, bin.missRecenter, bin.missLod, bin.missContent, bin.missChild, bin.missBuildVer);
        }
    }
    return true;
}

uint32_t SparseClipmapTileCache::MidMeshTrackedTileCount() const {
    // Resident mid-mesh tiles = occupied tile slots (slot != UINT32_MAX). The slot
    // map is keyed by the live tile coord, so its size is exactly the resident count.
    return static_cast<uint32_t>(m_slotByCoord.size());
}

uint32_t SparseClipmapTileCache::CollectMidMeshGpuExtractDirtyTiles(
    const std::vector<BrickCoord>& dirtyCoords,
    std::vector<MidMeshGpuExtractDirtyTile>& out) const
{
    // Phase B1.1: read-only projection. For each dirty synthetic coord {x, ring, z},
    // resolve its stable tile slot via m_slotByCoord (keyed by {ring, x, z}) and emit
    // the tile's persistent sample pointer + the metadata cached by the build that
    // just ran. O(dirty) lookups (no O(all tiles) scan), no extraction, no mutation.
    const uint32_t side = m_config.tileSampleSide;
    const uint32_t sampleCount = side >= 2u ? side * side : 0u;
    if (sampleCount == 0u) {
        return 0u;
    }
    uint32_t appended = 0u;
    out.reserve(out.size() + dirtyCoords.size());
    for (const BrickCoord& coord : dirtyCoords) {
        // Synthetic coord packs the tile coord as x->x, ring->y, z->z.
        const SparseClipmapTileCoord tileCoord{coord.y, coord.x, coord.z};
        const auto slotIt = m_slotByCoord.find(tileCoord);
        if (slotIt == m_slotByCoord.end()) {
            continue;  // tile no longer resident (evicted / re-centered)
        }
        const uint32_t slot = slotIt->second;
        if (slot >= m_tiles.size()) {
            continue;
        }
        const TilePayload& tile = m_tiles[slot];
        if (tile.record.slot == UINT32_MAX ||
            tile.packedSamples.size() < sampleCount ||
            tile.record.cellSize <= 0.0f) {
            continue;
        }
        MidMeshGpuExtractDirtyTile entry;
        entry.coord = coord;
        entry.slot = slot;
        entry.samples = tile.packedSamples.data();
        entry.sampleCount = sampleCount;
        entry.originX = tile.record.originX;
        entry.originZ = tile.record.originZ;
        entry.cellSize = tile.record.cellSize;
        // mergeCells / childMask were cached by the build that just extracted this
        // tile (computeTileLod -> extractTileMesh). meshCacheFaces.size() is the exact
        // CPU per-tile face count, the capacity bound the GPU range reservation uses.
        entry.mergeCells = tile.meshCacheMergeCells;
        entry.childMask = tile.meshCacheChildMask;
        entry.meshContentVersion = tile.meshContentVersion;
        entry.faceCount = static_cast<uint32_t>(tile.meshCacheFaces.size());
        entry.minY = tile.meshCacheMinY;
        entry.maxY = tile.meshCacheMaxY;
        out.push_back(entry);
        ++appended;
    }
    return appended;
}

uint32_t SparseClipmapTileCache::CollectAllResidentMidMeshGpuExtractTiles(
    std::vector<MidMeshGpuExtractDirtyTile>& out) const
{
    // Phase B1.3f-a: enumerate EVERY resident tile with a valid mesh cache (NOT just the
    // build's dirty set), so the LOD-merge fixture selector can find a far merged tile
    // (mergeCells>1). Same per-entry projection as the dirty collector; pure read of the
    // cached output (no re-extraction, no mutation). Cache fields reflect the build that
    // last extracted each tile (meshCacheMergeCells/ChildMask/Faces).
    const uint32_t side = m_config.tileSampleSide;
    const uint32_t sampleCount = side >= 2u ? side * side : 0u;
    if (sampleCount == 0u) {
        return 0u;
    }
    uint32_t appended = 0u;
    out.reserve(out.size() + m_tiles.size());
    for (uint32_t slot = 0u; slot < m_tiles.size(); ++slot) {
        const TilePayload& tile = m_tiles[slot];
        if (tile.record.slot == UINT32_MAX ||
            !tile.meshCacheValid ||
            tile.packedSamples.size() < sampleCount ||
            tile.record.cellSize <= 0.0f) {
            continue;
        }
        MidMeshGpuExtractDirtyTile entry;
        // Synthetic coord {x, ring, z} (matches dirtyBricks / the dirty collector).
        entry.coord = BrickCoord{tile.record.coord.x, tile.record.coord.ring, tile.record.coord.z};
        entry.slot = slot;
        entry.samples = tile.packedSamples.data();
        entry.sampleCount = sampleCount;
        entry.originX = tile.record.originX;
        entry.originZ = tile.record.originZ;
        entry.cellSize = tile.record.cellSize;
        entry.mergeCells = tile.meshCacheMergeCells;
        entry.childMask = tile.meshCacheChildMask;
        entry.meshContentVersion = tile.meshContentVersion;
        entry.faceCount = static_cast<uint32_t>(tile.meshCacheFaces.size());
        entry.minY = tile.meshCacheMinY;
        entry.maxY = tile.meshCacheMaxY;
        out.push_back(entry);
        ++appended;
    }
    return appended;
}

uint32_t SparseClipmapTileCache::CollectMidMeshPublicationDebugTiles(
    std::vector<MidMeshPublicationDebugTile>& out) const
{
    const uint32_t side = m_config.tileSampleSide;
    const uint32_t sampleCount = side >= 2u ? side * side : 0u;
    uint32_t appended = 0u;
    out.reserve(out.size() + m_tiles.size());
    for (uint32_t slot = 0u; slot < m_tiles.size(); ++slot) {
        const TilePayload& tile = m_tiles[slot];
        if (tile.record.slot == UINT32_MAX) {
            continue;
        }

        MidMeshPublicationDebugTile entry;
        entry.coord = BrickCoord{
            tile.record.coord.x,
            tile.record.coord.ring,
            tile.record.coord.z
        };
        entry.slot = slot;
        entry.currentOriginX = tile.record.originX;
        entry.currentOriginZ = tile.record.originZ;
        entry.currentRing = tile.record.coord.ring;
        entry.currentCellSize = tile.record.cellSize;
        entry.currentContentSerial = tile.meshContentVersion;
        entry.packedSamples =
            sampleCount != 0u && tile.packedSamples.size() >= sampleCount
            ? tile.packedSamples.data()
            : nullptr;
        entry.packedSampleCount =
            entry.packedSamples ? sampleCount : 0u;
        entry.desiredBuildVersion = tile.meshDesiredBuildVersion;
        entry.desiredMergeCells = tile.meshDesiredMergeCells;
        entry.desiredChildMask = tile.meshDesiredChildMask;
        entry.cacheContentSerial = tile.meshCacheContentVersion;
        entry.cacheRevision = tile.meshCacheRevision;
        entry.cacheBuildVersion = tile.meshCacheBuildVersion;
        entry.cacheMergeCells = tile.meshCacheMergeCells;
        entry.cacheChildMask = tile.meshCacheChildMask;
        entry.cacheOriginX = tile.meshCacheOriginX;
        entry.cacheOriginZ = tile.meshCacheOriginZ;
        entry.cacheRing = tile.meshCacheRing;
        entry.cacheFaceCount =
            static_cast<uint32_t>(tile.meshCacheFaces.size());
        entry.cacheCullDistanceEnabled =
            tile.meshCacheCullDistanceEnabled;
        entry.cacheCullFrustumEnabled =
            tile.meshCacheCullFrustumEnabled;
        entry.cacheCullCameraX = tile.meshCacheCullCameraX;
        entry.cacheCullCameraZ = tile.meshCacheCullCameraZ;
        entry.cacheCullMinDistance = tile.meshCacheCullMinDistance;
        entry.cacheCullMaxDistance = tile.meshCacheCullMaxDistance;
        entry.cacheCullPadding = tile.meshCacheCullPadding;
        entry.generationReady =
            sampleCount != 0u &&
            tile.record.cellSize > 0.0f &&
            tile.packedSamples.size() >= sampleCount;
        entry.cpuMeshReady =
            entry.generationReady &&
            tile.meshDesiredValid &&
            tile.meshCacheValid &&
            !tile.meshCacheFaces.empty() &&
            tile.meshCacheContentVersion == tile.meshContentVersion &&
            tile.meshCacheBuildVersion == tile.meshDesiredBuildVersion &&
            tile.meshCacheMergeCells == tile.meshDesiredMergeCells &&
            tile.meshCacheChildMask == tile.meshDesiredChildMask &&
            tile.meshCacheOriginX == tile.record.originX &&
            tile.meshCacheOriginZ == tile.record.originZ &&
            tile.meshCacheRing == tile.record.coord.ring;
        out.push_back(entry);
        ++appended;
    }
    return appended;
}

bool SparseClipmapTileCache::GetMidMeshTileCacheFacesBySlot(
    uint32_t slot,
    std::vector<SparseSurfaceFace>& outFaces,
    uint32_t* outMergeCells,
    uint32_t* outChildMask,
    uint64_t* outContentVersion) const
{
    // Phase B1.3a A/B reference: a pure READ of the tile's persistent meshCacheFaces -
    // the exact output extractTileMesh left for this tile. No re-extraction, no mutation.
    outFaces.clear();
    if (slot >= m_tiles.size()) {
        return false;
    }
    const TilePayload& tile = m_tiles[slot];
    if (tile.record.slot == UINT32_MAX || !tile.meshCacheValid) {
        return false;
    }
    outFaces = tile.meshCacheFaces;  // copy (read-only snapshot for the comparison)
    if (outMergeCells) {
        *outMergeCells = tile.meshCacheMergeCells;
    }
    if (outChildMask) {
        *outChildMask = tile.meshCacheChildMask;
    }
    if (outContentVersion) {
        *outContentVersion = tile.meshCacheContentVersion;
    }
    return true;
}

bool SparseClipmapTileCache::GetMidMeshTileCacheIdentityBySlot(
    uint32_t slot,
    BrickCoord* outCoord,
    uint64_t* outContentVersion,
    uint32_t* outFaceCount) const
{
    if (slot >= m_tiles.size()) {
        return false;
    }
    const TilePayload& tile = m_tiles[slot];
    if (tile.record.slot == UINT32_MAX || !tile.meshCacheValid) {
        return false;
    }
    if (outCoord) {
        *outCoord = BrickCoord{
            tile.record.coord.x,
            tile.record.coord.ring,
            tile.record.coord.z};
    }
    if (outContentVersion) {
        *outContentVersion = tile.meshCacheContentVersion;
    }
    if (outFaceCount) {
        *outFaceCount = static_cast<uint32_t>(tile.meshCacheFaces.size());
    }
    return true;
}

bool SparseClipmapTileCache::GetMidMeshTileCurrentIdentityBySlot(
    uint32_t slot,
    BrickCoord* outCoord,
    uint64_t* outContentVersion) const
{
    if (slot >= m_tiles.size()) {
        return false;
    }
    const TilePayload& tile = m_tiles[slot];
    if (tile.record.slot == UINT32_MAX) {
        return false;
    }
    if (outCoord) {
        *outCoord = BrickCoord{
            tile.record.coord.x,
            tile.record.coord.ring,
            tile.record.coord.z};
    }
    if (outContentVersion) {
        *outContentVersion = tile.meshContentVersion;
    }
    return true;
}

bool SparseClipmapTileCache::MidMeshTileHasEditFootprintBySlot(uint32_t slot) const {
    // Phase B1.3a fixture check: does any edited brick's XZ footprint overlap this tile?
    // Pure read of the edit overlays (mirrors the build's editXzBoxes intersection rule).
    if (slot >= m_tiles.size() || m_edits == nullptr || m_edits->EditedBrickCount() == 0u) {
        return false;
    }
    const TilePayload& tile = m_tiles[slot];
    if (tile.record.slot == UINT32_MAX || tile.record.cellSize <= 0.0f) {
        return false;
    }
    const uint32_t side = m_config.tileSampleSide;
    const uint32_t cellCount = side >= 2u ? side - 1u : 0u;
    const int32_t cell = std::max(1, RoundToInt32Clamped(tile.record.cellSize));
    const int64_t tileSpan = static_cast<int64_t>(cell) * static_cast<int64_t>(cellCount);
    const int32_t tileMinX = tile.record.originX;
    const int32_t tileMinZ = tile.record.originZ;
    const int32_t tileMaxX =
        SaturatingAddInt32(tile.record.originX, static_cast<int32_t>(tileSpan));
    const int32_t tileMaxZ =
        SaturatingAddInt32(tile.record.originZ, static_cast<int32_t>(tileSpan));
    bool overlaps = false;
    m_edits->ForEachOverlay([&](const BrickEditOverlay& overlay) {
        if (overlaps || overlay.voxels.empty()) {
            return;
        }
        uint8_t minLocalX = SPARSE_BRICK_SIZE - 1u, minLocalZ = SPARSE_BRICK_SIZE - 1u;
        uint8_t maxLocalX = 0u, maxLocalZ = 0u;
        for (const auto& [localIndex, packedVoxel] : overlay.voxels) {
            (void)packedVoxel;
            const LocalVoxelCoord local = LocalVoxelFromIndex(localIndex);
            minLocalX = std::min(minLocalX, local.x);
            maxLocalX = std::max(maxLocalX, local.x);
            minLocalZ = std::min(minLocalZ, local.z);
            maxLocalZ = std::max(maxLocalZ, local.z);
        }
        int32_t bMinX = 0, bMinZ = 0, bMaxX = 0, bMaxZ = 0;
        if (TryWorldVoxelFromBrickLocal(overlay.coord.x, minLocalX, &bMinX) &&
            TryWorldVoxelFromBrickLocal(overlay.coord.z, minLocalZ, &bMinZ) &&
            TryWorldVoxelFromBrickLocal(overlay.coord.x, maxLocalX, &bMaxX) &&
            TryWorldVoxelFromBrickLocal(overlay.coord.z, maxLocalZ, &bMaxZ)) {
            if (bMinX <= tileMaxX && bMaxX >= tileMinX &&
                bMinZ <= tileMaxZ && bMaxZ >= tileMinZ) {
                overlaps = true;
            }
        }
    });
    return overlaps;
}

uint32_t SparseClipmapTileCache::MidMeshTileEditBoxesBySlot(
    uint32_t slot,
    std::vector<MidMeshEditXzBox>& outBoxes,
    uint32_t maxBoxes) const
{
    // Phase B1.3e: collect the WORLD-VOXEL edit boxes overlapping this tile - byte-identical
    // to the `editXzBoxes` the build's `cellInEditFootprint` tests. Each box is the TIGHT XZ
    // footprint of the ACTUAL edited voxels (min/max local), exactly as the build computes it
    // (NOT the whole 16^3 brick), so the GPU's overlap test matches the CPU's. The boxes are
    // NOT clipped to the tile (the CPU keeps full world coords too); we only UPLOAD the boxes
    // that overlap this tile, so the per-tile list stays small + bounded. Pure read of the
    // edit overlays - the CPU edit path is never mutated.
    if (slot >= m_tiles.size() || m_edits == nullptr || m_edits->EditedBrickCount() == 0u) {
        return 0u;
    }
    const TilePayload& tile = m_tiles[slot];
    if (tile.record.slot == UINT32_MAX || tile.record.cellSize <= 0.0f) {
        return 0u;
    }
    const uint32_t side = m_config.tileSampleSide;
    const uint32_t cellCount = side >= 2u ? side - 1u : 0u;
    const int32_t cell = std::max(1, RoundToInt32Clamped(tile.record.cellSize));
    const int64_t tileSpan = static_cast<int64_t>(cell) * static_cast<int64_t>(cellCount);
    const int32_t tileMinX = tile.record.originX;
    const int32_t tileMinZ = tile.record.originZ;
    const int32_t tileMaxX =
        SaturatingAddInt32(tile.record.originX, static_cast<int32_t>(tileSpan));
    const int32_t tileMaxZ =
        SaturatingAddInt32(tile.record.originZ, static_cast<int32_t>(tileSpan));
    uint32_t totalOverlapping = 0u;
    m_edits->ForEachOverlay([&](const BrickEditOverlay& overlay) {
        if (overlay.voxels.empty()) {
            return;
        }
        // TIGHT footprint of the edited voxels (mirror of extractTileMesh's editXzBoxes).
        uint8_t minLocalX = SPARSE_BRICK_SIZE - 1u, minLocalZ = SPARSE_BRICK_SIZE - 1u;
        uint8_t maxLocalX = 0u, maxLocalZ = 0u;
        for (const auto& [localIndex, packedVoxel] : overlay.voxels) {
            (void)packedVoxel;
            const LocalVoxelCoord local = LocalVoxelFromIndex(localIndex);
            minLocalX = std::min(minLocalX, local.x);
            maxLocalX = std::max(maxLocalX, local.x);
            minLocalZ = std::min(minLocalZ, local.z);
            maxLocalZ = std::max(maxLocalZ, local.z);
        }
        MidMeshEditXzBox box{};
        if (TryWorldVoxelFromBrickLocal(overlay.coord.x, minLocalX, &box.minX) &&
            TryWorldVoxelFromBrickLocal(overlay.coord.z, minLocalZ, &box.minZ) &&
            TryWorldVoxelFromBrickLocal(overlay.coord.x, maxLocalX, &box.maxX) &&
            TryWorldVoxelFromBrickLocal(overlay.coord.z, maxLocalZ, &box.maxZ)) {
            // Only UPLOAD boxes that overlap this tile (inclusive bounds, same rule as
            // cellInEditFootprint) - the per-tile list stays bounded.
            if (box.minX <= tileMaxX && box.maxX >= tileMinX &&
                box.minZ <= tileMaxZ && box.maxZ >= tileMinZ) {
                ++totalOverlapping;
                if (static_cast<uint32_t>(outBoxes.size()) < maxBoxes) {
                    outBoxes.push_back(box);
                }
            }
        }
    });
    return totalOverlapping;
}

uint32_t SparseClipmapTileCache::MidMeshTileCullBlockMaskBySlot(
    uint32_t slot,
    std::vector<uint8_t>& outMask,
    uint32_t* outBlockCountPerAxis) const
{
    // Phase B1.3f-c: replay the EXACT CPU per-block camera-distance cull that produced this
    // tile's meshCacheFaces, so the GPU consumes the CPU's bit-identical decision. We mirror
    // extractTileMesh's block loop geometry + blockCullBounds/distanceCullBounds float math
    // byte-for-byte, using the cull params PINNED at extraction (meshCacheCull*), NOT the
    // current camera (the cache is not camera-keyed). Pure read; the CPU path is untouched.
    outMask.clear();
    if (outBlockCountPerAxis) {
        *outBlockCountPerAxis = 0u;
    }
    if (slot >= m_tiles.size()) {
        return 0u;
    }
    const TilePayload& tile = m_tiles[slot];
    if (tile.record.slot == UINT32_MAX || !tile.meshCacheValid) {
        return 0u;
    }
    const uint32_t side = m_config.tileSampleSide;
    const uint32_t cellCount = side >= 2u ? side - 1u : 0u;
    if (cellCount == 0u) {
        return 0u;
    }
    // The LOD merge the cache was built at (block span). Same source as the GPU metadata's
    // mergeCells (CollectAllResidentMidMeshGpuExtractTiles uses meshCacheMergeCells too).
    const uint32_t mergeCells = std::max(1u, tile.meshCacheMergeCells);
    const uint32_t blockCountPerAxis = (cellCount + mergeCells - 1u) / mergeCells;
    if (outBlockCountPerAxis) {
        *outBlockCountPerAxis = blockCountPerAxis;
    }
    outMask.assign(static_cast<size_t>(blockCountPerAxis) * blockCountPerAxis, 0u);
    if (!tile.meshCacheCullDistanceEnabled) {
        // Cull was OFF when these faces were built -> no block was removed. (Matches the CPU
        // distanceCullBounds early-out `if (!distanceCull) return false`.)
        return 0u;
    }
    // Mirror extractTileMesh's INTEGER cell size: max(1, RoundToInt32Clamped(record.cellSize))
    // (the same value computeTileLod derived + the block loop used for cellWorldX/width).
    const uint32_t cellSize =
        static_cast<uint32_t>(std::max(1, RoundToInt32Clamped(tile.record.cellSize)));
    // Pinned cull params (the EXACT values the build's lambdas closed over).
    const float cameraX = tile.meshCacheCullCameraX;
    const float cameraZ = tile.meshCacheCullCameraZ;
    const float minDistance = tile.meshCacheCullMinDistance;
    const float maxDistance = tile.meshCacheCullMaxDistance;
    const float cullPadding = tile.meshCacheCullPadding;
    // Byte-for-byte mirror of distanceCullBounds (SparseClipmap.cpp ~6764) + blockCullBounds
    // (~6797). Frustum cull is intentionally NOT replicated here; the B1.3f-c run requires
    // VENPOD_SPARSE_MID_MESH_FRUSTUM_CULL=0, so blockCullBounds reduces to distanceCullBounds.
    auto distanceCulled = [&](float centerX, float centerZ, float radius) -> bool {
        const float dx = centerX - cameraX;
        const float dz = centerZ - cameraZ;
        const float distance = std::sqrt(dx * dx + dz * dz);
        return distance - radius > maxDistance || distance + radius < minDistance;
    };
    // cellWorldX/Z (the SaturatingAdd version extractTileMesh used).
    auto cellWorldX = [&](uint32_t x) -> int32_t {
        return SaturatingAddInt32(
            tile.record.originX,
            static_cast<int32_t>(static_cast<int64_t>(x) * static_cast<int64_t>(cellSize)));
    };
    auto cellWorldZ = [&](uint32_t z) -> int32_t {
        return SaturatingAddInt32(
            tile.record.originZ,
            static_cast<int32_t>(static_cast<int64_t>(z) * static_cast<int64_t>(cellSize)));
    };
    uint32_t culledBlocks = 0u;
    // z OUTER, x INNER + the same block span as the loop (x=bx*mergeCells, xEnd=min(...)).
    // The GPU shader's blockId = bz*blockCountPerAxis + bx, so index the mask the same way.
    for (uint32_t bz = 0u; bz < blockCountPerAxis; ++bz) {
        const uint32_t z = bz * mergeCells;
        const uint32_t zEnd = std::min(cellCount, z + mergeCells);
        for (uint32_t bx = 0u; bx < blockCountPerAxis; ++bx) {
            const uint32_t x = bx * mergeCells;
            const uint32_t xEnd = std::min(cellCount, x + mergeCells);
            const int32_t worldX = cellWorldX(x);
            const int32_t worldZ = cellWorldZ(z);
            const uint32_t width = (xEnd - x) * cellSize;
            const uint32_t depth = (zEnd - z) * cellSize;
            // blockCullBounds center/radius (the EXACT float expression).
            const float centerX =
                static_cast<float>(worldX) + static_cast<float>(width) * 0.5f;
            const float centerZ =
                static_cast<float>(worldZ) + static_cast<float>(depth) * 0.5f;
            const float radius =
                std::sqrt(static_cast<float>(width) * static_cast<float>(width) +
                          static_cast<float>(depth) * static_cast<float>(depth)) * 0.5f +
                cullPadding;
            if (distanceCulled(centerX, centerZ, radius)) {
                outMask[static_cast<size_t>(bz) * blockCountPerAxis + bx] = 1u;
                ++culledBlocks;
            }
        }
    }
    return culledBlocks;
}

void SparseClipmapTileCache::ClearHeightDirtyRange() {
    m_dirtyHeightStartSlot = UINT32_MAX;
    m_dirtyHeightEndSlot = 0;
    m_dirtyHeightSlots.clear();
}

void SparseClipmapTileCache::ClearVoxelDirtyRange() {
    m_dirtyVoxelStartSlot = UINT32_MAX;
    m_dirtyVoxelEndSlot = 0;
    m_dirtyVoxelSlots.clear();
}

void SparseClipmapTileCache::MarkHeightSlotDirty(uint32_t slot) {
    if (slot == UINT32_MAX || slot >= m_tiles.size()) {
        return;
    }
    m_dirtyHeightStartSlot = std::min(m_dirtyHeightStartSlot, slot);
    m_dirtyHeightEndSlot = std::max(m_dirtyHeightEndSlot, slot);
    if (std::find(m_dirtyHeightSlots.begin(), m_dirtyHeightSlots.end(), slot) == m_dirtyHeightSlots.end()) {
        m_dirtyHeightSlots.push_back(slot);
    }
}

void SparseClipmapTileCache::MarkVoxelSlotDirty(uint32_t slot) {
    if (slot == UINT32_MAX || slot >= m_voxelBricks.size()) {
        return;
    }
    m_dirtyVoxelStartSlot = std::min(m_dirtyVoxelStartSlot, slot);
    m_dirtyVoxelEndSlot = std::max(m_dirtyVoxelEndSlot, slot);
    if (std::find(m_dirtyVoxelSlots.begin(), m_dirtyVoxelSlots.end(), slot) == m_dirtyVoxelSlots.end()) {
        m_dirtyVoxelSlots.push_back(slot);
    }
    // PERF: the brick at this slot changed (new coord / content / slot reuse), so its GPU
    // samples are stale -> force a re-dispatch on the next snapshot. (See
    // VoxelBrickPayload::gpuGenSamplesUploaded — this is the ONLY invalidation path, since
    // all voxel-brick mutations funnel through MarkVoxelSlotDirty.)
    m_voxelBricks[slot].gpuGenSamplesUploaded = false;
}

float SparseClipmapTileCache::NearestMissingHeightTileDistance(
    float cameraX,
    float cameraZ,
    const SparseClipmapPolicy& policy) const
{
    const auto rings = policy.BuildRings();
    const uint32_t side = policy.Config().tileSampleSide;
    if (side < 2u) {
        return std::numeric_limits<float>::max();
    }
    float nearest = std::numeric_limits<float>::max();
    for (const SparseClipmapTileCoord& coord : m_interestSet) {
        const auto existing = m_slotByCoord.find(coord);
        if (existing != m_slotByCoord.end() && existing->second < m_tiles.size()) {
            const TilePayload& tile = m_tiles[existing->second];
            // Same stale-slot validation as the mesh suppression: only trust the
            // mapping when the slot still holds THIS coord.
            if (tile.record.slot != UINT32_MAX &&
                tile.record.coord == coord &&
                !tile.packedSamples.empty()) {
                continue; // resident
            }
        }
        if (coord.ring < 0 || static_cast<uint32_t>(coord.ring) >= rings.size()) {
            continue;
        }
        // Same origin math as GenerateTile: origin = coord * cellSize*(side-1).
        const float cellSize = rings[static_cast<uint32_t>(coord.ring)].cellSize;
        const float tileWorldSize = cellSize * static_cast<float>(side - 1u);
        const float minX = static_cast<float>(coord.x) * tileWorldSize;
        const float minZ = static_cast<float>(coord.z) * tileWorldSize;
        const float dx = std::max(std::max(minX - cameraX, 0.0f), cameraX - (minX + tileWorldSize));
        const float dz = std::max(std::max(minZ - cameraZ, 0.0f), cameraZ - (minZ + tileWorldSize));
        const float dist = std::sqrt(dx * dx + dz * dz);
        nearest = std::min(nearest, dist);
    }
    return nearest;
}

void SparseClipmapTileCache::MarkVoxelGpuSamplesUploaded(
    const SparseClipmapGpuSnapshot& snapshot) {
    for (const SparseMidVoxelGpuGenRequest& req : snapshot.voxelGpuGenRequests) {
        if (req.destSlot < m_voxelBricks.size()) {
            m_voxelBricks[req.destSlot].gpuGenSamplesUploaded = true;
        }
    }
}

bool SparseClipmapTileCache::HasCompleteFinerVoxelCoverage(const SparseVoxelClipmapCoord& coord) const {
    if (coord.ring <= 0) {
        return false;
    }

    const int32_t childRing = coord.ring - 1;
    const int32_t baseX = SaturatingAddInt32(coord.x, coord.x);
    const int32_t baseY = SaturatingAddInt32(coord.y, coord.y);
    const int32_t baseZ = SaturatingAddInt32(coord.z, coord.z);
    for (int32_t dz = 0; dz <= 1; ++dz) {
        for (int32_t dy = 0; dy <= 1; ++dy) {
            for (int32_t dx = 0; dx <= 1; ++dx) {
                const SparseVoxelClipmapCoord child{
                    childRing,
                    SaturatingAddInt32(baseX, dx),
                    SaturatingAddInt32(baseY, dy),
                    SaturatingAddInt32(baseZ, dz)
                };
                if (m_voxelSlotByCoord.find(child) == m_voxelSlotByCoord.end()) {
                    return false;
                }
            }
        }
    }
    return true;
}

bool SparseClipmapTileCache::HasCoarserVoxelParent(const SparseVoxelClipmapCoord& coord) const {
    if (coord.ring < 0 ||
        static_cast<uint32_t>(coord.ring + 1) >= std::max<uint32_t>(1u, m_config.ringCount)) {
        return false;
    }

    const SparseVoxelClipmapCoord parent{
        coord.ring + 1,
        FloorDiv2Int32(coord.x),
        FloorDiv2Int32(coord.y),
        FloorDiv2Int32(coord.z)
    };
    return m_voxelSlotByCoord.find(parent) != m_voxelSlotByCoord.end();
}

bool SparseClipmapTileCache::MissingBrickWithinFarSvoDomain(const SparseVoxelClipmapCoord& coord) const {
    if (!m_farSvoFallbackMetadata.ready ||
        m_farSvoFallbackMetadata.pageRadius <= 0 ||
        !std::isfinite(m_farSvoFallbackMetadata.pageSize) ||
        m_farSvoFallbackMetadata.pageSize <= 0.0f ||
        !std::isfinite(m_farSvoFallbackMetadata.rootMinY) ||
        m_farSvoFallbackMetadata.pageCoverageRatio < 0.999f ||
        coord.ring < 0 ||
        static_cast<uint32_t>(coord.ring) >= std::max<uint32_t>(1u, m_config.ringCount)) {
        return false;
    }

    const double cellSize =
        std::max(1.0, static_cast<double>(m_config.minCellSize)) *
        static_cast<double>(uint64_t{1} << std::min<uint32_t>(static_cast<uint32_t>(coord.ring), 30u));
    const double brickWorldSize = cellSize * static_cast<double>(SPARSE_BRICK_SIZE);
    const double minX = static_cast<double>(coord.x) * brickWorldSize;
    const double minY = static_cast<double>(coord.y) * brickWorldSize;
    const double minZ = static_cast<double>(coord.z) * brickWorldSize;
    const double maxX = (static_cast<double>(coord.x) + 1.0) * brickWorldSize;
    const double maxY = (static_cast<double>(coord.y) + 1.0) * brickWorldSize;
    const double maxZ = (static_cast<double>(coord.z) + 1.0) * brickWorldSize;

    const double pageSize = static_cast<double>(m_farSvoFallbackMetadata.pageSize);
    const double radius = static_cast<double>(m_farSvoFallbackMetadata.pageRadius);
    const double domainMinX = -radius * pageSize;
    const double domainMaxX = (radius + 1.0) * pageSize;
    const double domainMinZ = domainMinX;
    const double domainMaxZ = domainMaxX;
    const double domainMinY = static_cast<double>(m_farSvoFallbackMetadata.rootMinY);
    const double domainMaxY = domainMinY + pageSize;

    return minX >= domainMinX &&
        maxX <= domainMaxX &&
        minZ >= domainMinZ &&
        maxZ <= domainMaxZ &&
        minY >= domainMinY &&
        maxY <= domainMaxY;
}

void SparseClipmapTileCache::RefreshStatsForTelemetry()
{
    m_statsHeavyTelemetryRequestedThisFrame = true;
    RefreshStats(
        m_stats.generatedTilesLastFrame,
        m_stats.evictedTilesLastFrame,
        m_stats.generatedVoxelBricksLastFrame,
        m_stats.evictedVoxelBricksLastFrame);
}

void SparseClipmapTileCache::RefreshStats(
    uint32_t generatedLastFrame,
    uint32_t evictedLastFrame,
    uint32_t generatedVoxelLastFrame,
    uint32_t evictedVoxelLastFrame)
{
    // Cheap O(1) fields kept fresh on EVERY call (callers may read these right after a
    // mutation): sizes, deltas, serials.
    m_stats.residentTiles = static_cast<uint32_t>(m_slotByCoord.size());
    m_stats.queuedTiles = static_cast<uint32_t>(m_generationQueue.size());
    m_stats.interestedTiles = static_cast<uint32_t>(m_interestSet.size());
    m_stats.generatedTilesLastFrame = generatedLastFrame;
    m_stats.evictedTilesLastFrame = evictedLastFrame;
    m_stats.dirtySerial = m_dirtySerial;
    m_stats.snapshotTiles = m_stats.residentTiles;
    m_stats.residentVoxelBricks = static_cast<uint32_t>(m_voxelSlotByCoord.size());
    m_stats.queuedVoxelBricks = static_cast<uint32_t>(m_voxelGenerationQueue.size());
    m_stats.backlogHeightBricks = m_stats.queuedTiles;
    m_stats.backlogVoxelBricks = m_stats.queuedVoxelBricks;
    m_stats.generatedVoxelBricksLastFrame = generatedVoxelLastFrame;
    m_stats.evictedVoxelBricksLastFrame = evictedVoxelLastFrame;
    m_stats.generatedVoxelBricksByRingLastFrame = m_generatedVoxelBricksByRingLastFrame;
    m_stats.voxelRingCount = std::min<uint32_t>(
        static_cast<uint32_t>(m_config.ringCount),
        SPARSE_CLIPMAP_MAX_STATS_RINGS);
    m_stats.heightPumpQueueMsLastFrame = m_heightPumpQueueMsLastFrame;
    m_stats.heightPumpDispatchMsLastFrame = m_heightPumpDispatchMsLastFrame;
    m_stats.heightPumpJoinMsLastFrame = m_heightPumpJoinMsLastFrame;
    m_stats.heightPumpWorkerMaxMsLastFrame = m_heightPumpWorkerMaxMsLastFrame;
    m_stats.heightPumpGenerateMsLastFrame = m_heightPumpGenerateMsLastFrame;
    m_stats.heightPumpCommitMsLastFrame = m_heightPumpCommitMsLastFrame;
    m_stats.heightPumpPendingTilesLastFrame = m_heightPumpPendingTilesLastFrame;
    m_stats.heightPumpWorkersLastFrame = m_heightPumpWorkersLastFrame;
    // Always-on coverage and maintenance. This block owns gameplay-visible stats
    // and the prune side effects, so it must stay before the heavy telemetry gate.
    if (m_lastCoverageStatsFrame != m_lastStatsFrame) {
        m_lastCoverageStatsFrame = m_lastStatsFrame;
        PruneAsyncVisibleReservations(m_lastStatsFrame);
        m_stats.missingInterestedTiles = 0;
        for (const SparseClipmapTileCoord& coord : m_interestSet) {
            if (m_slotByCoord.find(coord) == m_slotByCoord.end()) {
                ++m_stats.missingInterestedTiles;
            }
        }
        m_stats.interestedVoxelBricks = static_cast<uint32_t>(m_voxelInterestSet.size());
        m_stats.missingInterestedVoxelBricks = 0;
        m_stats.interestedVoxelBricksByRing.fill(0u);
        m_stats.missingInterestedVoxelBricksByRing.fill(0u);
        for (const SparseVoxelClipmapCoord& coord : m_voxelInterestSet) {
            if (coord.ring >= 0 &&
                static_cast<uint32_t>(coord.ring) < SPARSE_CLIPMAP_MAX_STATS_RINGS) {
                ++m_stats.interestedVoxelBricksByRing[static_cast<uint32_t>(coord.ring)];
            }
            if (m_voxelSlotByCoord.find(coord) == m_voxelSlotByCoord.end()) {
                ++m_stats.missingInterestedVoxelBricks;
                if (coord.ring >= 0 &&
                    static_cast<uint32_t>(coord.ring) < SPARSE_CLIPMAP_MAX_STATS_RINGS) {
                    ++m_stats.missingInterestedVoxelBricksByRing[static_cast<uint32_t>(coord.ring)];
                }
            }
        }
        m_stats.visiblePriorityVoxelBricks = 0;
        for (auto it = m_visiblePriorityVoxelSet.begin();
             it != m_visiblePriorityVoxelSet.end();) {
            const SparseVoxelClipmapCoord coord = *it;
            if ((!m_voxelInterestSet.empty() && m_voxelInterestSet.find(coord) == m_voxelInterestSet.end()) ||
                m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end() ||
                m_queuedVoxelSet.find(coord) == m_queuedVoxelSet.end()) {
                it = m_visiblePriorityVoxelSet.erase(it);
                continue;
            }
            ++m_stats.visiblePriorityVoxelBricks;
            ++it;
        }
        m_stats.cachePriorityVoxelBricks =
            m_stats.missingInterestedVoxelBricks > m_stats.visiblePriorityVoxelBricks
                ? m_stats.missingInterestedVoxelBricks - m_stats.visiblePriorityVoxelBricks
                : 0u;
        uint32_t criticalMissing = 0;
        const uint32_t criticalRingCount = std::min<uint32_t>(2u, m_stats.voxelRingCount);
        for (uint32_t ring = 0u; ring < criticalRingCount; ++ring) {
            criticalMissing += m_stats.missingInterestedVoxelBricksByRing[ring];
        }
        m_stats.visibleCriticalMissingVoxelBricks = criticalMissing;
        m_stats.nonCriticalMissingVoxelBricks =
            m_stats.missingInterestedVoxelBricks > criticalMissing
                ? m_stats.missingInterestedVoxelBricks - criticalMissing
                : 0u;
    }
    // Everything below is heavy TELEMETRY-ONLY aggregation — a 245-tile scan, the
    // 16384-brick sweep, the generation-queue/reservation/priority loops, and ~60 field
    // copies. RefreshStats is called HUNDREDS of times per frame from gen/evict
    // bookkeeping, and running this each time was the #1 profiled hot spot (~14% of frame
    // CPU on its own). It only feeds the PERF_SPARSE log + debug overlay, so run it at
    // most once per stats frame; (void) the unused voxel deltas on skipped calls.
    // Opt-in (engine main loop sets it): skip the heavy refresh if it already ran for
    // this stats frame. OFF by default so unit tests / isolated callers — which don't
    // advance m_lastStatsFrame — always get a fully refreshed snapshot.
    if (m_statsHeavyRefreshOncePerFrame &&
        m_lastFullStatsFrame == m_lastStatsFrame) {
        m_statsHeavyTelemetryRequestedThisFrame = false;
        (void)generatedVoxelLastFrame;
        (void)evictedVoxelLastFrame;
        return;
    }
    const bool willConsumeTelemetry =
        !m_statsHeavyRefreshOncePerFrame ||
        m_statsHeavyTelemetryRequestedThisFrame;
    if (!willConsumeTelemetry) {
        (void)generatedVoxelLastFrame;
        (void)evictedVoxelLastFrame;
        return;
    }
    m_statsHeavyTelemetryRequestedThisFrame = false;
    m_lastFullStatsFrame = m_lastStatsFrame;
    PruneAsyncVisibleReservations(m_lastStatsFrame);
    m_stats.missingInterestedTiles = 0;
    for (const SparseClipmapTileCoord& coord : m_interestSet) {
        if (m_slotByCoord.find(coord) == m_slotByCoord.end()) {
            ++m_stats.missingInterestedTiles;
        }
    }
    m_stats.residentVoxelNonAirSamples = 0;
    m_stats.residentVoxelSurfaceSamples = 0;
    m_stats.residentVoxelBricksByRing.fill(0u);
    m_stats.queuedVoxelBricksByRing.fill(0u);
    m_stats.interestedVoxelBricksByRing.fill(0u);
    m_stats.missingInterestedVoxelBricksByRing.fill(0u);
    for (const auto& [coord, slot] : m_voxelSlotByCoord) {
        if (coord.ring >= 0 &&
            static_cast<uint32_t>(coord.ring) < SPARSE_CLIPMAP_MAX_STATS_RINGS) {
            ++m_stats.residentVoxelBricksByRing[static_cast<uint32_t>(coord.ring)];
        }
        if (slot < m_voxelBricks.size()) {
            m_stats.residentVoxelNonAirSamples += m_voxelBricks[slot].nonAirSamples;
            m_stats.residentVoxelSurfaceSamples += m_voxelBricks[slot].surfaceSamples;
        }
    }
    m_stats.backlogVoxelOldestAge = 0;
    m_stats.backlogVoxelMaxAge = 0;
    m_stats.backlogVoxelAge0To30 = 0;
    m_stats.backlogVoxelAge31To90 = 0;
    m_stats.backlogVoxelAge91To180 = 0;
    m_stats.backlogVoxelAge181Plus = 0;
    m_stats.visiblePriorityVoxelBricks = 0;
    m_stats.cachePriorityVoxelBricks = 0;
    m_stats.queuedVisiblePriorityVoxelBricks = 0;
    m_stats.queuedCachePriorityVoxelBricks = 0;
    m_stats.visiblePriorityBacklogMaxAge = 0;
    m_stats.cachePriorityBacklogMaxAge = 0;
    m_stats.asyncVisibleReservations = static_cast<uint32_t>(
        std::min<size_t>(
            m_asyncVisibleReservations.size(),
            static_cast<size_t>(std::numeric_limits<uint32_t>::max())));
    m_stats.asyncVisibleReservationsDue = 0u;
    m_stats.asyncVisibleReservationsOverdue = 0u;
    m_stats.asyncVisibleReservationBacklogMaxAge = 0u;
    for (const auto& [coord, reservation] : m_asyncVisibleReservations) {
        (void)coord;
        if (reservation.deadlineFrame <= m_lastStatsFrame) {
            ++m_stats.asyncVisibleReservationsDue;
        }
        if (reservation.deadlineFrame < m_lastStatsFrame) {
            ++m_stats.asyncVisibleReservationsOverdue;
        }
        if (m_lastStatsFrame >= reservation.firstFrame) {
            m_stats.asyncVisibleReservationBacklogMaxAge =
                std::max(
                    m_stats.asyncVisibleReservationBacklogMaxAge,
                    m_lastStatsFrame - reservation.firstFrame);
        }
    }
    for (auto it = m_visiblePriorityVoxelSet.begin();
         it != m_visiblePriorityVoxelSet.end();) {
        const SparseVoxelClipmapCoord coord = *it;
        if ((!m_voxelInterestSet.empty() && m_voxelInterestSet.find(coord) == m_voxelInterestSet.end()) ||
            m_voxelSlotByCoord.find(coord) != m_voxelSlotByCoord.end() ||
            m_queuedVoxelSet.find(coord) == m_queuedVoxelSet.end()) {
            it = m_visiblePriorityVoxelSet.erase(it);
            continue;
        }
        ++m_stats.visiblePriorityVoxelBricks;
        ++it;
    }
    for (const SparseVoxelClipmapCoord& coord : m_voxelGenerationQueue) {
        if (coord.ring >= 0 &&
            static_cast<uint32_t>(coord.ring) < SPARSE_CLIPMAP_MAX_STATS_RINGS) {
            ++m_stats.queuedVoxelBricksByRing[static_cast<uint32_t>(coord.ring)];
        }
        const bool visiblePriority =
            m_visiblePriorityVoxelSet.find(coord) != m_visiblePriorityVoxelSet.end() ||
            m_asyncVisibleReservations.find(coord) != m_asyncVisibleReservations.end();
        if (visiblePriority) {
            ++m_stats.queuedVisiblePriorityVoxelBricks;
        } else {
            ++m_stats.queuedCachePriorityVoxelBricks;
        }
        const auto firstFrameIt = m_voxelBacklogFirstFrame.find(coord);
        if (firstFrameIt != m_voxelBacklogFirstFrame.end() &&
            m_lastStatsFrame >= firstFrameIt->second) {
            const uint32_t age = m_lastStatsFrame - firstFrameIt->second;
            m_stats.backlogVoxelMaxAge = std::max(m_stats.backlogVoxelMaxAge, age);
            if (visiblePriority) {
                m_stats.visiblePriorityBacklogMaxAge =
                    std::max(m_stats.visiblePriorityBacklogMaxAge, age);
            } else {
                m_stats.cachePriorityBacklogMaxAge =
                    std::max(m_stats.cachePriorityBacklogMaxAge, age);
            }
            if (age <= 30u) {
                ++m_stats.backlogVoxelAge0To30;
            } else if (age <= 90u) {
                ++m_stats.backlogVoxelAge31To90;
            } else if (age <= 180u) {
                ++m_stats.backlogVoxelAge91To180;
            } else {
                ++m_stats.backlogVoxelAge181Plus;
            }
        }
    }
    m_stats.backlogVoxelOldestAge = m_stats.backlogVoxelMaxAge;
    m_stats.interestedVoxelBricks = static_cast<uint32_t>(m_voxelInterestSet.size());
    m_stats.missingInterestedVoxelBricks = 0;
    m_stats.visiblePriorityTaggedLastFrame = m_visiblePriorityTaggedLastFrame;
    m_stats.visiblePriorityPrioritizedLastFrame = m_visiblePriorityPrioritizedLastFrame;
    m_stats.fallbackValidityClassifierActive = m_config.fallbackValidityClassifier ? 1u : 0u;
    m_stats.fallbackContractDiagnosticsActive = m_config.fallbackContractDiagnostics ? 1u : 0u;
    m_stats.farSvoFallbackProofActive = m_config.farSvoFallbackProof ? 1u : 0u;
    m_stats.asyncNoncriticalGenerationActive =
        (m_config.asyncNoncriticalGeneration ||
         m_config.asyncVisibleCriticalGeneration) ? 1u : 0u;
    if (m_config.asyncNoncriticalGeneration ||
        m_config.asyncVisibleCriticalGeneration) {
        std::lock_guard<std::mutex> lock(m_asyncNoncriticalGenerationMutex);
        m_stats.asyncNoncriticalGenerationQueueDepth =
            static_cast<uint32_t>(std::min<size_t>(
                m_asyncNoncriticalGenerationQueue.size(),
                static_cast<size_t>(std::numeric_limits<uint32_t>::max())));
        m_stats.asyncNoncriticalGenerationResultDepth =
            static_cast<uint32_t>(std::min<size_t>(
                m_asyncNoncriticalGenerationResults.size(),
                static_cast<size_t>(std::numeric_limits<uint32_t>::max())));
        m_stats.asyncNoncriticalGenerationPending =
            static_cast<uint32_t>(std::min<size_t>(
                m_asyncNoncriticalGenerationPending.size(),
                static_cast<size_t>(std::numeric_limits<uint32_t>::max())));
    } else {
        m_stats.asyncNoncriticalGenerationQueueDepth = 0u;
        m_stats.asyncNoncriticalGenerationResultDepth = 0u;
        m_stats.asyncNoncriticalGenerationPending = 0u;
    }
    m_stats.asyncNoncriticalGenerationEnqueuedLastFrame =
        m_asyncNoncriticalGenerationEnqueuedLastFrame;
    m_stats.asyncNoncriticalGenerationCompletedLastFrame =
        m_asyncNoncriticalGenerationCompletedLastFrame;
    m_stats.asyncNoncriticalGenerationAppliedLastFrame =
        m_asyncNoncriticalGenerationAppliedLastFrame;
    m_stats.asyncNoncriticalGenerationDiscardedLastFrame =
        m_asyncNoncriticalGenerationDiscardedLastFrame;
    m_stats.asyncNoncriticalGenerationDuplicateSyncLastFrame =
        m_asyncNoncriticalGenerationDuplicateSyncLastFrame;
    m_stats.asyncVisibleCriticalGenerationEnqueuedLastFrame =
        m_asyncVisibleCriticalGenerationEnqueuedLastFrame;
    m_stats.asyncVisibleCriticalGenerationCompletedLastFrame =
        m_asyncVisibleCriticalGenerationCompletedLastFrame;
    m_stats.asyncVisibleCriticalGenerationAppliedLastFrame =
        m_asyncVisibleCriticalGenerationAppliedLastFrame;
    m_stats.asyncVisibleCriticalGenerationDiscardedLastFrame =
        m_asyncVisibleCriticalGenerationDiscardedLastFrame;
    m_stats.asyncVisibleCriticalGenerationDuplicateSyncLastFrame =
        m_asyncVisibleCriticalGenerationDuplicateSyncLastFrame;
    m_stats.asyncVisibleReservationAppliedLastFrame =
        m_asyncVisibleReservationAppliedLastFrame;
    m_stats.asyncVisibleReservationApplyDeferredLastFrame =
        m_asyncVisibleReservationApplyDeferredLastFrame;
    m_stats.asyncVisibleReservationApplyLimitLastFrame =
        m_asyncVisibleReservationApplyLimitLastFrame;
    m_stats.asyncNoncriticalGenerationWorkerMsLastFrame =
        m_asyncNoncriticalGenerationWorkerMsLastFrame;
    m_stats.asyncNoncriticalGenerationApplyMsLastFrame =
        m_asyncNoncriticalGenerationApplyMsLastFrame;
    m_stats.persistentVoxelPumpWaitMsLastFrame =
        m_persistentVoxelPumpWaitMsLastFrame;
    m_stats.asyncNoncriticalGenerationWaitMsLastFrame =
        m_asyncNoncriticalGenerationWaitMsLastFrame;
    m_stats.predictedVisibleAdmissionSamplesLastFrame =
        m_predictedVisibleAdmissionSamplesLastFrame;
    m_stats.predictedVisibleAdmissionSnapshotMsLastFrame =
        m_predictedVisibleAdmissionSnapshotMsLastFrame;
    m_stats.predictedVisibleAdmissionRebuildMsLastFrame =
        m_predictedVisibleAdmissionRebuildMsLastFrame;
    m_stats.predictedVisibleAdmissionRestoreMsLastFrame =
        m_predictedVisibleAdmissionRestoreMsLastFrame;
    m_stats.predictedVisibleAdmissionQueueMsLastFrame =
        m_predictedVisibleAdmissionQueueMsLastFrame;
    m_stats.missingFallbackValidVoxelBricks = 0;
    m_stats.missingFallbackInvalidVoxelBricks = 0;
    m_stats.missingFallbackUnknownVoxelBricks = 0;
    m_stats.highAltitudeCurrentInterestVoxelBricks =
        (m_config.fallbackValidityClassifier && m_lastCameraYForStats > 384.0f)
            ? m_stats.interestedVoxelBricks
            : 0u;
    m_stats.highAltitudeFallbackValidVoxelBricks = 0;
    m_stats.highAltitudeFallbackInvalidVoxelBricks = 0;
    m_stats.highAltitudeFallbackUnknownVoxelBricks = 0;
    m_stats.finerLodFallbackAvailableVoxelBricks = 0;
    m_stats.lowerLodFallbackAvailableVoxelBricks = 0;
    m_stats.farSvoFallbackAvailableVoxelBricks = 0;
    m_stats.waterFallbackAvailableVoxelBricks = 0;
    m_stats.skyFallbackAvailableVoxelBricks = 0;
    m_stats.oldResidentFallbackAvailableVoxelBricks = 0;
    m_stats.fallbackRejectNoLowerLod = 0;
    m_stats.fallbackRejectFarSvoOutOfDomain = 0;
    m_stats.fallbackRejectShorelineMixedCell = 0;
    m_stats.fallbackRejectNearCamera = 0;
    m_stats.fallbackRejectScreenCritical = 0;
    m_stats.fallbackRejectUnknownOwner = 0;
    m_stats.asyncEligibleVoxelBricks = 0;
    m_stats.syncRequiredVoxelBricks = 0;
    m_stats.contractCpuProvableValid = 0;
    m_stats.contractCpuProvableInvalid = 0;
    m_stats.contractCpuUnknown = 0;
    m_stats.contractShaderOnlyUnknown = 0;
    m_stats.contractFinerValid = 0;
    m_stats.contractFinerInvalid = 0;
    m_stats.contractFinerUnknown = 0;
    m_stats.contractCoarserValid = 0;
    m_stats.contractCoarserRejectedHighAlt = 0;
    m_stats.contractCoarserRejectedRayAngle = 0;
    m_stats.contractCoarserRejectedError = 0;
    m_stats.contractCoarserMissing = 0;
    m_stats.contractFarSvoDomainValid = 0;
    m_stats.contractFarSvoDomainInvalid = 0;
    m_stats.contractFarSvoMaterialValid = 0;
    m_stats.contractFarSvoMaterialUnknown = 0;
    m_stats.contractFarSvoRejected = 0;
    m_stats.contractWaterValid = 0;
    m_stats.contractWaterRejectedShoreline = 0;
    m_stats.contractWaterUnknown = 0;
    m_stats.contractSkyValid = 0;
    m_stats.contractSkyUnknown = 0;
    m_stats.contractPreviousResidentValid = 0;
    m_stats.contractPreviousResidentStale = 0;
    m_stats.contractPublicReadinessRejected = 0;
    m_stats.contractEditStampRejected = 0;
    m_stats.contractMixedOwnerUnknown = 0;
    m_stats.contractNearCameraRejected = 0;
    m_stats.contractScreenCriticalRejected = 0;
    m_stats.contractCoverageEmergencyRejected = 0;
    m_stats.contractHighAltRejected = 0;
    m_stats.contractValidButNotDeferredReason = 0;
    m_stats.contractInvalidReasonTop1 = 0;
    m_stats.contractUnknownReasonTop1 = 0;
    const bool classifyFallback = m_config.fallbackValidityClassifier;
    const bool diagnoseContract = m_config.fallbackContractDiagnostics;
    const bool diagnoseFarSvo = diagnoseContract && m_config.farSvoFallbackProof;
    const bool highAltitudeFallbackView = m_lastCameraYForStats > 384.0f;
    for (const SparseVoxelClipmapCoord& coord : m_voxelInterestSet) {
        if (coord.ring >= 0 &&
            static_cast<uint32_t>(coord.ring) < SPARSE_CLIPMAP_MAX_STATS_RINGS) {
            ++m_stats.interestedVoxelBricksByRing[static_cast<uint32_t>(coord.ring)];
        }
        if (m_voxelSlotByCoord.find(coord) == m_voxelSlotByCoord.end()) {
            ++m_stats.missingInterestedVoxelBricks;
            if (coord.ring >= 0 &&
                static_cast<uint32_t>(coord.ring) < SPARSE_CLIPMAP_MAX_STATS_RINGS) {
                ++m_stats.missingInterestedVoxelBricksByRing[static_cast<uint32_t>(coord.ring)];
            }
            if (classifyFallback) {
                const bool completeFinerCoverage = HasCompleteFinerVoxelCoverage(coord);
                const bool coarserParentAvailable = HasCoarserVoxelParent(coord);
                const bool farSvoDomainAvailable =
                    diagnoseFarSvo && MissingBrickWithinFarSvoDomain(coord);
                if (completeFinerCoverage) {
                    ++m_stats.finerLodFallbackAvailableVoxelBricks;
                    ++m_stats.missingFallbackValidVoxelBricks;
                    ++m_stats.asyncEligibleVoxelBricks;
                    if (diagnoseContract) {
                        ++m_stats.contractCpuProvableValid;
                        ++m_stats.contractFinerValid;
                    }
                    if (highAltitudeFallbackView) {
                        ++m_stats.highAltitudeFallbackValidVoxelBricks;
                    }
                } else {
                    const bool screenCritical =
                        coord.ring >= 0 && static_cast<uint32_t>(coord.ring) < 2u;
                    if (coarserParentAvailable) {
                        ++m_stats.lowerLodFallbackAvailableVoxelBricks;
                        if (diagnoseContract) {
                            if (highAltitudeFallbackView) {
                                ++m_stats.contractCoarserRejectedHighAlt;
                            } else {
                                ++m_stats.contractCoarserRejectedRayAngle;
                            }
                        }
                    } else {
                        ++m_stats.fallbackRejectNoLowerLod;
                        if (diagnoseContract) {
                            ++m_stats.contractCoarserMissing;
                        }
                    }

                    if (diagnoseContract) {
                        ++m_stats.contractFinerInvalid;
                        if (diagnoseFarSvo) {
                            if (farSvoDomainAvailable) {
                                ++m_stats.farSvoFallbackAvailableVoxelBricks;
                                ++m_stats.contractFarSvoDomainValid;
                                ++m_stats.contractFarSvoMaterialUnknown;
                            } else {
                                ++m_stats.fallbackRejectFarSvoOutOfDomain;
                                ++m_stats.contractFarSvoDomainInvalid;
                                ++m_stats.contractFarSvoRejected;
                            }
                        }
                    }
                    if (screenCritical) {
                        ++m_stats.missingFallbackInvalidVoxelBricks;
                        ++m_stats.fallbackRejectScreenCritical;
                        if (diagnoseContract) {
                            ++m_stats.contractCpuProvableInvalid;
                            ++m_stats.contractScreenCriticalRejected;
                        }
                        if (coord.ring == 0) {
                            ++m_stats.fallbackRejectNearCamera;
                            if (diagnoseContract) {
                                ++m_stats.contractNearCameraRejected;
                            }
                        }
                        if (highAltitudeFallbackView) {
                            ++m_stats.highAltitudeFallbackInvalidVoxelBricks;
                            if (diagnoseContract) {
                                ++m_stats.contractHighAltRejected;
                            }
                        }
                    } else {
                        // Coarser mid-voxel parents are ray- and view-dependent
                        // in PS_Raymarch, and high-alt views explicitly reject
                        // them. Far-SVO/water/sky validity is also decided per
                        // ray in shader space, so CPU cannot safely defer this
                        // brick unless finer resident coverage already proved it.
                        ++m_stats.missingFallbackUnknownVoxelBricks;
                        ++m_stats.fallbackRejectUnknownOwner;
                        if (diagnoseContract) {
                            ++m_stats.contractCpuUnknown;
                            ++m_stats.contractShaderOnlyUnknown;
                            ++m_stats.contractMixedOwnerUnknown;
                            ++m_stats.contractWaterUnknown;
                            ++m_stats.contractSkyUnknown;
                            if (highAltitudeFallbackView) {
                                ++m_stats.contractHighAltRejected;
                            }
                        }
                        if (highAltitudeFallbackView) {
                            ++m_stats.highAltitudeFallbackUnknownVoxelBricks;
                        }
                    }
                    ++m_stats.syncRequiredVoxelBricks;
                }
            }
        }
    }
    m_stats.cachePriorityVoxelBricks =
        m_stats.missingInterestedVoxelBricks > m_stats.visiblePriorityVoxelBricks
            ? m_stats.missingInterestedVoxelBricks - m_stats.visiblePriorityVoxelBricks
            : 0u;
    if (diagnoseContract) {
        if (m_stats.contractNearCameraRejected > 0u) {
            m_stats.contractInvalidReasonTop1 = 1u;
        } else if (m_stats.contractScreenCriticalRejected > 0u) {
            m_stats.contractInvalidReasonTop1 = 2u;
        } else if (m_stats.contractHighAltRejected > 0u) {
            m_stats.contractInvalidReasonTop1 = 3u;
        } else if (m_stats.contractFarSvoDomainInvalid > 0u) {
            m_stats.contractInvalidReasonTop1 = 4u;
        } else if (m_stats.contractCoarserMissing > 0u) {
            m_stats.contractInvalidReasonTop1 = 5u;
        }

        if (m_stats.contractFarSvoMaterialUnknown > 0u) {
            m_stats.contractUnknownReasonTop1 = 1u;
        } else if (m_stats.contractMixedOwnerUnknown > 0u) {
            m_stats.contractUnknownReasonTop1 = 2u;
        } else if (m_stats.contractCoarserRejectedRayAngle > 0u) {
            m_stats.contractUnknownReasonTop1 = 3u;
        } else if (m_stats.contractWaterUnknown > 0u) {
            m_stats.contractUnknownReasonTop1 = 4u;
        } else if (m_stats.contractSkyUnknown > 0u) {
            m_stats.contractUnknownReasonTop1 = 5u;
        }
        if (m_stats.contractCpuProvableValid > 0u &&
            m_stats.asyncNoncriticalGenerationActive == 0u) {
            m_stats.contractValidButNotDeferredReason = 1u;
        }
    }
    m_stats.generatedVoxelBricksLastFrame = generatedVoxelLastFrame;
    m_stats.evictedVoxelBricksLastFrame = evictedVoxelLastFrame;
    m_stats.generatedVoxelBricksByRingLastFrame = m_generatedVoxelBricksByRingLastFrame;
    m_stats.sharedVoxelColumnCacheActive = m_config.sharedVoxelColumnCache ? 1u : 0u;
    m_stats.sharedVoxelColumnCacheEntries = static_cast<uint32_t>(
        std::min<size_t>(
            m_sharedVoxelColumnCache.size(),
            static_cast<size_t>(std::numeric_limits<uint32_t>::max())));
    m_stats.sharedVoxelColumnHeightHitsLastFrame = m_sharedVoxelColumnHeightHitsLastFrame;
    m_stats.sharedVoxelColumnHeightMissesLastFrame = m_sharedVoxelColumnHeightMissesLastFrame;
    m_stats.sharedVoxelColumnReliefHitsLastFrame = m_sharedVoxelColumnReliefHitsLastFrame;
    m_stats.sharedVoxelColumnReliefMissesLastFrame = m_sharedVoxelColumnReliefMissesLastFrame;
    m_stats.directVoxelFootprintColumnsActive = m_config.directVoxelFootprintColumns ? 1u : 0u;
    m_stats.parallelWorkerColumnCacheActive = m_config.parallelWorkerColumnCache ? 1u : 0u;
    m_stats.parallelWorkerColumnCacheEntries = m_parallelWorkerColumnCacheEntriesLastFrame;
    m_stats.parallelWorkerColumnHeightHitsLastFrame = m_parallelWorkerColumnHeightHitsLastFrame;
    m_stats.parallelWorkerColumnHeightMissesLastFrame = m_parallelWorkerColumnHeightMissesLastFrame;
    m_stats.parallelWorkerColumnReliefHitsLastFrame = m_parallelWorkerColumnReliefHitsLastFrame;
    m_stats.parallelWorkerColumnReliefMissesLastFrame = m_parallelWorkerColumnReliefMissesLastFrame;
    m_stats.parallelVoxelPumpActive = m_parallelVoxelPumpBricksLastFrame != 0u ? 1u : 0u;
    m_stats.parallelVoxelPumpBricksLastFrame = m_parallelVoxelPumpBricksLastFrame;
    m_stats.parallelVoxelPumpWorkersLastFrame = m_parallelVoxelPumpWorkersLastFrame;
    m_stats.parallelVoxelPumpWallMsLastFrame = m_parallelVoxelPumpWallMsLastFrame;
    m_stats.persistentVoxelPumpWaitMsLastFrame = m_persistentVoxelPumpWaitMsLastFrame;
    m_stats.asyncNoncriticalGenerationWaitMsLastFrame =
        m_asyncNoncriticalGenerationWaitMsLastFrame;
    m_stats.interestReusedLastFrame = m_interestReusedLastFrame;
    m_stats.voxelInterestRingsRebuiltLastFrame = m_voxelInterestRingsRebuiltLastFrame;
    m_stats.voxelInterestBudgetedRebuildsLastFrame = m_voxelInterestBudgetedRebuildsLastFrame;
    m_stats.backlogAwarePumpActive = m_config.backlogAwarePump ? 1u : 0u;
    m_stats.pumpBudgetMs = m_effectivePumpBudgetMsLastFrame;
    m_stats.pumpBudgetHitLastFrame = m_pumpBudgetHitLastFrame;
    m_stats.prunedVoxelBacklogLastFrame = m_prunedVoxelBacklogLastFrame;
    m_stats.newlyInterestedTilesLastFrame = m_newlyInterestedTilesLastFrame;
    m_stats.newlyInterestedVoxelBricksLastFrame = m_newlyInterestedVoxelBricksLastFrame;
    m_stats.noLongerInterestedTilesLastFrame = m_noLongerInterestedTilesLastFrame;
    m_stats.noLongerInterestedVoxelBricksLastFrame = m_noLongerInterestedVoxelBricksLastFrame;
    m_stats.residentInterestedTiles = m_residentInterestedTilesLastFrame;
    m_stats.residentInterestedVoxelBricks = m_residentInterestedVoxelBricksLastFrame;
    m_stats.reusedInterestedTilesLastFrame = m_reusedInterestedTilesLastFrame;
    m_stats.reusedInterestedVoxelBricksLastFrame = m_reusedInterestedVoxelBricksLastFrame;
    m_stats.voxelInterestLineMsLastFrame = m_voxelInterestLineMsLastFrame;
    m_stats.voxelInterestAnchorMsLastFrame = m_voxelInterestAnchorMsLastFrame;
    m_stats.voxelInterestSortEmitMsLastFrame = m_voxelInterestSortEmitMsLastFrame;
    m_stats.voxelInterestBacklogMsLastFrame = m_voxelInterestBacklogMsLastFrame;
    m_stats.voxelInterestDiagnosticsMsLastFrame = m_voxelInterestDiagnosticsMsLastFrame;
    m_stats.voxelInterestCandidatesLastFrame = m_voxelInterestCandidatesLastFrame;
    m_stats.voxelInterestCandidateAttemptsLastFrame = m_voxelInterestCandidateAttemptsLastFrame;
    m_stats.voxelInterestCandidateDuplicateHitsLastFrame = m_voxelInterestCandidateDuplicateHitsLastFrame;
    m_stats.voxelInterestCandidateScoreUpdatesLastFrame = m_voxelInterestCandidateScoreUpdatesLastFrame;
    m_stats.voxelInterestCandidateMaxRingUniqueLastFrame = m_voxelInterestCandidateMaxRingUniqueLastFrame;
    m_stats.voxelInterestCandidateMaxRingAttemptsLastFrame = m_voxelInterestCandidateMaxRingAttemptsLastFrame;
    m_stats.voxelInterestLineCandidateAttemptsLastFrame = m_voxelInterestLineCandidateAttemptsLastFrame;
    m_stats.voxelInterestLineCandidateDuplicateHitsLastFrame = m_voxelInterestLineCandidateDuplicateHitsLastFrame;
    m_stats.voxelInterestLineCandidateScoreUpdatesLastFrame = m_voxelInterestLineCandidateScoreUpdatesLastFrame;
    m_stats.voxelInterestAnchorTerrainCandidateAttemptsLastFrame =
        m_voxelInterestAnchorTerrainCandidateAttemptsLastFrame;
    m_stats.voxelInterestAnchorTerrainCandidateDuplicateHitsLastFrame =
        m_voxelInterestAnchorTerrainCandidateDuplicateHitsLastFrame;
    m_stats.voxelInterestAnchorTerrainCandidateScoreUpdatesLastFrame =
        m_voxelInterestAnchorTerrainCandidateScoreUpdatesLastFrame;
    m_stats.voxelInterestAnchorFootprintCandidateAttemptsLastFrame =
        m_voxelInterestAnchorFootprintCandidateAttemptsLastFrame;
    m_stats.voxelInterestAnchorFootprintCandidateDuplicateHitsLastFrame =
        m_voxelInterestAnchorFootprintCandidateDuplicateHitsLastFrame;
    m_stats.voxelInterestAnchorFootprintCandidateScoreUpdatesLastFrame =
        m_voxelInterestAnchorFootprintCandidateScoreUpdatesLastFrame;
    m_stats.voxelInterestAnchorCameraCandidateAttemptsLastFrame =
        m_voxelInterestAnchorCameraCandidateAttemptsLastFrame;
    m_stats.voxelInterestAnchorCameraCandidateDuplicateHitsLastFrame =
        m_voxelInterestAnchorCameraCandidateDuplicateHitsLastFrame;
    m_stats.voxelInterestAnchorCameraCandidateScoreUpdatesLastFrame =
        m_voxelInterestAnchorCameraCandidateScoreUpdatesLastFrame;
    m_stats.voxelInterestEmittedLastFrame = m_voxelInterestEmittedLastFrame;
    m_stats.voxelInterestReusedLastFrame = m_voxelInterestReusedLastFrame;
    m_stats.voxelInterestReuseAgeLastFrame = m_voxelInterestReuseAgeLastFrame;
    m_stats.backlogVoxelEnqueuedLastFrame = m_backlogVoxelEnqueuedLastFrame;
    m_stats.backlogVoxelCarriedLastFrame = m_backlogVoxelCarriedLastFrame;
    m_stats.backlogVoxelPumpedLastFrame = m_backlogVoxelPumpedLastFrame;
    m_stats.backlogVoxelResidentSkipLastFrame = m_backlogVoxelResidentSkipLastFrame;
    m_stats.generateVoxelAvgMsLastFrame =
        m_generatedVoxelTimingCountLastFrame > 0u
            ? m_generatedVoxelMsAccumLastFrame / static_cast<float>(m_generatedVoxelTimingCountLastFrame)
            : 0.0f;
    m_stats.generateVoxelMaxMsLastFrame = m_generatedVoxelMaxMsLastFrame;
    uint32_t criticalMissing = 0;
    const uint32_t criticalRingCount = std::min<uint32_t>(2u, m_stats.voxelRingCount);
    for (uint32_t ring = 0u; ring < criticalRingCount; ++ring) {
        criticalMissing += m_stats.missingInterestedVoxelBricksByRing[ring];
    }
    m_stats.visibleCriticalMissingVoxelBricks = criticalMissing;
    m_stats.nonCriticalMissingVoxelBricks =
        m_stats.missingInterestedVoxelBricks > criticalMissing
            ? m_stats.missingInterestedVoxelBricks - criticalMissing
            : 0u;
}

} // namespace VENPOD::Simulation

