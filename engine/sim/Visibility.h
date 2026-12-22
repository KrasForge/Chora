#pragma once

#include "sim/Bvh.h"

#include <string>
#include <vector>

namespace chora {

struct Sensor {
    std::string id;
    int floor = 0;
    V3 position{};           // metres
    double yawDeg = 0;       // counter-clockwise from east
    double pitchDeg = 0;     // up from horizontal
    double fovDeg = 90;      // full horizontal angle, up to 360
    double verticalFovDeg = 60;
    double range = 20;       // metres
};
struct VisibilityOptions {
    double cell = 0.25;        // metres
    double targetHeight = 1.0; // metres above the floor
    int threads = 1;           // the result does not depend on this
};
struct VisibilityGrid {
    int floor = 0;
    double originX = 0, originY = 0, cell = 0; // metres, lower-left corner
    int width = 0, height = 0;
    std::vector<std::uint8_t> state; // 255 not walkable, otherwise the number of sensors that see it (max 254)
    std::int64_t walkable = 0, seen = 0;
    double coverage() const { return walkable ? static_cast<double>(seen) / static_cast<double>(walkable) : 0.0; }
};

// Straight-line visibility at a fixed height over the walkable area of one floor.
VisibilityGrid visibility(const Scene& scene, const Bvh& bvh, int floor, const std::vector<Sensor>& sensors,
                          const VisibilityOptions& opt = {});
std::string gridHash(const VisibilityGrid& grid);

struct Endpoint {
    std::string id;
    V3 position{};
};
// Row-major [emitter][receiver]: 1 when the direct path is blocked. Direct path only: no reflection,
// transmission or diffraction, so a blocked acoustic or RF path may still carry some signal.
std::vector<std::uint8_t> occlusionMatrix(const Bvh& bvh, const std::vector<Endpoint>& emitters,
                                          const std::vector<Endpoint>& receivers);

} // namespace chora
