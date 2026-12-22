#pragma once

#include "common/DetMath.h"
#include "common/Error.h"
#include "common/Geometry.h"

#include <cmath>
#include <string>
#include <vector>

// CHORA-INV-01: nothing enters a scene without an explicit coordinate system and scale.
namespace chora::crs {

struct Vec3d {
    double x = 0, y = 0, z = 0;
};
struct Geodetic {
    double latDeg = 0, lonDeg = 0, height = 0;
};

inline constexpr double kA = 6378137.0;
inline constexpr double kF = 1.0 / 298.257223563;
inline constexpr double kE2 = kF * (2.0 - kF);

inline Vec3d toEcef(const Geodetic& g) {
    const double sp = det::sin(g.latDeg * det::kDegToRad), cp = det::cos(g.latDeg * det::kDegToRad);
    const double sl = det::sin(g.lonDeg * det::kDegToRad), cl = det::cos(g.lonDeg * det::kDegToRad);
    const double n = kA / std::sqrt(1.0 - kE2 * sp * sp);
    return {(n + g.height) * cp * cl, (n + g.height) * cp * sl, (n * (1.0 - kE2) + g.height) * sp};
}

inline Geodetic fromEcef(const Vec3d& e) {
    const double p = std::sqrt(e.x * e.x + e.y * e.y);
    double lat = det::atan2(e.z, p * (1.0 - kE2));
    double h = 0.0;
    // Fixed iteration count: converges below 1e-12 rad for terrestrial heights.
    for (int i = 0; i < 8; ++i) {
        const double s = det::sin(lat), c = det::cos(lat);
        const double n = kA / std::sqrt(1.0 - kE2 * s * s);
        h = c > 0.1 ? p / c - n : e.z / s - n * (1.0 - kE2);
        lat = det::atan2(e.z, p * (1.0 - kE2 * n / (n + h)));
    }
    return {lat / det::kDegToRad, det::atan2(e.y, e.x) / det::kDegToRad, h};
}

inline void requireGeodetic(const Geodetic& g) {
    if (!(g.latDeg >= -90.0 && g.latDeg <= 90.0 && g.lonDeg >= -180.0 && g.lonDeg <= 180.0 &&
          g.height >= -12000.0 && g.height <= 100000.0))
        throw Error("crs.out_of_range", "latitude, longitude or height is outside the WGS84 range");
}

// Local tangent plane: x east, y north, z up, metres.
class Enu {
public:
    explicit Enu(const Geodetic& origin) : origin_(origin) {
        requireGeodetic(origin);
        ecef_ = toEcef(origin);
        sp_ = det::sin(origin.latDeg * det::kDegToRad);
        cp_ = det::cos(origin.latDeg * det::kDegToRad);
        sl_ = det::sin(origin.lonDeg * det::kDegToRad);
        cl_ = det::cos(origin.lonDeg * det::kDegToRad);
    }
    Vec3d forward(const Geodetic& g) const {
        requireGeodetic(g);
        const Vec3d e = toEcef(g);
        const double dx = e.x - ecef_.x, dy = e.y - ecef_.y, dz = e.z - ecef_.z;
        return {-sl_ * dx + cl_ * dy, -sp_ * cl_ * dx - sp_ * sl_ * dy + cp_ * dz,
                cp_ * cl_ * dx + cp_ * sl_ * dy + sp_ * dz};
    }
    Geodetic inverse(const Vec3d& v) const {
        return fromEcef({ecef_.x - sl_ * v.x - sp_ * cl_ * v.y + cp_ * cl_ * v.z,
                         ecef_.y + cl_ * v.x - sp_ * sl_ * v.y + cp_ * sl_ * v.z,
                         ecef_.z + cp_ * v.y + sp_ * v.z});
    }
    const Geodetic& origin() const { return origin_; }

private:
    Geodetic origin_;
    Vec3d ecef_;
    double sp_, cp_, sl_, cl_;
};

enum class Kind { Geographic, ProjectedMetric, LocalEnu };

// Accepts WGS84, an allow-list of metric projections whose scale error is small, and a local ENU
// frame. Web Mercator is refused because its "metres" are stretched by 1/cos(latitude).
inline Kind classify(const std::string& crs) {
    if (crs == "EPSG:4326") return Kind::Geographic;
    if (crs == "ENU") return Kind::LocalEnu;
    if (crs.empty()) throw Error("crs.unanchored", "input declares no coordinate reference system");
    if (crs == "EPSG:3857") throw Error("crs.unsupported", "EPSG:3857 is not true to scale");
    if (crs.rfind("EPSG:", 0) == 0 && crs.size() >= 9 && crs.size() <= 10) {
        int code = 0;
        for (std::size_t i = 5; i < crs.size(); ++i) {
            if (crs[i] < '0' || crs[i] > '9') { code = -1; break; }
            code = code * 10 + (crs[i] - '0');
        }
        const bool utm = (code >= 32601 && code <= 32660) || (code >= 32701 && code <= 32760) ||
                         (code >= 25828 && code <= 25838);
        if (utm || code == 27700 || code == 2154 || code == 28992) return Kind::ProjectedMetric;
    }
    throw Error("crs.unsupported", "'" + crs + "' is not EPSG:4326, a supported metric projection or ENU");
}

// Catches data whose declared CRS contradicts its values, above all degrees labelled as metres.
inline void requirePlausible(Kind kind, const std::vector<D2>& pts) {
    if (pts.empty()) throw Error("crs.empty", "layer has no coordinates");
    double loX = pts[0].x, hiX = loX, loY = pts[0].y, hiY = loY;
    for (D2 p : pts) {
        if (!std::isfinite(p.x) || !std::isfinite(p.y)) throw Error("crs.not_finite", "coordinate is not finite");
        loX = std::min(loX, p.x);
        hiX = std::max(hiX, p.x);
        loY = std::min(loY, p.y);
        hiY = std::max(hiY, p.y);
    }
    const bool fitsDegrees = loX >= -180.0 && hiX <= 180.0 && loY >= -90.0 && hiY <= 90.0;
    if (kind == Kind::Geographic) {
        if (!fitsDegrees) throw Error("crs.metres_as_degrees", "EPSG:4326 layer holds values outside +/-180, +/-90");
        return;
    }
    if (kind == Kind::ProjectedMetric && fitsDegrees)
        throw Error("crs.degrees_as_metres", "projected layer holds values that are longitude/latitude degrees");
    if (kind == Kind::LocalEnu && pts.size() > 1 && std::max(hiX - loX, hiY - loY) < 0.5)
        throw Error("crs.degrees_as_metres", "local layer spans under 0.5 m, so its unit is not metres");
}

struct ScaleAnchor {
    D2 a{}, b{};          // two points in drawing units
    double metres = 0.0;  // the real distance between them
};

inline double metresPerDrawingUnit(const ScaleAnchor& s) {
    const double drawn = norm(s.b - s.a);
    if (!(drawn > 0.0) || !(s.metres > 0.0) || !std::isfinite(drawn) || !std::isfinite(s.metres))
        throw Error("scale.unanchored", "scale anchor needs two distinct points and a positive distance");
    const double k = s.metres / drawn;
    if (k < 1e-7 || k > 1e5) throw Error("scale.implausible", "scale anchor gives an implausible drawing scale");
    return k;
}

} // namespace chora::crs
