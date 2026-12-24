#pragma once

#include <cstdint>
#include <functional>
#include <vector>

namespace VENPOD::Simulation {

class SparseTerrainGenerator;

struct TerrainOracleRay {
    double originX = 0.0;
    double originY = 0.0;
    double originZ = 0.0;
    double directionX = 0.0;
    double directionY = 0.0;
    double directionZ = 0.0;
};

enum class TerrainOracleStatus : uint8_t {
    Invalid,
    Sky,
    Covered,
};

enum class TerrainOracleHitKind : uint8_t {
    None,
    Inside,
    Side,
    Top,
};

struct TerrainOracleHit {
    TerrainOracleStatus status = TerrainOracleStatus::Invalid;
    TerrainOracleHitKind kind = TerrainOracleHitKind::None;
    double distance = 0.0;
    double surfaceY = 0.0;
    int32_t columnX = 0;
    int32_t columnZ = 0;
    uint32_t visitedColumns = 0;
};

using TerrainColumnTopProvider =
    std::function<double(int32_t columnX, int32_t columnZ)>;

double GeneratedTerrainColumnTop(
    const SparseTerrainGenerator& terrain,
    int32_t columnX,
    int32_t columnZ);

TerrainOracleHit TraceTerrainColumnsExact(
    const TerrainOracleRay& ray,
    double horizon,
    const TerrainColumnTopProvider& columnTop);

std::vector<TerrainOracleHit> TraceTerrainColumnRayFamilyExact(
    const std::vector<TerrainOracleRay>& rays,
    double horizon,
    const TerrainColumnTopProvider& columnTop);

TerrainOracleHit TraceGeneratedTerrainExact(
    const SparseTerrainGenerator& terrain,
    const TerrainOracleRay& ray,
    double horizon);

} // namespace VENPOD::Simulation
