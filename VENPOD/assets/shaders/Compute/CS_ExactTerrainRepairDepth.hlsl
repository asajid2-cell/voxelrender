#include "../Common/SharedTypes.hlsli"
#define VENPOD_TERRAIN_HEIGHT_PRECISE_PARITY 1
#include "../Common/TerrainHeight.hlsli"
#undef VENPOD_TERRAIN_HEIGHT_PRECISE_PARITY

cbuffer FrameConstantsCB : register(b0) {
    FrameConstants frame;
}

RWTexture2D<float> ExactRepairDistance : register(u0);

struct TerrainHeightProbe {
    uint seed;
    int worldX;
    int worldZ;
    float height;
};

RWStructuredBuffer<TerrainHeightProbe> ExactHeightProbes : register(u1);

static const float kDirectionEpsilon = 1.0e-6f;
static const float kBoundaryEpsilon = 1.0e-5f;
static const float kCornerTieRelativeTolerance = 1.0e-7f;
static const double kBoundaryEpsilonDouble = 1.0e-11;
static const uint kMaxColumnSteps = 20000u;
static const uint kHeightProbeCount = 256u;

uint MixHeightProbe(uint value) {
    value ^= value >> 16;
    value *= 0x7feb352du;
    value ^= value >> 15;
    value *= 0x846ca68bu;
    value ^= value >> 16;
    return value;
}

int HeightProbeRadius(uint probeIndex) {
    if (probeIndex < 64u) {
        return 64;
    }
    if (probeIndex < 128u) {
        return 2048;
    }
    if (probeIndex < 192u) {
        return 9000;
    }
    return 32768;
}

void WriteHeightProbe(uint probeIndex, uint seed) {
    if (probeIndex >= kHeightProbeCount) {
        return;
    }
    const int radius = HeightProbeRadius(probeIndex);
    const uint span = (uint)(radius * 2 + 1);
    const uint hashX = MixHeightProbe(
        seed ^ ((probeIndex * 2u) * 0x9e3779b9u));
    const uint hashZ = MixHeightProbe(
        seed ^ ((probeIndex * 2u + 1u) * 0x9e3779b9u));
    const int worldX =
        (int)floor(frame.cameraPosition.x) +
        (int)(hashX % span) -
        radius;
    const int worldZ =
        (int)floor(frame.cameraPosition.z) +
        (int)(hashZ % span) -
        radius;
    TerrainHeightProbe probe;
    probe.seed = seed;
    probe.worldX = worldX;
    probe.worldZ = worldZ;
    probe.height = TH_HeightAt(worldX, worldZ, seed);
    ExactHeightProbes[probeIndex] = probe;
}

float3 CameraRayForPixel(uint x, uint y) {
    const float2 pixel =
        float2((float)x + 0.5f, (float)y + 0.5f);
    float2 ndc =
        pixel /
        max(float2(frame.viewportWidth, frame.viewportHeight), 1.0f) *
        2.0f - 1.0f;
    ndc.y = -ndc.y;
    const float tanHalfFov =
        tan(frame.cameraPosition.w * 0.5f);
    return normalize(
        frame.cameraForward.xyz +
        frame.cameraRight.xyz *
            ndc.x * tanHalfFov * frame.cameraForward.w +
        frame.cameraUp.xyz * ndc.y * tanHalfFov);
}

double2 BoundaryDistancesDouble(
    int2 column,
    int2 step,
    float2 origin,
    double2 direction,
    float horizontalDirectionLength) {
    const double distanceScale =
        (double)horizontalDirectionLength;
    const double numeratorX = abs(
        (double)(column.x + (step.x > 0 ? 1 : 0)) -
        (double)origin.x);
    const double numeratorZ = abs(
        (double)(column.y + (step.y > 0 ? 1 : 0)) -
        (double)origin.y);
    return double2(
        numeratorX /
            max(abs(direction.x), 1.0e-30) *
            distanceScale,
        numeratorZ /
            max(abs(direction.y), 1.0e-30) *
            distanceScale);
}

