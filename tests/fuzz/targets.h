#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Runs one input. Refusals (chora::Error) are swallowed; everything else escapes.
void fuzzOne(const std::string& target, const std::uint8_t* data, std::size_t size);
// Valid inputs to start from.
std::vector<std::string> fuzzSeeds(const std::string& target);
std::vector<std::string> fuzzTargets();
