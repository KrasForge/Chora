#pragma once

#include "chora/core/error.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>

namespace chora::field {

// A box of equal cells, x fastest. A flat field has nz = 1. Lengths in metres.
struct Grid {
    static constexpr std::size_t kMost = 1u << 25; // cells
    std::uint32_t nx = 1, ny = 1, nz = 1;
    double dx = 1.0, dy = 1.0, dz = 1.0;

    std::size_t cells() const { return std::size_t{nx} * ny * nz; }
    std::size_t at(std::uint32_t x, std::uint32_t y, std::uint32_t z) const { return x + std::size_t{nx} * (y + std::size_t{ny} * z); }
    double volume() const { return dx * dy * dz; }
    void check() const {
        const auto fits = [](std::uint32_t n) { return n >= 1 && n <= 4096; };
        if (!fits(nx) || !fits(ny) || !fits(nz) || cells() > kMost) throw Error("field.size", "a grid has 1 to 4096 cells along each axis and at most " + std::to_string(kMost));
        for (double d : {dx, dy, dz})
            if (!(d >= 1e-9 && d <= 1e6)) throw Error("field.spacing", "a cell is 1e-9 to 1e6 m long");
    }
};

// The six sides of the box, in this order.
enum Side { kLeft, kRight, kFront, kBack, kBottom, kTop }; // -x, +x, -y, +y, -z, +z

} // namespace chora::field
