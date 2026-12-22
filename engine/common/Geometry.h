#pragma once

// Exact planar predicates on the scene grid. One grid unit is 0.1 mm; coordinates are limited to
// +/-20 km, so orientation tests fit in 64 bits and in-circle tests in 128.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace chora {

inline constexpr double kUnitsPerMetre = 10000.0;
inline constexpr std::int64_t kMaxCoord = 200000000; // 20 km

inline double toMetres(std::int64_t u) { return static_cast<double>(u) / kUnitsPerMetre; }
inline std::int64_t roundUnits(double v) { return static_cast<std::int64_t>(std::floor(v + 0.5)); }
inline std::int64_t toUnits(double metres) { return roundUnits(metres * kUnitsPerMetre); }

struct P2 {
    std::int64_t x = 0, y = 0;
    bool operator==(const P2& o) const { return x == o.x && y == o.y; }
    bool operator!=(const P2& o) const { return !(*this == o); }
    bool operator<(const P2& o) const { return x != o.x ? x < o.x : y < o.y; }
};

using Poly = std::vector<P2>; // counter-clockwise

struct D2 {
    double x = 0, y = 0;
    D2 operator+(D2 o) const { return {x + o.x, y + o.y}; }
    D2 operator-(D2 o) const { return {x - o.x, y - o.y}; }
    D2 operator*(double k) const { return {x * k, y * k}; }
};
inline double dot(D2 a, D2 b) { return a.x * b.x + a.y * b.y; }
inline double cross(D2 a, D2 b) { return a.x * b.y - a.y * b.x; }
inline double norm(D2 a) { return std::sqrt(dot(a, a)); }
inline D2 metres(P2 p) { return {toMetres(p.x), toMetres(p.y)}; }
inline D2 raw(P2 p) { return {static_cast<double>(p.x), static_cast<double>(p.y)}; }

inline std::int64_t cross64(P2 a, P2 b, P2 c) {
    return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}
inline int orient(P2 a, P2 b, P2 c) {
    const std::int64_t d = cross64(a, b, c);
    return d > 0 ? 1 : (d < 0 ? -1 : 0);
}

// Portable signed 128-bit accumulator (MSVC has no __int128).
struct I128 {
    std::uint64_t lo = 0;
    std::uint64_t hi = 0; // two's complement

    static I128 mul(std::int64_t a, std::int64_t b) {
        const bool neg = (a < 0) != (b < 0);
        const std::uint64_t x = a < 0 ? 0 - static_cast<std::uint64_t>(a) : static_cast<std::uint64_t>(a);
        const std::uint64_t y = b < 0 ? 0 - static_cast<std::uint64_t>(b) : static_cast<std::uint64_t>(b);
        const std::uint64_t x0 = x & 0xffffffffu, x1 = x >> 32, y0 = y & 0xffffffffu, y1 = y >> 32;
        const std::uint64_t p00 = x0 * y0, p01 = x0 * y1, p10 = x1 * y0, p11 = x1 * y1;
        const std::uint64_t mid = (p00 >> 32) + (p01 & 0xffffffffu) + (p10 & 0xffffffffu);
        I128 r;
        r.lo = (p00 & 0xffffffffu) | (mid << 32);
        r.hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
        return neg ? r.negated() : r;
    }
    I128 negated() const {
        I128 r;
        r.lo = ~lo + 1;
        r.hi = ~hi + (r.lo == 0 ? 1 : 0);
        return r;
    }
    I128 operator+(const I128& o) const {
        I128 r;
        r.lo = lo + o.lo;
        r.hi = hi + o.hi + (r.lo < lo ? 1 : 0);
        return r;
    }
    int sign() const {
        if (hi >> 63) return -1;
        return (hi | lo) ? 1 : 0;
    }
};

// > 0 when d lies strictly inside the circle through counter-clockwise a, b, c.
inline int inCircle(P2 a, P2 b, P2 c, P2 d) {
    const std::int64_t ax = a.x - d.x, ay = a.y - d.y, bx = b.x - d.x, by = b.y - d.y, cx = c.x - d.x,
                       cy = c.y - d.y;
    return (I128::mul(ax * ax + ay * ay, bx * cy - by * cx) + I128::mul(bx * bx + by * by, cx * ay - cy * ax) +
            I128::mul(cx * cx + cy * cy, ax * by - ay * bx))
        .sign();
}

