#pragma once

#include "chora/field/grid.h"

#include <vector>

namespace chora::field {

// Marks the cells whose middle lies inside a closed surface of triangles (three corners of x, y, z; three
// indices each). A surface with a hole is refused as voxel.open, because it has no inside.
std::vector<std::uint8_t> voxelize(const Grid& grid, const std::array<double, 3>& origin, const std::vector<double>& corners, const std::vector<std::uint32_t>& triangles);

} // namespace chora::field
