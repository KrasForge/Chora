#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace IKore::cv {

struct Image {
    int width = 0;
    int height = 0;
    int channels = 0;
    std::vector<std::uint8_t> data; // row-major interleaved pixels

    Image() = default;
    Image(int w, int h, int c)
        : width(w),
          height(h),
          channels(c),
          data(w > 0 && h > 0 && c > 0
                   ? static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * static_cast<std::size_t>(c)
                   : 0,
               0) {}

    bool inBounds(int x, int y) const noexcept { return x >= 0 && y >= 0 && x < width && y < height; }

    std::uint8_t at(int x, int y, int c) const noexcept {
        return data[(static_cast<std::size_t>(y) * width + x) * channels + c];
    }

    void set(int x, int y, int c, std::uint8_t val) noexcept {
        data[(static_cast<std::size_t>(y) * width + x) * channels + c] = val;
    }

    float luminance(int x, int y) const noexcept {
        if (channels >= 3) {
            return 0.299f * at(x, y, 0) + 0.587f * at(x, y, 1) + 0.114f * at(x, y, 2);
        }
        return channels >= 1 ? static_cast<float>(at(x, y, 0)) : 0.0f;
    }

    float sample(float fx, float fy, int c) const noexcept {
        if (width <= 0 || height <= 0) return 0.0f;
        const float cx = std::clamp(fx, 0.0f, static_cast<float>(width - 1));
        const float cy = std::clamp(fy, 0.0f, static_cast<float>(height - 1));
        const int x0 = static_cast<int>(std::floor(cx));
        const int y0 = static_cast<int>(std::floor(cy));
        const int x1 = std::min(x0 + 1, width - 1);
        const int y1 = std::min(y0 + 1, height - 1);
        const float u = cx - static_cast<float>(x0);
        const float v = cy - static_cast<float>(y0);
        const float row0 = at(x0, y0, c) * (1.0f - u) + at(x1, y0, c) * u;
        const float row1 = at(x0, y1, c) * (1.0f - u) + at(x1, y1, c) * u;
        return row0 * (1.0f - v) + row1 * v;
    }
};

inline std::uint8_t clampByte(float v) noexcept {
    if (v <= 0.0f) return 0;
    if (v >= 255.0f) return 255;
    return static_cast<std::uint8_t>(v + 0.5f);
}

} // namespace IKore::cv

namespace IKore::charta_internal {

struct LumIntegral {
    int width = 0;
    int height = 0;
    std::vector<double> sum; // (width + 1) x (height + 1) summed-area table

    explicit LumIntegral(const cv::Image& img) : width(img.width), height(img.height) {
        if (width <= 0 || height <= 0) return;
        const int stride = width + 1;
        sum.assign(static_cast<std::size_t>(stride) * (height + 1), 0.0);
        for (int y = 0; y < height; ++y) {
            double rowAcc = 0.0;
            const auto prevOff = static_cast<std::size_t>(y) * stride;
            const auto curOff = static_cast<std::size_t>(y + 1) * stride;
            for (int x = 0; x < width; ++x) {
                rowAcc += img.luminance(x, y);
                sum[curOff + x + 1] = sum[prevOff + x + 1] + rowAcc;
            }
        }
    }

    float boxMean(int x, int y, int radius) const noexcept {
        if (width <= 0 || height <= 0 || radius < 0) return 0.0f;
        const int x0 = std::max(0, x - radius);
        const int y0 = std::max(0, y - radius);
        const int x1 = std::min(width - 1, x + radius);
        const int y1 = std::min(height - 1, y + radius);
        const int stride = width + 1;
        const double total = sum[static_cast<std::size_t>(y1 + 1) * stride + x1 + 1] -
                             sum[static_cast<std::size_t>(y0) * stride + x1 + 1] -
                             sum[static_cast<std::size_t>(y1 + 1) * stride + x0] +
                             sum[static_cast<std::size_t>(y0) * stride + x0];
        const int area = (x1 - x0 + 1) * (y1 - y0 + 1);
        return area > 0 ? static_cast<float>(total / area) : 0.0f;
    }
};

} // namespace IKore::charta_internal
