#include "chora/field/voxel.h"

#include <algorithm>

namespace chora::field {

std::vector<std::uint8_t> voxelize(const Grid& g, const std::array<double, 3>& origin, const std::vector<double>& corners, const std::vector<std::uint32_t>& triangles) {
    g.check();
    if (corners.size() % 3 || triangles.size() % 3 || triangles.empty()) throw Error("voxel.mesh", "a mesh needs triples of coordinates and at least one triangle");
    for (double x : origin)
        if (!(std::fabs(x) <= 1e6)) throw Error("voxel.mesh", "the origin is out of range");
    for (double x : corners)
        if (!(std::fabs(x) <= 1e6)) throw Error("voxel.mesh", "a corner is out of range");
    for (std::uint32_t t : triangles)
        if (t >= corners.size() / 3) throw Error("voxel.mesh", "a triangle names a corner that does not exist");

    // A line goes up through the middle of each column of cells; each crossing flips all cells above it. An
    // edge is always computed from its lower end, so that two triangles agree on the side a line passes.
    std::vector<std::uint8_t> flips(g.cells(), 0), odd(std::size_t{g.nx} * g.ny, 0);
    const auto first = [](double at, double from, double step, std::uint32_t n) { // first middle at or above `at`
        const double k = std::ceil((at - from) / step - 0.5);
        return static_cast<std::uint32_t>(std::clamp(k, 0.0, static_cast<double>(n)));
    };
    for (std::size_t t = 0; t < triangles.size(); t += 3) {
        const double* p[3];
        for (std::size_t k = 0; k < 3; ++k) p[k] = &corners[3 * std::size_t{triangles[t + k]}];
        const double ux = p[1][0] - p[0][0], uy = p[1][1] - p[0][1], uz = p[1][2] - p[0][2];
        const double wx = p[2][0] - p[0][0], wy = p[2][1] - p[0][1], wz = p[2][2] - p[0][2];
        const double area = ux * wy - uy * wx;
        if (area == 0) continue; // upright: the lines pass beside it
        const auto [low, high] = std::minmax({p[0][1], p[1][1], p[2][1]});
        const double bottom = std::min({p[0][2], p[1][2], p[2][2]}), top = std::max({p[0][2], p[1][2], p[2][2]});
        // One row more on each side, because `first` rounds; the comparison below decides.
        const std::uint32_t from = first(low, origin[1], g.dy, g.ny), to = std::min(g.ny, first(high, origin[1], g.dy, g.ny) + 1);
        for (std::uint32_t y = from ? from - 1 : 0; y < to; ++y) {
            const double py = origin[1] + (y + 0.5) * g.dy;
            double cross[2];
            int found = 0;
            for (std::size_t k = 0; k < 3; ++k) {
                const double *a = p[k], *b = p[(k + 1) % 3];
                if ((a[1] > py) == (b[1] > py)) continue;
                if (a[1] > b[1]) std::swap(a, b);
                if (found < 2) cross[found] = a[0] + (py - a[1]) / (b[1] - a[1]) * (b[0] - a[0]);
                ++found;
            }
            if (found != 2) continue;
            if (cross[0] > cross[1]) std::swap(cross[0], cross[1]);
            const std::uint32_t begin = first(cross[0], origin[0], g.dx, g.nx), end = std::min(g.nx, first(cross[1], origin[0], g.dx, g.nx) + 1);
            for (std::uint32_t x = begin ? begin - 1 : 0; x < end; ++x) {
                const double px = origin[0] + (x + 0.5) * g.dx;
                if (!(px >= cross[0] && px < cross[1])) continue;
                const double s = ((px - p[0][0]) * wy - (py - p[0][1]) * wx) / area, r = (ux * (py - p[0][1]) - uy * (px - p[0][0])) / area;
                const double z = std::clamp(p[0][2] + s * uz + r * wz, bottom, top);
                odd[x + std::size_t{g.nx} * y] ^= 1;
                std::uint32_t at = first(z, origin[2], g.dz, g.nz);
                if (at < g.nz) flips[g.at(x, y, at)] ^= 1;
            }
        }
    }
    if (std::find(odd.begin(), odd.end(), 1) != odd.end()) throw Error("voxel.open", "the surface has a hole, so it has no inside");
    const std::size_t slab = std::size_t{g.nx} * g.ny;
    for (std::size_t i = slab; i < flips.size(); ++i) flips[i] ^= flips[i - slab];
    return flips;
}

} // namespace chora::field
