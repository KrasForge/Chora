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

// Demyen's triangle width: the largest disc passing from edge CA to edge CB around vertex C.
struct Passage {
    double width;
    D2 a, b; // the two points it squeezes between
};
class WidthFinder {
public:
    explicit WidthFinder(const FloorMesh& m) : m_(m) {}
    Passage around(std::int32_t t, int c) const {
        const auto& tri = m_.triangles()[t];
        const P2 C = m_.points()[tri.v[c]], A = m_.points()[tri.v[(c + 1) % 3]], B = m_.points()[tri.v[(c + 2) % 3]];
        const double da = norm(raw(A) - raw(C)), db = norm(raw(B) - raw(C));
        Passage best = da <= db ? Passage{da, raw(C), raw(A)} : Passage{db, raw(C), raw(B)};
        search(raw(C), t, c, best, 0);
        return best;
    }

private:
    void search(D2 C, std::int32_t t, int e, Passage& best, int depth) const {
        const auto& tri = m_.triangles()[t];
        const D2 u = raw(m_.points()[tri.v[(e + 1) % 3]]), v = raw(m_.points()[tri.v[(e + 2) % 3]]);
        // Obtuse at an end: everything past this edge is farther than that end.
        if (dot(C - u, v - u) <= 0.0 || dot(C - v, u - v) <= 0.0) return;
        const D2 q = closestOnSegment(u, v, C);
        const double d = norm(q - C);
        if (d >= best.width) return;
        const std::int32_t nb = tri.n[e];
        if (nb < 0) {
            best = {d, C, q};
            return;
        }
        if (depth > 64) return;
        const auto& next = m_.triangles()[nb];
        int back = 0;
        while (next.n[back] != t) ++back;
        const D2 w = raw(m_.points()[next.v[back]]);
        const double dw = norm(w - C);
        if (dw < best.width && cross(u - C, w - C) * cross(w - C, v - C) >= 0.0) best = {dw, C, w};
        search(C, nb, (back + 1) % 3, best, depth + 1);
        search(C, nb, (back + 2) % 3, best, depth + 1);
    }
    const FloorMesh& m_;
};

std::vector<std::string> causesAt(const FloorBlockers& blockers, D2 a, D2 b) {
    std::set<std::string> ids;
    for (D2 p : {a, b})
        for (const Blocker& s : blockers.solids)
            if (convexGap(toD2(s.shape), {p}).distance <= 2.0) ids.insert(s.id);
    return {ids.begin(), ids.end()};
}

// Widest routes from every triangle edge to the exits, over all floors, on the bare free space.
class RouteWidths {
public:
    explicit RouteWidths(const Scene& s) : scene_(s) {
        for (std::size_t f = 0; f < s.floors.size(); ++f) {
            base_.push_back(static_cast<std::int32_t>(total_));
            meshes_.push_back(FloorMesh::build(s, static_cast<int>(f), 0));
            total_ += meshes_.back().triangles().size() * 3;
        }
        value_.assign(total_, -1.0);
        pinch_.resize(total_);
        for (const Stair& st : s.stairs) {
            if (st.blocked) continue;
            const std::int32_t ta = meshes_[st.from].locate(raw(st.a)), tb = meshes_[st.to].locate(raw(st.b));
            if (ta < 0 || tb < 0) continue;
            links_[{st.from, ta}].push_back({st.to, tb, &st});
            links_[{st.to, tb}].push_back({st.from, ta, &st});
        }
        run();
    }