void ProcessDeferredConflictInterval(
    uint x,
    float surfaceY,
    double intervalStart,
    double intervalEnd,
    float horizon,
    inout int currentRow) {
    const double intervalScale = max(
        max(abs(intervalStart), abs(intervalEnd)),
        1.0);
    const double intervalEpsilon =
        kBoundaryEpsilonDouble * intervalScale;
    [loop]
    while (currentRow >= 0) {
        const float3 ray =
            CameraRayForPixel(x, (uint)currentRow);
        if (ray.y >= 0.0f) {
            currentRow = -1;
            return;
        }
        if (ray.y < -0.35f) {
            --currentRow;
            continue;
        }
        const float horizontalMagnitude = length(ray.xz);
        if (horizontalMagnitude <= kDirectionEpsilon) {
            currentRow = -1;
            return;
        }
        const double horizontalHorizon =
            (double)horizon * (double)horizontalMagnitude;
        const double boundedIntervalEnd =
            min(intervalEnd, horizontalHorizon);
        if (boundedIntervalEnd <= intervalStart + intervalEpsilon) {
            if (horizontalHorizon <=
                intervalStart + intervalEpsilon) {
                --currentRow;
                continue;
            }
            return;
        }
        const double slope =
            (double)ray.y / (double)horizontalMagnitude;
        const double yIn =
            (double)frame.cameraPosition.y + intervalStart * slope;
        const double yOut =
            (double)frame.cameraPosition.y +
            boundedIntervalEnd * slope;
        if (min(yIn, yOut) < (double)surfaceY) {
            const double hitDistance =
                yIn < (double)surfaceY
                    ? intervalStart / (double)horizontalMagnitude
                    : ((double)surfaceY -
                        (double)frame.cameraPosition.y) /
                        (double)ray.y;
            if (hitDistance >= 0.0 &&
                hitDistance < (double)horizon) {
                ExactRepairDistance[
                    uint2(x, (uint)currentRow)] =
                    (float)hitDistance;
            }
            --currentRow;
            continue;
        }
        if (boundedIntervalEnd >=
            horizontalHorizon - intervalEpsilon) {
            --currentRow;
            continue;
        }
        return;
    }
}

int CompareBoundaryOrderDouble(
    int2 column,
    int2 step,
    float2 origin,
    double2 boundaryOrderDirection) {
    const double numeratorX = abs(
        (double)(column.x + (step.x > 0 ? 1 : 0)) -
        (double)origin.x);
    const double numeratorZ = abs(
        (double)(column.y + (step.y > 0 ? 1 : 0)) -
        (double)origin.y);
    const double directionX = abs(boundaryOrderDirection.x);
    const double directionZ = abs(boundaryOrderDirection.y);
    const double productX = numeratorX * directionZ;
    const double productZ = numeratorZ * directionX;
    if (productX < productZ) {
        return -1;
    }
    if (productX > productZ) {
        return 1;
    }
    return 0;
}

int CompareNextBoundaries(
    int2 column,
    int2 step,
    float2 origin,
    double2 boundaryOrderDirection,
    float2 nextBoundary) {
    if (step.x == 0) {
        return 1;
    }
    if (step.y == 0) {
        return -1;
    }
    if (nextBoundary.x == nextBoundary.y) {
        return CompareBoundaryOrderDouble(
            column,
            step,
            origin,
            boundaryOrderDirection);
    }

    const int floatOrder =
        nextBoundary.x < nextBoundary.y ? -1 : 1;
    const int doubleOrder =
        CompareBoundaryOrderDouble(
            column,
            step,
            origin,
            boundaryOrderDirection);
    if (doubleOrder == 0 || doubleOrder != floatOrder) {
        return doubleOrder;
    }
    const float cornerScale = max(
        max(abs(nextBoundary.x), abs(nextBoundary.y)),
        1.0f);
    if (abs(nextBoundary.x - nextBoundary.y) <=
        kCornerTieRelativeTolerance * cornerScale) {
        return 0;
    }
    return floatOrder;
}

