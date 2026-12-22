#pragma once

#include "cv/Image.h"
#include "cv/Rectify.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace IKore::cv {

using Polyline = std::vector<Point>;

struct Mask {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> px;

    Mask() = default;
    Mask(int w, int h)
        : width(w), height(h), px(w > 0 && h > 0 ? static_cast<std::size_t>(w) * h : 0, 0) {}

    std::uint8_t get(int x, int y) const noexcept {
        if (x < 0 || y < 0 || x >= width || y >= height) return 0;
        return px[static_cast<std::size_t>(y) * width + x];
    }

    void set(int x, int y, std::uint8_t v) noexcept {
        if (x >= 0 && y >= 0 && x < width && y < height) px[static_cast<std::size_t>(y) * width + x] = v;
    }

    int count() const noexcept {
        return static_cast<int>(
            std::count_if(px.begin(), px.end(), [](std::uint8_t v) { return v != 0; }));
    }
};

namespace detail {

inline constexpr int kNb8X[8] = {1, -1, 0, 0, 1, 1, -1, -1};
inline constexpr int kNb8Y[8] = {0, 0, 1, -1, 1, -1, 1, -1};

template <typename Pred, typename Fn>
void forEachComponent8(int w, int h, Pred&& active, Fn&& onComponent) {
    if (w <= 0 || h <= 0) return;
    Mask seen(w, h);
    std::vector<std::pair<int, int>> frontier;
    std::vector<std::pair<int, int>> comp;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (!active(x, y) || seen.get(x, y)) continue;
            frontier.clear();
            comp.clear();
            frontier.emplace_back(x, y);
            seen.set(x, y, 1);
            while (!frontier.empty()) {
                const auto [cx, cy] = frontier.back();
                frontier.pop_back();
                comp.emplace_back(cx, cy);
                for (int d = 0; d < 8; ++d) {
                    const int nx = cx + kNb8X[d];
                    const int ny = cy + kNb8Y[d];
                    if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                    if (!seen.get(nx, ny) && active(nx, ny)) {
                        seen.set(nx, ny, 1);
                        frontier.emplace_back(nx, ny);
                    }
                }
            }
            onComponent(comp);
        }
    }
}

inline void rdpMark(const Polyline& pts, std::size_t lo, std::size_t hi, float eps,
                    std::vector<std::uint8_t>& keep) {
    if (hi <= lo + 1) return;
    const float dx = pts[hi].x - pts[lo].x;
    const float dy = pts[hi].y - pts[lo].y;
    const float segLen = std::sqrt(dx * dx + dy * dy);
    float farthest = -1.0f;
    std::size_t split = lo;

    for (std::size_t i = lo + 1; i < hi; ++i) {
        const float px = pts[i].x - pts[lo].x;
        const float py = pts[i].y - pts[lo].y;
        const float dist = segLen < 1e-6f ? std::sqrt(px * px + py * py)
                                          : std::fabs(px * dy - py * dx) / segLen;
        if (dist > farthest) {
            farthest = dist;
            split = i;
        }
    }
    if (farthest > eps && split > lo) {
        keep[split] = 1;
        rdpMark(pts, lo, split, eps, keep);
        rdpMark(pts, split, hi, eps, keep);
    }
}

inline float quantize(float v, float step) noexcept {
    return step > 0.0f ? std::round(v / step) * step : v;
}

} // namespace detail

inline Mask binarizeAdaptive(const Image& img, int radius = 6, float c = 10.0f) {
    Mask out(img.width, img.height);
    if (img.width <= 0 || img.height <= 0) return out;
    const charta_internal::LumIntegral integral(img);
    for (int y = 0; y < img.height; ++y) {
        for (int x = 0; x < img.width; ++x) {
            if (img.luminance(x, y) < integral.boxMean(x, y, radius) - c) out.set(x, y, 1);
        }
    }
    return out;
}

inline void denoise(Mask& m, int minArea = 12) {
    detail::forEachComponent8(
        m.width, m.height, [&](int x, int y) { return m.get(x, y) != 0; },
        [&](const std::vector<std::pair<int, int>>& comp) {
            if (static_cast<int>(comp.size()) < minArea) {
                for (const auto& [x, y] : comp) m.set(x, y, 0);
            }
        });
}

