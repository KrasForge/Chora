#pragma once

// Pure C++17 exact fixed-point (fixed_i128, fixed_u256) and conservative interval_f64 arithmetic.
// Zero I/O, zero platform UB, bit-identical across GCC and Clang (-ffp-contract=off).

#include "chora/core/error.h"
#include "chora/core/math.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace chora::core {

enum class RoundingMode : std::uint8_t {
    Floor = 0,
    Ceil = 1,
    HalfUp = 2,
};

// Exact unsigned 256-bit integer (little-endian limbs: w[0] is LSB, w[3] is MSB).
struct U256 {
    std::array<std::uint64_t, 4> w{0, 0, 0, 0};

    constexpr U256() = default;
    constexpr explicit U256(std::uint64_t v) : w{v, 0, 0, 0} {}
    constexpr U256(std::uint64_t w0, std::uint64_t w1, std::uint64_t w2, std::uint64_t w3)
        : w{w0, w1, w2, w3} {}

    static constexpr U256 zero() { return U256(0); }
    static constexpr U256 one() { return U256(1); }
    static constexpr U256 max_value() {
        return U256(~std::uint64_t{0}, ~std::uint64_t{0}, ~std::uint64_t{0}, ~std::uint64_t{0});
    }
    // WAD = 10^18
    static constexpr U256 wad() { return U256(1000000000000000000ULL, 0, 0, 0); }
    static constexpr U256 half_wad() { return U256(500000000000000000ULL, 0, 0, 0); }
    // RAY = 10^27 = 0x33b2e3c9fd0803ce8000000 (w0 = 0x9fd0803ce8000000, w1 = 0x33b2e3c)
    static constexpr U256 ray() { return U256(0x9fd0803ce8000000ULL, 0x33b2e3cULL, 0, 0); }
    static constexpr U256 half_ray() { return U256(0x4fe8401e74000000ULL, 0x19d971eULL, 0, 0); }
    // Q96 = 2^96 (Uniswap v3 Q64.96 scale factor: bit 96 = w[1] bit 32)
    static constexpr U256 q96() { return U256(0ULL, 1ULL << 32, 0ULL, 0ULL); }
    static constexpr U256 half_q96() { return U256(0ULL, 1ULL << 31, 0ULL, 0ULL); }

    constexpr bool is_zero() const { return (w[0] | w[1] | w[2] | w[3]) == 0; }

    static int compare(const U256& a, const U256& b);
    static U256 add_checked(const U256& a, const U256& b);
    static U256 sub_checked(const U256& a, const U256& b);
    static U256 mul_checked(const U256& a, const U256& b);
    static U256 div_checked(const U256& a, const U256& b, RoundingMode mode = RoundingMode::Floor);
    static U256 mod_checked(const U256& a, const U256& b);

    // Exact 512-bit intermediate mulDiv matching Solidity FullMath / PRBMath / Aave WadRayMath bit-for-bit.
    static U256 mul_div_floor(const U256& a, const U256& b, const U256& denom);
    static U256 mul_div_ceil(const U256& a, const U256& b, const U256& denom);
    static U256 mul_div_half_up(const U256& a, const U256& b, const U256& denom);
    static U256 mul_div(const U256& a, const U256& b, const U256& denom, RoundingMode mode);

    static U256 wad_mul(const U256& a, const U256& b, RoundingMode mode = RoundingMode::Floor);
    static U256 wad_div(const U256& a, const U256& b, RoundingMode mode = RoundingMode::Floor);
    static U256 ray_mul(const U256& a, const U256& b, RoundingMode mode = RoundingMode::Floor);
    static U256 ray_div(const U256& a, const U256& b, RoundingMode mode = RoundingMode::Floor);

    // Exact Q64.96 (2^96 scale) Uniswap v3 FullMath / SqrtPriceMath fixed-point arithmetic.
    static constexpr U256 q64_96_from_u64(std::uint64_t v) {
        return U256(0ULL, v << 32, v >> 32, 0ULL);
    }
    static U256 q64_96_mul(const U256& a, const U256& b, RoundingMode mode = RoundingMode::Floor);
    static U256 q64_96_div(const U256& a, const U256& b, RoundingMode mode = RoundingMode::Floor);
    static U256 q64_96_sqrt(const U256& x, RoundingMode mode = RoundingMode::Floor);

    static U256 from_dec(std::string_view s);
    std::string to_dec() const;
    double to_double() const;
};

inline bool operator==(const U256& a, const U256& b) { return a.w == b.w; }
inline bool operator!=(const U256& a, const U256& b) { return a.w != b.w; }
inline bool operator<(const U256& a, const U256& b) { return U256::compare(a, b) < 0; }
inline bool operator<=(const U256& a, const U256& b) { return U256::compare(a, b) <= 0; }
inline bool operator>(const U256& a, const U256& b) { return U256::compare(a, b) > 0; }
inline bool operator>=(const U256& a, const U256& b) { return U256::compare(a, b) >= 0; }

// Free-function aliases for exact Q64.96 (2^96 scale) fixed-point operations.
constexpr inline U256 q64_96_from_u64(std::uint64_t v) { return U256::q64_96_from_u64(v); }
inline U256 q64_96_mul(const U256& a, const U256& b, RoundingMode mode = RoundingMode::Floor) {
    return U256::q64_96_mul(a, b, mode);
}
inline U256 q64_96_div(const U256& a, const U256& b, RoundingMode mode = RoundingMode::Floor) {
    return U256::q64_96_div(a, b, mode);
}
inline U256 q64_96_sqrt(const U256& x, RoundingMode mode = RoundingMode::Floor) {
    return U256::q64_96_sqrt(x, mode);
}

