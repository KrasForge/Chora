#pragma once

// Elementary functions from + - * / sqrt and floor only, so results do not depend on the C library.
// IEEE-754 requires those operations to be correctly rounded; libm's exp, log or sin are not.
// Coefficients are from fdlibm (Sun Microsystems, freely redistributable) and Cephes (tanh).
//
//   function   range used              largest error found by tests/unit/test_math.cpp, in units in the last place
//   exp        all, 0 below -745       2
//   log        x > 0                   2
//   sin, cos   |x| < 1e6               2 (absolute error below 1e-15 near zeros)
//   tanh       all                     4
//   pow        x > 0                   at most 2 + 2 |y log x|, because exp magnifies the rounding of y log x; whole y up to 64 by multiplication
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

#if defined(__FAST_MATH__) || defined(_M_FP_FAST)
#error "Chora must not be built with fast-math: it breaks CHORA-INV-01"
#endif

namespace chora::math {

inline constexpr double kPi = 3.14159265358979323846;
inline constexpr double kDegToRad = kPi / 180.0;

namespace detail {
inline double kSin(double x) {
    const double z = x * x;
    const double r = 8.33333333332248946124e-03 +
                     z * (-1.98412698298579493134e-04 +
                          z * (2.75573137070700676789e-06 +
                               z * (-2.50507602534068634195e-08 + z * 1.58969099521155010221e-10)));
    return x + z * x * (-1.66666666666666324348e-01 + z * r);
}
inline double kCos(double x) {
    const double z = x * x;
    const double r = z * (4.16666666666666019037e-02 +
                          z * (-1.38888888888741095749e-03 +
                               z * (2.48015872894767294178e-05 +
                                    z * (-2.75573143513906633035e-07 +
                                         z * (2.08757232129817482790e-09 + z * -1.13596475577881948265e-11)))));
    return 1.0 - (0.5 * z - z * r);
}
// Cody-Waite reduction, exact in its first step for |x| < 1.6e6. Larger angles would lose their accuracy, and
// from 2^63 on the quadrant would differ between processors, so sin and cos answer NaN beyond kMaxAngle.
inline constexpr double kMaxAngle = 1e6;
inline int reduce(double x, double& r) {
    if (!(x >= -kMaxAngle && x <= kMaxAngle)) {
        r = std::numeric_limits<double>::quiet_NaN();
        return 0;
    }
    const double n = std::floor(x * (2.0 / kPi) + 0.5);
    r = (x - n * 1.57079632673412561417e+00) - n * 6.07710050650619224932e-11;
    return static_cast<int>(static_cast<std::int64_t>(n) & 3);
}
} // namespace detail

inline double sin(double x) {
    double r;
    switch (detail::reduce(x, r)) {
    case 0: return detail::kSin(r);
    case 1: return detail::kCos(r);
    case 2: return -detail::kSin(r);
    default: return -detail::kCos(r);
    }
}
inline double cos(double x) {
    double r;
    switch (detail::reduce(x, r)) {
    case 0: return detail::kCos(r);
    case 1: return -detail::kSin(r);
    case 2: return -detail::kCos(r);
    default: return detail::kSin(r);
    }
}

inline double atan(double x) {
    const bool neg = x < 0.0;
    double a = neg ? -x : x;
    double hi = 0.0, lo = 0.0;
    if (a >= 2.4375) {
        a = -1.0 / a;
        hi = 1.57079632679489655800e+00;
        lo = 6.12323399573676603587e-17;
    } else if (a >= 1.1875) {
        a = (a - 1.5) / (1.0 + 1.5 * a);
        hi = 9.82793723247329054082e-01;
        lo = 1.39033110312309984516e-17;
    } else if (a >= 0.6875) {
        a = (a - 1.0) / (a + 1.0);
        hi = 7.85398163397448278999e-01;
        lo = 3.06161699786838301793e-17;
    } else if (a >= 0.4375) {
        a = (2.0 * a - 1.0) / (2.0 + a);
        hi = 4.63647609000806093515e-01;
        lo = 2.26987774529616870924e-17;
    }
    static constexpr double c[11] = {
        3.33333333333329318027e-01, -1.99999999998764832476e-01, 1.42857142725034663711e-01,
        -1.11111104054623557880e-01, 9.09088713343650656196e-02, -7.69187620504482999495e-02,
        6.66107313738753120669e-02, -5.83357013379057348645e-02, 4.97687799461593236017e-02,
        -3.65315727442169155270e-02, 1.62858201153657823623e-02};
    const double z = a * a;
    double s = 0.0;
    for (int i = 10; i >= 0; --i) s = c[i] + z * s;
    const double out = hi - ((a * z * s - lo) - a);
    return neg ? -out : out;
}

inline double atan2(double y, double x) {
    if (x > 0.0) return atan(y / x);
    if (x < 0.0) return y >= 0.0 ? atan(y / x) + kPi : atan(y / x) - kPi;
    return y > 0.0 ? kPi / 2 : (y < 0.0 ? -kPi / 2 : 0.0);
}

namespace detail {
inline double scale(double x, int k) { // x * 2^k for a normal x near 1
    if (k > 1023) return x * 8.98846567431157953865e+307 * (k > 1024 ? std::numeric_limits<double>::infinity() : 2.0);
    if (k < -1021) {
        const std::uint64_t tiny = static_cast<std::uint64_t>(k + 1000 + 1023) << 52;
        double f;
        std::memcpy(&f, &tiny, 8);
        return x * f * 9.33263618503218878990e-302; // 2^-1000
    }
    const std::uint64_t bits = static_cast<std::uint64_t>(k + 1023) << 52;
    double f;
    std::memcpy(&f, &bits, 8);
    return x * f;
}
} // namespace detail

inline double exp(double x) {
    if (!(x == x)) return x;
    if (x > 709.782712893383973096) return std::numeric_limits<double>::infinity();
    if (x < -745.13321910194110842) return 0.0;
    const double n = std::floor(x * 1.44269504088896338700e+00 + 0.5);
    const double hi = x - n * 6.93147180369123816490e-01, lo = n * 1.90821492927058770002e-10;
    const double r = hi - lo, t = r * r;
    const double c = r - t * (1.66666666666666019037e-01 +
                              t * (-2.77777777770155933842e-03 +
                                   t * (6.61375632143793436117e-05 +
                                        t * (-1.65339022054652515390e-06 + t * 4.13813679705723846039e-08))));
    return detail::scale(1.0 - ((lo - (r * c) / (2.0 - c)) - hi), static_cast<int>(n));
}

inline double log(double x) {
    if (!(x == x) || x < 0.0) return std::numeric_limits<double>::quiet_NaN();
    if (x == 0.0) return -std::numeric_limits<double>::infinity();
    if (x > std::numeric_limits<double>::max()) return x;
    int k = 0;
    if (x < 2.2250738585072014e-308) {
        x *= 18014398509481984.0; // 2^54
        k = -54;
    }
    std::uint64_t bits;
    std::memcpy(&bits, &x, 8);
    k += static_cast<int>(bits >> 52) - 1023;
    bits = (bits & 0xfffffffffffffull) | 0x3ff0000000000000ull;
    std::memcpy(&x, &bits, 8);
    if (x > 1.41421356237309514547) {
        x *= 0.5;
        ++k;
    }
    const double f = x - 1.0, s = f / (2.0 + f), z = s * s, dk = k;
    const double r = z * (6.666666666666735130e-01 +
                          z * (3.999999999940941908e-01 +
                               z * (2.857142874366239149e-01 +
                                    z * (2.222219843214978396e-01 +
                                         z * (1.818357216161805012e-01 +
                                              z * (1.531383769920937332e-01 + z * 1.479819860511658591e-01))))));
    const double half = 0.5 * f * f;
    return dk * 6.93147180369123816490e-01 - ((half - (s * (half + r) + dk * 1.90821492927058770002e-10)) - f);
}

inline double tanh(double x) {
    const double a = x < 0.0 ? -x : x;
    if (a < 0.625) {
        const double z = x * x;
        const double p = (-9.64399179425052238628e-1 * z - 9.92877231001918586564e1) * z - 1.61468768441708447952e3;
        const double q = ((z + 1.12811678491632931402e2) * z + 2.23548839060100448583e3) * z + 4.84406305325125486048e3;
        return x + x * z * (p / q);
    }
    if (a > 22.0) return x < 0.0 ? -1.0 : 1.0;
    const double r = 1.0 - 2.0 / (exp(2.0 * a) + 1.0);
    return x < 0.0 ? -r : r;
}

inline double pow(double x, double y) {
    if (y == std::floor(y) && y >= -64.0 && y <= 64.0) {
        int n = static_cast<int>(y < 0.0 ? -y : y);
        double out = 1.0;
        for (double b = x; n; n >>= 1, b *= b)
            if (n & 1) out *= b;
        return y < 0.0 ? 1.0 / out : out;
    }
    if (x == 0.0) return y > 0.0 ? 0.0 : std::numeric_limits<double>::infinity();
    return exp(y * log(x)); // NaN for negative x
}

} // namespace chora::math
