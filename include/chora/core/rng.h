#pragma once

#include "chora/core/math.h"
#include "chora/core/xxhash.h"

#include <cmath>
#include <cstdint>
#include <string>

// Random numbers without shared state. Every (seed, stream, entity, tick) has its own short PCG32 sequence,
// so a draw depends neither on the order of the work nor on what was drawn before, and a rewound or forked
// run draws the same numbers again.
namespace chora {

inline std::uint64_t splitmix64(std::uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

inline std::uint64_t streamId(const std::string& name) { return xxh64(name.data(), name.size(), 0x63686f7261ull); }

class Rng {
public:
    Rng(std::uint64_t seed, std::uint64_t stream, std::uint64_t entity, std::uint64_t tick) {
        const std::uint64_t a = splitmix64(splitmix64(seed) ^ stream), b = splitmix64(a ^ splitmix64(entity * 0xD1342543DE82EF95ull + 1));
        const std::uint64_t c = splitmix64(b ^ splitmix64(tick * 0xAF251AF3B0F025B5ull + 2));
        inc_ = splitmix64(c) | 1u;
        state_ = c + inc_;
        next();
    }
    std::uint32_t next() { // PCG-XSH-RR 64/32
        const std::uint64_t old = state_;
        state_ = old * 6364136223846793005ull + inc_;
        const auto x = static_cast<std::uint32_t>(((old >> 18) ^ old) >> 27);
        const auto r = static_cast<std::uint32_t>(old >> 59);
        return (x >> r) | (x << ((32 - r) & 31));
    }
    double uniform() { // (0, 1): never 0 or 1
        const std::uint64_t hi = next(), lo = next();
        return (static_cast<double>(((hi << 32) | lo) >> 12) + 0.5) * 2.22044604925031308085e-16; // 2^-52
    }
    double normal() { // Box-Muller, one value per pair
        const double r = std::sqrt(-2.0 * math::log(uniform()));
        return r * math::cos(2.0 * math::kPi * uniform());
    }
    double poisson(double mean) { // Knuth, in parts of at most 16, which keeps it exact
        if (!(mean > 0.0)) return 0.0;
        double count = 0.0;
        for (double left = mean; left > 0.0; left -= 16.0) {
            const double limit = math::exp(-(left < 16.0 ? left : 16.0));
            for (double p = uniform(); p > limit; p *= uniform()) count += 1.0;
        }
        return count;
    }

private:
    std::uint64_t state_ = 0, inc_ = 1;
};

} // namespace chora
