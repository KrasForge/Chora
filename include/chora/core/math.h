#pragma once

// Trigonometry from + - * / only, so results do not depend on the C library. IEEE-754 requires those
// operations and sqrt to be correctly rounded; libm functions such as sin and atan2 are not.
// Coefficients are the fdlibm kernels (Sun Microsystems, freely redistributable).

#include <cmath>
#include <cstdint>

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
// Cody-Waite reduction; accurate for the |x| < 1e5 range used here.
inline int reduce(double x, double& r) {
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

} // namespace chora::math
