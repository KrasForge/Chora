#pragma once

#include "scene/Scene.h"

#include <string>
#include <vector>

namespace chora {

struct Encroachment {
    std::string a, b;        // ids; b is "outline:<floor>" when an obstacle sticks out of its floor
    std::int64_t depth = 0;  // grid units
};
// Obstacles that intrude into walls, doorways, stairs' landings, other obstacles or the outside by
// more than `tolerance`. Heights count, so a shelf above a cabinet is no conflict.
std::vector<Encroachment> encroachments(const Scene& scene, std::int64_t tolerance = 10);

} // namespace chora
