#include "../Common/SharedTypes.hlsli"

#ifndef VENPOD_BACKGROUND_COMPOSITE_FORCE_COLOR
#define VENPOD_BACKGROUND_COMPOSITE_FORCE_COLOR 0
#endif

Texture2D<float4> BackgroundColor : register(t0);
#ifdef VENPOD_TERRAIN_EVIDENCE
Texture2D<float> BackgroundCoverage : register(t1);
Texture2D<float> BackgroundDepth : register(t2);
#endif
#ifdef VENPOD_TERRAIN_EVIDENCE_ATTEMPT
RWByteAddressBuffer TerrainAttemptMask : register(u1);
RWByteAddressBuffer TerrainAttemptMinDepthD24 : register(u2);
RWByteAddressBuffer TerrainAttemptMaxDepthD24 : register(u3);
cbuffer AttemptConstants : register(b0) {
    uint AttemptWidth;
};
#endif
SamplerState BackgroundSampler : register(s0);

struct PSInput {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

struct PSOutput {
    float4 color : SV_Target0;
#ifdef VENPOD_TERRAIN_EVIDENCE
    uint owner : SV_Target1;
    float selectedDepth : SV_Target2;
#endif
};

#ifdef VENPOD_TERRAIN_EVIDENCE_ATTEMPT
void main(PSInput input) {
    const float2 evidenceUv = saturate(input.uv);
    const float coverage =
        BackgroundCoverage.SampleLevel(
            BackgroundSampler,
            evidenceUv,
            0.0f);
    if (coverage < 0.999f) {
        return;
    }
    const float selectedDepth =
        saturate(
            BackgroundDepth.SampleLevel(
                BackgroundSampler,
                evidenceUv,
                0.0f));
    const uint depthD24 =
        (uint)round(selectedDepth * 16777215.0f);
    const uint2 pixel = uint2(input.position.xy);
    const uint byteOffset =
        (pixel.y * AttemptWidth + pixel.x) * 4u;
    TerrainAttemptMask.InterlockedOr(byteOffset, 1u << 1u);
    TerrainAttemptMinDepthD24.InterlockedMin(byteOffset, depthD24);
    TerrainAttemptMaxDepthD24.InterlockedMax(byteOffset, depthD24);
}
#else
PSOutput main(PSInput input) {
    PSOutput output;
#if VENPOD_BACKGROUND_COMPOSITE_FORCE_COLOR
    output.color = float4(0.0f, 0.95f, 1.0f, 1.0f);
#else
    // Linear filter the low-res (0.3-scale) background when upscaling to the main
    // RT. The previous Load() point-sampled, which hard-upscaled ~576x324 -> 1080p
    // with nearest-neighbor = the blocky "static-TV" mid/far in perf mode. The
    // linear BackgroundSampler (s0) was declared but unused; use it.
    output.color = BackgroundColor.SampleLevel(BackgroundSampler, saturate(input.uv), 0.0f);
    output.color.a = 1.0f;
#endif
#ifdef VENPOD_TERRAIN_EVIDENCE
    const float2 evidenceUv = saturate(input.uv);
    const float coverage =
        BackgroundCoverage.SampleLevel(
            BackgroundSampler,
            evidenceUv,
            0.0f);
    const bool evidenceOwned = coverage >= 0.999f;
#ifdef VENPOD_TERRAIN_EVIDENCE_FAULT_OWNER_ZERO
    output.owner = 0u;
#else
    output.owner = evidenceOwned ? 1u : 0u;
#endif
    output.selectedDepth =
        evidenceOwned
            ? BackgroundDepth.SampleLevel(
                BackgroundSampler,
                evidenceUv,
                0.0f)
            : 1.0f;
#ifdef VENPOD_TERRAIN_EVIDENCE_FAULT_BACKGROUND_DEPTH
    if (evidenceOwned) {
        output.selectedDepth =
            min(output.selectedDepth + 0.125f, 0.999999f);
    }
#endif
#endif
    return output;
}
#endif