    Pinch from(int floor, D2 at) const {
        const std::int32_t t = meshes_[floor].locate(at);
        Pinch out;
        out.width = -1.0;
        out.floor = floor;
        out.at = at;
        if (t < 0) return out;
        if (goals_.count({floor, t})) {
            out.width = 1e18;
            return out;
        }
        for (int e = 0; e < 3; ++e) {
            const std::int32_t id = node(floor, t, e);
            if (value_[id] > out.width) {
                out.width = value_[id];
                fill(out, pinch_[id]);
            }
        }
        const auto it = links_.find({floor, t});
        if (it != links_.end())
            for (const Link& l : it->second) {
                const Hop h = across(l);
                if (h.width > out.width) {
                    out.width = h.width;
                    fill(out, h.at);
                }
            }
        return out;
    }

private:
    struct Where {
        int floor = 0;
        D2 a{}, b{};
        const Stair* stair = nullptr;
    };
    struct Link {
        int floor;
        std::int32_t tri;
        const Stair* stair;
    };
    struct Hop {
        double width;
        Where at;
    };

    std::int32_t node(int f, std::int32_t t, int e) const { return base_[f] + t * 3 + e; }

    void fill(Pinch& out, const Where& w) const {
        out.floor = w.floor;
        if (w.stair) {
            out.at = raw(w.floor == w.stair->from ? w.stair->a : w.stair->b);
            out.causes = {w.stair->id};
            return;
        }
        out.at = (w.a + w.b) * 0.5;
        out.causes = causesAt(floorBlockers(scene_, w.floor), w.a, w.b);
    }

    // Best value on the far side of a stair, limited by its width.
    Hop across(const Link& l) const {
        Hop best{-1.0, {}};
        if (goals_.count({l.floor, l.tri})) best = {1e18, {}};
        for (int e = 0; e < 3; ++e) {
            const std::int32_t id = node(l.floor, l.tri, e);
            if (value_[id] > best.width) best = {value_[id], pinch_[id]};
        }
        const auto w = static_cast<double>(l.stair->width);
        if (best.width > w) best = {w, {l.floor, {}, {}, l.stair}};
        return best;
    }

    void run() {
        using Item = std::pair<double, std::int32_t>;
        const auto less = [](const Item& a, const Item& b) { return a.first != b.first ? a.first < b.first : a.second > b.second; };
        std::priority_queue<Item, std::vector<Item>, decltype(less)> pq(less);
        // Node (t, e): standing in t, about to leave through edge e.
        const auto relax = [&](int f, std::int32_t t, int e, double w, const Where& at) {
            if (meshes_[f].triangles()[t].n[e] < 0) return;
            const std::int32_t id = node(f, t, e);
            if (w > value_[id]) {
                value_[id] = w;
                pinch_[id] = at;
                pq.push({w, id});
            }
        };
        const auto enter = [&](int f, std::int32_t t, double w, const Where& at) { // whole triangle t has value w
            const auto& tri = meshes_[f].triangles()[t];
            for (int e = 0; e < 3; ++e) {
                const std::int32_t nb = tri.n[e];
                if (nb < 0) continue;
                int back = 0;
                while (meshes_[f].triangles()[nb].n[back] != t) ++back;
                const D2 a = raw(meshes_[f].points()[tri.v[(e + 1) % 3]]), b = raw(meshes_[f].points()[tri.v[(e + 2) % 3]]);
                const double len = norm(b - a);
                relax(f, nb, back, std::min(w, len), len < w ? Where{f, a, b, nullptr} : at);
            }
        };
        for (const Door& d : scene_.doors) {
            if (!d.isExit || !d.passable()) continue;
            const int f = scene_.walls[d.wall].floor;
            const std::int32_t t = meshes_[f].locate(exitGoal(scene_, d));
            if (t >= 0 && goals_.insert({f, t}).second) enter(f, t, 1e18, {});
        }
        std::set<std::pair<int, std::int32_t>> linked;
        while (!pq.empty()) {
            const auto [w, id] = pq.top();
            pq.pop();
            if (w < value_[id]) continue;
            int f = 0;
            while (f + 1 < static_cast<int>(base_.size()) && base_[f + 1] <= id) ++f;
            const std::int32_t t = (id - base_[f]) / 3;
            const int e = (id - base_[f]) % 3;
            const auto& tri = meshes_[f].triangles()[t];
            const WidthFinder finder(meshes_[f]);
            for (int k = 1; k < 3; ++k) { // arrive over edge g, turn round the shared vertex, leave through e
                const int g = (e + k) % 3, c = 3 - e - g;
                const std::int32_t nb = tri.n[g];
                if (nb < 0) continue;
                const Passage p = finder.around(t, c);
                int back = 0;
                while (meshes_[f].triangles()[nb].n[back] != t) ++back;
                relax(f, nb, back, std::min(w, p.width), p.width < w ? Where{f, p.a, p.b, nullptr} : pinch_[id]);
            }
            const auto it = links_.find({f, t});
            if (it != links_.end() && linked.insert({f, t}).second)
                for (const Link& l : it->second) {
                    const auto sw = static_cast<double>(l.stair->width);
                    enter(l.floor, l.tri, std::min(w, sw), sw < w ? Where{l.floor, {}, {}, l.stair} : pinch_[id]);
                }
        }
    }

