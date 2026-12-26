#include "chora/core/fixed.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace chora::core {

namespace {

inline bool add_carry(std::uint64_t a, std::uint64_t b, bool cin, std::uint64_t& out) {
    const std::uint64_t s1 = a + b;
    const bool c1 = s1 < a;
    const std::uint64_t s2 = s1 + (cin ? 1ULL : 0ULL);
    const bool c2 = s2 < s1;
    out = s2;
    return c1 || c2;
}

inline bool sub_borrow(std::uint64_t a, std::uint64_t b, bool bin, std::uint64_t& out) {
    const std::uint64_t d1 = a - b;
    const bool b1 = a < b;
    const std::uint64_t d2 = d1 - (bin ? 1ULL : 0ULL);
    const bool b2 = d1 < (bin ? 1ULL : 0ULL);
    out = d2;
    return b1 || b2;
}

U256 u256_sub_mod(const U256& a, const U256& b) {
    U256 out;
    bool borrow = false;
    for (int i = 0; i < 4; ++i) borrow = sub_borrow(a.w[i], b.w[i], borrow, out.w[i]);
    return out;
}

U256 u256_shr1(const U256& a) {
    U256 out;
    out.w[0] = (a.w[0] >> 1) | (a.w[1] << 63);
    out.w[1] = (a.w[1] >> 1) | (a.w[2] << 63);
    out.w[2] = (a.w[2] >> 1) | (a.w[3] << 63);
    out.w[3] = (a.w[3] >> 1);
    return out;
}

U256 u256_shl1(const U256& a) {
    U256 out;
    out.w[3] = (a.w[3] << 1) | (a.w[2] >> 63);
    out.w[2] = (a.w[2] << 1) | (a.w[1] >> 63);
    out.w[1] = (a.w[1] << 1) | (a.w[0] >> 63);
    out.w[0] = (a.w[0] << 1);
    return out;
}

U256 u256_shl2(const U256& a) {
    U256 out;
    out.w[3] = (a.w[3] << 2) | (a.w[2] >> 62);
    out.w[2] = (a.w[2] << 2) | (a.w[1] >> 62);
    out.w[1] = (a.w[1] << 2) | (a.w[0] >> 62);
    out.w[0] = (a.w[0] << 2);
    return out;
}

// Exact 256x256 -> 512-bit product in little-endian 64-bit limbs.
std::array<std::uint64_t, 8> mul256x256(const U256& a, const U256& b) {
    std::array<std::uint64_t, 8> p{};
    for (int i = 0; i < 4; ++i) {
        std::uint64_t carry = 0;
        for (int j = 0; j < 4; ++j) {
            std::uint64_t hi = 0, lo = 0;
            mul64x64(a.w[i], b.w[j], hi, lo);
            std::uint64_t s = 0;
            bool c1 = add_carry(p[i + j], lo, false, s);
            bool c2 = add_carry(s, carry, false, p[i + j]);
            carry = hi + (c1 ? 1ULL : 0ULL) + (c2 ? 1ULL : 0ULL);
        }
        p[i + 4] += carry;
    }
    return p;
}

struct DivMod256 {
    U256 q;
    U256 r;
};

// Exact 512-bit / 256-bit unsigned division. Throws fixed.overflow if quotient >= 2^256.
DivMod256 div512_by_256(const std::array<std::uint64_t, 8>& prod, const U256& d) {
    if (d.is_zero()) throw Error("fixed.div_zero", "division by zero in U256");
    U256 rem(prod[4], prod[5], prod[6], prod[7]);
    if (U256::compare(rem, d) >= 0) {
        throw Error("fixed.overflow", "512/256 quotient exceeds U256");
    }
    U256 q;
    for (int bit = 255; bit >= 0; --bit) {
        const std::uint64_t top_carry = rem.w[3] >> 63;
        rem.w[3] = (rem.w[3] << 1) | (rem.w[2] >> 63);
        rem.w[2] = (rem.w[2] << 1) | (rem.w[1] >> 63);
        rem.w[1] = (rem.w[1] << 1) | (rem.w[0] >> 63);
        const std::uint64_t in_bit = (prod[bit / 64] >> (bit % 64)) & 1ULL;
        rem.w[0] = (rem.w[0] << 1) | in_bit;

        if (top_carry != 0 || U256::compare(rem, d) >= 0) {
            rem = u256_sub_mod(rem, d);
            q.w[bit / 64] |= (1ULL << (bit % 64));
        }
    }
    return {q, rem};
}

DivMod256 div256_by_256(const U256& a, const U256& b) {
    std::array<std::uint64_t, 8> p{a.w[0], a.w[1], a.w[2], a.w[3], 0, 0, 0, 0};
    return div512_by_256(p, b);
}

std::uint32_t u256_div_u32_inplace(U256& v, std::uint32_t divisor) {
    std::uint64_t rem = 0;
    for (int i = 3; i >= 0; --i) {
        const std::uint64_t hi32 = (rem << 32) | (v.w[i] >> 32);
        const std::uint64_t qhi = hi32 / divisor;
        rem = hi32 % divisor;
        const std::uint64_t lo32 = (rem << 32) | (v.w[i] & 0xFFFFFFFFULL);
        const std::uint64_t qlo = lo32 / divisor;
        rem = lo32 % divisor;
        v.w[i] = (qhi << 32) | qlo;
    }
    return static_cast<std::uint32_t>(rem);
}

// Helpers for signed I128 <-> (sign, U256 magnitude).
void i128_to_sign_mag(const I128& v, bool& neg, U256& mag) {
    if (!v.is_neg()) {
        neg = false;
        mag = U256(v.lo, static_cast<std::uint64_t>(v.hi), 0, 0);
        return;
    }
    neg = true;
    const std::uint64_t inv_lo = ~v.lo;
    const std::uint64_t inv_hi = ~static_cast<std::uint64_t>(v.hi);
    std::uint64_t lo = 0, hi = 0;
    bool c = add_carry(inv_lo, 1ULL, false, lo);
    add_carry(inv_hi, 0ULL, c, hi);
    mag = U256(lo, hi, 0, 0);
}

I128 i128_from_sign_mag(bool neg, const U256& mag) {
    if (mag.w[2] != 0 || mag.w[3] != 0) {
        throw Error("fixed.overflow", "value exceeds I128 range");
    }
    if (!neg) {
        if (mag.w[1] >= 0x8000000000000000ULL) {
            throw Error("fixed.overflow", "positive overflow in I128");
        }
        return I128(static_cast<std::int64_t>(mag.w[1]), mag.w[0]);
    }
    if (mag.is_zero()) return I128::zero();
    if (mag.w[1] > 0x8000000000000000ULL || (mag.w[1] == 0x8000000000000000ULL && mag.w[0] != 0)) {
        throw Error("fixed.overflow", "negative overflow in I128");
    }
    if (mag.w[1] == 0x8000000000000000ULL && mag.w[0] == 0) {
        return I128::min_value();
    }
    const std::uint64_t inv_lo = ~mag.w[0];
    const std::uint64_t inv_hi = ~mag.w[1];
    std::uint64_t lo = 0, hi = 0;
    bool c = add_carry(inv_lo, 1ULL, false, lo);
    add_carry(inv_hi, 0ULL, c, hi);
    return I128(static_cast<std::int64_t>(hi), lo);
}

I128 i128_mul_div_signed(const I128& a, const I128& b, const U256& denom, RoundingMode mode) {
    if (denom.is_zero()) throw Error("fixed.div_zero", "division by zero in I128");
    bool neg_a = false, neg_b = false;
    U256 mag_a, mag_b;
    i128_to_sign_mag(a, neg_a, mag_a);
    i128_to_sign_mag(b, neg_b, mag_b);
    const bool neg = neg_a != neg_b;
    const auto prod = mul256x256(mag_a, mag_b);
    auto dm = div512_by_256(prod, denom);
    if (!dm.r.is_zero()) {
        bool round_up_mag = false;
        if (mode == RoundingMode::Floor) {
            // Mathematical floor: round toward -inf (so negative non-zero remainder increases magnitude)
            round_up_mag = neg;
        } else if (mode == RoundingMode::Ceil) {
            // Mathematical ceil: round toward +inf
            round_up_mag = !neg;
        } else {
            // HalfUp away from zero
            const U256 half = u256_sub_mod(denom, u256_shr1(denom));
            round_up_mag = U256::compare(dm.r, half) >= 0;
        }
        if (round_up_mag) dm.q = U256::add_checked(dm.q, U256::one());
    }
    return i128_from_sign_mag(neg, dm.q);
}

double down1(double x) {
    if (!std::isfinite(x)) return x;
    return std::nextafter(x, -std::numeric_limits<double>::infinity());
}

double up1(double x) {
    if (!std::isfinite(x)) return x;
    return std::nextafter(x, std::numeric_limits<double>::infinity());
}

} // namespace

