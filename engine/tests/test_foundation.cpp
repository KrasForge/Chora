// SHA-256 vectors, deterministic trigonometry, exact predicates and the CRS/scale guard (CHORA-INV-01).
#include "Check.h"
#include "common/Sha256.h"
#include "core/sim/Simulation.h"
#include "crs/Crs.h"

using namespace chora;

int main() {
    CHECK(sha256Hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(sha256Hex(std::string(1000000, 'a')) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");

    double worst = 0.0;
    for (int i = -200000; i <= 200000; ++i) {
        const double x = i * 1.7e-4;
        worst = std::max({worst, std::fabs(det::sin(x) - std::sin(x)), std::fabs(det::cos(x) - std::cos(x)),
                          std::fabs(det::atan(x) - std::atan(x)), std::fabs(det::atan2(x, 0.3) - std::atan2(x, 0.3)),
                          std::fabs(det::atan2(0.3, -x) - std::atan2(0.3, -x))});
    }
    CHECK(worst < 1e-15);

    // 128-bit products, checked modulo a prime so no wide type is needed.
    IKore::sim::DeterministicRng rng(7);
    for (int i = 0; i < 20000; ++i) {
        const auto pick = [&] { return P2{rng.nextInt(-200000000, 200000000), rng.nextInt(-200000000, 200000000)}; };
        const P2 a = pick(), b = pick(), c = pick(), d = pick();
        if (orient(a, b, c) <= 0) continue;
        const int s = inCircle(a, b, c, d);
        CHECK(s == inCircle(b, c, a, d));
        CHECK(inCircle(a, b, c, a) == 0);
        const D2 ra = raw(a) - raw(d), rb = raw(b) - raw(d), rc = raw(c) - raw(d);
        const double approx = dot(ra, ra) * cross(rb, rc) + dot(rb, rb) * cross(rc, ra) + dot(rc, rc) * cross(ra, rb);
        if (std::fabs(approx) > 1e22) CHECK((approx > 0) == (s > 0));
    }
    CHECK(inCircle({0, 0}, {100000000, 0}, {100000000, 100000000}, {0, 100000000}) == 0);
    CHECK(inCircle({0, 0}, {100000000, 0}, {100000000, 100000000}, {1, 99999999}) == 1);

    using namespace crs;
    const Enu enu({52.52, 13.405, 34.0});
    const Vec3d north = enu.forward({52.521, 13.405, 34.0});
    CHECK(std::fabs(north.y - 111.27) < 0.05 && std::fabs(north.x) < 1e-6);
    const Geodetic back = enu.inverse({1234.5, -987.25, 12.0});
    const Vec3d round = enu.forward(back);
    CHECK(std::fabs(round.x - 1234.5) < 1e-6 && std::fabs(round.y + 987.25) < 1e-6 && std::fabs(round.z - 12.0) < 1e-6);
    const Vec3d equator = toEcef({0, 0, 0});
    CHECK(equator.x == kA && equator.y == 0.0 && equator.z == 0.0);
    CHECK(std::fabs(toEcef({90, 0, 0}).z - 6356752.314245) < 1e-6);

    CHECK(rejection([] { classify(""); }) == "crs.unanchored");
    CHECK(rejection([] { classify("EPSG:3857"); }) == "crs.unsupported");
    CHECK(rejection([] { classify("EPSG:99999"); }) == "crs.unsupported");
    CHECK(classify("EPSG:4326") == Kind::Geographic && classify("EPSG:32633") == Kind::ProjectedMetric);
    const std::vector<D2> degrees{{13.40, 52.51}, {13.41, 52.52}};
    CHECK(rejection([&] { requirePlausible(Kind::ProjectedMetric, degrees); }) == "crs.degrees_as_metres");
    CHECK(rejection([&] { requirePlausible(Kind::LocalEnu, degrees); }) == "crs.degrees_as_metres");
    CHECK(rejection([&] { requirePlausible(Kind::Geographic, {{391000, 5820000}}); }) == "crs.metres_as_degrees");
    CHECK(rejection([&] { requirePlausible(Kind::Geographic, degrees); }).empty());
    CHECK(rejection([] { requirePlausible(Kind::LocalEnu, {{std::nan(""), 0}}); }) == "crs.not_finite");
    CHECK(rejection([] { metresPerDrawingUnit({{1, 1}, {1, 1}, 5.0}); }) == "scale.unanchored");
    CHECK(rejection([] { metresPerDrawingUnit({{0, 0}, {10, 0}, 0.0}); }) == "scale.unanchored");
    CHECK(metresPerDrawingUnit({{0, 0}, {200, 0}, 10.0}) == 0.05);
    return finish("foundation");
}
