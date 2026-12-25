#include "chora/core/sweep.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <numeric>

namespace chora::core {

namespace {

// Joe & Kuo primitive polynomials (degree s, polynomial a, initial direction numbers m_i) for 16 dimensions.
struct SobolDim {
    std::uint32_t s;
    std::uint32_t a;
    std::array<std::uint32_t, 6> m;
};

constexpr std::array<SobolDim, 16> kSobolDims = {{
    {1, 0, {1, 0, 0, 0, 0, 0}},          // dim 0 (Van der Corput)
    {1, 0, {1, 0, 0, 0, 0, 0}},          // dim 1: x + 1
    {2, 1, {1, 3, 0, 0, 0, 0}},          // dim 2
    {3, 1, {1, 3, 1, 0, 0, 0}},          // dim 3
    {3, 2, {1, 1, 1, 0, 0, 0}},          // dim 4
    {4, 1, {1, 1, 3, 3, 0, 0}},          // dim 5
    {4, 4, {1, 3, 5, 13, 0, 0}},         // dim 6
    {5, 2, {1, 1, 5, 5, 17, 0}},         // dim 7
    {5, 4, {1, 1, 5, 5, 5, 0}},          // dim 8
    {5, 7, {1, 1, 7, 11, 19, 0}},        // dim 9
    {5, 11, {1, 1, 5, 1, 1, 0}},         // dim 10
    {5, 13, {1, 1, 1, 3, 11, 0}},        // dim 11
    {5, 14, {1, 3, 5, 5, 31, 0}},        // dim 12
    {6, 1, {1, 3, 3, 9, 7, 49}},         // dim 13
    {6, 13, {1, 1, 1, 15, 21, 21}},      // dim 14
    {6, 16, {1, 3, 1, 13, 27, 49}},      // dim 15
}};

std::array<std::uint32_t, 32> sobol_direction_numbers(std::uint32_t dim) {
    std::array<std::uint32_t, 32> v{};
    if (dim == 0) {
        for (std::uint32_t i = 0; i < 32; ++i) v[i] = 1U << (31 - i);
        return v;
    }
    const SobolDim& d = kSobolDims[dim % kSobolDims.size()];
    for (std::uint32_t i = 0; i < d.s; ++i) {
        v[i] = d.m[i] << (31 - i);
    }
    for (std::uint32_t i = d.s; i < 32; ++i) {
        std::uint32_t val = v[i - d.s] ^ (v[i - d.s] >> d.s);
        for (std::uint32_t k = 1; k < d.s; ++k) {
            if ((d.a >> (d.s - 1 - k)) & 1U) {
                val ^= v[i - k];
            }
        }
        v[i] = val;
    }
    return v;
}

} // namespace

double sobol_sample(std::uint64_t master_seed, std::uint64_t index, std::uint32_t dim) {
    const auto v = sobol_direction_numbers(dim);
    // Gray-coded Sobol index (offset by 1 to avoid exact 0).
    const std::uint32_t idx = static_cast<std::uint32_t>((index + 1ULL) & 0xFFFFFFFFULL);
    const std::uint32_t gray = idx ^ (idx >> 1);
    std::uint32_t x = 0;
    for (std::uint32_t bit = 0; bit < 32; ++bit) {
        if ((gray >> bit) & 1U) x ^= v[bit];
    }
    // Cranley-Patterson / digital XOR shift keyed by (master_seed, dim) for deterministic scrambling.
    const auto scramble_bits = philox_draw(master_seed, 0x534F424F4CULL, dim, 0);
    const std::uint32_t shift = static_cast<std::uint32_t>(scramble_bits[0] & 0xFFFFFFFFULL);
    x ^= shift;
    return (static_cast<double>(x) + 0.5) * (1.0 / 4294967296.0);
}

std::vector<std::vector<double>> generate_sample_points(
    const std::vector<ParameterSpec>& params,
    std::uint32_t count,
    std::uint64_t master_seed,
    SamplerKind kind) {
    const std::size_t dims = params.size();
    std::vector<std::vector<double>> points(count, std::vector<double>(dims, 0.0));
    if (count == 0) return points;

    if (kind == SamplerKind::Lhs) {
        for (std::size_t d = 0; d < dims; ++d) {
            const auto& p = params[d];
            if (!p.has_range || p.range_hi <= p.range_lo) {
                for (std::uint32_t i = 0; i < count; ++i) points[i][d] = p.value_f64;
                continue;
            }
            // Deterministic Fisher-Yates permutation using Philox4x64-10.
            std::vector<std::uint32_t> perm(count);
            std::iota(perm.begin(), perm.end(), 0u);
            for (std::uint32_t i = count - 1; i > 0; --i) {
                const auto draw = philox_draw(master_seed, 0x4C485350ULL, i, d);
                const std::uint32_t j = static_cast<std::uint32_t>(draw[0] % (static_cast<std::uint64_t>(i) + 1ULL));
                std::swap(perm[i], perm[j]);
            }
            const double span = p.range_hi - p.range_lo;
            for (std::uint32_t i = 0; i < count; ++i) {
                const double u = philox_uniform(master_seed, i, 0x4C4853ULL, d);
                const double strat = (static_cast<double>(perm[i]) + u) / static_cast<double>(count);
                points[i][d] = p.range_lo + strat * span;
            }
        }
        return points;
    }

    for (std::uint32_t i = 0; i < count; ++i) {
        for (std::size_t d = 0; d < dims; ++d) {
            const auto& p = params[d];
            if (!p.has_range || p.range_hi <= p.range_lo) {
                points[i][d] = p.value_f64;
                continue;
            }
            double u = 0.5;
            if (kind == SamplerKind::Sobol || kind == SamplerKind::BoundaryHunt) {
                u = sobol_sample(master_seed, i, static_cast<std::uint32_t>(d));
            } else {
                u = philox_uniform(master_seed, i, 0x4D4353ULL, d);
            }
            points[i][d] = p.range_lo + u * (p.range_hi - p.range_lo);
        }
    }
    return points;
}

} // namespace chora::core