int U256::compare(const U256& a, const U256& b) {
    for (int i = 3; i >= 0; --i) {
        if (a.w[i] < b.w[i]) return -1;
        if (a.w[i] > b.w[i]) return 1;
    }
    return 0;
}

U256 U256::add_checked(const U256& a, const U256& b) {
    U256 out;
    bool carry = false;
    for (int i = 0; i < 4; ++i) carry = add_carry(a.w[i], b.w[i], carry, out.w[i]);
    if (carry) throw Error("fixed.overflow", "U256 addition overflow");
    return out;
}

U256 U256::sub_checked(const U256& a, const U256& b) {
    U256 out;
    bool borrow = false;
    for (int i = 0; i < 4; ++i) borrow = sub_borrow(a.w[i], b.w[i], borrow, out.w[i]);
    if (borrow) throw Error("fixed.underflow", "U256 subtraction underflow");
    return out;
}

U256 U256::mul_checked(const U256& a, const U256& b) {
    const auto p = mul256x256(a, b);
    if ((p[4] | p[5] | p[6] | p[7]) != 0) {
        throw Error("fixed.overflow", "U256 multiplication overflow");
    }
    return U256(p[0], p[1], p[2], p[3]);
}

U256 U256::div_checked(const U256& a, const U256& b, RoundingMode mode) {
    const auto dm = div256_by_256(a, b);
    if (mode == RoundingMode::Floor || dm.r.is_zero()) return dm.q;
    if (mode == RoundingMode::Ceil) return add_checked(dm.q, U256::one());
    const U256 half = u256_sub_mod(b, u256_shr1(b));
    return compare(dm.r, half) >= 0 ? add_checked(dm.q, U256::one()) : dm.q;
}

