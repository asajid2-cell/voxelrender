#include "../Common/SharedTypes.hlsli"
#include "../Common/BitPacking.hlsli"

cbuffer FrameConstantsCB : register(b0) {
    FrameConstants frame;
}

Texture1D<float4> MaterialPalette : register(t1);
SamplerState PaletteSampler : register(s0);
RWStructuredBuffer<uint> RenderOwnershipStats : register(u0);
RWByteAddressBuffer TerrainAttemptMask : register(u1);
RWByteAddressBuffer TerrainAttemptMinDepthD24 : register(u2);
RWByteAddressBuffer TerrainAttemptMaxDepthD24 : register(u3);
RWByteAddressBuffer TerrainAttemptOwner3MinDepthD24 : register(u4);
RWByteAddressBuffer TerrainAttemptOwner3MaxDepthD24 : register(u5);
RWByteAddressBuffer TerrainAttemptOwner4MinDepthD24 : register(u6);
RWByteAddressBuffer TerrainAttemptOwner4MaxDepthD24 : register(u7);

struct SparseBrickPageEntry {
    int3 coord;
    uint pageIndex;
    uint generation;
    uint flags;
    uint occupancyWord0;
    uint occupancyWord1;
};

StructuredBuffer<uint> SparseBrickVoxelPool : register(t6);
StructuredBuffer<SparseBrickPageEntry> SparseBrickPageTable : register(t7);
StructuredBuffer<uint2> SparseBrickOccupancy : register(t8);
StructuredBuffer<uint> SparseBrickPageGenerations : register(t9);

static const uint RENDER_OWNER_SURFACE = 9u;
static const uint RENDER_OWNER_UNSAFE_NEAR_MISS = 10u;
static const uint RENDER_OWNER_FRAME = 8u;
static const uint RENDER_OWNER_WATER_CONTEXT = 12u;
static const uint RENDER_OWNER_FAR_SURFACE = 21u;
static const uint RENDER_OWNER_EXACT_SURFACE = 30u;
static const uint RENDER_OWNER_MID_SURFACE = 31u;
static const uint RENDER_OWNER_PROTECTED_MID_SURFACE = 32u;
static const uint RENDER_OWNER_PROTECTED_EXACT_SURFACE = 33u;
static const uint RENDER_OWNER_UNSAFE_SAMPLE_COUNT = 15u;
static const uint RENDER_OWNER_UNSAFE_SAMPLE_BRICK_X = 16u;
static const uint RENDER_OWNER_UNSAFE_SAMPLE_BRICK_Y = 17u;
static const uint RENDER_OWNER_UNSAFE_SAMPLE_BRICK_Z = 18u;
static const uint RENDER_OWNER_UNSAFE_SAMPLE_DIST = 19u;
static const uint RENDER_OWNER_UNSAFE_SAMPLE_LIST_BASE = 40u;
static const uint RENDER_OWNER_UNSAFE_SAMPLE_LIST_CAPACITY = 256u;
static const float FAR_SEA_LEVEL = -48.0f;
static const float FAR_WATER_SURFACE_Y = FAR_SEA_LEVEL + 1.0f;
static const uint SPARSE_BRICK_SIZE = 16u;
static const uint SPARSE_BRICK_VOXEL_COUNT = 4096u;
static const uint SPARSE_INVALID_PAGE = 0xFFFFFFFFu;
static const uint SPARSE_TOMBSTONE_PAGE = 0xFFFFFFFEu;
static const uint SPARSE_PAGE_TABLE_LOOKUP_PROBES = 256u;

struct PSInput {
    float4 position : SV_Position;
    float3 normal : NORMAL0;
    nointerpolation uint material : MATERIAL0;
    nointerpolation uint faceDirection : TEXCOORD2;
    nointerpolation uint debugMarker : TEXCOORD3;
    nointerpolation uint debugFaceExtent : TEXCOORD4;
    float distance : TEXCOORD0;
    float3 worldPos : TEXCOORD1;
};

float HashVoxelCell(float3 cell) {
    const float3 p = frac(cell * float3(0.1031f, 0.11369f, 0.13787f));
    return frac((p.x + p.y + p.z) * (p.x + p.y * 19.19f + p.z * 7.31f));
}

int FloorModInt(int value, int modulus) {
    int r = value % modulus;
    return r < 0 ? r + modulus : r;
}

int FloorDiv16(int value) {
    return value >= 0 ? value / 16 : -(((-value) + 15) / 16);
}

uint HashSparseBrickCoord(int3 coord) {
    uint hash = 2166136261u;
    hash = (hash ^ (uint)coord.x) * 16777619u;
    hash = (hash ^ (uint)coord.y) * 16777619u;
    hash = (hash ^ (uint)coord.z) * 16777619u;
    return hash;
}

uint SparseLocalIndex(uint3 localVoxel) {
    return localVoxel.x + localVoxel.y * SPARSE_BRICK_SIZE +
        localVoxel.z * SPARSE_BRICK_SIZE * SPARSE_BRICK_SIZE;
}

bool LookupSparseBrick(int3 brickCoord, uint tableCapacity, out SparseBrickPageEntry result) {
    result = (SparseBrickPageEntry)0;
    if (tableCapacity == 0u || (tableCapacity & (tableCapacity - 1u)) != 0u) {
        return false;
    }

    const uint mask = tableCapacity - 1u;
    const uint start = HashSparseBrickCoord(brickCoord) & mask;
    [loop]
    for (uint probe = 0u; probe < SPARSE_PAGE_TABLE_LOOKUP_PROBES; ++probe) {
        const uint slot = (start + probe) & mask;
        SparseBrickPageEntry entry = SparseBrickPageTable[slot];
        if (entry.pageIndex == SPARSE_INVALID_PAGE) {
            return false;
        }
        if (entry.pageIndex == SPARSE_TOMBSTONE_PAGE) {
            continue;
        }
        if (all(entry.coord == brickCoord)) {
            result = entry;
            return entry.generation != 0u;
        }
    }
    return false;
}

