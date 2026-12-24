#include "TerrainCoverageOracle.h"

#include "SparseTerrainGenerator.h"
#include "TerrainConstants.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace VENPOD::Simulation {
namespace {

constexpr double kDirectionEpsilon = 1.0e-12;
constexpr double kBoundaryEpsilon = 1.0e-11;

bool IsFiniteRay(const TerrainOracleRay& ray) {
    return
        std::isfinite(ray.originX) &&
        std::isfinite(ray.originY) &&
        std::isfinite(ray.originZ) &&
        std::isfinite(ray.directionX) &&
        std::isfinite(ray.directionY) &&
        std::isfinite(ray.directionZ);
}

bool NearlyEqualBoundary(double a, double b) {
    if (!std::isfinite(a) || !std::isfinite(b)) {
        return a == b;
    }
    const double scale = std::max({1.0, std::abs(a), std::abs(b)});
    return std::abs(a - b) <= kBoundaryEpsilon * scale;
}

} // namespace

double GeneratedTerrainColumnTop(
    const SparseTerrainGenerator& terrain,
    int32_t columnX,
    int32_t columnZ)
{
    const double solidTop =
        std::floor(static_cast<double>(terrain.HeightAt(columnX, columnZ))) +
        1.0;
    return std::max(
        solidTop,
        static_cast<double>(SEA_LEVEL_Y + 1));
}

TerrainOracleHit TraceTerrainColumnsExact(
    const TerrainOracleRay& ray,
    double horizon,
    const TerrainColumnTopProvider& columnTop)
{
    TerrainOracleHit result;
    if (!columnTop || !IsFiniteRay(ray) ||
        !std::isfinite(horizon) || horizon <= 0.0) {
        return result;
    }

    const double directionLength = std::sqrt(
        ray.directionX * ray.directionX +
        ray.directionY * ray.directionY +
        ray.directionZ * ray.directionZ);
    if (!std::isfinite(directionLength) ||
        directionLength <= kDirectionEpsilon) {
        return result;
    }

    const double dx = ray.directionX / directionLength;
    const double dy = ray.directionY / directionLength;
    const double dz = ray.directionZ / directionLength;
    int32_t columnX = static_cast<int32_t>(std::floor(ray.originX));
    int32_t columnZ = static_cast<int32_t>(std::floor(ray.originZ));
    const int32_t stepX =
        dx > kDirectionEpsilon ? 1 :
        (dx < -kDirectionEpsilon ? -1 : 0);
    const int32_t stepZ =
        dz > kDirectionEpsilon ? 1 :
        (dz < -kDirectionEpsilon ? -1 : 0);
    const double infinity = std::numeric_limits<double>::infinity();
    const double deltaX =
        stepX == 0 ? infinity : 1.0 / std::abs(dx);
    const double deltaZ =
        stepZ == 0 ? infinity : 1.0 / std::abs(dz);

    double maxX = infinity;
    if (stepX > 0) {
        maxX =
            (static_cast<double>(columnX + 1) - ray.originX) / dx;
    } else if (stepX < 0) {
        maxX =
            (static_cast<double>(columnX) - ray.originX) / dx;
    }
    double maxZ = infinity;
    if (stepZ > 0) {
        maxZ =
            (static_cast<double>(columnZ + 1) - ray.originZ) / dz;
    } else if (stepZ < 0) {
        maxZ =
            (static_cast<double>(columnZ) - ray.originZ) / dz;
    }
    maxX = std::max(0.0, maxX);
    maxZ = std::max(0.0, maxZ);

    double intervalStart = 0.0;
    while (intervalStart < horizon) {
        const double nextBoundary = std::min(maxX, maxZ);
        const double intervalEnd = std::min(nextBoundary, horizon);
        if (intervalEnd > intervalStart + kBoundaryEpsilon ||
            (!std::isfinite(nextBoundary) && intervalStart == 0.0)) {
            ++result.visitedColumns;
            const double surfaceY = columnTop(columnX, columnZ);
            if (!std::isfinite(surfaceY)) {
                result.status = TerrainOracleStatus::Invalid;
                result.kind = TerrainOracleHitKind::None;
                return result;
            }
            const double yIn = ray.originY + intervalStart * dy;
            const double yOut = ray.originY + intervalEnd * dy;
            if (std::min(yIn, yOut) < surfaceY) {
                result.status = TerrainOracleStatus::Covered;
                result.surfaceY = surfaceY;
                result.columnX = columnX;
                result.columnZ = columnZ;
                if (yIn < surfaceY) {
                    result.distance = intervalStart;
                    result.kind =
                        intervalStart <= kBoundaryEpsilon
                            ? TerrainOracleHitKind::Inside
                            : TerrainOracleHitKind::Side;
                } else {
                    result.distance =
                        intervalStart + (surfaceY - yIn) / dy;
                    result.kind = TerrainOracleHitKind::Top;
                }
                return result;
            }
        }

        if (intervalEnd >= horizon) {
            result.status = TerrainOracleStatus::Sky;
            result.kind = TerrainOracleHitKind::None;
            result.distance = horizon;
            return result;
        }

        const bool crossX =
            maxX < maxZ || NearlyEqualBoundary(maxX, maxZ);
        const bool crossZ =
            maxZ < maxX || NearlyEqualBoundary(maxX, maxZ);
        if (!crossX && !crossZ) {
            return result;
        }
        intervalStart = nextBoundary;
        if (crossX) {
            columnX += stepX;
            maxX += deltaX;
        }
        if (crossZ) {
            columnZ += stepZ;
            maxZ += deltaZ;
        }
    }

    result.status = TerrainOracleStatus::Sky;
    result.kind = TerrainOracleHitKind::None;
    result.distance = horizon;
    return result;
}