[numthreads(1, 1, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID) {
    const uint width = (uint)frame.viewportWidth;
    const uint height = (uint)frame.viewportHeight;
    const uint x = dispatchThreadId.x;
    const uint seed = asuint(frame.exactNearParams.y);
    WriteHeightProbe(x, seed);
    if (x >= width || height == 0u ||
        frame.cameraPosition.y <= 384.0f) {
        return;
    }

    // Fixed screen X shares one XZ azimuth for the level-camera family used by
    // this high-altitude repair. Other camera bases leave the clear output.
    if (abs(frame.cameraForward.y) > 1.0e-4f ||
        abs(frame.cameraRight.y) > 1.0e-4f ||
        abs(frame.cameraUp.x) > 1.0e-4f ||
        abs(frame.cameraUp.y - 1.0f) > 1.0e-4f ||
        abs(frame.cameraUp.z) > 1.0e-4f) {
        return;
    }

    const double boundaryNdcX =
        (((double)x + 0.5) / max((double)width, 1.0)) *
        2.0 - 1.0;
    const double boundaryTanHalfFov =
        asdouble(
            asuint(frame.exactNearParams.z),
            asuint(frame.exactNearParams.w));
    const double boundaryScale =
        boundaryNdcX *
        boundaryTanHalfFov *
        (double)frame.cameraForward.w;
    const double2 boundaryOrderDirection = double2(
        (double)frame.cameraForward.x +
            (double)frame.cameraRight.x * boundaryScale,
        (double)frame.cameraForward.z +
            (double)frame.cameraRight.z * boundaryScale);
    const float2 alignedHorizontalBase =
        (float2)boundaryOrderDirection;
    const float horizontalBaseLength =
        length(alignedHorizontalBase);
    if (horizontalBaseLength <= kDirectionEpsilon) {
        return;
    }
    const float2 horizontalDirection =
        alignedHorizontalBase / horizontalBaseLength;

    int currentRow = (int)height - 1;
    [loop]
    while (currentRow >= 0) {
        const float3 ray =
            CameraRayForPixel(x, (uint)currentRow);
        if (ray.y >= -0.35f && ray.y < 0.0f) {
            break;
        }
        --currentRow;
    }
    if (currentRow < 0) {
        return;
    }

    const float2 origin = frame.cameraPosition.xz;
    int2 column = int2(floor(origin));
    const int2 step = int2(
        horizontalDirection.x > kDirectionEpsilon ? 1 :
            (horizontalDirection.x < -kDirectionEpsilon ? -1 : 0),
        horizontalDirection.y > kDirectionEpsilon ? 1 :
            (horizontalDirection.y < -kDirectionEpsilon ? -1 : 0));
    const float infinity = 1.0e30f;
    float2 nextBoundary = float2(infinity, infinity);
    if (step.x > 0) {
        nextBoundary.x =
            ((float)(column.x + 1) - origin.x) /
            horizontalDirection.x;
    } else if (step.x < 0) {
        nextBoundary.x =
            ((float)column.x - origin.x) /
            horizontalDirection.x;
    }
    if (step.y > 0) {
        nextBoundary.y =
            ((float)(column.y + 1) - origin.y) /
            horizontalDirection.y;
    } else if (step.y < 0) {
        nextBoundary.y =
            ((float)column.y - origin.y) /
            horizontalDirection.y;
    }
    nextBoundary = max(nextBoundary, 0.0f);

    const float horizon = max(frame.midFieldParams.z, 1.0f);
    float intervalStart = 0.0f;
    bool deferredConflictInterval = false;
    double deferredIntervalStart = 0.0;
    double deferredIntervalEnd = 0.0;
    int deferredBoundaryOrder = 0;
    [loop]
    for (uint columnStep = 0u;
         columnStep < kMaxColumnSteps && currentRow >= 0;
        ++columnStep) {
        const int boundaryOrder = CompareNextBoundaries(
            column,
            step,
            origin,
            boundaryOrderDirection,
            nextBoundary);
        const float sharedIntervalEnd =
            boundaryOrder < 0 ? nextBoundary.x :
            (boundaryOrder > 0 ? nextBoundary.y : nextBoundary.x);
        if (deferredConflictInterval) {
            const float deferredGeneratedHeight =
                TH_HeightAt(column.x, column.y, seed);
            const float deferredSurfaceY = max(
                floor(deferredGeneratedHeight) + 1.0f,
                (float)(TH_SEA_LEVEL_Y + 1));
            ProcessDeferredConflictInterval(
                x,
                deferredSurfaceY,
                deferredIntervalStart,
                deferredIntervalEnd,
                horizon,
                currentRow);
            if (currentRow < 0) {
                return;
            }
            intervalStart = (float)deferredIntervalEnd;
            if (deferredBoundaryOrder <= 0) {
                column.x += step.x;
                nextBoundary.x =
                    ((float)(column.x + (step.x > 0 ? 1 : 0)) -
                        origin.x) /
                    horizontalDirection.x;
            }
            if (deferredBoundaryOrder >= 0) {
                column.y += step.y;
                nextBoundary.y =
                    ((float)(column.y + (step.y > 0 ? 1 : 0)) -
                        origin.y) /
                    horizontalDirection.y;
            }
            deferredConflictInterval = false;
            continue;
        }
        if (sharedIntervalEnd <= intervalStart) {
            if (boundaryOrder <= 0) {
                column.x += step.x;
                nextBoundary.x =
                    ((float)(column.x + (step.x > 0 ? 1 : 0)) -
                        origin.x) /
                    horizontalDirection.x;
            }
            if (boundaryOrder >= 0) {
                column.y += step.y;
                nextBoundary.y =
                    ((float)(column.y + (step.y > 0 ? 1 : 0)) -
                        origin.y) /
                    horizontalDirection.y;
            }
            continue;
        }
        const float generatedHeight =
            TH_HeightAt(column.x, column.y, seed);
        const float surfaceY = max(
            floor(generatedHeight) + 1.0f,
            (float)(TH_SEA_LEVEL_Y + 1));

        [loop]
        while (currentRow >= 0) {
            const float3 ray =
                CameraRayForPixel(x, (uint)currentRow);
            if (ray.y >= 0.0f) {
                return;
            }
            if (ray.y < -0.35f) {
                --currentRow;
                continue;
            }
            const float horizontalMagnitude =
                length(ray.xz);
            if (horizontalMagnitude <= kDirectionEpsilon) {
                return;
            }
            const float horizontalHorizon =
                horizon * horizontalMagnitude;
            const float intervalEnd =
                min(sharedIntervalEnd, horizontalHorizon);
            if (intervalEnd <= intervalStart + kBoundaryEpsilon) {
                if (horizontalHorizon <=
                    intervalStart + kBoundaryEpsilon) {
                    // This ray has exhausted its horizon. Shallower rays in
                    // the same screen column have a larger horizontal
                    // horizon and must continue through the shared XZ
                    // traversal.
                    --currentRow;
                    continue;
                }
                // A quantized shared-column interval can be shorter than the
                // boundary epsilon without exhausting this ray. Advance the
                // DDA column without retiring any screen rows.
                break;
            }
            const float slope =
                ray.y / horizontalMagnitude;
            const float yIn =
                frame.cameraPosition.y + intervalStart * slope;
            const float yOut =
                frame.cameraPosition.y + intervalEnd * slope;
            if (min(yIn, yOut) < surfaceY) {
                const float hitDistance =
                    yIn < surfaceY
                        ? intervalStart / horizontalMagnitude
                        : (surfaceY - frame.cameraPosition.y) /
                            ray.y;
                if (hitDistance >= 0.0f &&
                    hitDistance < horizon) {
                    ExactRepairDistance[
                        uint2(x, (uint)currentRow)] =
                        hitDistance;
                }
                --currentRow;
                continue;
            }
            if (intervalEnd >=
                horizontalHorizon - kBoundaryEpsilon) {
                --currentRow;
                continue;
            }
            break;
        }

        const int floatBoundaryOrder =
            nextBoundary.x < nextBoundary.y ? -1 :
            (nextBoundary.y < nextBoundary.x ? 1 : 0);
        const int doubleBoundaryOrder =
            CompareBoundaryOrderDouble(
                column,
                step,
                origin,
                boundaryOrderDirection);
        if (floatBoundaryOrder != 0 &&
            doubleBoundaryOrder != 0 &&
            floatBoundaryOrder != doubleBoundaryOrder) {
            const double2 exactBoundaries =
                BoundaryDistancesDouble(
                    column,
                    step,
                    origin,
                    boundaryOrderDirection,
                    horizontalBaseLength);
            const double exactFirst =
                doubleBoundaryOrder < 0
                    ? exactBoundaries.x
                    : exactBoundaries.y;
            const double exactSecond =
                doubleBoundaryOrder < 0
                    ? exactBoundaries.y
                    : exactBoundaries.x;
            const double exactScale = max(
                max(abs(exactFirst), abs(exactSecond)),
                1.0);
            if (exactSecond >
                exactFirst +
                    kBoundaryEpsilonDouble * exactScale) {
                deferredConflictInterval = true;
                deferredIntervalStart = exactFirst;
                deferredIntervalEnd = exactSecond;
                deferredBoundaryOrder = -doubleBoundaryOrder;
            }
        }

        intervalStart =
            deferredConflictInterval
                ? (float)deferredIntervalStart
                : sharedIntervalEnd;
        if (boundaryOrder <= 0) {
            column.x += step.x;
            nextBoundary.x =
                ((float)(column.x + (step.x > 0 ? 1 : 0)) -
                    origin.x) /
                horizontalDirection.x;
        }
        if (boundaryOrder >= 0) {
            column.y += step.y;
            nextBoundary.y =
                ((float)(column.y + (step.y > 0 ? 1 : 0)) -
                    origin.y) /
                horizontalDirection.y;
        }
    }
}