bool TrySampleSparseSurfaceVoxel(int3 worldVoxel, out uint voxel) {
    voxel = 0u;
    if (frame.sparseNearParams.x < 0.5f) {
        return false;
    }
    const uint maxPages = (uint)frame.sparseNearParams.y;
    const uint tableCapacity = (uint)frame.sparseNearParams.z;
    const int3 brickCoord = int3(
        FloorDiv16(worldVoxel.x),
        FloorDiv16(worldVoxel.y),
        FloorDiv16(worldVoxel.z));
    const uint3 localVoxel = uint3(
        (uint)FloorModInt(worldVoxel.x, 16),
        (uint)FloorModInt(worldVoxel.y, 16),
        (uint)FloorModInt(worldVoxel.z, 16));

    SparseBrickPageEntry entry;
    if (!LookupSparseBrick(brickCoord, tableCapacity, entry) || entry.pageIndex >= maxPages) {
        return false;
    }
    if (SparseBrickPageGenerations[entry.pageIndex] != entry.generation) {
        return false;
    }

    const uint3 subCoord = localVoxel >> 2u;
    const uint subIndex = subCoord.x + subCoord.y * 4u + subCoord.z * 16u;
    const uint2 pageOccupancy = SparseBrickOccupancy[entry.pageIndex];
    const uint occupancyWord = subIndex < 32u ? pageOccupancy.x : pageOccupancy.y;
    const uint occupancyBit = subIndex < 32u ? subIndex : subIndex - 32u;
    if (((occupancyWord >> occupancyBit) & 1u) == 0u) {
        return false;
    }

    voxel = SparseBrickVoxelPool[entry.pageIndex * SPARSE_BRICK_VOXEL_COUNT + SparseLocalIndex(localVoxel)];
    return true;
}

// Resolves the live material for a rasterized surface fragment. Sets liveErased
// when the live sparse voxel is RESIDENT and has been carved to air: the baked
// face is stale (e.g. an erase removed it) and the caller must discard so the 3D
// voxel raymarch behind it shows the real carve, instead of re-drawing the old
// terrain (which made erasing look like it did nothing).
uint ResolveSparseSurfaceMaterial(uint bakedMaterial, float3 worldPos, float3 normal,
                                  out bool liveErased) {
    liveErased = false;
    uint liveVoxel = 0u;
    // Sample the voxel CENTRE behind the face (half a voxel along -normal), not a
    // hair off the face. A tiny 0.01 offset sat right on the voxel boundary, so
    // per-fragment floating-point jitter in worldPos made floor() land in
    // different voxels for adjacent pixels of the same face - some discarded, some
    // not - which rendered an erased patch as a torn/speckled "fork-dragged"
    // surface instead of a clean hole. Half a voxel in lands every fragment of the
    // face in the same owning voxel, so the whole face discards or stays together.
    const int3 sampleVoxel = int3(floor(worldPos - normalize(normal) * 0.5f));
    if (TrySampleSparseSurfaceVoxel(sampleVoxel, liveVoxel)) {
        const uint liveMaterial = GetMaterial(liveVoxel);
        if (liveMaterial != MAT_AIR) {
            return liveMaterial;
        }
        // Resident and air = carved away. Stale baked face must not draw.
        liveErased = true;
    }
    return bakedMaterial;
}

float UnderwaterCaustic(float3 worldPos) {
    const float t = (float)(frame.frameIndex & 2047u) * 0.018f;
    const float a = sin(worldPos.x * 0.115f + worldPos.z * 0.071f + t);
    const float b = sin(worldPos.x * 0.047f - worldPos.z * 0.163f - t * 0.72f);
    const float c = sin((worldPos.x + worldPos.z + worldPos.y * 0.35f) * 0.091f + t * 1.37f);
    return saturate(0.50f + a * b * 0.24f + c * 0.14f);
}

float UnderwaterParticulate(float3 worldPos) {
    const float t = (float)(frame.frameIndex & 4095u) * 0.009f;
    const float a = sin(worldPos.x * 0.029f + worldPos.y * 0.061f + t);
    const float b = sin(worldPos.z * 0.037f - worldPos.y * 0.023f - t * 0.83f);
    return saturate(0.52f + a * 0.15f + b * 0.13f);
}

float3 SparseSurfaceMaterialVariation(float3 baseColor, uint material, float3 worldPos, float3 normal) {
    const float patch = HashVoxelCell(floor(worldPos / 9.0f));
    const float largePatch = HashVoxelCell(floor((worldPos + 31.0f) / 27.0f));
    const float slope = saturate((0.72f - normal.y) / 0.64f);
    const float highExposure = saturate((worldPos.y - 70.0f) / 190.0f);

    float3 varied = baseColor;
    if (material == MAT_STONE) {
        const float blendedPatch = lerp(patch, largePatch, 0.42f);
        const float3 coolStone = float3(0.38f, 0.41f, 0.36f);
        const float3 warmStone = float3(0.62f, 0.57f, 0.45f);
        const float3 weatheredStone = float3(0.42f, 0.50f, 0.32f);
        varied = lerp(coolStone, warmStone, blendedPatch * 0.72f + 0.14f);
        const float ledgeWeathering = (1.0f - slope) * smoothstep(0.54f, 0.92f, largePatch);
        const float lowWeathering = (1.0f - saturate((worldPos.y - FAR_SEA_LEVEL - 18.0f) / 170.0f));
        varied = lerp(varied, weatheredStone, saturate(ledgeWeathering * 0.28f + lowWeathering * 0.20f));
    } else if (material == MAT_DIRT) {
        const float3 grassDirt = float3(0.36f, 0.52f, 0.25f);
        const float3 exposedDirt = float3(0.48f, 0.42f, 0.31f);
        const float3 dryScrub = float3(0.50f, 0.49f, 0.32f);
        varied = lerp(grassDirt, exposedDirt, slope * 0.68f + highExposure * 0.22f);
        varied = lerp(varied, dryScrub, smoothstep(0.62f, 0.94f, largePatch) * 0.22f);
    } else if (material == MAT_SAND) {
        const float3 dampSand = float3(0.58f, 0.53f, 0.36f);
        const float3 drySand = float3(0.78f, 0.70f, 0.44f);
        varied = lerp(dampSand, drySand, patch * 0.72f + (1.0f - slope) * 0.18f);
    }

    const float variationStrength = material == MAT_STONE ? 0.58f : 0.44f;
    return lerp(baseColor, varied, variationStrength);
}

float3 DebugMaterialColor(uint material) {
    if (material == MAT_WATER) {
        return float3(0.05f, 0.38f, 1.0f);
    }
    if (material == MAT_SAND) {
        return float3(1.0f, 0.84f, 0.12f);
    }
    if (material == MAT_DIRT) {
        return float3(0.18f, 0.78f, 0.20f);
    }
    if (material == MAT_STONE) {
        return float3(0.55f, 0.55f, 0.55f);
    }
    if (material == MAT_AIR) {
        return float3(0.03f, 0.04f, 0.06f);
    }
    if (material == MAT_BEDROCK) {
        return float3(0.12f, 0.12f, 0.13f);
    }
    if (material == MAT_GLASS) {
        return float3(0.70f, 0.95f, 1.0f);
    }
    return float3(1.0f, 0.10f, 0.90f);
}

float3 DebugSurfaceOwnerMaterialColor(uint material) {
    const float3 materialColor = DebugMaterialColor(material);
    const float3 exactSurfaceTint = float3(0.95f, 0.95f, 0.95f);
    return saturate(materialColor * 0.86f + exactSurfaceTint * 0.14f);
}