U256 U256::mod_checked(const U256& a, const U256& b) {
    return div256_by_256(a, b).r;
}

U256 U256::mul_div_floor(const U256& a, const U256& b, const U256& denom) {
    const auto prod = mul256x256(a, b);
    return div512_by_256(prod, denom).q;
}

U256 U256::mul_div_ceil(const U256& a, const U256& b, const U256& denom) {
    const auto prod = mul256x256(a, b);
    const auto dm = div512_by_256(prod, denom);
    return dm.r.is_zero() ? dm.q : add_checked(dm.q, U256::one());
}

U256 U256::mul_div_half_up(const U256& a, const U256& b, const U256& denom) {
    const auto prod = mul256x256(a, b);
    const auto dm = div512_by_256(prod, denom);
    const U256 half = u256_sub_mod(denom, u256_shr1(denom));
    return compare(dm.r, half) >= 0 ? add_checked(dm.q, U256::one()) : dm.q;
}

U256 U256::mul_div(const U256& a, const U256& b, const U256& denom, RoundingMode mode) {
    switch (mode) {
    case RoundingMode::Floor: return mul_div_floor(a, b, denom);
    case RoundingMode::Ceil: return mul_div_ceil(a, b, denom);
    case RoundingMode::HalfUp: return mul_div_half_up(a, b, denom);
    }
    return mul_div_floor(a, b, denom);
}

U256 U256::wad_mul(const U256& a, const U256& b, RoundingMode mode) {
    return mul_div(a, b, wad(), mode);
}

U256 U256::wad_div(const U256& a, const U256& b, RoundingMode mode) {
    return mul_div(a, wad(), b, mode);
}

U256 U256::ray_mul(const U256& a, const U256& b, RoundingMode mode) {
    return mul_div(a, b, ray(), mode);
}

U256 U256::ray_div(const U256& a, const U256& b, RoundingMode mode) {
    return mul_div(a, ray(), b, mode);
}

U256 U256::q64_96_mul(const U256& a, const U256& b, RoundingMode mode) {
    return mul_div(a, b, q96(), mode);
}

U256 U256::q64_96_div(const U256& a, const U256& b, RoundingMode mode) {
    return mul_div(a, q96(), b, mode);
}