// Exact signed 128-bit integer (two's complement via lo/hi limbs, portable pure C++17).
struct I128 {
    std::uint64_t lo = 0;
    std::int64_t hi = 0;

    constexpr I128() = default;
    constexpr explicit I128(std::int64_t v)
        : lo(static_cast<std::uint64_t>(v)), hi(v < 0 ? -1 : 0) {}
    constexpr I128(std::int64_t h, std::uint64_t l) : lo(l), hi(h) {}

    static constexpr I128 zero() { return I128(0); }
    static constexpr I128 max_value() {
        return I128(std::numeric_limits<std::int64_t>::max(), ~std::uint64_t{0});
    }
    static constexpr I128 min_value() {
        return I128(std::numeric_limits<std::int64_t>::min(), 0ULL);
    }
    static constexpr I128 wad() { return I128(0, 1000000000000000000ULL); }
    static constexpr I128 ray() { return I128(0x33b2e3cLL, 0x9fd0803ce8000000ULL); }

    constexpr bool is_neg() const { return hi < 0; }
    constexpr bool is_zero() const { return lo == 0 && hi == 0; }

    static int compare(const I128& a, const I128& b);
    static I128 neg_checked(const I128& a);
    static I128 add_checked(const I128& a, const I128& b);
    static I128 sub_checked(const I128& a, const I128& b);
    static I128 mul_checked(const I128& a, const I128& b);
    static I128 div_checked(const I128& a, const I128& b, RoundingMode mode = RoundingMode::Floor);
    static I128 wad_mul(const I128& a, const I128& b, RoundingMode mode = RoundingMode::Floor);
    static I128 wad_div(const I128& a, const I128& b, RoundingMode mode = RoundingMode::Floor);
    static I128 ray_mul(const I128& a, const I128& b, RoundingMode mode = RoundingMode::Floor);
    static I128 ray_div(const I128& a, const I128& b, RoundingMode mode = RoundingMode::Floor);

    static I128 from_dec(std::string_view s);
    std::string to_dec() const;
    double to_double() const;
};

inline bool operator==(const I128& a, const I128& b) { return a.lo == b.lo && a.hi == b.hi; }
inline bool operator!=(const I128& a, const I128& b) { return !(a == b); }
inline bool operator<(const I128& a, const I128& b) { return I128::compare(a, b) < 0; }
inline bool operator<=(const I128& a, const I128& b) { return I128::compare(a, b) <= 0; }
inline bool operator>(const I128& a, const I128& b) { return I128::compare(a, b) > 0; }
inline bool operator>=(const I128& a, const I128& b) { return I128::compare(a, b) >= 0; }

// Conservative outward-rounded IEEE-754 f64 interval [lo, hi].
struct IntervalF64 {
    double lo = 0.0;
    double hi = 0.0;

    constexpr IntervalF64() = default;
    constexpr explicit IntervalF64(double v) : lo(v), hi(v) {}
    constexpr IntervalF64(double a, double b) : lo(a <= b ? a : b), hi(a <= b ? b : a) {}

    bool contains(double x) const { return x >= lo && x <= hi; }
    double width() const { return hi - lo; }
    double midpoint() const { return 0.5 * (lo + hi); }

    static IntervalF64 add(const IntervalF64& a, const IntervalF64& b);
    static IntervalF64 sub(const IntervalF64& a, const IntervalF64& b);
    static IntervalF64 mul(const IntervalF64& a, const IntervalF64& b);
    static IntervalF64 div(const IntervalF64& a, const IntervalF64& b);
    static IntervalF64 neg(const IntervalF64& a);
    static IntervalF64 abs_iv(const IntervalF64& a);
    static IntervalF64 sqrt_iv(const IntervalF64& a);
    static IntervalF64 exp_iv(const IntervalF64& a);
    static IntervalF64 log_iv(const IntervalF64& a);
    static IntervalF64 min_iv(const IntervalF64& a, const IntervalF64& b);
    static IntervalF64 max_iv(const IntervalF64& a, const IntervalF64& b);
    static IntervalF64 pow_int(const IntervalF64& a, int n);
};

// Pure portable 64x64 -> 128-bit unsigned multiplication (no __uint128_t required).
inline void mul64x64(std::uint64_t a, std::uint64_t b, std::uint64_t& hi, std::uint64_t& lo) {
    const std::uint64_t a0 = a & 0xFFFFFFFFULL;
    const std::uint64_t a1 = a >> 32;
    const std::uint64_t b0 = b & 0xFFFFFFFFULL;
    const std::uint64_t b1 = b >> 32;

    const std::uint64_t p00 = a0 * b0;
    const std::uint64_t p01 = a0 * b1;
    const std::uint64_t p10 = a1 * b0;
    const std::uint64_t p11 = a1 * b1;

    const std::uint64_t mid1 = (p00 >> 32) + (p01 & 0xFFFFFFFFULL) + (p10 & 0xFFFFFFFFULL);
    const std::uint64_t mid2 = (mid1 >> 32) + (p01 >> 32) + (p10 >> 32);

    lo = (p00 & 0xFFFFFFFFULL) | (mid1 << 32);
    hi = p11 + mid2;
}

} // namespace chora::core