bool UseXzSurfaceClipMetric() {
    if (frame.debugMode == 91u) {
        return false;
    }
    return frame.nearOwnershipParams.x > 0.5f ||
        frame.debugMode == 90u ||
        frame.debugMode == 92u;
}

float SurfaceClipMetricForDebug(float3 worldPos) {
    const float3 cameraToPixel = worldPos - frame.cameraPosition.xyz;
    return UseXzSurfaceClipMetric()
        ? length(cameraToPixel.xz)
        : length(cameraToPixel);
}

bool RenderOwnershipEnabled(bool recordOwnershipStats) {
    return recordOwnershipStats && frame.farFieldGridParams.w > 0.5f;
}

void RecordUnsafeSparseMissSample(
    int3 brickCoord,
    float distanceFromCamera,
    bool recordOwnershipStats) {
    if (!RenderOwnershipEnabled(recordOwnershipStats)) {
        return;
    }

    uint writeIndex = 0u;
    InterlockedAdd(RenderOwnershipStats[RENDER_OWNER_UNSAFE_SAMPLE_COUNT], 1u, writeIndex);
    if (writeIndex == 0u) {
        RenderOwnershipStats[RENDER_OWNER_UNSAFE_SAMPLE_BRICK_X] = (uint)brickCoord.x;
        RenderOwnershipStats[RENDER_OWNER_UNSAFE_SAMPLE_BRICK_Y] = (uint)brickCoord.y;
        RenderOwnershipStats[RENDER_OWNER_UNSAFE_SAMPLE_BRICK_Z] = (uint)brickCoord.z;
        RenderOwnershipStats[RENDER_OWNER_UNSAFE_SAMPLE_DIST] =
            (uint)min(max(distanceFromCamera, 0.0f), 1000000.0f);
    }

    uint h = (uint)brickCoord.x * 73856093u;
    h ^= (uint)brickCoord.y * 19349663u;
    h ^= (uint)brickCoord.z * 83492791u;
    h ^= (uint)frame.frameIndex * 2654435761u;
    const uint sampleSlot = h % RENDER_OWNER_UNSAFE_SAMPLE_LIST_CAPACITY;
    const uint base = RENDER_OWNER_UNSAFE_SAMPLE_LIST_BASE + sampleSlot * 4u;
    RenderOwnershipStats[base + 0u] = (uint)brickCoord.x;
    RenderOwnershipStats[base + 1u] = (uint)brickCoord.y;
    RenderOwnershipStats[base + 2u] = (uint)brickCoord.z;
    RenderOwnershipStats[base + 3u] =
        (uint)min(max(distanceFromCamera, 0.0f), 1000000.0f);
    RenderOwnershipStats[RENDER_OWNER_FRAME] = frame.frameIndex;
}