U256 U256::q64_96_sqrt(const U256& x, RoundingMode mode) {
    // Exact integer square root of N = x * 2^96 (< 2^352), yielding result < 2^176.
    // Restoring binary square root processes 176 two-bit groups of N from MSB to LSB.
    // For k in [48..175], bits (2k+1, 2k) of (x << 96) are bits (2k-95, 2k-96) of x.
    // For k in [0..47], bits (2k+1, 2k) of (x << 96) are 0.
    U256 res = U256::zero();
    U256 rem = U256::zero();
    for (int k = 175; k >= 0; --k) {
        std::uint64_t b2 = 0ULL;
        if (k >= 48) {
            const int bit_pos = 2 * k - 96;
            b2 = (x.w[bit_pos / 64] >> (bit_pos % 64)) & 3ULL;
        }
        rem = u256_shl2(rem);
        rem.w[0] |= b2;

        U256 trial = u256_shl2(res);
        trial.w[0] |= 1ULL;

        res = u256_shl1(res);
        if (compare(rem, trial) >= 0) {
            rem = u256_sub_mod(rem, trial);
            res.w[0] |= 1ULL;
        }
    }
    if (mode == RoundingMode::Floor || rem.is_zero()) {
        return res;
    }
    if (mode == RoundingMode::Ceil) {
        return add_checked(res, U256::one());
    }
    // HalfUp: sqrt(N) >= res + 0.5  <=>  N >= res^2 + res + 1  <=>  rem > res
    return compare(rem, res) > 0 ? add_checked(res, U256::one()) : res;
}

U256 U256::from_dec(std::string_view s) {
    if (s.empty()) throw Error("fixed.parse", "empty U256 decimal string");
    U256 acc = U256::zero();
    const U256 ten(10);
    for (char c : s) {
        if (c == '_') continue;
        if (c < '0' || c > '9') throw Error("fixed.parse", "invalid digit in U256");
        acc = add_checked(mul_checked(acc, ten), U256(static_cast<std::uint64_t>(c - '0')));
    }
    return acc;
}

std::string U256::to_dec() const {
    if (is_zero()) return "0";
    U256 tmp = *this;
    std::string rev;
    while (!tmp.is_zero()) {
        std::uint32_t chunk = u256_div_u32_inplace(tmp, 1000000000u);
        if (tmp.is_zero()) {
            while (chunk > 0) {
                rev.push_back(static_cast<char>('0' + (chunk % 10)));
                chunk /= 10;
            }
        } else {
            for (int k = 0; k < 9; ++k) {
                rev.push_back(static_cast<char>('0' + (chunk % 10)));
                chunk /= 10;
            }
        }
    }
    std::reverse(rev.begin(), rev.end());
    return rev;
}

double U256::to_double() const {
    constexpr double kTwo64 = 18446744073709551616.0;
    return (((static_cast<double>(w[3]) * kTwo64 + static_cast<double>(w[2])) * kTwo64 +
             static_cast<double>(w[1])) * kTwo64 + static_cast<double>(w[0]));
}

// --- I128 ---

int I128::compare(const I128& a, const I128& b) {
    if (a.hi < b.hi) return -1;
    if (a.hi > b.hi) return 1;
    if (a.lo < b.lo) return -1;
    if (a.lo > b.lo) return 1;
    return 0;
}

I128 I128::neg_checked(const I128& a) {
    if (a == min_value()) throw Error("fixed.overflow", "negation overflow on I128::min");
    bool neg = false;
    U256 mag;
    i128_to_sign_mag(a, neg, mag);
    return i128_from_sign_mag(!neg, mag);
}

I128 I128::add_checked(const I128& a, const I128& b) {
    std::uint64_t lo = 0;
    bool c = add_carry(a.lo, b.lo, false, lo);
    const std::uint64_t a_hi = static_cast<std::uint64_t>(a.hi);
    const std::uint64_t b_hi = static_cast<std::uint64_t>(b.hi);
    std::uint64_t hi_u = 0;
    add_carry(a_hi, b_hi, c, hi_u);
    const std::int64_t hi = static_cast<std::int64_t>(hi_u);
    const bool same_sign = (a.hi < 0) == (b.hi < 0);
    if (same_sign && ((hi < 0) != (a.hi < 0))) {
        throw Error("fixed.overflow", "I128 addition overflow");
    }
    return I128(hi, lo);
}