inline Mask thinZhangSuen(const Mask& src) {
    Mask sk = src;
    std::vector<std::pair<int, int>> drop;
    bool modified = true;
    while (modified) {
        modified = false;
        for (int phase = 0; phase < 2; ++phase) {
            drop.clear();
            for (int y = 1; y < sk.height - 1; ++y) {
                for (int x = 1; x < sk.width - 1; ++x) {
                    if (!sk.get(x, y)) continue;
                    const int ring[8] = {
                        sk.get(x, y - 1),     sk.get(x + 1, y - 1), sk.get(x + 1, y),
                        sk.get(x + 1, y + 1), sk.get(x, y + 1),     sk.get(x - 1, y + 1),
                        sk.get(x - 1, y),     sk.get(x - 1, y - 1),
                    };
                    int sum = 0;
                    int transitions = 0;
                    for (int k = 0; k < 8; ++k) {
                        sum += ring[k];
                        if (ring[k] == 0 && ring[(k + 1) & 7] == 1) ++transitions;
                    }
                    if (sum < 2 || sum > 6 || transitions != 1) continue;
                    const bool ok = phase == 0
                                        ? (ring[0] * ring[2] * ring[4] == 0 && ring[2] * ring[4] * ring[6] == 0)
                                        : (ring[0] * ring[2] * ring[6] == 0 && ring[0] * ring[4] * ring[6] == 0);
                    if (ok) drop.emplace_back(x, y);
                }
            }
            if (!drop.empty()) {
                modified = true;
                for (const auto& [x, y] : drop) sk.set(x, y, 0);
            }
        }
    }
    return sk;
}

inline std::vector<Polyline> tracePolylines(const Mask& sk) {
    std::vector<Polyline> paths;
    Mask used(sk.width, sk.height);

    const auto degree = [&](int x, int y) {
        int deg = 0;
        for (int d = 0; d < 8; ++d) deg += sk.get(x + detail::kNb8X[d], y + detail::kNb8Y[d]) != 0;
        return deg;
    };

    const auto traceFrom = [&](int x, int y) {
        Polyline poly;
        for (;;) {
            poly.push_back({static_cast<float>(x), static_cast<float>(y)});
            used.set(x, y, 1);
            int nextX = -1, nextY = -1;
            for (int d = 0; d < 8; ++d) {
                const int nx = x + detail::kNb8X[d];
                const int ny = y + detail::kNb8Y[d];
                if (sk.get(nx, ny) && !used.get(nx, ny)) {
                    nextX = nx;
                    nextY = ny;
                    break;
                }
            }
            if (nextX < 0) break;
            x = nextX;
            y = nextY;
        }
        if (poly.size() >= 2) paths.push_back(std::move(poly));
    };

    for (int pass = 0; pass < 2; ++pass) {
        for (int y = 0; y < sk.height; ++y) {
            for (int x = 0; x < sk.width; ++x) {
                if (!sk.get(x, y) || used.get(x, y)) continue;
                if (pass == 0 && degree(x, y) != 1) continue;
                traceFrom(x, y);
            }
        }
    }
    return paths;
}

inline Polyline douglasPeucker(const Polyline& pts, float eps) {
    if (pts.size() < 3) return pts;
    std::vector<std::uint8_t> keep(pts.size(), 0);
    keep.front() = 1;
    keep.back() = 1;
    detail::rdpMark(pts, 0, pts.size() - 1, eps, keep);
    Polyline out;
    out.reserve(pts.size());
    for (std::size_t i = 0; i < pts.size(); ++i) {
        if (keep[i]) out.push_back(pts[i]);
    }
    return out;
}

inline Polyline snapPolyline(const Polyline& pts, float grid) {
    if (pts.empty()) return pts;
    Polyline out;
    out.reserve(pts.size());
    Point anchor{detail::quantize(pts[0].x, grid), detail::quantize(pts[0].y, grid)};
    out.push_back(anchor);

    for (std::size_t i = 1; i < pts.size(); ++i) {
        const float dx = pts[i].x - anchor.x;
        const float dy = pts[i].y - anchor.y;
        const float ax = std::fabs(dx);
        const float ay = std::fabs(dy);
        Point dst = pts[i];
        if (ax >= 2.0f * ay) {
            dst.y = anchor.y;
        } else if (ay >= 2.0f * ax) {
            dst.x = anchor.x;
        } else {
            const float avg = (ax + ay) * 0.5f;
            dst.x = anchor.x + (dx < 0.0f ? -avg : avg);
            dst.y = anchor.y + (dy < 0.0f ? -avg : avg);
        }
        dst = {detail::quantize(dst.x, grid), detail::quantize(dst.y, grid)};
        if (dst.x != anchor.x || dst.y != anchor.y) out.push_back(dst);
        anchor = dst;
    }
    return out;
}

struct VectorizeOptions {
    int adaptiveRadius = 6;
    float threshC = 10.0f;
    int minComponentArea = 12;
    float simplifyEps = 2.5f;
    float gridSize = 10.0f;
};

inline std::vector<Polyline> vectorizeWalls(const Image& img, const VectorizeOptions& opt = {}) {
    Mask mask = binarizeAdaptive(img, opt.adaptiveRadius, opt.threshC);
    denoise(mask, opt.minComponentArea);
    const auto traced = tracePolylines(thinZhangSuen(mask));
    std::vector<Polyline> out;
    for (const auto& raw : traced) {
        if (raw.size() < 2) continue;
        auto snapped = snapPolyline(douglasPeucker(raw, opt.simplifyEps), opt.gridSize);
        if (snapped.size() >= 2) out.push_back(std::move(snapped));
    }
    return out;
}

} // namespace IKore::cv