#if defined(VENPOD_SPARSE_SURFACE_EARLY_DEPTH) && VENPOD_SPARSE_SURFACE_EARLY_DEPTH
[earlydepthstencil]
#endif
float4 ShadeSparseSurface(PSInput input, bool recordOwnershipStats) {
    const float surfaceDistance = distance(input.worldPos, frame.cameraPosition.xyz);
    const float exactNearDistance = max(frame.exactNearParams.x, 0.0f);
    const uint surfaceDebugPassKind = (uint)frame.surfaceRasterParams.w;
    const bool exactSurfacePass = surfaceDebugPassKind == 1u;
    const bool midSurfacePass = surfaceDebugPassKind == 2u;
    const float publicExactSurfaceDistance =
        max(max(frame.exactNearParams.z, frame.exactNearParams.x), 1.0f);
    const bool protectedExactSurfaceZone =
        SurfaceClipMetricForDebug(input.worldPos) <= publicExactSurfaceDistance;
    const bool terrainOwnershipContractActive = frame.exactNearParams.w > 0.5f;
    const bool debugBakedSurfaceMaterialOnly = frame.debugMode == 72u;
    const bool debugLiveSurfaceMaterialDelta = frame.debugMode == 73u;
    const bool debugKeepLiveErasedSurfaceFaces = frame.debugMode == 74u;
    bool liveErased = false;
    const uint material = (!debugBakedSurfaceMaterialOnly && exactSurfacePass)
        ? ResolveSparseSurfaceMaterial(input.material, input.worldPos, input.normal, liveErased)
        : input.material;
    // Only honour the erase-discard within the EXACT near-surface range. There the
    // baked faces align with single voxels, so a live-air sample reliably means
    // "this voxel was carved" -> drop the fragment and let the voxel raymarch show
    // the carve. On the coarse mid-height mesh (beyond the near range) a face does
    // NOT align with a voxel, so the inward sample can hit air on unedited terrain;
    // discarding there punched black holes. Mid-distance carves are owned by the
    // voxel layers separately, not by this raster discard.
    const float eraseDiscardRange = exactNearDistance > 0.0f
        ? exactNearDistance
        : 192.0f;
    if (!debugBakedSurfaceMaterialOnly && !debugLiveSurfaceMaterialDelta &&
        !debugKeepLiveErasedSurfaceFaces &&
        liveErased && surfaceDistance <= eraseDiscardRange) {
        discard;
    }
    const float protectedSurfaceDistance = max(exactNearDistance + 768.0f, 1536.0f);
    const bool aboveWaterView = frame.cameraPosition.y >= FAR_WATER_SURFACE_Y - 0.5f;
    const bool sparseWaterVoxelOccludedByPlane = false;
    float waterPlaneT = 0.0f;
    bool deterministicWaterBeforeSurface = false;
    if (material != MAT_WATER && aboveWaterView) {
        const float3 toSurface = input.worldPos - frame.cameraPosition.xyz;
        const float rayLength = length(toSurface);
        if (rayLength > 0.001f) {
            const float3 rayDir = toSurface / rayLength;
            if (rayDir.y < -0.0001f) {
                waterPlaneT = (FAR_WATER_SURFACE_Y - frame.cameraPosition.y) / rayDir.y;
                deterministicWaterBeforeSurface =
                    waterPlaneT >= 4.0f &&
                    waterPlaneT < rayLength - 0.25f &&
                    input.worldPos.y < FAR_WATER_SURFACE_Y + 18.0f;
            }
        }
    }
    const bool sparseSubmergedTerrainOccludedByPlane =
        material != MAT_WATER &&
        aboveWaterView &&
        (input.worldPos.y < FAR_WATER_SURFACE_Y - 0.05f ||
         deterministicWaterBeforeSurface);
    if (RenderOwnershipEnabled(recordOwnershipStats)) {
        InterlockedAdd(RenderOwnershipStats[RENDER_OWNER_SURFACE], 1u);
        if (exactSurfacePass) {
            InterlockedAdd(RenderOwnershipStats[RENDER_OWNER_EXACT_SURFACE], 1u);
            if (protectedExactSurfaceZone) {
                InterlockedAdd(RenderOwnershipStats[RENDER_OWNER_PROTECTED_EXACT_SURFACE], 1u);
            }
        } else if (midSurfacePass) {
            InterlockedAdd(RenderOwnershipStats[RENDER_OWNER_MID_SURFACE], 1u);
            if (protectedExactSurfaceZone && !terrainOwnershipContractActive) {
                InterlockedAdd(RenderOwnershipStats[RENDER_OWNER_PROTECTED_MID_SURFACE], 1u);
            }
        }
        if (exactNearDistance > 0.0f && surfaceDistance > protectedSurfaceDistance) {
            InterlockedAdd(RenderOwnershipStats[RENDER_OWNER_FAR_SURFACE], 1u);
        }
        RenderOwnershipStats[RENDER_OWNER_FRAME] = frame.frameIndex;
    }

    if (sparseWaterVoxelOccludedByPlane ||
        sparseSubmergedTerrainOccludedByPlane) {
        // Exact water surfaces are generated sparse geometry and should own
        // when resident. Only discard terrain that is actually below the
        // deterministic water surface; the analytic plane is the fallback for
        // missing/far water, not a replacement for exact water drawables.
        if (frame.debugMode == 97u) {
            // Debug 97: show what the submerged discard removes (coverage-void probe).
            return float4(0.0f, 1.0f, 1.0f, 1.0f);
        }
        discard;
    }

    if (surfaceDebugPassKind == 2u &&
        input.debugFaceExtent >= 4u &&
        SurfaceClipMetricForDebug(input.worldPos) <= publicExactSurfaceDistance) {
        const int3 worldVoxel =
            int3(floor(input.worldPos - normalize(input.normal) * 0.5f));
        const int3 brickCoord = int3(
            FloorDiv16(worldVoxel.x),
            FloorDiv16(worldVoxel.y),
            FloorDiv16(worldVoxel.z));
        RecordUnsafeSparseMissSample(
            brickCoord,
            max(SurfaceClipMetricForDebug(input.worldPos), 1.0f),
            recordOwnershipStats);
    }

    if (frame.debugMode == 75u && input.debugMarker != 0u) {
        return float4(1.0f, 0.0f, 1.0f, 1.0f);
    }
    if (frame.debugMode == 76u && input.debugMarker != 0u) {
        return float4(1.0f, 0.0f, 1.0f, 1.0f);
    }
    if (frame.debugMode == 77u || frame.debugMode == 78u) {
        if (surfaceDebugPassKind == 2u && input.debugMarker != 0u) {
            return float4(1.0f, 0.0f, 1.0f, 1.0f);
        }
    }
    if (frame.debugMode == 79u && surfaceDebugPassKind == 2u) {
        return float4(0.0f, 0.85f, 1.0f, 1.0f);
    }
    if (frame.debugMode == 80u && surfaceDebugPassKind == 1u) {
        return float4(1.0f, 0.95f, 0.05f, 1.0f);
    }
    if (frame.debugMode == 81u) {
        if (surfaceDebugPassKind == 1u) {
            return float4(1.0f, 0.95f, 0.05f, 1.0f);
        }
        if (surfaceDebugPassKind == 2u) {
            return float4(0.0f, 0.85f, 1.0f, 1.0f);
        }
        return float4(1.0f, 0.35f, 0.05f, 1.0f);
    }
    if (frame.debugMode == 82u) {
        const uint extent = input.debugFaceExtent;
        if (extent <= 4u) {
            return float4(0.08f, 0.95f, 0.18f, 1.0f);
        }
        if (extent <= 8u) {
            return float4(0.0f, 0.85f, 1.0f, 1.0f);
        }
        if (extent <= 16u) {
            return float4(1.0f, 0.95f, 0.05f, 1.0f);
        }
        if (extent <= 32u) {
            return float4(1.0f, 0.45f, 0.02f, 1.0f);
        }
        return float4(1.0f, 0.0f, 1.0f, 1.0f);
    }

    if (frame.debugMode == 50u) {
        return float4(1.0f, 0.95f, 0.05f, 1.0f);
    }
    if (frame.debugMode == 70u) {
        // CHUNK VIZ (raster surface): flat hash color per 16-unit exact brick -- the
        // 16^3 chunk you actually edit -- so the chunk grid is visible on the terrain you
        // walk on. Far-mesh terraces span several cells, showing their coarser scale
        // against the unit grid. (The mid-voxel raymarch band gets its own per-ring chunk
        // color via the same debug mode in PS_Raymarch.) Color-only, no behavior change.
        const int3 chunkCoord = int3(floor(input.worldPos / 16.0f));
        uint h = 2166136261u;
        h = (h ^ (uint)chunkCoord.x) * 16777619u;
        h = (h ^ (uint)chunkCoord.y) * 16777619u;
        h = (h ^ (uint)chunkCoord.z) * 16777619u;
        return float4(
            (float)((h) & 255u) / 255.0f,
            (float)((h >> 8u) & 255u) / 255.0f,
            (float)((h >> 16u) & 255u) / 255.0f,
            1.0f);
    }
    if (frame.debugMode == 51u) {
        const float heightDelta = input.worldPos.y - frame.cameraPosition.y;
        const float above = saturate(heightDelta / 160.0f);
        const float below = saturate(-heightDelta / 80.0f);
        const float nearEye = 1.0f - saturate(abs(heightDelta) / 32.0f);
        return float4(above, nearEye, below, 1.0f);
    }
    if (frame.debugMode == 52u) {
        const float dist = distance(input.worldPos, frame.cameraPosition.xyz);
        const float nearBand = 1.0f - saturate(dist / 128.0f);
        const float midBand = 1.0f - abs(saturate((dist - 128.0f) / 384.0f) * 2.0f - 1.0f);
        const float farBand = saturate((dist - 384.0f) / 512.0f);
        return float4(nearBand, midBand, farBand, 1.0f);
    }
    if (frame.debugMode == 54u) {
        return float4(DebugMaterialColor(material), 1.0f);
    }
    if (frame.debugMode == 55u) {
        // Owner debug: exact sparse raster surfaces are the bounded near-field
        // authority. They must stand apart from mid/far voxel background
        // colors so distant surface leakage is obvious in a single capture.
        if (exactNearDistance > 0.0f && surfaceDistance > protectedSurfaceDistance) {
            return float4(1.0f, 0.05f, 0.90f, 1.0f);
        }
        if (exactNearDistance > 0.0f && surfaceDistance > exactNearDistance) {
            return float4(1.0f, 0.46f, 0.05f, 1.0f);
        }
        return float4(1.0f, 0.95f, 0.05f, 1.0f);
    }
    if (frame.debugMode == 71u) {
        const float drawMaxDistance = max(frame.surfaceRasterParams.x, 1.0f);
        const bool midMeshDraw =
            drawMaxDistance > max(frame.exactNearParams.x + 2048.0f, 5000.0f);
        const float clipT = saturate(surfaceDistance / drawMaxDistance);
        const float boundaryBand =
            1.0f - smoothstep(0.0f, 0.025f, abs(clipT - 0.985f));
        if (midMeshDraw) {
            return float4(lerp(float3(0.03f, 0.55f, 1.0f), float3(1.0f, 1.0f, 1.0f), boundaryBand), 1.0f);
        }
        const float3 nearColor = surfaceDistance <= frame.exactNearParams.x
            ? float3(1.0f, 0.95f, 0.05f)
            : float3(1.0f, 0.42f, 0.05f);
        return float4(lerp(nearColor, float3(1.0f, 1.0f, 1.0f), boundaryBand), 1.0f);
    }
    if (frame.debugMode == 73u) {
        if (liveErased) {
            return float4(1.0f, 0.05f, 0.95f, 1.0f);
        }
        if (material != input.material) {
            return float4(1.0f, 0.92f, 0.05f, 1.0f);
        }
        return float4(DebugMaterialColor(input.material) * 0.12f, 1.0f);
    }
    if (frame.debugMode == 58u) {
        return float4(1.0f, 0.95f, 0.05f, 1.0f);
    }
    if (frame.debugMode == 59u) {
        const float nearBand = 1.0f - saturate(surfaceDistance / max(exactNearDistance, 1.0f));
        return float4(1.0f, nearBand, 0.0f, 1.0f);
    }
    if (frame.debugMode == 60u) {
        const float fog = saturate(surfaceDistance / 3000.0f) * 0.5f;
        return float4(fog, fog, fog, 1.0f);
    }
    if (frame.debugMode == 61u) {
        return material == MAT_WATER
            ? float4(0.02f, 0.88f, 1.0f, 1.0f)
            : float4(0.12f, 0.08f, 0.05f, 1.0f);
    }
    if (frame.debugMode == 62u) {
        return float4(0.05f, 0.26f, 0.08f, 1.0f);
    }
    if (frame.debugMode == 63u) {
        return float4(saturate(normalize(input.normal) * 0.5f + 0.5f), 1.0f);
    }
    if (frame.debugMode == 64u) {
        if (input.faceDirection == 3u) {
            return float4(0.05f, 0.95f, 0.18f, 1.0f);
        }
        if (input.faceDirection == 2u) {
            return float4(0.95f, 0.05f, 0.95f, 1.0f);
        }
        if (input.faceDirection == 0u || input.faceDirection == 1u) {
            return float4(1.0f, 0.48f, 0.05f, 1.0f);
        }
        return float4(1.0f, 0.86f, 0.05f, 1.0f);
    }
    if (frame.debugMode == 65u) {
        if (input.faceDirection == 3u) {
            return float4(0.05f, 0.95f, 0.18f, 1.0f);
        }
        if (input.faceDirection == 2u) {
            return float4(0.95f, 0.05f, 0.95f, 1.0f);
        }
        return float4(1.0f, 0.48f, 0.05f, 1.0f);
    }
    if (frame.debugMode == 66u) {
        const float distanceBand = saturate(surfaceDistance / 6400.0f);
        return float4(distanceBand, distanceBand, distanceBand, 1.0f);
    }
    if (frame.debugMode == 56u) {
        return float4(DebugSurfaceOwnerMaterialColor(material), 1.0f);
    }

    const float u = ((float)material + 0.5f) / 256.0f;
    const float3 n = normalize(input.normal);
    const bool sideFace =
        input.faceDirection == 0u ||
        input.faceDirection == 1u ||
        input.faceDirection == 4u ||
        input.faceDirection == 5u;
    float3 baseColor = MaterialPalette.SampleLevel(PaletteSampler, u, 0).rgb;
    const bool underwaterView = frame.cameraPosition.y < FAR_WATER_SURFACE_Y - 0.5f;
    if (material == MAT_SAND || material == MAT_DIRT || material == MAT_STONE) {
        baseColor = SparseSurfaceMaterialVariation(baseColor, material, input.worldPos, n);
    }
    if (material == MAT_WATER) {
        if (frame.farFieldGridParams.w > 0.5f) {
            InterlockedAdd(RenderOwnershipStats[RENDER_OWNER_WATER_CONTEXT], 1u);
        }
        const bool underwaterCamera = frame.cameraPosition.y < FAR_WATER_SURFACE_Y - 1.0f;
        if (underwaterCamera &&
            input.worldPos.y > frame.cameraPosition.y + 2.0f &&
            abs(n.y) > 0.42f) {
            const float t = (float)(frame.frameIndex & 4095u) * 0.012f;
            const float ripple =
                sin(input.worldPos.x * 0.053f + input.worldPos.z * 0.041f + t) * 0.5f +
                sin(input.worldPos.x * -0.029f + input.worldPos.z * 0.074f - t * 0.67f) * 0.5f;
            const float distanceFog = saturate((input.distance - 18.0f) / 220.0f);
            const float depthBelowSurface = saturate((input.worldPos.y - frame.cameraPosition.y) / 72.0f);
            const float2 waterCell = abs(frac(input.worldPos.xz / 10.0f) - 0.5f);
            const float edgeGrid = (1.0f - smoothstep(0.476f, 0.498f, max(waterCell.x, waterCell.y))) * 0.025f;
            float3 boundaryColor = lerp(
                float3(0.055f, 0.205f, 0.245f),
                float3(0.145f, 0.375f, 0.415f),
                0.40f + ripple * 0.10f + depthBelowSurface * 0.18f);
            boundaryColor = lerp(boundaryColor, float3(0.24f, 0.48f, 0.52f), edgeGrid);
            boundaryColor = lerp(boundaryColor, float3(0.17f, 0.34f, 0.38f), distanceFog * 0.42f);
            return float4(boundaryColor, 1.0f);
        }
        const float t = (float)(frame.frameIndex & 4095u) * 0.014f;
        const float ripple =
            sin(input.worldPos.x * 0.072f + input.worldPos.z * 0.045f + t) * 0.5f +
            sin(input.worldPos.x * -0.031f + input.worldPos.z * 0.096f - t * 0.73f) * 0.5f;
        const float2 waterCell = abs(frac(input.worldPos.xz / 12.0f) - 0.5f);
        // Suppress the per-voxel edge grid on water SIDE faces: a side riser seen
        // edge-on otherwise draws a hard cell line that, combined with the deep<->
        // reflection flip below, reads as opaque diagonal staircase bands instead
        // of one flat sheet. Top faces keep the subtle ripple-cell edge.
        const float edgeGrid = (1.0f - smoothstep(0.465f, 0.497f, max(waterCell.x, waterCell.y)))
            * (sideFace ? 0.006f : 0.045f);
        // Reflective water: deep base color + fresnel sky reflection + sun glint, so it
        // reads as water (bright reflective horizon, darker looking straight down).
        // Treat ALL water fragments as a flat-up sheet: the voxel side faces have a
        // horizontal normal, but using viewDir.y / (0,1,0) for fresnel+reflection on
        // every face makes top and side fragments shade the same, removing the
        // diagonal banding where adjacent top/side faces flipped deep<->sky.
        const float3 viewDir = normalize(frame.cameraPosition.xyz - input.worldPos);
        const float ndotv = saturate(viewDir.y);                 // water normal ~ up
        const float fresnel = 0.03f + 0.97f * pow(1.0f - ndotv, 5.0f);
        const float3 reflDir = reflect(-viewDir, float3(0.0f, 1.0f, 0.0f));
        const float3 skyRefl = lerp(float3(0.74f, 0.85f, 0.96f), float3(0.32f, 0.52f, 0.84f), saturate(reflDir.y));
        const float3 sunDir = normalize(float3(0.45f, 0.72f, 0.28f)); // shared sun (SkySunDirection)
        const float glint = pow(saturate(dot(reflDir, sunDir)), 200.0f);
        // PALETTE UNIFICATION: canonical deep-water ramp shared with the far
        // ocean plane (ShadeWaterSurface in PS_Raymarch.hlsl) so the near sheet
        // and the analytic far water are the same color family at the handoff.
        float3 deep = lerp(float3(0.10f, 0.27f, 0.35f), float3(0.05f, 0.16f, 0.24f),
            saturate((input.distance - 30.0f) / 420.0f));
        deep *= 1.0f + ripple * 0.06f;
        float3 waterColor = lerp(deep, skyRefl, saturate(fresnel * 0.88f));
        waterColor += float3(1.0f, 0.96f, 0.82f) * glint * 1.6f;
        waterColor = lerp(waterColor, float3(0.58f, 0.72f, 0.80f), edgeGrid);
        const float fog = saturate((input.distance - 900.0f) / 3500.0f);
        return float4(lerp(waterColor, skyRefl, fog * 0.22f), 1.0f);
    }
    if (underwaterView &&
        (material == MAT_SAND || material == MAT_DIRT || material == MAT_STONE)) {
        const float basinNoise = HashVoxelCell(floor(input.worldPos / 7.0f));
        const float reefNoise = HashVoxelCell(floor((input.worldPos + 19.0f) / 19.0f));
        const float slope = saturate((0.72f - n.y) / 0.58f);
        const float shelfBand = smoothstep(0.34f, 0.76f, basinNoise) * (1.0f - slope * 0.35f);
        const float rockBand = saturate(slope * 0.85f + smoothstep(0.70f, 0.93f, reefNoise) * 0.55f);
        const float3 paleSediment = float3(0.52f, 0.58f, 0.44f);
        const float3 reefStone = float3(0.34f, 0.39f, 0.35f);
        const float3 siltOlive = float3(0.40f, 0.47f, 0.35f);
        baseColor = lerp(baseColor, paleSediment, shelfBand * 0.46f);
        baseColor = lerp(baseColor, siltOlive, smoothstep(0.12f, 0.34f, basinNoise) * 0.28f);
        baseColor = lerp(baseColor, reefStone, rockBand * 0.52f);
    }
    float shorelineWetBoundary = 0.0f;
    if (material == MAT_DIRT) {
        const float steepFace = saturate((0.62f - n.y) / 0.55f);
        const float strata = HashVoxelCell(floor(float3(input.worldPos.x * 0.18f, input.worldPos.y * 0.55f, input.worldPos.z * 0.18f)));
        const float contour = 0.5f + 0.5f * sin(input.worldPos.y * 0.42f + strata * 6.28318f);
        const float3 bankSoil = lerp(
            float3(0.39f, 0.45f, 0.30f),
            float3(0.54f, 0.50f, 0.34f),
            strata * 0.62f + contour * 0.18f);
        const float3 vegetatedBank = float3(0.34f, 0.49f, 0.25f);
        const float sideBlend = sideFace ? 0.72f : 0.0f;
        baseColor = lerp(baseColor, bankSoil, sideBlend);
        baseColor = lerp(baseColor, vegetatedBank, sideFace ? (1.0f - steepFace) * 0.18f : 0.0f);
        baseColor = lerp(baseColor, float3(0.47f, 0.45f, 0.37f), steepFace * (sideFace ? 0.14f : 0.72f));
    }
    if (material == MAT_SAND && sideFace) {
        const float strata = HashVoxelCell(floor(float3(
            input.worldPos.x * 0.14f,
            input.worldPos.y * 0.48f,
            input.worldPos.z * 0.14f)));
        const float contour =
            0.5f + 0.5f * sin(input.worldPos.y * 0.36f + strata * 6.28318f);
        const float waterlineFace =
            1.0f - saturate((input.worldPos.y - FAR_SEA_LEVEL + 8.0f) / 34.0f);
        const float distanceBlend = saturate((input.distance - 96.0f) / 900.0f);
        const float3 compactSand = float3(0.55f, 0.51f, 0.35f);
        const float3 dryBankSand = float3(0.66f, 0.60f, 0.39f);
        const float3 dampBankSand = float3(0.43f, 0.45f, 0.35f);
        float3 bankSand = lerp(compactSand, dryBankSand, strata * 0.48f + contour * 0.22f);
        bankSand = lerp(bankSand, dampBankSand, waterlineFace * 0.46f);
        baseColor = lerp(baseColor, bankSand, lerp(0.62f, 0.82f, distanceBlend));
    }
    if (material == MAT_SAND || material == MAT_DIRT || material == MAT_STONE) {
        const float waterlineFace = 1.0f - saturate((input.worldPos.y - FAR_SEA_LEVEL + 2.0f) / 14.0f);
        const float verticalBank = saturate((0.54f - n.y) / 0.62f);
        const float wetBoundary = waterlineFace * (0.35f + verticalBank * 0.65f);
        shorelineWetBoundary = saturate(wetBoundary);
        const float3 wetSediment = material == MAT_SAND
            ? float3(0.40f, 0.43f, 0.34f)
            : float3(0.34f, 0.39f, 0.34f);
        baseColor = lerp(baseColor, wetSediment, saturate(wetBoundary * 0.78f));
    }

    // Shared sun direction: must match SkySunDirection() in PS_Raymarch.hlsl
    // (normalize(0.45,0.72,0.28)) so the diffuse term does not shift at the
    // near-exact -> mid/far LOD boundary (was a steeper normalize(0.45,0.82,0.34)).
    const float3 lightDir = normalize(float3(0.45f, 0.72f, 0.28f));
    const float diffuse = saturate(dot(n, lightDir));
    // Higher-contrast lighting for terrain depth/definition (was ambient-dominated and
    // washed out). Warm directional sun + cooler sky fill, with a slope-based ambient
    // occlusion (downward/horizontal faces receive less sky light).
    const float3 sunColor = float3(1.04f, 0.99f, 0.88f);
    const float3 skyFill = float3(0.48f, 0.52f, 0.58f);
    // Smooth-shade the voxel staircase: bias the lighting normal toward macro-up so the
    // many small step risers don't read as hard contour bands. Keep enough of the true
    // face normal for slope definition. (Geometry stays steppy; shading reads smooth.)
    const float3 litN = normalize(n + float3(0.0f, 1.0f, 0.0f) * 1.35f);
    const float smoothDiffuse = saturate(dot(litN, lightDir));
    const float skyAccess = saturate(litN.y * 0.5f + 0.5f);
    float3 color = baseColor * (skyFill * (0.40f + 0.30f * skyAccess) + sunColor * smoothDiffuse * 0.72f);
    color = max(color, baseColor * 0.30f);
    // Per-WORLD-VOXEL micro variation (lever 2): brightness + tiny per-channel hue skew,
    // hashed on the integer voxel position so adjacent blocks differ subtly (natural
    // block-to-block texture, not screen noise). Stable as the camera moves.
    const float3 voxelCell = floor(input.worldPos + n * 0.01f);
    const float voxelTone = HashVoxelCell(voxelCell) - 0.5f;
    const float voxelHue = HashVoxelCell(voxelCell + 17.31f) - 0.5f;
    const float terrainToneStrength = material == MAT_STONE
        ? (sideFace ? 0.060f : 0.10f)
        : (sideFace ? 0.075f : 0.14f);
    const float brightJitter = underwaterView ? 0.014f : terrainToneStrength;
    color *= 1.0f + voxelTone * brightJitter;
    if (!underwaterView) {
        // a few % hue skew so blocks read as varied material, not uniform tint
        color *= float3(1.0f + voxelHue * 0.030f,
                        1.0f + voxelTone * 0.016f,
                        1.0f - voxelHue * 0.026f);
    }

    const float3 absNormal = abs(n);
    float2 gridUv = input.worldPos.xy;
    if (absNormal.x > absNormal.y && absNormal.x > absNormal.z) {
        gridUv = input.worldPos.zy;
    } else if (absNormal.y > absNormal.z) {
        gridUv = input.worldPos.xz;
    }
    const float2 cell = abs(frac(gridUv) - 0.5f);
    const float gridLine = 1.0f - smoothstep(0.455f, 0.495f, max(cell.x, cell.y));
    const float underwaterGridStrength =
        0.0005f + (1.0f - saturate((input.distance - 12.0f) / 80.0f)) * 0.0025f;
    const float stoneGridScale = material == MAT_STONE ? 0.42f : 1.0f;
    const float sideSandGridScale =
        (sideFace && material == MAT_SAND) ? 0.42f : 1.0f;
    const float shorelineGridSuppression =
        1.0f - shorelineWetBoundary * (sideFace ? 0.82f : 0.54f);
    const float sideDistanceGridFade = sideFace
        ? lerp(0.48f, 0.18f, saturate((input.distance - 220.0f) / 620.0f))
        : 1.0f;
    const float dryGridStrength =
        (sideFace ? 0.05f : 0.14f) *
        stoneGridScale *
        sideSandGridScale *
        shorelineGridSuppression *
        sideDistanceGridFade;
    color *= lerp(1.0f, underwaterView ? 0.998f : 0.78f, gridLine * (underwaterView ? underwaterGridStrength : dryGridStrength));

    if (underwaterView) {
        const float underwaterFog = saturate((input.distance - 3.0f) / 54.0f);
        const float aboveWaterPenalty = saturate((input.worldPos.y - FAR_SEA_LEVEL + 8.0f) / 88.0f);
        const float verticalSilhouette = saturate((input.worldPos.y - frame.cameraPosition.y - 12.0f) / 120.0f);
        const float waterColumn = saturate((input.distance - 42.0f) / 220.0f);
        const float fogStrength = saturate(
            0.42f +
            underwaterFog * 0.34f +
            waterColumn * 0.30f +
            aboveWaterPenalty * 0.26f +
            verticalSilhouette * 0.18f);
        const float particulate = UnderwaterParticulate(input.worldPos);
        const float3 deepWaterTint = lerp(
            float3(0.15f, 0.36f, 0.40f),
            float3(0.12f, 0.32f, 0.36f) + particulate * float3(0.026f, 0.044f, 0.040f),
            waterColumn);
        const float3 surfaceVolumeTint =
            float3(0.22f, 0.45f, 0.49f) + particulate * float3(0.020f, 0.034f, 0.030f);
        const float3 waterTint = lerp(
            deepWaterTint,
            surfaceVolumeTint,
            saturate(aboveWaterPenalty * 0.46f + verticalSilhouette * 0.32f));
        color = lerp(color, waterTint, fogStrength);

        const float nearWaterLight = 1.0f - saturate((input.distance - 8.0f) / 190.0f);
        const float upwardFace = saturate(n.y * 0.55f + 0.45f);
        const float caustic = UnderwaterCaustic(input.worldPos);
        const float causticLines = smoothstep(0.58f, 0.93f, caustic);
        color += float3(0.040f, 0.078f, 0.066f) * causticLines * nearWaterLight * upwardFace;
        color *= 1.0f + (causticLines - 0.5f) * nearWaterLight * upwardFace * 0.026f;
    }

    const float fog = saturate((input.distance - 1500.0f) / 4500.0f);
    const float3 sky = float3(0.62f, 0.70f, 0.78f);
    color = lerp(color, sky, fog * 0.35f);

    if (frame.debugMode == 96u) {
        const float3 exactOwnerColor = float3(0.05f, 0.86f, 0.20f);
        const bool illegalMidOwner =
            protectedExactSurfaceZone && !terrainOwnershipContractActive;
        const float3 midOwnerColor = illegalMidOwner
            ? float3(1.0f, 0.0f, 1.0f)
            : float3(0.04f, 0.32f, 1.0f);
        color = lerp(color,
            exactSurfacePass ? exactOwnerColor : midOwnerColor,
            exactSurfacePass ? 0.88f : (illegalMidOwner ? 0.94f : 0.78f));
    }

    if (frame.debugMode == 91u || frame.debugMode == 92u) {
        const float surfaceMaxDistance = max(frame.nearOwnershipParams.w, 0.0f);
        if (surfaceMaxDistance > 0.0f) {
            const float3 cameraToPixel = input.worldPos - frame.cameraPosition.xyz;
            const float clipMetric3d = length(cameraToPixel);
            const float clipMetricXz = length(cameraToPixel.xz);
            const float bandWidth = max(12.0f, surfaceMaxDistance * 0.003f);
            const float stockBoundary =
                1.0f - smoothstep(0.0f, bandWidth, abs(clipMetric3d - surfaceMaxDistance));
            if (frame.debugMode == 91u) {
                color = lerp(color, float3(1.0f, 0.0f, 1.0f), stockBoundary * 0.82f);
            } else {
                const bool rescuedByXzClip =
                    clipMetricXz <= surfaceMaxDistance &&
                    clipMetric3d > surfaceMaxDistance;
                const float xzOnlyShell = rescuedByXzClip ? 1.0f : 0.0f;
                const float proof = max(xzOnlyShell, stockBoundary * 0.55f);
                color = lerp(color, float3(1.0f, 0.0f, 1.0f), proof * 0.82f);
            }
        }
    }
    if (frame.debugMode == 93u) {
        const bool midSurfacePass = surfaceDebugPassKind == 2u;
        if (midSurfacePass) {
            const uint extent = input.debugFaceExtent;
            const float3 extentColor =
                extent >= 16u ? float3(1.0f, 0.0f, 1.0f) :
                extent >= 8u ? float3(1.0f, 0.45f, 0.02f) :
                extent >= 4u ? float3(1.0f, 0.95f, 0.05f) :
                                float3(0.0f, 0.85f, 1.0f);
            color = lerp(color, extentColor, 0.78f);
        } else if (exactSurfacePass && input.debugFaceExtent >= 8u) {
            color = lerp(color, float3(0.15f, 0.45f, 1.0f), 0.35f);
        }
    }
    if (frame.debugMode == 94u && surfaceDebugPassKind == 2u && input.debugFaceExtent >= 4u) {
        const float3 absNormal = abs(normalize(input.normal));
        float2 faceUv = input.worldPos.xy;
        if (absNormal.x > absNormal.y && absNormal.x > absNormal.z) {
            faceUv = input.worldPos.zy;
        } else if (absNormal.y > absNormal.z) {
            faceUv = input.worldPos.xz;
        }
        const float extent = max((float)input.debugFaceExtent, 1.0f);
        const float2 cell = abs(frac(faceUv / extent) - 0.5f);
        const float edge = smoothstep(0.455f, 0.495f, max(cell.x, cell.y));
        color = lerp(color, float3(1.0f, 0.0f, 1.0f), edge * 0.86f);
    }
    if (frame.debugMode == 95u && surfaceDebugPassKind == 2u && input.debugFaceExtent >= 4u) {
        const float publicExactMaxDistance =
            max(max(frame.exactNearParams.z, frame.exactNearParams.x), 1.0f);
        if (SurfaceClipMetricForDebug(input.worldPos) <= publicExactMaxDistance) {
            const float3 absNormal = abs(normalize(input.normal));
            float2 faceUv = input.worldPos.xy;
            if (absNormal.x > absNormal.y && absNormal.x > absNormal.z) {
                faceUv = input.worldPos.zy;
            } else if (absNormal.y > absNormal.z) {
                faceUv = input.worldPos.xz;
            }
            const float extent = max((float)input.debugFaceExtent, 1.0f);
            const float2 cell = abs(frac(faceUv / extent) - 0.5f);
            const float edge = smoothstep(0.455f, 0.495f, max(cell.x, cell.y));
            color = lerp(color, float3(1.0f, 0.0f, 1.0f), edge * 0.92f);
        }
    }
    return float4(color, 1.0f);
}