    const Scene& scene_;
    std::vector<FloorMesh> meshes_;
    std::vector<std::int32_t> base_;
    std::size_t total_ = 0;
    std::vector<double> value_;
    std::vector<Where> pinch_;
    std::map<std::pair<int, std::int32_t>, std::vector<Link>> links_;
    std::set<std::pair<int, std::int32_t>> goals_;
};

struct Item {
    std::vector<D2> shape;
    std::string id;
};

// Largest disc that passes between `left` and `right` with `items` in the way: over every chain of
// things joining the two sides, the biggest gap in the chain; then the tightest chain.
Pinch chainClearance(const std::vector<D2>& left, const std::vector<D2>& right, const std::vector<Item>& items,
                     const std::string& self, int floor) {
    const std::size_t n = items.size() + 2;
    const auto shape = [&](std::size_t i) -> const std::vector<D2>& { return i == 0 ? left : (i == 1 ? right : items[i - 2].shape); };
    std::vector<double> best(n, 1e300);
    std::vector<std::pair<std::size_t, std::size_t>> edge(n);
    std::vector<Gap> gap(n);
    std::vector<bool> done(n, false);
    best[0] = 0.0;
    while (true) {
        std::size_t u = n;
        for (std::size_t i = 0; i < n; ++i)
            if (!done[i] && best[i] < 1e299 && (u == n || best[i] < best[u])) u = i;
        if (u == n || u == 1) break;
        done[u] = true;
        for (std::size_t v = 0; v < n; ++v) {
            if (done[v]) continue;
            const Gap g = convexGap(shape(u), shape(v));
            const double w = std::max(best[u], g.distance);
            if (w < best[v]) {
                best[v] = w;
                const bool wider = g.distance >= best[u];
                edge[v] = wider ? std::make_pair(u, v) : edge[u];
                gap[v] = wider ? g : gap[u];
            }
        }
    }
    Pinch p;
    p.width = best[1];
    p.floor = floor;
    p.at = (gap[1].a + gap[1].b) * 0.5;
    std::set<std::string> ids;
    for (std::size_t i : {edge[1].first, edge[1].second}) ids.insert(i < 2 ? self : items[i - 2].id);
    p.causes = {ids.begin(), ids.end()};
    return p;
}

std::vector<D2> clipHalfPlane(const std::vector<D2>& p, D2 origin, D2 inward) {
    std::vector<D2> out;
    for (std::size_t i = 0; i < p.size(); ++i) {
        const D2 a = p[i], b = p[(i + 1) % p.size()];
        const double da = dot(a - origin, inward), db = dot(b - origin, inward);
        if (da >= 0.0) out.push_back(a);
        if ((da > 0.0 && db < 0.0) || (da < 0.0 && db > 0.0)) out.push_back(a + (b - a) * (da / (da - db)));
        if (p.size() == 2 && i == 0 && db >= 0.0) {
            out.push_back(b);
            break;
        }
    }
    return out;
}

