#include "sim/Bvh.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace chora {
namespace {
V3 sub(const V3& a, const V3& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
V3 cross3(const V3& a, const V3& b) {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
double dot3(const V3& a, const V3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
float down(double v) { return std::nextafter(static_cast<float>(v), -std::numeric_limits<float>::infinity()); }
float up(double v) { return std::nextafter(static_cast<float>(v), std::numeric_limits<float>::infinity()); }
} // namespace

bool Bvh::intersect(const Triangle& tri, const V3& o, const V3& d, double& t) {
    const V3 a = sub(tri.a, o), b = sub(tri.b, o), c = sub(tri.c, o);
    const double u = dot3(cross3(b, c), d), v = dot3(cross3(c, a), d), w = dot3(cross3(a, b), d);
    // Signed volumes within their own rounding error count as zero, and zero counts as a hit.
    // Without that, a ray through a shared vertex can be rejected by every triangle around it.
    const double lo = std::min({u, v, w}), hi = std::max({u, v, w});
    if (lo < 0.0 && hi > 0.0) {
        if (std::min(-lo, hi) > 1e-9 * (hi - lo)) return false; // clear miss, by far the usual case
        const auto big = [](const V3& p) { return std::max({std::fabs(p[0]), std::fabs(p[1]), std::fabs(p[2])}); };
        const double ma = big(a), mb = big(b), mc = big(c);
        if (std::min(-lo, hi) > 4e-15 * big(d) * std::max({ma * mb, mb * mc, mc * ma})) return false;
    }
    const double det = u + v + w;
    if (det == 0.0) return false; // edge-on or degenerate
    t = (u * dot3(a, d) + v * dot3(b, d) + w * dot3(c, d)) / (det * dot3(d, d));
    return true;
}

Bvh::Bvh(const std::vector<Triangle>& triangles) : tris_(triangles) {
    const auto n = static_cast<std::int32_t>(tris_.size());
    order_.resize(tris_.size());
    centroids_.resize(tris_.size());
    for (std::int32_t i = 0; i < n; ++i) {
        order_[i] = i;
        for (int k = 0; k < 3; ++k) centroids_[i][k] = tris_[i].a[k] + tris_[i].b[k] + tris_[i].c[k];
    }
    nodes_.reserve(tris_.size());
    nodes_.push_back({});
    if (n > 0) build(0, 0, n);
    std::vector<Triangle> sorted;
    sorted.reserve(tris_.size());
    for (std::int32_t i : order_) sorted.push_back(tris_[i]);
    tris_ = std::move(sorted);
    centroids_.clear();
    centroids_.shrink_to_fit();
}

void Bvh::build(std::int32_t node, std::int32_t first, std::int32_t count) {
    V3 lo{1e300, 1e300, 1e300}, hi{-1e300, -1e300, -1e300}, cl = lo, ch = hi;
    for (std::int32_t i = first; i < first + count; ++i) {
        const Triangle& t = tris_[order_[i]];
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min({lo[k], t.a[k], t.b[k], t.c[k]});
            hi[k] = std::max({hi[k], t.a[k], t.b[k], t.c[k]});
            cl[k] = std::min(cl[k], centroids_[order_[i]][k]);
            ch[k] = std::max(ch[k], centroids_[order_[i]][k]);
        }
    }
    for (int k = 0; k < 3; ++k) {
        nodes_[node].lo[k] = down(lo[k]);
        nodes_[node].hi[k] = up(hi[k]);
    }
    if (count <= 4) {
        nodes_[node].first = first;
        nodes_[node].count = count;
        return;
    }
    int axis = 0;
    for (int k = 1; k < 3; ++k)
        if (ch[k] - cl[k] > ch[axis] - cl[axis]) axis = k;
    const std::int32_t half = count / 2;
    std::nth_element(order_.begin() + first, order_.begin() + first + half, order_.begin() + first + count,
                     [&](std::int32_t a, std::int32_t b) {
                         return centroids_[a][axis] != centroids_[b][axis] ? centroids_[a][axis] < centroids_[b][axis] : a < b;
                     });
    const auto child = static_cast<std::int32_t>(nodes_.size());
    nodes_[node].first = child;
    nodes_[node].count = 0;
    nodes_.push_back({});
    nodes_.push_back({});
    build(child, first, half);
    build(child + 1, first + half, count - half);
}

template <typename Visit>
void Bvh::traverse(const V3& o, const V3& d, double tMin, double& tMax, Visit&& visit) const {
    if (tris_.empty()) return;
    const V3 inv{1.0 / d[0], 1.0 / d[1], 1.0 / d[2]};
    std::int32_t stack[64];
    int top = 0;
    stack[top++] = 0;
    while (top > 0) {
        const Node& n = nodes_[stack[--top]];
        double t0 = tMin, t1 = tMax;
        bool miss = false;
        for (int k = 0; k < 3 && !miss; ++k) {
            if (d[k] == 0.0) {
                miss = o[k] < static_cast<double>(n.lo[k]) || o[k] > static_cast<double>(n.hi[k]);
                continue;
            }
            double a = (static_cast<double>(n.lo[k]) - o[k]) * inv[k], b = (static_cast<double>(n.hi[k]) - o[k]) * inv[k];
            if (a > b) std::swap(a, b);
            t0 = std::max(t0, a);
            t1 = std::min(t1, b);
            miss = t0 > t1 + 1e-12 * std::fabs(t1);
        }
        if (miss) continue;
        if (n.count > 0) {
            for (std::int32_t i = n.first; i < n.first + n.count; ++i) {
                double t;
                if (intersect(tris_[i], o, d, t) && t > tMin && t < std::numeric_limits<double>::infinity() && visit(i, t)) return;
            }
        } else {
            stack[top++] = n.first + 1;
            stack[top++] = n.first;
        }
    }
}

RayHit Bvh::nearest(const V3& o, const V3& d, double tMin, double tMax) const {
    RayHit best{tMax, -1};
    double limit = tMax;
    traverse(o, d, tMin, limit, [&](std::int32_t i, double t) {
        const std::int32_t original = order_[i];
        if (t < best.t || (t == best.t && best.triangle >= 0 && original < best.triangle)) {
            best = {t, original};
            limit = t;
        }
        return false;
    });
    return best;
}

bool Bvh::occluded(const V3& from, const V3& to) const {
    bool hit = false;
    double limit = 1.0 - 1e-9;
    traverse(from, sub(to, from), 1e-9, limit, [&](std::int32_t, double t) { return hit = t < 1.0 - 1e-9; });
    return hit;
}

} // namespace chora