std::vector<TerrainOracleHit> TraceTerrainColumnRayFamilyExact(
    const std::vector<TerrainOracleRay>& rays,
    double horizon,
    const TerrainColumnTopProvider& columnTop)
{
    std::vector<TerrainOracleHit> results(rays.size());
    if (rays.empty() || !columnTop ||
        !std::isfinite(horizon) || horizon <= 0.0) {
        return results;
    }

    struct NormalizedFamilyRay {
        double originY = 0.0;
        double directionY = 0.0;
        double horizontalMagnitude = 0.0;
        double horizontalHorizon = 0.0;
        bool resolved = false;
    };
    std::vector<NormalizedFamilyRay> family;
    family.reserve(rays.size());

    double originX = 0.0;
    double originZ = 0.0;
    double horizontalX = 0.0;
    double horizontalZ = 0.0;
    for (size_t index = 0; index < rays.size(); ++index) {
        const TerrainOracleRay& ray = rays[index];
        if (!IsFiniteRay(ray)) {
            return results;
        }
        const double directionLength = std::sqrt(
            ray.directionX * ray.directionX +
            ray.directionY * ray.directionY +
            ray.directionZ * ray.directionZ);
        if (!std::isfinite(directionLength) ||
            directionLength <= kDirectionEpsilon) {
            return results;
        }
        const double dx = ray.directionX / directionLength;
        const double dy = ray.directionY / directionLength;
        const double dz = ray.directionZ / directionLength;
        const double horizontalMagnitude =
            std::sqrt(dx * dx + dz * dz);
        if (!std::isfinite(horizontalMagnitude) ||
            horizontalMagnitude <= kDirectionEpsilon) {
            return results;
        }
        const double familyX = dx / horizontalMagnitude;
        const double familyZ = dz / horizontalMagnitude;
        if (index == 0u) {
            originX = ray.originX;
            originZ = ray.originZ;
            horizontalX = familyX;
            horizontalZ = familyZ;
        } else {
            const double originScale = std::max({
                1.0,
                std::abs(originX),
                std::abs(originZ),
                std::abs(ray.originX),
                std::abs(ray.originZ)
            });
            if (std::abs(ray.originX - originX) >
                    kBoundaryEpsilon * originScale ||
                std::abs(ray.originZ - originZ) >
                    kBoundaryEpsilon * originScale ||
                std::abs(familyX - horizontalX) > kBoundaryEpsilon ||
                std::abs(familyZ - horizontalZ) > kBoundaryEpsilon) {
                return results;
            }
        }
        family.push_back({
            ray.originY,
            dy,
            horizontalMagnitude,
            horizon * horizontalMagnitude,
            false,
        });
    }

    int32_t columnX = static_cast<int32_t>(std::floor(originX));
    int32_t columnZ = static_cast<int32_t>(std::floor(originZ));
    const int32_t stepX =
        horizontalX > kDirectionEpsilon ? 1 :
        (horizontalX < -kDirectionEpsilon ? -1 : 0);
    const int32_t stepZ =
        horizontalZ > kDirectionEpsilon ? 1 :
        (horizontalZ < -kDirectionEpsilon ? -1 : 0);
    const double infinity = std::numeric_limits<double>::infinity();
    const double deltaX =
        stepX == 0 ? infinity : 1.0 / std::abs(horizontalX);
    const double deltaZ =
        stepZ == 0 ? infinity : 1.0 / std::abs(horizontalZ);

    double maxX = infinity;
    if (stepX > 0) {
        maxX =
            (static_cast<double>(columnX + 1) - originX) /
            horizontalX;
    } else if (stepX < 0) {
        maxX =
            (static_cast<double>(columnX) - originX) /
            horizontalX;
    }
    double maxZ = infinity;
    if (stepZ > 0) {
        maxZ =
            (static_cast<double>(columnZ + 1) - originZ) /
            horizontalZ;
    } else if (stepZ < 0) {
        maxZ =
            (static_cast<double>(columnZ) - originZ) /
            horizontalZ;
    }
    maxX = std::max(0.0, maxX);
    maxZ = std::max(0.0, maxZ);

    size_t unresolved = family.size();
    double intervalStart = 0.0;
    while (unresolved > 0u) {
        const double nextBoundary = std::min(maxX, maxZ);
        bool sampledColumn = false;
        double surfaceY = 0.0;
        for (size_t index = 0; index < family.size(); ++index) {
            NormalizedFamilyRay& ray = family[index];
            if (ray.resolved) {
                continue;
            }
            const double intervalEnd =
                std::min(nextBoundary, ray.horizontalHorizon);
            if (intervalEnd <= intervalStart + kBoundaryEpsilon &&
                (std::isfinite(nextBoundary) || intervalStart != 0.0)) {
                if (intervalStart >=
                    ray.horizontalHorizon - kBoundaryEpsilon) {
                    results[index].status = TerrainOracleStatus::Sky;
                    results[index].kind = TerrainOracleHitKind::None;
                    results[index].distance = horizon;
                    ray.resolved = true;
                    --unresolved;
                }
                continue;
            }
            if (!sampledColumn) {
                surfaceY = columnTop(columnX, columnZ);
                if (!std::isfinite(surfaceY)) {
                    return std::vector<TerrainOracleHit>(rays.size());
                }
                sampledColumn = true;
            }

            ++results[index].visitedColumns;
            const double distanceIn =
                intervalStart / ray.horizontalMagnitude;
            const double distanceOut =
                intervalEnd / ray.horizontalMagnitude;
            const double yIn =
                ray.originY + distanceIn * ray.directionY;
            const double yOut =
                ray.originY + distanceOut * ray.directionY;
            if (std::min(yIn, yOut) < surfaceY) {
                TerrainOracleHit& result = results[index];
                result.status = TerrainOracleStatus::Covered;
                result.surfaceY = surfaceY;
                result.columnX = columnX;
                result.columnZ = columnZ;
                if (yIn < surfaceY) {
                    result.distance = distanceIn;
                    result.kind =
                        distanceIn <= kBoundaryEpsilon
                            ? TerrainOracleHitKind::Inside
                            : TerrainOracleHitKind::Side;
                } else {
                    result.distance =
                        distanceIn +
                        (surfaceY - yIn) / ray.directionY;
                    result.kind = TerrainOracleHitKind::Top;
                }
                ray.resolved = true;
                --unresolved;
            } else if (intervalEnd >=
                ray.horizontalHorizon - kBoundaryEpsilon) {
                results[index].status = TerrainOracleStatus::Sky;
                results[index].kind = TerrainOracleHitKind::None;
                results[index].distance = horizon;
                ray.resolved = true;
                --unresolved;
            }
        }

        if (unresolved == 0u) {
            break;
        }
        if (!std::isfinite(nextBoundary)) {
            return std::vector<TerrainOracleHit>(rays.size());
        }
        const bool crossX =
            maxX < maxZ || NearlyEqualBoundary(maxX, maxZ);
        const bool crossZ =
            maxZ < maxX || NearlyEqualBoundary(maxX, maxZ);
        if (!crossX && !crossZ) {
            return std::vector<TerrainOracleHit>(rays.size());
        }
        intervalStart = nextBoundary;
        if (crossX) {
            columnX += stepX;
            maxX += deltaX;
        }
        if (crossZ) {
            columnZ += stepZ;
            maxZ += deltaZ;
        }
    }

    return results;
}

TerrainOracleHit TraceGeneratedTerrainExact(
    const SparseTerrainGenerator& terrain,
    const TerrainOracleRay& ray,
    double horizon)
{
    return TraceTerrainColumnsExact(
        ray,
        horizon,
        [&terrain](int32_t columnX, int32_t columnZ) {
            return GeneratedTerrainColumnTop(
                terrain,
                columnX,
                columnZ);
        });
}

} // namespace VENPOD::Simulation