float4 main(PSInput input) : SV_Target0 {
    return ShadeSparseSurface(input, true);
}

struct SparseSurfaceMrtOutput {
    float4 color : SV_Target0;
    float selectedDepth : SV_Target1;
};

SparseSurfaceMrtOutput mainMrt(PSInput input) {
    SparseSurfaceMrtOutput output;
    output.color = ShadeSparseSurface(input, true);
    output.selectedDepth = saturate(input.position.z);
    return output;
}

SparseSurfaceMrtOutput mainMrtFaultDepthOffset(PSInput input) {
    SparseSurfaceMrtOutput output;
    output.color = ShadeSparseSurface(input, true);
    output.selectedDepth =
        saturate(input.position.z + (4.0f / 16777215.0f));
    return output;
}

float mainNearestOracle(PSInput input) : SV_Target0 {
    ShadeSparseSurface(input, false);
    return saturate(input.position.z);
}

struct SparseSurfaceTerrainWinnerOutput {
    uint owner : SV_Target0;
    float selectedDepth : SV_Target1;
};

SparseSurfaceTerrainWinnerOutput mainTerrainWinner(PSInput input) {
    ShadeSparseSurface(input, false);
    SparseSurfaceTerrainWinnerOutput output;
    output.owner =
        (uint)frame.surfaceRasterParams.w == 2u ? 3u : 4u;
    output.selectedDepth = saturate(input.position.z);
    return output;
}

