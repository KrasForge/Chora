#include "sim/Visibility.h"

#include "common/DetMath.h"
#include "common/Sha256.h"
#include "navmesh/NavMesh.h"

#include <algorithm>
#include <thread>

namespace chora {

VisibilityGrid visibility(const Scene& scene, const Bvh& bvh, int floor, const std::vector<Sensor>& sensors,
                          const VisibilityOptions& opt) {
    if (!(opt.cell >= 0.02 && opt.cell <= 10.0)) throw Error("sensor.invalid", "grid cell must be 0.02 m to 10 m");
    for (const Sensor& s : sensors)
        if (!(s.range > 0.0 && s.fovDeg > 0.0 && s.fovDeg <= 360.0 && s.verticalFovDeg > 0.0 && s.verticalFovDeg <= 180.0))
            throw Error("sensor.invalid", "sensor '" + s.id + "' has an invalid range or field of view");
    const Floor& f = scene.floors[floor];
    P2 lo = f.outline[0], hi = lo;
    for (P2 p : f.outline) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y)};
    }
    VisibilityGrid g;
    g.floor = floor;
    g.originX = toMetres(lo.x);
    g.originY = toMetres(lo.y);
    g.cell = opt.cell;
    const double cols = std::ceil(toMetres(hi.x - lo.x) / opt.cell), rows = std::ceil(toMetres(hi.y - lo.y) / opt.cell);
    if (cols * rows > 4e7) throw Error("sensor.invalid", "visibility grid is too fine for this floor");
    g.width = static_cast<int>(cols);
    g.height = static_cast<int>(rows);
    g.state.assign(static_cast<std::size_t>(g.width) * static_cast<std::size_t>(g.height), 255);
    const FloorMesh mesh = FloorMesh::build(scene, floor, 0);
    const double z = toMetres(f.z) + opt.targetHeight;

    struct Prepared {
        V3 pos;
        double cosYaw, sinYaw, halfFovCos, minZ, maxZ, range2;
        bool allRound, wide;
    };
    std::vector<Prepared> prepared;
    for (const Sensor& s : sensors) {
        if (s.floor != floor) continue;
        const double half = s.fovDeg * 0.5 * det::kDegToRad;
        const auto slope = [](double deg) { // tan, saturated near vertical
            if (deg >= 89.9) return 1e6;
            if (deg <= -89.9) return -1e6;
            return det::sin(deg * det::kDegToRad) / det::cos(deg * det::kDegToRad);
        };
        prepared.push_back({s.position, det::cos(s.yawDeg * det::kDegToRad), det::sin(s.yawDeg * det::kDegToRad), det::cos(half),
                            slope(s.pitchDeg - s.verticalFovDeg * 0.5), slope(s.pitchDeg + s.verticalFovDeg * 0.5),
                            s.range * s.range, s.fovDeg >= 360.0, s.fovDeg > 180.0});
    }

    const auto rowJob = [&](int y) {
        std::vector<std::int32_t> leaf(prepared.size(), -1);
        for (int x = 0; x < g.width; ++x) {
            const double cx = g.originX + (x + 0.5) * opt.cell, cy = g.originY + (y + 0.5) * opt.cell;
            const D2 units{cx * kUnitsPerMetre, cy * kUnitsPerMetre};
            if (!insidePolygon(f.outline, {roundUnits(units.x), roundUnits(units.y)}) || mesh.locate(units) < 0) continue;
            int count = 0;
            for (std::size_t k = 0; k < prepared.size(); ++k) {
                const Prepared& s = prepared[k];
                const double dx = cx - s.pos[0], dy = cy - s.pos[1], dz = z - s.pos[2];
                const double flat2 = dx * dx + dy * dy;
                if (flat2 + dz * dz > s.range2) continue;
                const double flat = std::sqrt(flat2);
                if (!s.allRound && dx * s.cosYaw + dy * s.sinYaw < s.halfFovCos * flat) continue;
                if (dz < s.minZ * flat || dz > s.maxZ * flat) continue;
                if (!bvh.occluded(s.pos, {cx, cy, z}, leaf[k])) ++count;
            }
            g.state[static_cast<std::size_t>(y) * static_cast<std::size_t>(g.width) + static_cast<std::size_t>(x)] =
                static_cast<std::uint8_t>(std::min(count, 254));
        }
    };
    // Every cell is computed on its own, so splitting rows between threads cannot change the grid.
    const int threads = std::max(1, std::min(opt.threads, 64));
    std::vector<std::thread> pool;
    for (int k = 1; k < threads; ++k)
        pool.emplace_back([&, k] { for (int y = k; y < g.height; y += threads) rowJob(y); });
    for (int y = 0; y < g.height; y += threads) rowJob(y);
    for (auto& t : pool) t.join();

    for (std::uint8_t v : g.state) {
        g.walkable += v != 255;
        g.seen += v != 255 && v > 0;
    }
    return g;
}

std::string gridHash(const VisibilityGrid& g) {
    Sha256 h;
    h.update(std::to_string(g.width) + "x" + std::to_string(g.height) + ":");
    h.update(g.state.data(), g.state.size());
    return hex(h.finish());
}

std::vector<std::uint8_t> occlusionMatrix(const Bvh& bvh, const std::vector<Endpoint>& emitters,
                                          const std::vector<Endpoint>& receivers) {
    std::vector<std::uint8_t> out;
    out.reserve(emitters.size() * receivers.size());
    for (const Endpoint& e : emitters)
        for (const Endpoint& r : receivers) out.push_back(bvh.occluded(e.position, r.position) ? 1 : 0);
    return out;
}

} // namespace chora
