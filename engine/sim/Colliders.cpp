#include "sim/Colliders.h"

namespace chora {
namespace {

// Smallest shift that separates two convex polygons, 0 when they do not overlap.
double penetration(const Poly& a, const Poly& b) {
    double best = 1e300;
    for (const auto& [p, q] : {std::pair<const Poly&, const Poly&>{a, b}, std::pair<const Poly&, const Poly&>{b, a}})
        for (std::size_t i = 0; i < p.size(); ++i) {
            const D2 e = raw(p[(i + 1) % p.size()]) - raw(p[i]);
            const double len = norm(e);
            if (len <= 0.0) continue;
            const D2 outward{e.y / len, -e.x / len};
            double nearest = 1e300;
            for (P2 v : q) nearest = std::min(nearest, dot(raw(v) - raw(p[i]), outward));
            if (nearest >= 0.0) return 0.0;
            best = std::min(best, -nearest);
        }
    return best;
}

} // namespace

std::vector<Encroachment> encroachments(const Scene& s, std::int64_t tolerance) {
    std::vector<Encroachment> out;
    const auto add = [&](const std::string& a, const std::string& b, double depth) {
        if (depth > static_cast<double>(tolerance)) out.push_back({a, b, roundUnits(depth)});
    };
    const auto meet = [](std::int64_t a0, std::int64_t a1, std::int64_t b0, std::int64_t b1) { return a0 < b1 && b0 < a1; };
    for (std::size_t i = 0; i < s.obstacles.size(); ++i) {
        const Obstacle& o = s.obstacles[i];
        const Floor& f = s.floors[o.floor];
        for (const Wall& w : s.walls) {
            if (w.floor != o.floor || !meet(o.z0, o.z1, f.z, f.z + w.height)) continue;
            // The doorway is part of the wall's strip: standing in it is an encroachment too.
            const D2 d = raw(w.b) - raw(w.a), n = D2{-d.y, d.x} * (0.5 * static_cast<double>(w.thickness) / norm(d));
            const auto at = [](D2 p) { return P2{roundUnits(p.x), roundUnits(p.y)}; };
            add(o.id, w.id, penetration(o.footprint, convexHull({at(raw(w.a) - n), at(raw(w.b) - n), at(raw(w.b) + n), at(raw(w.a) + n)})));
        }
        for (const Stair& t : s.stairs)
            for (int side = 0; side < 2; ++side) {
                if ((side ? t.to : t.from) != o.floor) continue;
                const P2 c = side ? t.b : t.a;
                const std::int64_t h = 3000; // the 0.6 m square where people step on and off
                add(o.id, t.id, penetration(o.footprint, {{c.x - h, c.y - h}, {c.x + h, c.y - h}, {c.x + h, c.y + h}, {c.x - h, c.y + h}}));
            }
        for (std::size_t j = i + 1; j < s.obstacles.size(); ++j) {
            const Obstacle& q = s.obstacles[j];
            if (q.floor == o.floor && meet(o.z0, o.z1, q.z0, q.z1)) add(o.id, q.id, penetration(o.footprint, q.footprint));
        }
        double outside = 0.0;
        for (P2 p : o.footprint) {
            if (insidePolygon(f.outline, p)) continue;
            double nearest = 1e300;
            for (std::size_t k = 0; k < f.outline.size(); ++k)
                nearest = std::min(nearest, norm(closestOnSegment(raw(f.outline[k]), raw(f.outline[(k + 1) % f.outline.size()]), raw(p)) - raw(p)));
            outside = std::max(outside, nearest);
        }
        add(o.id, "outline:" + f.id, outside);
    }
    return out;
}

} // namespace chora
