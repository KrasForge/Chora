#include "chora/core/philox.h"

#include <cmath>

namespace chora::core {

std::array<std::uint64_t, 4> philox4x64_10(std::array<std::uint64_t, 4> ctr,
                                           std::array<std::uint64_t, 2> key) {
    constexpr std::uint64_t kMul0 = 0xD2E7470EE14C6C93ULL;
    constexpr std::uint64_t kMul1 = 0xCA5A826395121157ULL;
    constexpr std::uint64_t kWeyl0 = 0x9E3779B97F4A7C15ULL;
    constexpr std::uint64_t kWeyl1 = 0xBB67AE8584CAA73BULL;

    for (int round = 0; round < 10; ++round) {
        std::uint64_t hi0 = 0, lo0 = 0;
        std::uint64_t hi1 = 0, lo1 = 0;
        mul64x64(kMul0, ctr[0], hi0, lo0);
        mul64x64(kMul1, ctr[2], hi1, lo1);

        const std::uint64_t next0 = hi1 ^ ctr[1] ^ key[0];
        const std::uint64_t next1 = lo1;
        const std::uint64_t next2 = hi0 ^ ctr[3] ^ key[1];
        const std::uint64_t next3 = lo0;

        ctr = {next0, next1, next2, next3};
        key[0] += kWeyl0;
        key[1] += kWeyl1;
    }
    return ctr;
}

double philox_uniform(std::uint64_t master_seed, std::uint64_t trajectory_id,
                      std::uint64_t step_index, std::uint64_t var_slot,
                      std::uint64_t sub_index) {
    const auto out = philox_draw(master_seed, trajectory_id, step_index, var_slot, sub_index);
    return u64_to_unit_open(out[0]);
}

double philox_normal(std::uint64_t master_seed, std::uint64_t trajectory_id,
                     std::uint64_t step_index, std::uint64_t var_slot,
                     std::uint64_t sub_index) {
    const auto out = philox_draw(master_seed, trajectory_id, step_index, var_slot, sub_index);
    const double u1 = u64_to_unit_open(out[0]);
    const double u2 = u64_to_unit_open(out[1]);
    const double r = std::sqrt(-2.0 * chora::math::log(u1));
    return r * chora::math::cos(2.0 * chora::math::kPi * u2);
}

double philox_lognormal(std::uint64_t master_seed, std::uint64_t trajectory_id,
                        std::uint64_t step_index, std::uint64_t var_slot,
                        double mu, double sigma, std::uint64_t sub_index) {
    const double z = philox_normal(master_seed, trajectory_id, step_index, var_slot, sub_index);
    return chora::math::exp(mu + sigma * z);
}

double philox_exponential(std::uint64_t master_seed, std::uint64_t trajectory_id,
                          std::uint64_t step_index, std::uint64_t var_slot,
                          double rate, std::uint64_t sub_index) {
    if (!(rate > 0.0)) return 0.0;
    const double u = philox_uniform(master_seed, trajectory_id, step_index, var_slot, sub_index);
    return -chora::math::log(u) / rate;
}

double philox_poisson(std::uint64_t master_seed, std::uint64_t trajectory_id,
                      std::uint64_t step_index, std::uint64_t var_slot,
                      double mean, std::uint64_t sub_index) {
    if (!(mean > 0.0)) return 0.0;
    double count = 0.0;
    std::uint64_t draw_idx = sub_index * 1024ULL;
    for (double left = mean; left > 0.0; left -= 16.0) {
        const double chunk = left < 16.0 ? left : 16.0;
        const double limit = chora::math::exp(-chunk);
        double p = philox_uniform(master_seed, trajectory_id, step_index, var_slot, draw_idx++);
        while (p > limit) {
            count += 1.0;
            p *= philox_uniform(master_seed, trajectory_id, step_index, var_slot, draw_idx++);
        }
    }
    return count;
}

} // namespace chora::core
