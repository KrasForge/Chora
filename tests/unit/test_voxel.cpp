#include "chora/field/voxel.h"
#include "check.h"

#include <cmath>
#include <map>

using namespace chora;
using namespace chora::field;

namespace {

struct Mesh {
    std::vector<double> corners;
    std::vector<std::uint32_t> triangles;
};
Mesh box(double x0, double y0, double z0, double x1, double y1, double z1) {
    Mesh m;
    for (int k = 0; k < 8; ++k) m.corners.insert(m.corners.end(), {k & 1 ? x1 : x0, k & 2 ? y1 : y0, k & 4 ? z1 : z0});
    m.triangles = {0, 2, 3, 0, 3, 1, 4, 5, 7, 4, 7, 6, 0, 1, 5, 0, 5, 4, 2, 6, 7, 2, 7, 3, 0, 4, 6, 0, 6, 2, 1, 3, 7, 1, 7, 5};
    return m;
}
// A ball from an octahedron whose triangles are split again and again.
Mesh ball(double radius, int splits) {
    Mesh m;
    m.corners = {1, 0, 0, -1, 0, 0, 0, 1, 0, 0, -1, 0, 0, 0, 1, 0, 0, -1};
    m.triangles = {0, 2, 4, 2, 1, 4, 1, 3, 4, 3, 0, 4, 2, 0, 5, 1, 2, 5, 3, 1, 5, 0, 3, 5};
    for (int s = 0; s < splits; ++s) {
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> middle;
        const auto half = [&](std::uint32_t a, std::uint32_t b) {
            const auto [it, added] = middle.insert({{std::min(a, b), std::max(a, b)}, static_cast<std::uint32_t>(m.corners.size() / 3)});
            if (added) {
                double p[3], length = 0;
                for (std::size_t k = 0; k < 3; ++k) {
                    p[k] = m.corners[3 * a + k] + m.corners[3 * b + k];
                    length += p[k] * p[k];
                }
                for (double x : p) m.corners.push_back(x / std::sqrt(length));
            }
            return it->second;
        };
        std::vector<std::uint32_t> next;
        for (std::size_t t = 0; t < m.triangles.size(); t += 3) {
            const std::uint32_t a = m.triangles[t], b = m.triangles[t + 1], c = m.triangles[t + 2], ab = half(a, b), bc = half(b, c), ca = half(c, a);
            next.insert(next.end(), {a, ab, ca, ab, b, bc, ca, bc, c, ab, bc, ca});
        }
        m.triangles = next;
    }
    for (double& x : m.corners) x *= radius;
    return m;
}

} // namespace

int main() {
    // Corners and edges exactly on the lines through the middles of cells.
    const Grid g{10, 10, 10, 1, 1, 1};
    const Mesh b = box(1.5, 2.5, 3.5, 5.5, 6.5, 8.5);
    const auto in = voxelize(g, {0, 0, 0}, b.corners, b.triangles);
    std::size_t count = 0;
    for (std::uint8_t x : in) count += x;
    CHECK(count == 4 * 4 * 5 && in[g.at(1, 2, 3)] && in[g.at(4, 5, 7)] && !in[g.at(5, 2, 3)] && !in[g.at(1, 2, 8)]);
    // Two boxes that touch share no cell and leave none out.
    const Mesh c = box(5.5, 2.5, 3.5, 9, 6.5, 8.5);
    const auto beside = voxelize(g, {0, 0, 0}, c.corners, c.triangles);
    for (std::size_t i = 0; i < in.size(); ++i) CHECK(!(in[i] && beside[i]));
    CHECK(in[g.at(4, 3, 4)] && beside[g.at(5, 3, 4)]);
    // Reaching out of the grid.
    const Mesh big = box(-5, -5, -5, 50, 50, 50);
    for (std::uint8_t x : voxelize(g, {0, 0, 0}, big.corners, big.triangles)) CHECK(x == 1);

    const Mesh round = ball(1, 5);
    const Grid fine{80, 80, 80, 0.03, 0.03, 0.03};
    const auto sphere = voxelize(fine, {-1.2, -1.2, -1.2}, round.corners, round.triangles);
    std::size_t wrong = 0, inside = 0;
    for (std::uint32_t z = 0; z < 80; ++z)
        for (std::uint32_t y = 0; y < 80; ++y)
            for (std::uint32_t x = 0; x < 80; ++x) {
                const double r = std::sqrt(std::pow((x + 0.5) * 0.03 - 1.2, 2) + std::pow((y + 0.5) * 0.03 - 1.2, 2) + std::pow((z + 0.5) * 0.03 - 1.2, 2));
                inside += sphere[fine.at(x, y, z)];
                if (std::fabs(r - 1) > 0.002) wrong += sphere[fine.at(x, y, z)] != (r < 1);
            }
    CHECK(wrong == 0 && std::fabs(static_cast<double>(inside) * 0.03 * 0.03 * 0.03 - 4.18879) < 0.02);

    Mesh open = b;
    open.triangles.resize(open.triangles.size() - 30); // only the lid and nothing else
    CHECK(rejection([&] { voxelize(g, {0, 0, 0}, open.corners, open.triangles); }) == "voxel.open");
    open.triangles = {0, 1, 99};
    CHECK(rejection([&] { voxelize(g, {0, 0, 0}, open.corners, open.triangles); }) == "voxel.mesh");
    return finish("voxel");
}