I128 I128::sub_checked(const I128& a, const I128& b) {
    std::uint64_t lo = 0;
    bool borrow = sub_borrow(a.lo, b.lo, false, lo);
    const std::uint64_t a_hi = static_cast<std::uint64_t>(a.hi);
    const std::uint64_t b_hi = static_cast<std::uint64_t>(b.hi);
    std::uint64_t hi_u = 0;
    sub_borrow(a_hi, b_hi, borrow, hi_u);
    const std::int64_t hi = static_cast<std::int64_t>(hi_u);
    const bool diff_sign = (a.hi < 0) != (b.hi < 0);
    if (diff_sign && ((hi < 0) != (a.hi < 0))) {
        throw Error("fixed.overflow", "I128 subtraction overflow");
    }
    return I128(hi, lo);
}

I128 I128::mul_checked(const I128& a, const I128& b) {
    bool neg_a = false, neg_b = false;
    U256 mag_a, mag_b;
    i128_to_sign_mag(a, neg_a, mag_a);
    i128_to_sign_mag(b, neg_b, mag_b);
    const U256 prod = U256::mul_checked(mag_a, mag_b);
    return i128_from_sign_mag(neg_a != neg_b, prod);
}

I128 I128::div_checked(const I128& a, const I128& b, RoundingMode mode) {
    if (b.is_zero()) throw Error("fixed.div_zero", "division by zero in I128");
    bool neg_a = false, neg_b = false;
    U256 mag_a, mag_b;
    i128_to_sign_mag(a, neg_a, mag_a);
    i128_to_sign_mag(b, neg_b, mag_b);
    const bool neg = neg_a != neg_b;
    auto dm = div256_by_256(mag_a, mag_b);
    if (!dm.r.is_zero()) {
        bool round_up_mag = false;
        if (mode == RoundingMode::Floor) round_up_mag = neg;
        else if (mode == RoundingMode::Ceil) round_up_mag = !neg;
        else {
            const U256 half = u256_sub_mod(mag_b, u256_shr1(mag_b));
            round_up_mag = U256::compare(dm.r, half) >= 0;
        }
        if (round_up_mag) dm.q = U256::add_checked(dm.q, U256::one());
    }
    return i128_from_sign_mag(neg, dm.q);
}

I128 I128::wad_mul(const I128& a, const I128& b, RoundingMode mode) {
    return i128_mul_div_signed(a, b, U256::wad(), mode);
}

I128 I128::wad_div(const I128& a, const I128& b, RoundingMode mode) {
    if (b.is_zero()) throw Error("fixed.div_zero", "division by zero in I128::wad_div");
    bool neg_b = false;
    U256 mag_b;
    i128_to_sign_mag(b, neg_b, mag_b);
    I128 num = neg_b ? neg_checked(a) : a;
    return i128_mul_div_signed(num, I128::wad(), mag_b, mode);
}

I128 I128::ray_mul(const I128& a, const I128& b, RoundingMode mode) {
    return i128_mul_div_signed(a, b, U256::ray(), mode);
}

I128 I128::ray_div(const I128& a, const I128& b, RoundingMode mode) {
    if (b.is_zero()) throw Error("fixed.div_zero", "division by zero in I128::ray_div");
    bool neg_b = false;
    U256 mag_b;
    i128_to_sign_mag(b, neg_b, mag_b);
    I128 num = neg_b ? neg_checked(a) : a;
    return i128_mul_div_signed(num, I128::ray(), mag_b, mode);
}

I128 I128::from_dec(std::string_view s) {
    if (s.empty()) throw Error("fixed.parse", "empty I128 decimal string");
    bool neg = false;
    if (s.front() == '-') {
        neg = true;
        s.remove_prefix(1);
    } else if (s.front() == '+') {
        s.remove_prefix(1);
    }
    const U256 mag = U256::from_dec(s);
    return i128_from_sign_mag(neg, mag);
}

std::string I128::to_dec() const {
    if (is_zero()) return "0";
    bool neg = false;
    U256 mag;
    i128_to_sign_mag(*this, neg, mag);
    return (neg ? "-" : "") + mag.to_dec();
}

double I128::to_double() const {
    bool neg = false;
    U256 mag;
    i128_to_sign_mag(*this, neg, mag);
    const double v = mag.to_double();
    return neg ? -v : v;
}

// --- IntervalF64 ---

IntervalF64 IntervalF64::add(const IntervalF64& a, const IntervalF64& b) {
    return IntervalF64(down1(a.lo + b.lo), up1(a.hi + b.hi));
}

IntervalF64 IntervalF64::sub(const IntervalF64& a, const IntervalF64& b) {
    return IntervalF64(down1(a.lo - b.hi), up1(a.hi - b.lo));
}

