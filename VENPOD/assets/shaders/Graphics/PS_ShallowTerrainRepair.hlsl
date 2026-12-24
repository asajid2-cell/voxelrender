// Compile the established terrain implementation as a library while replacing
// its production entry point with a native-resolution miss-only repair pass.
#define main VenpodUnusedFullRaymarchMain
#include "PS_Raymarch.hlsl"
#undef main
#include "../Common/TerrainHeight.hlsli"

Texture2D<float> ExactRepairDistance : register(t18);

#ifdef VENPOD_TERRAIN_EVIDENCE
RWByteAddressBuffer TerrainAttemptMask : register(u1);
RWByteAddressBuffer TerrainAttemptMinDepthD24 : register(u2);
RWByteAddressBuffer TerrainAttemptMaxDepthD24 : register(u3);
cbuffer RepairConstants : register(b1) {
    uint RepairWidth;
};
#endif

struct ShallowTerrainRepairOutput {
    float4 color : SV_Target0;
#ifdef VENPOD_TERRAIN_EVIDENCE
    uint owner : SV_Target1;
    float selectedDepth : SV_Target2;
    #endif
};

float4 ShadeExactGeneratedRepair(
    float3 rayOrigin,
    float3 rayDir,
    float hitDistance)
{
    const uint seed = FarWorldSeed();
    const float3 hitPos =
        rayOrigin + rayDir * hitDistance;
    const int columnX = (int)floor(hitPos.x);
    const int columnZ = (int)floor(hitPos.z);
    const float height =
        TH_HeightAt(columnX, columnZ, seed);
    if (height < (float)TH_SEA_LEVEL_Y) {
        return float4(
            ShadeWaterSurface(
                rayDir,
                hitPos,
                hitDistance),
            1.0f);
    }

    const float left =
        TH_HeightAt(columnX - 1, columnZ, seed);
    const float right =
        TH_HeightAt(columnX + 1, columnZ, seed);
    const float down =
        TH_HeightAt(columnX, columnZ - 1, seed);
    const float upHeight =
        TH_HeightAt(columnX, columnZ + 1, seed);
    const float3 normal = normalize(
        float3(left - right, 2.0f, down - upHeight));
    const float relief = TH_SurfaceRelief(
        columnX,
        columnZ,
        height,
        4,
        seed);
    const uint packed = TH_SampleVoxel(
        columnX,
        (int)floor(height),
        columnZ,
        height,
        relief,
        seed);
    uint material = TH_UnpackMaterial(packed);
    if (material == TH_MAT_AIR ||
        material == TH_MAT_WATER) {
        material =
            height < (float)(TH_SEA_LEVEL_Y + 72)
                ? MAT_SAND
                : MAT_DIRT;
    }
    float4 baseColor = MaterialPalette.SampleLevel(
        PaletteSampler,
        ((float)material + 0.5f) / 256.0f,
        0.0f);
    baseColor.rgb = BackgroundTerrainMaterialVariation(
        baseColor.rgb,
        material,
        hitPos,
        normal,
        hitDistance,
        0.70f);
    baseColor.rgb = ApplyWaterlineWetTerrainTint(
        baseColor.rgb,
        material,
        hitPos.y,
        normal.y,
        0.66f);
    const float lighting = saturate(
        dot(normal, SkySunDirection()) * 0.62f +
        0.28f);
    float3 color =
        baseColor.rgb *
        (SkyAmbient(normal) * 0.76f +
         lighting * 0.34f);
    color = max(
        color,
        baseColor.rgb * 0.54f + 0.045f);
    const float fogFactor = saturate(
        (hitDistance - 900.0f) /
        max(frame.midFieldParams.z - 900.0f, 1.0f));
    color = lerp(
        color,
        SkyColor(rayDir),
        fogFactor * 0.58f *
        FarHazeDowncastScale(rayDir.y));
    return float4(color, 1.0f);
}

[earlydepthstencil]
ShallowTerrainRepairOutput main(PSInput input) {
    const float3 rayOrigin = frame.cameraPosition.xyz;
    const float3 forward = frame.cameraForward.xyz;
    const float3 right = frame.cameraRight.xyz;
    const float3 up = frame.cameraUp.xyz;
    const float fov = frame.cameraPosition.w;
    const float aspectRatio = frame.cameraForward.w;

    float2 ndc = input.uv * 2.0f - 1.0f;
    ndc.y = -ndc.y;
    const float tanHalfFov = tan(fov * 0.5f);
    const float3 rayDir = normalize(
        forward +
        right * ndc.x * tanHalfFov * aspectRatio +
        up * ndc.y * tanHalfFov);

    if (!VoxelTerrainOnly() ||
        rayOrigin.y <= 384.0f ||
        rayDir.y < -0.35f ||
        rayDir.y >= 0.0f) {
        discard;
    }

    const float repairHorizon = max(frame.midFieldParams.z, 1.0f);
    const uint2 pixel = uint2(input.position.xy);
    const float repairDistance =
        ExactRepairDistance.Load(int3(pixel, 0));
    if (!isfinite(repairDistance) ||
        repairDistance < 0.0f ||
        repairDistance >= repairHorizon) {
        discard;
    }

    const float exactDistance = ExactNearDistance();
    const float surfaceOwnershipDistance =
        max(frame.nearOwnershipParams.w, exactDistance);
    if (surfaceOwnershipDistance > 0.0f &&
        repairDistance <= surfaceOwnershipDistance + 64.0f &&
        SparseExactResidentAirOrWaterAt(
            rayOrigin + rayDir * repairDistance)) {
        discard;
    }

    ShallowTerrainRepairOutput output;
    output.color = ShadeExactGeneratedRepair(
        rayOrigin,
        rayDir,
        repairDistance);
#ifdef VENPOD_TERRAIN_EVIDENCE
    output.owner = 1u;
    output.selectedDepth =
        ProjectRayDepth(repairDistance, rayDir);
    const uint depthD24 =
        (uint)round(saturate(output.selectedDepth) * 16777215.0f);
    const uint byteOffset =
        (pixel.y * max(RepairWidth, 1u) + pixel.x) * 4u;
    TerrainAttemptMask.InterlockedOr(
        byteOffset,
        (1u << 1u) | (1u << 6u));
    TerrainAttemptMinDepthD24.InterlockedMin(
        byteOffset,
        depthD24);
    TerrainAttemptMaxDepthD24.InterlockedMax(
        byteOffset,
        depthD24);
#endif
    return output;
}
