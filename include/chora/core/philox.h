#pragma once

// Pure C++17 counter-based Philox4x64-10 + SplitMix64 PRNG.
// Keyed purely by (master_seed, trajectory_id, step_index, var_slot): zero shared PRNG state.

#include "chora/core/fixed.h"
#include "chora/core/math.h"

#include <array>
#include <cstdint>

namespace chora::core {

inline constexpr std::uint64_t splitmix64_pure(std::uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

// Standard Philox4x64-10 bijection (Salmon et al., SC11).
std::array<std::uint64_t, 4> philox4x64_10(std::array<std::uint64_t, 4> counter,
                                           std::array<std::uint64_t, 2> key);

inline std::array<std::uint64_t, 2> philox_key_from_seed(std::uint64_t master_seed) {
    return {
        splitmix64_pure(master_seed),
        splitmix64_pure(master_seed ^ 0x9E3779B97F4A7C15ULL),
    };
}

inline std::array<std::uint64_t, 4> philox_draw(std::uint64_t master_seed,
                                                std::uint64_t trajectory_id,
                                                std::uint64_t step_index,
                                                std::uint64_t var_slot,
                                                std::uint64_t sub_index = 0) {
    return philox4x64_10({trajectory_id, step_index, var_slot, sub_index},
                         philox_key_from_seed(master_seed));
}

// Open-interval uniform double in (0, 1), never 0.0 or 1.0, strictly deterministic.
inline double u64_to_unit_open(std::uint64_t bits) {
    return (static_cast<double>(bits >> 11) + 0.5) * 1.11022302462515654042e-16; // 2^-53
}

double philox_uniform(std::uint64_t master_seed, std::uint64_t trajectory_id,
                      std::uint64_t step_index, std::uint64_t var_slot,
                      std::uint64_t sub_index = 0);

double philox_normal(std::uint64_t master_seed, std::uint64_t trajectory_id,
                     std::uint64_t step_index, std::uint64_t var_slot,
                     std::uint64_t sub_index = 0);

double philox_lognormal(std::uint64_t master_seed, std::uint64_t trajectory_id,
                        std::uint64_t step_index, std::uint64_t var_slot,
                        double mu, double sigma, std::uint64_t sub_index = 0);

double philox_exponential(std::uint64_t master_seed, std::uint64_t trajectory_id,
                          std::uint64_t step_index, std::uint64_t var_slot,
                          double rate, std::uint64_t sub_index = 0);

double philox_poisson(std::uint64_t master_seed, std::uint64_t trajectory_id,
                      std::uint64_t step_index, std::uint64_t var_slot,
                      double mean, std::uint64_t sub_index = 0);

} // namespace chora::core