ClearWidth doorClearance(const Scene& s, const Door& d) {
    const DoorFrame f = doorFrame(s, d);
    ClearWidth out;
    out.id = d.id;
    if (!d.passable()) {
        out.pinch.at = f.centre;
        out.pinch.floor = f.floor;
        out.pinch.causes = {d.id};
        return out;
    }
    const auto side = [&](double k) {
        const D2 p = f.centre + f.along * (k * f.halfWidth);
        return std::vector<D2>{p - f.normal * f.halfThickness, p + f.normal * f.halfThickness};
    };
    std::vector<Item> items;
    const std::vector<D2> gapBox{side(-1)[0], side(1)[0], side(1)[1], side(-1)[1]};
    for (const Blocker& b : floorBlockers(s, f.floor).solids)
        if (b.kind == Blocker::Kind::Obstacle && convexGap(toD2(b.shape), gapBox).distance < 2.0 * f.halfWidth)
            items.push_back({toD2(b.shape), b.id});
    out.pinch = chainClearance(side(-1), side(1), items, d.id, f.floor);
    return out;
}

ClearWidth corridorClearance(const Scene& s, const Corridor& c) {
    const D2 a = raw(c.a), b = raw(c.b), d = b - a;
    const D2 u = d * (1.0 / norm(d)), n{-u.y, u.x};
    const double h = static_cast<double>(c.width) * 0.5;
    std::vector<Item> items;
    for (const Blocker& bl : floorBlockers(s, c.floor).solids) {
        auto p = clipHalfPlane(toD2(bl.shape), a, u);
        if (!p.empty()) p = clipHalfPlane(p, b, u * -1.0);
        if (!p.empty()) p = clipHalfPlane(p, a - n * h, n);
        if (!p.empty()) p = clipHalfPlane(p, a + n * h, n * -1.0);
        if (!p.empty()) items.push_back({std::move(p), bl.id});
    }
    return {c.id, chainClearance({a - n * h, b - n * h}, {a + n * h, b + n * h}, items, c.id, c.floor)};
}

// Components that reach an exit, over all floors.
std::vector<std::vector<char>> exitComponents(const Scene& s, const std::vector<FloorMesh>& meshes) {
    std::vector<std::vector<char>> ok;
    for (const auto& m : meshes) ok.emplace_back(static_cast<std::size_t>(m.components()), 0);
    const auto comp = [&](int f, D2 p) {
        const std::int32_t t = meshes[f].locate(p);
        return t < 0 ? -1 : meshes[f].triangles()[t].component;
    };
    for (const Door& d : s.doors) {
        if (!d.isExit || !d.passable()) continue;
        const int f = s.walls[d.wall].floor;
        if (const int c = comp(f, exitGoal(s, d)); c >= 0) ok[f][c] = 1;
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (const Stair& st : s.stairs) {
            if (st.blocked) continue;
            const int ca = comp(st.from, raw(st.a)), cb = comp(st.to, raw(st.b));
            if (ca < 0 || cb < 0 || ok[st.from][ca] == ok[st.to][cb]) continue;
            ok[st.from][ca] = ok[st.to][cb] = 1;
            changed = true;
        }
    }
    return ok;
}

