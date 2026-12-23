#include "navmesh/Cdt.h"

#include "common/Error.h"

#include <algorithm>
#include <deque>

namespace chora {
namespace {

P2 crossing(P2 a, P2 b, P2 c, P2 d) {
    const double o1 = static_cast<double>(cross64(c, d, a)), o2 = static_cast<double>(cross64(c, d, b));
    const D2 p = raw(a) + (raw(b) - raw(a)) * (o1 / (o1 - o2));
    return {roundUnits(p.x), roundUnits(p.y)};
}

void normalize(std::vector<Segment>& s) {
    for (Segment& e : s)
        if (e.b < e.a) std::swap(e.a, e.b);
    s.erase(std::remove_if(s.begin(), s.end(), [](const Segment& e) { return e.a == e.b; }), s.end());
    std::sort(s.begin(), s.end(), [](const Segment& x, const Segment& y) { return x.a != y.a ? x.a < y.a : x.b < y.b; });
    s.erase(std::unique(s.begin(), s.end(), [](const Segment& x, const Segment& y) { return x.a == y.a && x.b == y.b; }), s.end());
}

// Time and memory grow with the crossings, not the lines: 3,000 random lines cross two million times. Walls
// meet a few others each, so a building stays far below this.
constexpr std::size_t kMaxCuts = 100000;

} // namespace

std::vector<Segment> arrange(std::vector<Segment> segs) {
    std::size_t total = 0;
    for (int round = 0; round < 64; ++round) {
        normalize(segs); // sorted by a.x, which is each segment's left end
        std::vector<std::vector<P2>> cuts(segs.size());
        bool changed = false;
        for (std::size_t i = 0; i < segs.size(); ++i) {
            const Segment& s = segs[i];
            const auto sy = std::minmax(s.a.y, s.b.y);
            for (std::size_t j = i + 1; j < segs.size() && segs[j].a.x <= s.b.x; ++j) {
                const Segment& t = segs[j];
                if (std::max(t.a.y, t.b.y) < sy.first || std::min(t.a.y, t.b.y) > sy.second) continue;
                const auto touch = [&](std::size_t k, P2 p) {
                    const Segment& e = segs[k];
                    if (p != e.a && p != e.b && onSegment(e.a, e.b, p)) {
                        cuts[k].push_back(p);
                        changed = true;
                        ++total;
                    }
                };
                touch(i, t.a);
                touch(i, t.b);
                touch(j, s.a);
                touch(j, s.b);
                if (properCross(s.a, s.b, t.a, t.b)) {
                    const P2 p = crossing(s.a, s.b, t.a, t.b);
                    if (p != s.a && p != s.b) cuts[i].push_back(p);
                    if (p != t.a && p != t.b) cuts[j].push_back(p);
                    changed = true;
                    ++total;
                }
                if (total > kMaxCuts) throw Error("limit.crossings", "lines cross each other too often");
            }
        }
        if (!changed) return segs;
        std::vector<Segment> next;
        next.reserve(segs.size() * 2);
        for (std::size_t i = 0; i < segs.size(); ++i) {
            auto& c = cuts[i];
            const D2 a = raw(segs[i].a), d = raw(segs[i].b) - a;
            std::sort(c.begin(), c.end(), [&](P2 p, P2 q) {
                const double tp = dot(raw(p) - a, d), tq = dot(raw(q) - a, d);
                return tp != tq ? tp < tq : p < q;
            });
            P2 prev = segs[i].a;
            for (P2 p : c) {
                if (p != prev) next.push_back({prev, p});
                prev = p;
            }
            next.push_back({prev, segs[i].b});
        }
        segs = std::move(next);
    }
    throw Error("navmesh.arrangement", "geometry did not settle on the grid");
}

Cdt::Cdt(P2 lo, P2 hi, const std::vector<Segment>& segments) {
    std::vector<P2> pts;
    pts.reserve(segments.size() * 2);
    for (const Segment& s : segments) {
        pts.push_back(s.a);
        pts.push_back(s.b);
    }
    std::sort(pts.begin(), pts.end());
    pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
    for (P2 p : pts)
        if (p.x <= lo.x || p.y <= lo.y || p.x >= hi.x || p.y >= hi.y) throw Error("navmesh.bounds", "point outside the domain");

    // Visit points cell by cell in a snake so each walk to the next point is short.
    const double cells = std::max(1.0, std::floor(std::sqrt(static_cast<double>(pts.size()) / 3.0)));
    const auto cell = [&](P2 p) {
        const auto cx = static_cast<std::int64_t>(toMetres(p.x - lo.x) / toMetres(hi.x - lo.x) * cells);
        auto cy = static_cast<std::int64_t>(toMetres(p.y - lo.y) / toMetres(hi.y - lo.y) * cells);
        if (cx & 1) cy = static_cast<std::int64_t>(cells) - cy;
        return std::pair<std::int64_t, std::int64_t>{cx, cy};
    };
    std::stable_sort(pts.begin(), pts.end(), [&](P2 a, P2 b) { return cell(a) < cell(b); });

    pts_ = {lo, {hi.x, lo.y}, hi, {lo.x, hi.y}};
    pts_.insert(pts_.end(), pts.begin(), pts.end());
    vt_.assign(pts_.size(), -1);
    tris_.push_back({{0, 1, 2}, {-1, 1, -1}, {}});
    tris_.push_back({{0, 2, 3}, {-1, -1, 0}, {}});
    vt_[0] = vt_[1] = vt_[2] = 0;
    vt_[3] = 1;
    for (std::size_t i = 4; i < pts_.size(); ++i) insert(static_cast<std::int32_t>(i));

    std::vector<std::pair<P2, std::int32_t>> index;
    index.reserve(pts_.size());
    for (std::size_t i = 0; i < pts_.size(); ++i) index.push_back({pts_[i], static_cast<std::int32_t>(i)});
    std::sort(index.begin(), index.end());
    const auto id = [&](P2 p) {
        return std::lower_bound(index.begin(), index.end(), std::make_pair(p, std::int32_t{-1}))->second;
    };
    for (const Segment& s : segments) constrain(id(s.a), id(s.b));
}

int Cdt::indexOf(std::int32_t t, std::int32_t v) const {
    for (int i = 0; i < 3; ++i)
        if (tris_[t].v[i] == v) return i;
    throw Error("navmesh.topology", "vertex is not in the triangle");
}
int Cdt::edgeTo(std::int32_t t, std::int32_t nb) const {
    for (int i = 0; i < 3; ++i)
        if (tris_[t].n[i] == nb) return i;
    throw Error("navmesh.topology", "triangles are not adjacent");
}

std::int32_t Cdt::locate(P2 p, std::int32_t t) const {
    int from = -1;
    for (std::size_t guard = 0; guard < tris_.size() * 4 + 16; ++guard) {
        const Tri& tri = tris_[t];
        int next = -1;
        for (int k = 0; k < 3; ++k) {
            const int i = static_cast<int>((guard + static_cast<std::size_t>(k)) % 3); // rotate to avoid cycling
            if (tri.n[i] >= 0 && tri.n[i] != from && orient(pts_[tri.v[(i + 1) % 3]], pts_[tri.v[(i + 2) % 3]], p) < 0) {
                next = i;
                break;
            }
        }
        if (next < 0) {
            bool inside = true;
            for (int i = 0; i < 3; ++i) inside = inside && orient(pts_[tri.v[(i + 1) % 3]], pts_[tri.v[(i + 2) % 3]], p) >= 0;
            if (inside) return t;
            from = -1;
            continue;
        }
        from = t;
        t = tri.n[next];
    }
    throw Error("navmesh.topology", "point location did not finish");
}

void Cdt::insert(std::int32_t v) {
    const P2 p = pts_[v];
    const std::int32_t t = locate(p, last_);
    const Tri old = tris_[t];
    int on = -1;
    for (int i = 0; i < 3; ++i)
        if (orient(pts_[old.v[(i + 1) % 3]], pts_[old.v[(i + 2) % 3]], p) == 0) on = i;
    std::vector<std::pair<std::int32_t, int>> stack;
    const auto relink = [&](std::int32_t nb, std::int32_t from, std::int32_t to) {
        if (nb >= 0) tris_[nb].n[edgeTo(nb, from)] = to;
    };
    if (on < 0) {
        const auto t1 = static_cast<std::int32_t>(tris_.size()), t2 = t1 + 1;
        const auto [a, b, c] = old.v;
        tris_[t] = {{v, a, b}, {old.n[2], t1, t2}, {}};
        tris_.push_back({{v, b, c}, {old.n[0], t2, t}, {}});
        tris_.push_back({{v, c, a}, {old.n[1], t, t1}, {}});
        relink(old.n[0], t, t1);
        relink(old.n[1], t, t2);
        vt_[a] = vt_[b] = vt_[v] = t;
        vt_[c] = t1;
        stack = {{t, 0}, {t1, 0}, {t2, 0}};
    } else {
        // p on edge (b, c) opposite a; the neighbour u has apex d.
        const std::int32_t a = old.v[on], b = old.v[(on + 1) % 3], c = old.v[(on + 2) % 3];
        const std::int32_t u = old.n[on];
        const std::int32_t nab = old.n[(on + 2) % 3], nca = old.n[(on + 1) % 3];
        const auto t1 = static_cast<std::int32_t>(tris_.size());
        if (u < 0) throw Error("navmesh.bounds", "point on the domain edge");
        const std::int32_t t2 = t1 + 1;
        const Tri ou = tris_[u];
        const int ui = edgeTo(u, t);
        const std::int32_t d = ou.v[ui], ncd = ou.n[(ui + 1) % 3] , ndb = ou.n[(ui + 2) % 3];
        // u is (d, c, b): the edge opposite c is (b, d), the edge opposite b is (d, c).
        const std::int32_t nbd = ncd, ndc = ndb;
        tris_[t] = {{v, a, b}, {nab, u, t1}, {}};
        tris_.push_back({{v, c, a}, {nca, t, t2}, {}});
        tris_[u] = {{v, b, d}, {nbd, t2, t}, {}};
        tris_.push_back({{v, d, c}, {ndc, t1, u}, {}});
        relink(nca, t, t1);
        relink(ndc, u, t2);
        vt_[a] = vt_[b] = vt_[v] = t;
        vt_[c] = t1;
        vt_[d] = u;
        stack = {{t, 0}, {t1, 0}, {u, 0}, {t2, 0}};
    }
    legalize(stack);
    last_ = vt_[v];
}

// Turns the edge opposite v[e] of t. Afterwards t and its old neighbour share the other diagonal.
bool Cdt::flip(std::int32_t t, int e) {
    const std::int32_t u = tris_[t].n[e];
    if (u < 0) return false;
    const Tri a = tris_[t], b = tris_[u];
    const int f = edgeTo(u, t);
    const std::int32_t p = a.v[e], q = a.v[(e + 1) % 3], r = a.v[(e + 2) % 3], s = b.v[f];
    if (orient(pts_[p], pts_[q], pts_[s]) <= 0 || orient(pts_[p], pts_[s], pts_[r]) <= 0) return false;
    // Around the quad p, q, s, r.
    const std::int32_t npq = a.n[(e + 2) % 3], nrp = a.n[(e + 1) % 3];
    const std::int32_t nqs = b.n[(f + 1) % 3], nsr = b.n[(f + 2) % 3];
    const bool fpq = a.fixed[(e + 2) % 3], frp = a.fixed[(e + 1) % 3];
    const bool fqs = b.fixed[(f + 1) % 3], fsr = b.fixed[(f + 2) % 3];
    tris_[t] = {{p, q, s}, {nqs, u, npq}, {fqs, false, fpq}};
    tris_[u] = {{p, s, r}, {nsr, nrp, t}, {fsr, frp, false}};
    if (nqs >= 0) tris_[nqs].n[edgeTo(nqs, u)] = t;
    if (nrp >= 0) tris_[nrp].n[edgeTo(nrp, t)] = u;
    vt_[p] = vt_[q] = vt_[s] = t;
    vt_[r] = u;
    return true;
}

void Cdt::legalize(std::vector<std::pair<std::int32_t, int>>& stack) {
    while (!stack.empty()) {
        const auto [t, e] = stack.back();
        stack.pop_back();
        const Tri& tri = tris_[t];
        const std::int32_t u = tri.n[e];
        if (u < 0 || tri.fixed[e]) continue;
        const std::int32_t s = tris_[u].v[edgeTo(u, t)];
        if (inCircle(pts_[tri.v[0]], pts_[tri.v[1]], pts_[tri.v[2]], pts_[s]) <= 0) continue;
        if (!flip(t, e)) continue;
        // p stays v[0] in both triangles; re-check the edges facing it.
        stack.push_back({t, 0});
        stack.push_back({u, 0});
    }
}

std::vector<std::int32_t> Cdt::star(std::int32_t v) const {
    std::vector<std::int32_t> out;
    const std::int32_t first = vt_[v];
    std::int32_t t = first;
    do {
        out.push_back(t);
        t = tris_[t].n[(indexOf(t, v) + 1) % 3];
    } while (t >= 0 && t != first);
    if (t < 0) { // hull vertex: also go the other way
        t = tris_[first].n[(indexOf(first, v) + 2) % 3];
        while (t >= 0) {
            out.push_back(t);
            t = tris_[t].n[(indexOf(t, v) + 2) % 3];
        }
    }
    return out;
}

bool Cdt::findEdge(std::int32_t a, std::int32_t b, std::int32_t& t, int& e) const {
    for (std::int32_t s : star(a))
        for (int i = 0; i < 3; ++i)
            if (tris_[s].v[i] == b) {
                t = s;
                e = 3 - i - indexOf(s, a);
                return true;
            }
    return false;
}

void Cdt::constrain(std::int32_t a, std::int32_t b) {
    std::int32_t t = -1;
    int e = -1;
    std::vector<std::pair<std::int32_t, std::int32_t>> created;
    if (!findEdge(a, b, t, e)) {
        const P2 pa = pts_[a], pb = pts_[b];
        std::deque<std::pair<std::int32_t, std::int32_t>> crossing;
        std::int32_t cur = -1;
        for (std::int32_t s : star(a)) {
            const int i = indexOf(s, a);
            if (properCross(pa, pb, pts_[tris_[s].v[(i + 1) % 3]], pts_[tris_[s].v[(i + 2) % 3]])) {
                cur = s;
                e = i;
                break;
            }
        }
        if (cur < 0) throw Error("navmesh.topology", "constraint passes through a vertex");
        while (true) {
            const Tri& tri = tris_[cur];
            if (tri.fixed[e]) throw Error("navmesh.topology", "constraints cross");
            const std::int32_t p = tri.v[(e + 1) % 3], q = tri.v[(e + 2) % 3];
            crossing.push_back({p, q});
            const std::int32_t nb = tri.n[e];
            const std::int32_t apex = tris_[nb].v[edgeTo(nb, cur)];
            if (apex == b) break;
            const int side = orient(pa, pb, pts_[apex]);
            if (side == 0) throw Error("navmesh.topology", "constraint passes through a vertex");
            const int sideP = orient(pa, pb, pts_[p]);
            e = indexOf(nb, side == sideP ? p : q); // leave through the edge that still straddles
            cur = nb;
        }
        std::size_t guard = 0;
        const std::size_t limit = 64 + crossing.size() * crossing.size() * 8;
        while (!crossing.empty()) {
            if (++guard > limit) throw Error("navmesh.topology", "constraint insertion did not finish");
            const auto [p, q] = crossing.front();
            crossing.pop_front();
            if (!findEdge(p, q, t, e)) throw Error("navmesh.topology", "lost edge");
            const std::int32_t s1 = tris_[t].v[e], nb = tris_[t].n[e], s2 = tris_[nb].v[edgeTo(nb, t)];
            if (!flip(t, e)) crossing.push_back({p, q});
            else if (properCross(pa, pb, pts_[s1], pts_[s2])) crossing.push_back({s1, s2});
            else created.push_back({s1, s2});
        }
        if (!findEdge(a, b, t, e)) throw Error("navmesh.topology", "constraint missing after insertion");
    }
    tris_[t].fixed[e] = true;
    const std::int32_t nb = tris_[t].n[e];
    if (nb >= 0) tris_[nb].fixed[edgeTo(nb, t)] = true;

    // Restore the Delaunay property on the edges this constraint created.
    std::size_t guard = 0;
    bool again = !created.empty();
    while (again && ++guard < 1000) {
        again = false;
        for (auto& edge : created) {
            if (!findEdge(edge.first, edge.second, t, e) || tris_[t].fixed[e] || tris_[t].n[e] < 0) continue;
            const Tri& tri = tris_[t];
            const std::int32_t s1 = tri.v[e], s2 = tris_[tri.n[e]].v[edgeTo(tri.n[e], t)];
            if (inCircle(pts_[tri.v[0]], pts_[tri.v[1]], pts_[tri.v[2]], pts_[s2]) > 0 && flip(t, e)) {
                edge = {s1, s2};
                again = true;
            }
        }
    }
}

} // namespace chora