inline bool onSegment(P2 a, P2 b, P2 p) {
    return orient(a, b, p) == 0 && p.x >= std::min(a.x, b.x) && p.x <= std::max(a.x, b.x) &&
           p.y >= std::min(a.y, b.y) && p.y <= std::max(a.y, b.y);
}
inline bool properCross(P2 a, P2 b, P2 c, P2 d) {
    return orient(a, b, c) * orient(a, b, d) < 0 && orient(c, d, a) * orient(c, d, b) < 0;
}

inline std::int64_t twiceArea(const Poly& p) {
    std::int64_t s = 0;
    for (std::size_t i = 1; i + 1 < p.size(); ++i) s += cross64(p[0], p[i], p[i + 1]);
    return s;
}

// Even-odd rule; points on the boundary count as inside.
inline bool insidePolygon(const Poly& poly, P2 p) {
    bool in = false;
    for (std::size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++) {
        const P2 a = poly[i], b = poly[j];
        if (onSegment(a, b, p)) return true;
        if ((a.y > p.y) != (b.y > p.y)) {
            const int o = orient(a, b, p);
            if (b.y > a.y ? o > 0 : o < 0) in = !in;
        }
    }
    return in;
}

inline Poly convexHull(std::vector<P2> pts) {
    std::sort(pts.begin(), pts.end());
    pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
    if (pts.size() < 3) return pts;
    Poly h(pts.size() * 2);
    std::size_t k = 0;
    for (std::size_t i = 0; i < pts.size(); ++i) {
        while (k >= 2 && orient(h[k - 2], h[k - 1], pts[i]) <= 0) --k;
        h[k++] = pts[i];
    }
    for (std::size_t i = pts.size() - 1, t = k + 1; i-- > 0;) {
        while (k >= t && orient(h[k - 2], h[k - 1], pts[i]) <= 0) --k;
        h[k++] = pts[i];
    }
    h.resize(k - 1);
    return h;
}

inline D2 closestOnSegment(D2 a, D2 b, D2 p) {
    const D2 d = b - a;
    const double len2 = dot(d, d);
    if (len2 <= 0.0) return a;
    double t = dot(p - a, d) / len2;
    t = t < 0.0 ? 0.0 : (t > 1.0 ? 1.0 : t);
    return a + d * t;
}

struct Gap {
    double distance = 0.0; // grid units
    D2 a{}, b{};           // closest points
};

// Distance between two convex polygons (or segments), 0 when they touch or overlap.
inline Gap convexGap(const std::vector<D2>& p, const std::vector<D2>& q) {
    const auto contains = [](const std::vector<D2>& poly, D2 pt) {
        if (poly.size() < 3) return false;
        for (std::size_t i = 0; i < poly.size(); ++i)
            if (cross(poly[(i + 1) % poly.size()] - poly[i], pt - poly[i]) < 0.0) return false;
        return true;
    };
    if (contains(p, q[0])) return {0.0, q[0], q[0]};
    if (contains(q, p[0])) return {0.0, p[0], p[0]};
    Gap best{1e300, {}, {}};
    const auto consider = [&](D2 a, D2 b) {
        const double d = norm(a - b);
        if (d < best.distance) best = {d, a, b};
    };
    const std::size_t np = p.size() < 2 ? p.size() : (p.size() == 2 ? 1 : p.size());
    const std::size_t nq = q.size() < 2 ? q.size() : (q.size() == 2 ? 1 : q.size());
    for (std::size_t i = 0; i < np; ++i) {
        const D2 a = p[i], b = p[(i + 1) % p.size()];
        for (std::size_t j = 0; j < nq; ++j) {
            const D2 c = q[j], d = q[(j + 1) % q.size()];
            const double o1 = cross(b - a, c - a), o2 = cross(b - a, d - a);
            const double o3 = cross(d - c, a - c), o4 = cross(d - c, b - c);
            if (((o1 > 0 && o2 < 0) || (o1 < 0 && o2 > 0)) && ((o3 > 0 && o4 < 0) || (o3 < 0 && o4 > 0))) {
                const D2 x = a + (b - a) * (o3 / (o3 - o4));
                return {0.0, x, x};
            }
            consider(a, closestOnSegment(c, d, a));
            consider(b, closestOnSegment(c, d, b));
            consider(closestOnSegment(a, b, c), c);
            consider(closestOnSegment(a, b, d), d);
        }
    }
    return best;
}

inline std::vector<D2> toD2(const Poly& p) {
    std::vector<D2> out;
    out.reserve(p.size());
    for (P2 v : p) out.push_back(raw(v));
    return out;
}

} // namespace chora
