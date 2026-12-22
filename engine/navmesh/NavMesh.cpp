#include "navmesh/NavMesh.h"

#include "common/DetMath.h"

#include <map>
#include <queue>
#include <set>

namespace chora {
namespace {

struct Box {
    P2 lo, hi;
    bool holds3(P2 p3) const { return p3.x > 3 * lo.x && p3.x < 3 * hi.x && p3.y > 3 * lo.y && p3.y < 3 * hi.y; }
};
Box bounds(const Poly& p) {
    Box b{p[0], p[0]};
    for (P2 q : p) {
        b.lo = {std::min(b.lo.x, q.x), std::min(b.lo.y, q.y)};
        b.hi = {std::max(b.hi.x, q.x), std::max(b.hi.y, q.y)};
    }
    return b;
}
P2 times3(P2 p) { return {3 * p.x, 3 * p.y}; }

void arc(Poly& out, D2 v, double r, D2 n0, D2 n1, int depth) {
    const double c = dot(n0, n1);
    if (c > 0.92 || depth > 6) { // at most 22.5 degrees: one tangent corner
        const D2 p = v + (n0 + n1) * (r / (1.0 + c));
        out.push_back({roundUnits(p.x), roundUnits(p.y)});
        return;
    }
    D2 m = n0 + n1;
    const double len = norm(m);
    m = len > 1e-6 ? m * (1.0 / len) : D2{-n0.y, n0.x};
    if (cross(n0, n1) < 0.0 && len > 1e-6) m = m * -1.0; // turning more than half way round
    arc(out, v, r, n0, m, depth + 1);
    arc(out, v, r, m, n1, depth + 1);
}

} // namespace

Poly offsetConvex(const Poly& p, std::int64_t radius) {
    if (radius <= 0) return p;
    Poly out;
    const double r = static_cast<double>(radius);
    const std::size_t n = p.size();
    const auto normal = [&](std::size_t i) {
        const D2 d = raw(p[(i + 1) % n]) - raw(p[i]);
        const double len = norm(d);
        return D2{d.y / len, -d.x / len};
    };
    for (std::size_t i = 0; i < n; ++i) arc(out, raw(p[i]), r, normal((i + n - 1) % n), normal(i), 0);
    return convexHull(out);
}

FloorMesh FloorMesh::build(const Scene& scene, int floor, std::int64_t radius, const BlockerOptions& opt) {
    const FloorBlockers blockers = floorBlockers(scene, floor, opt);
    std::vector<Poly> solids;
    for (const Blocker& b : blockers.solids) solids.push_back(offsetConvex(b.shape, radius));
    // Input order must not matter.
    std::sort(solids.begin(), solids.end());
    solids.erase(std::unique(solids.begin(), solids.end()), solids.end());

    std::vector<Segment> segs;
    Box all = bounds(scene.floors[floor].outline);
    for (const Poly& p : solids) {
        const Box b = bounds(p);
        all.lo = {std::min(all.lo.x, b.lo.x), std::min(all.lo.y, b.lo.y)};
        all.hi = {std::max(all.hi.x, b.hi.x), std::max(all.hi.y, b.hi.y)};
        for (std::size_t i = 0; i < (p.size() == 2 ? 1 : p.size()); ++i) segs.push_back({p[i], p[(i + 1) % p.size()]});
    }
    const std::int64_t margin = 50000; // 5 m of open ground around the building
    const Cdt cdt({all.lo.x - margin, all.lo.y - margin}, {all.hi.x + margin, all.hi.y + margin}, arrange(std::move(segs)));

    std::vector<Box> boxes;
    for (const Poly& p : solids) boxes.push_back(bounds(p));
    std::vector<Poly> rings3;
    for (Poly r : blockers.closedRings) {
        for (P2& v : r) v = times3(v);
        rings3.push_back(std::move(r));
    }

    FloorMesh m;
    m.pts_ = cdt.points();
    const auto& src = cdt.triangles();
    std::vector<std::int32_t> remap(src.size(), -1);
    // Boxes sorted by left edge (solids are sorted by their first, lowest-left point).
    for (std::size_t t = 0; t < src.size(); ++t) {
        const P2 a = m.pts_[src[t].v[0]], b = m.pts_[src[t].v[1]], c = m.pts_[src[t].v[2]];
        const P2 g{a.x + b.x + c.x, a.y + b.y + c.y}; // three times the centroid, exact
        bool blocked = false;
        for (std::size_t i = 0; i < solids.size() && !blocked && 3 * boxes[i].lo.x < g.x; ++i) {
            const Poly& p = solids[i];
            if (p.size() < 3 || !boxes[i].holds3(g)) continue;
            bool in = true;
            for (std::size_t k = 0; k < p.size() && in; ++k) in = orient(times3(p[k]), times3(p[(k + 1) % p.size()]), g) > 0;
            blocked = in;
        }
        for (std::size_t i = 0; i < rings3.size() && !blocked; ++i) blocked = insidePolygon(rings3[i], g);
        if (!blocked) {
            remap[t] = static_cast<std::int32_t>(m.tris_.size());
            m.tris_.push_back({src[t].v, {-1, -1, -1}, -1});
        }
    }
    for (std::size_t t = 0; t < src.size(); ++t) {
        if (remap[t] < 0) continue;
        for (int i = 0; i < 3; ++i)
            if (src[t].n[i] >= 0 && !src[t].fixed[i]) m.tris_[remap[t]].n[i] = remap[src[t].n[i]];
    }
    for (std::size_t t = 0; t < m.tris_.size(); ++t) {
        if (m.tris_[t].component >= 0) continue;
        std::vector<std::int32_t> stack{static_cast<std::int32_t>(t)};
        m.tris_[t].component = m.components_;
        while (!stack.empty()) {
            const std::int32_t u = stack.back();
            stack.pop_back();
            for (std::int32_t nb : m.tris_[u].n)
                if (nb >= 0 && m.tris_[nb].component < 0) {
                    m.tris_[nb].component = m.components_;
                    stack.push_back(nb);
                }
        }
        ++m.components_;
    }

    const double w = static_cast<double>(all.hi.x - all.lo.x + 2 * margin), h = static_cast<double>(all.hi.y - all.lo.y + 2 * margin);
    m.binX_ = static_cast<double>(all.lo.x - margin);
    m.binY_ = static_cast<double>(all.lo.y - margin);
    m.binSize_ = std::max(1.0, std::sqrt(w * h / (static_cast<double>(m.tris_.size()) + 1.0)));
    m.binsW_ = static_cast<int>(w / m.binSize_) + 1;
    m.binsH_ = static_cast<int>(h / m.binSize_) + 1;
    m.bins_.resize(static_cast<std::size_t>(m.binsW_) * static_cast<std::size_t>(m.binsH_));
    for (std::size_t t = 0; t < m.tris_.size(); ++t) {
        const auto& v = m.tris_[t].v;
        const Box b = bounds({m.pts_[v[0]], m.pts_[v[1]], m.pts_[v[2]]});
        const auto bx = [&](std::int64_t x) { return static_cast<int>((static_cast<double>(x) - m.binX_) / m.binSize_); };
        const auto by = [&](std::int64_t y) { return static_cast<int>((static_cast<double>(y) - m.binY_) / m.binSize_); };
        for (int y = by(b.lo.y); y <= by(b.hi.y); ++y)
            for (int x = bx(b.lo.x); x <= bx(b.hi.x); ++x)
                m.bins_[static_cast<std::size_t>(y) * static_cast<std::size_t>(m.binsW_) + static_cast<std::size_t>(x)].push_back(static_cast<std::int32_t>(t));
    }
    return m;
}

std::int32_t FloorMesh::locate(D2 p) const {
    const double fx = (p.x - binX_) / binSize_, fy = (p.y - binY_) / binSize_;
    if (!(fx >= 0.0 && fy >= 0.0 && fx < binsW_ && fy < binsH_)) return -1;
    const auto& bin = bins_[static_cast<std::size_t>(static_cast<int>(fy)) * static_cast<std::size_t>(binsW_) + static_cast<std::size_t>(static_cast<int>(fx))];
    for (std::int32_t t : bin) {
        const auto& v = tris_[t].v;
        const D2 a = raw(pts_[v[0]]), b = raw(pts_[v[1]]), c = raw(pts_[v[2]]);
        if (cross(b - a, p - a) >= 0.0 && cross(c - b, p - b) >= 0.0 && cross(a - c, p - c) >= 0.0) return t;
    }
    return -1;
}

D2 FloorMesh::centroid(std::int32_t t) const {
    const auto& v = tris_[t].v;
    return (raw(pts_[v[0]]) + raw(pts_[v[1]]) + raw(pts_[v[2]])) * (1.0 / 3.0);
}
double FloorMesh::area(std::int32_t t) const {
    const auto& v = tris_[t].v;
    return static_cast<double>(cross64(pts_[v[0]], pts_[v[1]], pts_[v[2]])) * 0.5 / (kUnitsPerMetre * kUnitsPerMetre);
}

void FloorMesh::hashInto(Sha256& h) const {
    const auto put = [&](std::int64_t v) {
        std::uint8_t b[8];
        for (int i = 0; i < 8; ++i) b[i] = static_cast<std::uint8_t>(static_cast<std::uint64_t>(v) >> (8 * i));
        h.update(b, 8);
    };
    put(static_cast<std::int64_t>(pts_.size()));
    for (P2 p : pts_) {
        put(p.x);
        put(p.y);
    }
    put(static_cast<std::int64_t>(tris_.size()));
    for (const Tri& t : tris_) {
        for (int i = 0; i < 3; ++i) put(t.v[i]);
        for (int i = 0; i < 3; ++i) put(t.n[i]);
    }
}

bool Room::contains(D2 p) const {
    const P2 q{roundUnits(p.x), roundUnits(p.y)};
    if (!insidePolygon(outline, q)) return false;
    for (const Poly& h : holes)
        if (insidePolygon(h, q)) return false;
    return true;
}

std::vector<Room> findRooms(const Scene& scene) {
    std::vector<Room> rooms;
    for (std::size_t f = 0; f < scene.floors.size(); ++f) {
        const FloorMesh m = FloorMesh::build(scene, static_cast<int>(f), 0, {false, true});
        std::vector<Room> found(static_cast<std::size_t>(m.components()));
        std::vector<char> inside(found.size(), 1);
        std::vector<std::map<P2, std::vector<P2>>> next(found.size());
        for (std::size_t t = 0; t < m.triangles().size(); ++t) {
            const auto& tri = m.triangles()[t];
            Room& r = found[tri.component];
            const D2 g = m.centroid(static_cast<std::int32_t>(t));
            if (!insidePolygon(scene.floors[f].outline, {roundUnits(g.x), roundUnits(g.y)})) inside[tri.component] = 0;
            r.area += m.area(static_cast<std::int32_t>(t));
            r.triangles.push_back({m.points()[tri.v[0]], m.points()[tri.v[1]], m.points()[tri.v[2]]});
            for (int i = 0; i < 3; ++i)
                if (tri.n[i] < 0) next[tri.component][m.points()[tri.v[(i + 1) % 3]]].push_back(m.points()[tri.v[(i + 2) % 3]]);
        }
        for (std::size_t i = 0; i < found.size(); ++i) {
            Room& r = found[i];
            if (!inside[i] || r.area < 0.25) continue; // slivers between walls are not rooms
            while (!next[i].empty()) {
                Poly loop;
                P2 at = next[i].begin()->first;
                const P2 start = at;
                do {
                    loop.push_back(at);
                    auto it = next[i].find(at);
                    // Where the boundary touches itself, turn the sharpest left to keep loops simple.
                    std::size_t pick = 0;
                    if (it->second.size() > 1 && loop.size() > 1) {
                        const D2 in = raw(at) - raw(loop[loop.size() - 2]);
                        double best = -10.0;
                        for (std::size_t k = 0; k < it->second.size(); ++k) {
                            const D2 o = raw(it->second[k]) - raw(at);
                            const double turn = det::atan2(cross(in, o), dot(in, o));
                            if (turn > best) {
                                best = turn;
                                pick = k;
                            }
                        }
                    }
                    const P2 to = it->second[pick];
                    it->second.erase(it->second.begin() + static_cast<std::ptrdiff_t>(pick));
                    if (it->second.empty()) next[i].erase(it);
                    at = to;
                } while (at != start && next[i].count(at));
                (twiceArea(loop) > 0 ? (r.outline.empty() || twiceArea(loop) > twiceArea(r.outline) ? r.outline : r.holes.emplace_back()) : r.holes.emplace_back()) = loop;
            }
            r.floor = static_cast<int>(f);
            const P2 low = *std::min_element(r.outline.begin(), r.outline.end());
            r.id = "room:" + scene.floors[f].id + ":" + std::to_string(low.x) + "_" + std::to_string(low.y);
            rooms.push_back(std::move(r));
        }
    }
    std::sort(rooms.begin(), rooms.end(), [](const Room& a, const Room& b) { return a.floor != b.floor ? a.floor < b.floor : a.id < b.id; });
    return rooms;
}

Mesh extrudeRoom(const Scene& scene, const Room& room) {
    const Floor& f = scene.floors[room.floor];
    Mesh m;
    std::map<std::array<std::int64_t, 3>, std::uint32_t> index;
    const auto id = [&](P2 p, std::int64_t z) {
        const std::array<std::int64_t, 3> key{p.x, p.y, z};
        const auto [it, fresh] = index.emplace(key, static_cast<std::uint32_t>(m.vertices.size()));
        if (fresh) m.vertices.push_back(key);
        return it->second;
    };
    const std::int64_t z0 = f.z, z1 = f.z + f.height;
    std::map<std::pair<P2, P2>, int> edges;
    for (const auto& t : room.triangles) {
        m.triangles.push_back({id(t[0], z1), id(t[1], z1), id(t[2], z1)});
        m.triangles.push_back({id(t[0], z0), id(t[2], z0), id(t[1], z0)});
        for (int i = 0; i < 3; ++i) edges[{t[i], t[(i + 1) % 3]}] = 1;
    }
    for (const auto& [e, one] : edges) {
        (void)one;
        if (edges.count({e.second, e.first})) continue;
        m.triangles.push_back({id(e.first, z0), id(e.second, z0), id(e.second, z1)});
        m.triangles.push_back({id(e.first, z0), id(e.second, z1), id(e.first, z1)});
    }
    return m;
}

bool isWatertight(const Mesh& m) {
    std::map<std::pair<std::uint32_t, std::uint32_t>, int> balance;
    for (const auto& t : m.triangles)
        for (int i = 0; i < 3; ++i) {
            const std::uint32_t a = t[i], b = t[(i + 1) % 3];
            if (a == b) return false;
            balance[{std::min(a, b), std::max(a, b)}] += a < b ? 1 : -1;
        }
    return !m.triangles.empty() && std::all_of(balance.begin(), balance.end(), [](const auto& e) { return e.second == 0; });
}

} // namespace chora