SparseSurfaceTerrainWinnerOutput mainTerrainWinnerFaultOwnerZero(
    PSInput input)
{
    SparseSurfaceTerrainWinnerOutput output = mainTerrainWinner(input);
    output.owner = 0u;
    return output;
}

void RecordTerrainAttempt(PSInput input, bool injectOverlapDepth) {
    ShadeSparseSurface(input, false);
    const uint width = max((uint)frame.viewportWidth, 1u);
    const uint height = max((uint)frame.viewportHeight, 1u);
    const uint2 pixel = uint2(input.position.xy);
    if (pixel.x >= width || pixel.y >= height) {
        return;
    }
    const uint owner =
        (uint)frame.surfaceRasterParams.w == 2u ? 3u : 4u;
    uint ownerMask = 1u << owner;
    uint minDepth =
        (uint)round(saturate(input.position.z) * 16777215.0f);
    uint maxDepth = minDepth;
    if (injectOverlapDepth) {
        ownerMask = (1u << 3u) | (1u << 4u);
        maxDepth = min(minDepth + 8u, 16777215u);
    }
    const uint index = pixel.y * width + pixel.x;
    const uint byteAddress = index * 4u;
    uint ignored;
    TerrainAttemptMask.InterlockedOr(
        byteAddress,
        ownerMask,
        ignored);
    TerrainAttemptMinDepthD24.InterlockedMin(
        byteAddress,
        minDepth,
        ignored);
    TerrainAttemptMaxDepthD24.InterlockedMax(
        byteAddress,
        maxDepth,
        ignored);
    if (owner == 3u || injectOverlapDepth) {
        TerrainAttemptOwner3MinDepthD24.InterlockedMin(
            byteAddress,
            minDepth,
            ignored);
        TerrainAttemptOwner3MaxDepthD24.InterlockedMax(
            byteAddress,
            maxDepth,
            ignored);
    }
    if (owner == 4u || injectOverlapDepth) {
        TerrainAttemptOwner4MinDepthD24.InterlockedMin(
            byteAddress,
            minDepth,
            ignored);
        TerrainAttemptOwner4MaxDepthD24.InterlockedMax(
            byteAddress,
            maxDepth,
            ignored);
    }
}

void mainTerrainAttempt(PSInput input) {
    RecordTerrainAttempt(input, false);
}

void mainTerrainAttemptFaultOverlapDepth(PSInput input) {
    RecordTerrainAttempt(input, true);
}
