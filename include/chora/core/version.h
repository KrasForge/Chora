#pragma once

#include <string>

namespace chora {

// Version, and what the results depend on. Two builds with the same text give the same digests.
std::string engineVersion();

} // namespace chora