IntervalF64 IntervalF64::mul(const IntervalF64& a, const IntervalF64& b) {
    const double p0 = a.lo * b.lo;
    const double p1 = a.lo * b.hi;
    const double p2 = a.hi * b.lo;
    const double p3 = a.hi * b.hi;
    const double lo = std::min(std::min(p0, p1), std::min(p2, p3));
    const double hi = std::max(std::max(p0, p1), std::max(p2, p3));
    return IntervalF64(down1(lo), up1(hi));
}

IntervalF64 IntervalF64::div(const IntervalF64& a, const IntervalF64& b) {
    if (b.lo <= 0.0 && b.hi >= 0.0) {
        return IntervalF64(-std::numeric_limits<double>::infinity(),
                           std::numeric_limits<double>::infinity());
    }
    const double p0 = a.lo / b.lo;
    const double p1 = a.lo / b.hi;
    const double p2 = a.hi / b.lo;
    const double p3 = a.hi / b.hi;
    const double lo = std::min(std::min(p0, p1), std::min(p2, p3));
    const double hi = std::max(std::max(p0, p1), std::max(p2, p3));
    return IntervalF64(down1(lo), up1(hi));
}

IntervalF64 IntervalF64::neg(const IntervalF64& a) { return IntervalF64(-a.hi, -a.lo); }

IntervalF64 IntervalF64::abs_iv(const IntervalF64& a) {
    if (a.lo >= 0.0) return a;
    if (a.hi <= 0.0) return IntervalF64(-a.hi, -a.lo);
    return IntervalF64(0.0, std::max(-a.lo, a.hi));
}

IntervalF64 IntervalF64::sqrt_iv(const IntervalF64& a) {
    if (a.hi < 0.0) {
        return IntervalF64(std::numeric_limits<double>::quiet_NaN(),
                           std::numeric_limits<double>::quiet_NaN());
    }
    const double lo = a.lo <= 0.0 ? 0.0 : std::max(0.0, down1(std::sqrt(a.lo)));
    const double hi = up1(std::sqrt(a.hi));
    return IntervalF64(lo, hi);
}

IntervalF64 IntervalF64::exp_iv(const IntervalF64& a) {
    // chora::math::exp has <= 2 ULP error; pad by 4 ULPs conservatively.
    double lo = chora::math::exp(a.lo);
    double hi = chora::math::exp(a.hi);
    for (int i = 0; i < 4; ++i) {
        lo = down1(lo);
        hi = up1(hi);
    }
    return IntervalF64(lo < 0.0 ? 0.0 : lo, hi);
}

IntervalF64 IntervalF64::log_iv(const IntervalF64& a) {
    if (a.hi <= 0.0) {
        return IntervalF64(std::numeric_limits<double>::quiet_NaN(),
                           std::numeric_limits<double>::quiet_NaN());
    }
    double lo = a.lo <= 0.0 ? -std::numeric_limits<double>::infinity() : chora::math::log(a.lo);
    double hi = chora::math::log(a.hi);
    for (int i = 0; i < 4; ++i) {
        if (std::isfinite(lo)) lo = down1(lo);
        hi = up1(hi);
    }
    return IntervalF64(lo, hi);
}

IntervalF64 IntervalF64::min_iv(const IntervalF64& a, const IntervalF64& b) {
    return IntervalF64(std::min(a.lo, b.lo), std::min(a.hi, b.hi));
}

IntervalF64 IntervalF64::max_iv(const IntervalF64& a, const IntervalF64& b) {
    return IntervalF64(std::max(a.lo, b.lo), std::max(a.hi, b.hi));
}

IntervalF64 IntervalF64::pow_int(const IntervalF64& a, int n) {
    if (n == 0) return IntervalF64(1.0, 1.0);
    if (n < 0) return div(IntervalF64(1.0, 1.0), pow_int(a, -n));
    IntervalF64 acc(1.0, 1.0);
    IntervalF64 base = a;
    if ((n & 1) == 0 && a.lo < 0.0 && a.hi > 0.0) {
        // Even power crossing zero has exact minimum 0.0
        double m = std::max(-a.lo, a.hi);
        IntervalF64 pos(0.0, m);
        return pow_int(pos, n);
    }
    while (n > 0) {
        if (n & 1) acc = mul(acc, base);
        n >>= 1;
        if (n > 0) base = mul(base, base);
    }
    return acc;
}

} // namespace chora::core
