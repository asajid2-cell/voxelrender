// Compile the established raymarch implementation as a library while renaming
// its production entry point. This candidate entry keeps only the background
// branch reached by the split, surface-authoritative production configuration.
#define main VenpodUnusedFullRaymarchMain
#include "PS_Raymarch.hlsl"
#undef main

RayHit RaymarchSurfaceAuthoritativeBackgroundOnly(
    float3 rayOrigin,
    float3 rayDir,
    bool runTerrainSkyReasonDebug,
    out bool evidenceOwned,
    out float evidenceDepth)
{
    evidenceOwned = false;
    evidenceDepth = 1.0f;
    const float3 gridMin = frame.regionOrigin.xyz;
    const float3 gridMax =
        frame.regionOrigin.xyz +
        float3(frame.gridSizeX, frame.gridSizeY, frame.gridSizeZ);
    const float backgroundStart =
        SurfaceAuthoritativeBackgroundStartForRay(
            rayOrigin,
            rayDir,
            gridMin,
            gridMax);

    RayHit backgroundHit;
    uint backgroundLayer;
    if (RaymarchBackgroundField(
            rayOrigin,
            rayDir,
            backgroundStart,
            true,
            true,
            backgroundHit,
            backgroundLayer)) {
        evidenceOwned =
            backgroundLayer != BACKGROUND_LAYER_NONE &&
            backgroundHit.distance < 1e19f;
        evidenceDepth =
            evidenceOwned
                ? ProjectRayDepth(backgroundHit.distance, rayDir)
                : 1.0f;
        return DebugBackgroundLayerHitWithExactFeedback(
            rayOrigin,
            rayDir,
            backgroundHit,
            backgroundLayer);
    }

    const bool nearSurfaceTerrainMiss =
        SurfaceAuthoritativeNearTerrainMiss(
            rayOrigin,
            rayDir,
            backgroundStart);
    return DebugBackgroundMissHit(
        rayOrigin,
        rayDir,
        backgroundStart,
        nearSurfaceTerrainMiss,
        runTerrainSkyReasonDebug);
}

struct BackgroundOnlyPSOutput {
    float4 color : SV_Target0;
#ifdef VENPOD_TERRAIN_EVIDENCE
    float coverage : SV_Target1;
    float selectedDepth : SV_Target2;
#endif
};

[earlydepthstencil]
BackgroundOnlyPSOutput main(PSInput input) {
    BackgroundOnlyPSOutput output;
    output.color = float4(0.0f, 0.0f, 0.0f, 1.0f);
#ifdef VENPOD_TERRAIN_EVIDENCE
    output.coverage = 0.0f;
    output.selectedDepth = 1.0f;
#endif

    // Camera data from constant buffer
    float3 cameraPos = frame.cameraPosition.xyz;
    float3 forward = frame.cameraForward.xyz;
    float3 right = frame.cameraRight.xyz;
    float3 up = frame.cameraUp.xyz;
    float fov = frame.cameraPosition.w;
    float aspectRatio = frame.cameraForward.w;

    // Ray direction from UV
    float2 ndc = input.uv * 2.0f - 1.0f;
    ndc.y = -ndc.y;  // Flip Y

    float tanHalfFov = tan(fov * 0.5f);

    float3 rayDir = normalize(
        forward +
        right * ndc.x * tanHalfFov * aspectRatio +
        up * ndc.y * tanHalfFov
    );

    if (frame.debugMode == 42u) {
        output.color = float4(0.08f, 0.16f, 0.22f, 1.0f);
        return output;
    }
    if (frame.debugMode == 48u) {
        const uint voxel = SparseBrickVoxelPool[0];
        const uint material = GetMaterial(voxel);
        const float shade = saturate((float)material / 16.0f);
        output.color =
            float4(0.05f + shade, 0.10f, 0.18f, 1.0f);
        return output;
    }

    const uint2 pixelCoord = uint2(input.position.xy);
    const bool runTerrainSkyReasonDebug =
        frame.debugMode == 57u &&
        ((pixelCoord.x & 7u) == 0u) &&
        ((pixelCoord.y & 7u) == 0u);

    bool evidenceOwned;
    float evidenceDepth;
    RayHit worldHit = RaymarchSurfaceAuthoritativeBackgroundOnly(
        cameraPos,
        rayDir,
        runTerrainSkyReasonDebug,
        evidenceOwned,
        evidenceDepth);
#ifdef VENPOD_TERRAIN_EVIDENCE
    output.coverage = evidenceOwned ? 1.0f : 0.0f;
    output.selectedDepth = evidenceDepth;
#endif
    float4 voxelColor = worldHit.color;

    float avatarT;
    float4 avatarColor;
    if (RenderBlockCharacter(
            cameraPos,
            rayDir,
            avatarT,
            avatarColor) &&
        avatarT < worldHit.distance) {
        voxelColor = frame.debugMode == 53u
            ? float4(0.20f, 1.0f, 0.80f, 1.0f)
            : avatarColor;
    }

    if (frame.brushParams.z > 0.5f) {
        const float3 brushPos = frame.brushPosition.xyz;
        const float brushRadius = frame.brushPosition.w;
        const uint brushMaterial = (uint)frame.brushParams.x;
        const uint brushShape = (uint)frame.brushParams.y;
        const float paletteU =
            (float(brushMaterial) + 0.5f) / 256.0f;
        const float3 materialColor =
            MaterialPalette.SampleLevel(
                PaletteSampler,
                paletteU,
                0).rgb;
        const float4 brushPreview = RenderBrushPreview(
            cameraPos,
            rayDir,
            brushPos,
            brushRadius,
            brushShape,
            materialColor);
        if (brushPreview.a > 0.0f) {
            if (frame.debugMode == 53u) {
                voxelColor =
                    float4(1.0f, 0.20f, 0.80f, 1.0f);
            } else {
                voxelColor.rgb = lerp(
                    voxelColor.rgb,
                    brushPreview.rgb,
                    brushPreview.a);
            }
        }
    }

    output.color = voxelColor;
    return output;
}
