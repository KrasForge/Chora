#include "chora/core/math.h"
#include "chora/core/rng.h"
#include "check.h"

#include <algorithm>

using namespace chora;

namespace {
double ulps(double got, double want) {
    if (got == want) return 0;
    const double next = std::nextafter(std::fabs(want), INFINITY) - std::fabs(want);
    return std::fabs(got - want) / next;
}
template <typename F, typename G>
double worst(F mine, G theirs, double lo, double hi, std::uint64_t stream) {
    double most = 0;
    for (std::uint64_t i = 0; i < 200000; ++i) {
        const double x = lo + (hi - lo) * Rng(1, stream, i, 0).uniform();
        most = std::max(most, ulps(mine(x), theirs(x)));
    }
    return most;
}
} // namespace

int main() {
    const auto small = [](double most, double limit, const char* name) {
        std::printf("%s: %.2f\n", name, most);
        return most <= limit;
    };
    // The C library is itself off by up to one unit in the last place.
    CHECK(small(worst([](double x) { return math::exp(x); }, [](double x) { return std::exp(x); }, -700, 700, 1), 2, "exp"));
    CHECK(small(worst([](double x) { return math::exp(x); }, [](double x) { return std::exp(x); }, -1, 1, 2), 2, "exp near 0"));
    CHECK(small(worst([](double x) { return math::log(x); }, [](double x) { return std::log(x); }, 1e-9, 10, 3), 2, "log"));
    CHECK(small(worst([](double x) { return math::log(x); }, [](double x) { return std::log(x); }, 1, 1e300, 4), 2, "log, large"));
    CHECK(small(worst([](double x) { return math::tanh(x); }, [](double x) { return std::tanh(x); }, -25, 25, 5), 4, "tanh"));
    CHECK(small(worst([](double x) { return math::tanh(x); }, [](double x) { return std::tanh(x); }, -0.7, 0.7, 6), 4, "tanh near 0"));
    CHECK(small(worst([](double x) { return math::pow(x, 1.7); }, [](double x) { return std::pow(x, 1.7); }, 0.1, 100, 7), 2 + 2 * 1.7 * std::log(100.0), "pow 1.7"));
    double most = 0;
    for (int i = -200000; i <= 200000; ++i) {
        const double x = i * 0.0123;
        most = std::max({most, std::fabs(math::sin(x) - std::sin(x)), std::fabs(math::cos(x) - std::cos(x))});
    }
    for (int i = -200000; i <= 200000; ++i) {
        const double x = i * 4.9999;
        most = std::max({most, std::fabs(math::sin(x) - std::sin(x)), std::fabs(math::cos(x) - std::cos(x))});
    }
    CHECK(most < 1e-15);

    const double inf = INFINITY;
    for (double x : {1.1e6, -1.1e6, 1.2e20, 1e300, inf, -inf, std::nan("")}) CHECK(std::isnan(math::sin(x)) && std::isnan(math::cos(x)));
    CHECK(!std::isnan(math::sin(1e6)) && !std::isnan(math::cos(-1e6)));
    CHECK(math::exp(0) == 1 && math::exp(-800) == 0 && math::exp(800) == inf && math::exp(-740) > 0);
    CHECK(ulps(math::exp(709.7), std::exp(709.7)) < 2 && math::exp(-inf) == 0);
    CHECK(math::log(1) == 0 && math::log(0) == -inf && math::log(-1) != math::log(-1) && math::log(inf) == inf);
    CHECK(ulps(math::log(5e-324), std::log(5e-324)) < 2);
    CHECK(math::pow(2, 10) == 1024 && math::pow(2, -2) == 0.25 && math::pow(-3, 3) == -27 && math::pow(0, 0.5) == 0);
    CHECK(math::tanh(30) == 1 && math::tanh(-30) == -1 && math::tanh(0) == 0);

    CHECK(xxh64("", 0) == 0xEF46DB3751D8E999ull && xxh64("abc", 3) == 0x44BC2CF5AD770999ull);
    const std::string text = "Nobody inspects the spammish repetition";
    CHECK(xxh64(text.data(), text.size()) == 0xFBCEA83C8A378BF1ull);

    // Moments of the generators, each within five standard errors.
    const int n = 200000;
    double u = 0, m = 0, v = 0, p = 0, pv = 0, q = 0;
    for (int i = 0; i < n; ++i) {
        Rng r(42, streamId("moments"), static_cast<std::uint64_t>(i), 7);
        const double a = r.uniform(), z = r.normal(), k = r.poisson(3.5), big = r.poisson(40);
        CHECK(a > 0 && a < 1);
        u += a;
        m += z;
        v += z * z;
        p += k;
        pv += (k - 3.5) * (k - 3.5);
        q += big;
    }
    CHECK(std::fabs(u / n - 0.5) < 5 * 0.2887 / std::sqrt(n));
    CHECK(std::fabs(m / n) < 5 / std::sqrt(n) && std::fabs(v / n - 1) < 5 * std::sqrt(2.0 / n));
    CHECK(std::fabs(p / n - 3.5) < 5 * std::sqrt(3.5 / n) && std::fabs(pv / n - 3.5) < 0.12);
    CHECK(std::fabs(q / n - 40) < 5 * std::sqrt(40.0 / n));
    CHECK(Rng(1, 2, 3, 4).next() == Rng(1, 2, 3, 4).next() && Rng(1, 2, 3, 4).next() != Rng(1, 2, 4, 3).next());
    return finish("math");
}