std::string roomAt(const std::vector<Room>& rooms, int floor, D2 p) {
    for (const Room& r : rooms)
        if (r.floor == floor && r.contains(p)) return r.id;
    return {};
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

Pinch widestRoute(const Scene& scene, int floor, D2 from) { return RouteWidths(scene).from(floor, from); }

Topology analyzeTopology(const Scene& s, const TopologyOptions& opt) {
    Topology out;
    out.rooms = findRooms(s);
    for (const Door& d : s.doors) out.doors.push_back(doorClearance(s, d));
    for (const Corridor& c : s.corridors) out.corridors.push_back(corridorClearance(s, c));

    Sha256 h;
    const auto build = [&](std::int64_t radius) {
        std::vector<FloorMesh> meshes;
        for (std::size_t f = 0; f < s.floors.size(); ++f) {
            meshes.push_back(FloorMesh::build(s, static_cast<int>(f), radius));
            meshes.back().hashInto(h);
        }
        return meshes;
    };
    const auto cutOff = [&](const std::vector<FloorMesh>& meshes, const std::vector<std::vector<char>>& ok) {
        std::vector<StrandedArea> areas;
        for (std::size_t f = 0; f < meshes.size(); ++f) {
            const FloorMesh& m = meshes[f];
            std::vector<double> area(static_cast<std::size_t>(m.components()), 0.0), big(area);
            std::vector<D2> at(area.size());
            for (std::size_t t = 0; t < m.triangles().size(); ++t) {
                const int c = m.triangles()[t].component;
                const double a = m.area(static_cast<std::int32_t>(t));
                area[c] += a;
                if (a > big[c]) {
                    big[c] = a;
                    at[c] = m.centroid(static_cast<std::int32_t>(t));
                }
            }
            for (std::size_t c = 0; c < area.size(); ++c) {
                if (ok[f][c] || area[c] < opt.minArea) continue;
                // Open ground around the building is not part of it.
                if (!insidePolygon(s.floors[f].outline, {roundUnits(at[c].x), roundUnits(at[c].y)})) continue;
                areas.push_back({static_cast<int>(f), roomAt(out.rooms, static_cast<int>(f), at[c]), area[c], at[c]});
            }
        }
        std::sort(areas.begin(), areas.end(), [](const StrandedArea& a, const StrandedArea& b) {
            if (a.floor != b.floor) return a.floor < b.floor;
            return a.at.x != b.at.x ? a.at.x < b.at.x : a.at.y < b.at.y;
        });
        return areas;
    };

    const auto body = build(opt.bodyRadius);
    const auto bodyOk = exitComponents(s, body);
    for (const auto& m : body) out.components += m.components();
    out.stranded = cutOff(body, bodyOk);
    if (opt.requiredClearance > 2 * opt.bodyRadius) {
        // A gap of exactly the required width meets the requirement. Eroding by the full half width would
        // leave a passage of zero area there, so stop 0.1 mm short on each side.
        const auto wide = build((opt.requiredClearance - 1) / 2);
        for (StrandedArea& a : cutOff(wide, exitComponents(s, wide))) {
            const std::int32_t t = body[a.floor].locate(a.at);
            if (t >= 0 && bodyOk[a.floor][body[a.floor].triangles()[t].component]) out.restricted.push_back(std::move(a));
        }
    }

    const RouteWidths routes(s);
    for (const Room& r : out.rooms) { // measured from the room's roomiest standing spot
        const FloorMesh& m = body[r.floor];
        double best = 0.0;
        D2 at{};
        for (std::size_t t = 0; t < m.triangles().size(); ++t) {
            const double a = m.area(static_cast<std::int32_t>(t));
            const D2 g = m.centroid(static_cast<std::int32_t>(t));
            if (a > best && r.contains(g)) {
                best = a;
                at = g;
            }
        }
        ClearWidth w;
        w.id = r.id;
        w.pinch.width = -1.0;
        w.pinch.floor = r.floor;
        if (best > 0.0) w.pinch = routes.from(r.floor, at);
        out.egress.push_back(std::move(w));
    }

    const auto num = [&](double v) { h.update(std::to_string(roundUnits(v)) + ";"); };
    for (const auto* set : {&out.doors, &out.corridors, &out.egress})
        for (const ClearWidth& c : *set) {
            h.update(c.id + "=");
            num(std::min(c.pinch.width, 1e15));
        }
    for (const auto* set : {&out.stranded, &out.restricted})
        for (const StrandedArea& a : *set) {
            num(a.at.x);
            num(a.at.y);
        }
    out.hash = hex(h.finish());
    return out;
}

} // namespace chora
