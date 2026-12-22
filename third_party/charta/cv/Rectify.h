#pragma once

#include "cv/Image.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace IKore::cv {

struct Point {
    float x = 0.0f;
    float y = 0.0f;
};

struct Quad {
    Point tl{};
    Point tr{};
    Point br{};
    Point bl{};
};

struct Mat3 {
    double m[9] = {1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0};
};

namespace detail {

inline bool solveSystem(int n, double* mat, double* rhs, double* sol) noexcept {
    for (int p = 0; p < n; ++p) {
        int bestRow = p;
        double bestAbs = std::fabs(mat[p * n + p]);
        for (int r = p + 1; r < n; ++r) {
            if (const double v = std::fabs(mat[r * n + p]); v > bestAbs) {
                bestAbs = v;
                bestRow = r;
            }
        }
        if (bestAbs < 1e-12) return false;
        if (bestRow != p) {
            for (int c = p; c < n; ++c) std::swap(mat[p * n + c], mat[bestRow * n + c]);
            std::swap(rhs[p], rhs[bestRow]);
        }
        const double invDiag = 1.0 / mat[p * n + p];
        for (int r = p + 1; r < n; ++r) {
            const double factor = mat[r * n + p] * invDiag;
            for (int c = p; c < n; ++c) mat[r * n + c] -= factor * mat[p * n + c];
            rhs[r] -= factor * rhs[p];
        }
    }
    for (int r = n - 1; r >= 0; --r) {
        double acc = rhs[r];
        for (int c = r + 1; c < n; ++c) acc -= mat[r * n + c] * sol[c];
        sol[r] = acc / mat[r * n + r];
    }
    return true;
}

inline Quad fullFrameQuad(int w, int h) noexcept {
    const auto mx = static_cast<float>(w - 1);
    const auto my = static_cast<float>(h - 1);
    return {{0.0f, 0.0f}, {mx, 0.0f}, {mx, my}, {0.0f, my}};
}

template <typename Pred>
Quad quadFromPixels(int w, int h, Pred&& include) noexcept {
    Quad q = fullFrameQuad(w, h);
    if (w <= 1 || h <= 1) return q;

    bool found = false;
    int minAdd = 0, maxAdd = 0, minSub = 0, maxSub = 0;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (!include(x, y)) continue;
            const int add = x + y;
            const int sub = x - y;
            const Point pt{static_cast<float>(x), static_cast<float>(y)};
            if (!found) {
                minAdd = maxAdd = add;
                minSub = maxSub = sub;
                q = {pt, pt, pt, pt};
                found = true;
                continue;
            }
            if (add < minAdd) { minAdd = add; q.tl = pt; }
            if (add > maxAdd) { maxAdd = add; q.br = pt; }
            if (sub > maxSub) { maxSub = sub; q.tr = pt; }
            if (sub < minSub) { minSub = sub; q.bl = pt; }
        }
    }
    return q;
}

} // namespace detail

inline Mat3 computeHomography(const Point from[4], const Point to[4]) noexcept {
    double a[64]{};
    double b[8]{};
    for (int i = 0; i < 4; ++i) {
        const double sx = from[i].x, sy = from[i].y;
        const double dx = to[i].x, dy = to[i].y;
        double* rowX = a + (2 * i) * 8;
        rowX[0] = sx;
        rowX[1] = sy;
        rowX[2] = 1.0;
        rowX[6] = -sx * dx;
        rowX[7] = -sy * dx;
        b[2 * i] = dx;

        double* rowY = a + (2 * i + 1) * 8;
        rowY[3] = sx;
        rowY[4] = sy;
        rowY[5] = 1.0;
        rowY[6] = -sx * dy;
        rowY[7] = -sy * dy;
        b[2 * i + 1] = dy;
    }
    double coeff[8]{};
    Mat3 h;
    if (!detail::solveSystem(8, a, b, coeff)) return h;
    for (int i = 0; i < 8; ++i) h.m[i] = coeff[i];
    h.m[8] = 1.0;
    return h;
}

inline Point applyHomography(const Mat3& h, float x, float y) noexcept {
    const double w = h.m[6] * x + h.m[7] * y + h.m[8];
    if (std::fabs(w) <= 1e-12) return {0.0f, 0.0f};
    const double invW = 1.0 / w;
    return {static_cast<float>((h.m[0] * x + h.m[1] * y + h.m[2]) * invW),
            static_cast<float>((h.m[3] * x + h.m[4] * y + h.m[5]) * invW)};
}

inline Quad detectPaperQuad(const Image& img, float threshFrac = 0.5f) noexcept {
    if (img.width <= 1 || img.height <= 1) return detail::fullFrameQuad(img.width, img.height);
    float peakLum = 0.0f;
    for (int y = 0; y < img.height; ++y) {
        for (int x = 0; x < img.width; ++x) peakLum = std::max(peakLum, img.luminance(x, y));
    }
    const float cut = threshFrac * peakLum;
    return detail::quadFromPixels(img.width, img.height,
                                  [&](int x, int y) { return img.luminance(x, y) > cut; });
}

inline Image warpPerspective(const Image& src, const Mat3& dstToSrc, int outW, int outH) {
    Image dst(outW, outH, src.channels);
    for (int y = 0; y < outH; ++y) {
        for (int x = 0; x < outW; ++x) {
            const Point sp = applyHomography(dstToSrc, static_cast<float>(x), static_cast<float>(y));
            for (int c = 0; c < src.channels; ++c) dst.set(x, y, c, clampByte(src.sample(sp.x, sp.y, c)));
        }
    }
    return dst;
}

inline void whiteBalance(Image& img) {
    if (img.channels <= 0 || img.data.empty()) return;
    const auto nc = static_cast<std::size_t>(img.channels);
    std::vector<float> gain(nc, 1.0f);
    for (std::size_t i = 0; i < img.data.size(); i += nc) {
        for (std::size_t c = 0; c < nc; ++c) gain[c] = std::max(gain[c], static_cast<float>(img.data[i + c]));
    }
    for (float& g : gain) g = 255.0f / g;
    for (std::size_t i = 0; i < img.data.size(); i += nc) {
        for (std::size_t c = 0; c < nc; ++c) img.data[i + c] = clampByte(img.data[i + c] * gain[c]);
    }
}

namespace detail {

inline Image rectifyFromQuad(const Image& photo, const Quad& q, int outSize) {
    const auto sz = static_cast<float>(outSize);
    const Point dstCorners[4] = {{0.0f, 0.0f}, {sz, 0.0f}, {sz, sz}, {0.0f, sz}};
    const Point srcCorners[4] = {q.tl, q.tr, q.br, q.bl};
    Image out = warpPerspective(photo, computeHomography(dstCorners, srcCorners), outSize, outSize);
    whiteBalance(out);
    return out;
}

} // namespace detail

inline Image rectify(const Image& photo, int outSize) {
    return detail::rectifyFromQuad(photo, detectPaperQuad(photo), outSize);
}

} // namespace IKore::cv
