#pragma once

#include "core/detail/MiniJson.h"
#include "core/ecs/Registry.h"
#include "core/ecs/components/Components.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace IKore::world {

struct Building {
    std::vector<ecs::Vec3> footprint;
    float height = 0.0f;
    ecs::Vec3 center{};
    ecs::Vec3 size{};
};

struct Road {
    std::vector<ecs::Vec3> centerline;
    float width = 0.0f;
    std::string kind;
};

enum class RegionKind { Generic, Water, Park, Grass };

struct Region {
    std::vector<ecs::Vec3> footprint;
    ecs::Vec3 center{};
    ecs::Vec3 size{};
    RegionKind kind = RegionKind::Generic;
};

struct Poi {
    ecs::Vec3 position{};
    std::string category;
    std::string name;
};

struct Barrier {
    std::vector<ecs::Vec3> line;
    float width = 0.5f;
    std::string kind;
};

struct City {
    std::vector<Building> buildings;
    std::vector<Road> roads;
    std::vector<Region> regions;
    std::vector<Poi> pois;
    std::vector<Barrier> barriers;
    std::vector<ecs::Vec3> intersections;
};

struct GeoImportOptions {
    float scale = 1.0f;
    float floorHeight = 3.0f;
    float defaultBuildingHeight = 6.0f;
    float roadThickness = 0.05f;
    float regionThickness = 0.02f;
    int roadSmoothingIterations = 1;
    float barrierWidth = 0.5f;
    int barrierSmoothingIterations = 0;
};

namespace detail {

using Json = IKore::charta_internal::JsonValue;

struct JsonParser {
    std::string src;
    explicit JsonParser(std::string text) : src(std::move(text)) {}
    Json parse() const {
        Json out;
        IKore::charta_internal::parseJson(src, out, false);
        return out;
    }
};

inline float highwayWidth(const std::string& kind) noexcept {
    if (kind == "motorway" || kind == "trunk") return 12.0f;
    if (kind == "primary") return 8.0f;
    if (kind == "secondary") return 7.0f;
    if (kind == "service") return 4.0f;
    if (kind == "footway" || kind == "path" || kind == "pedestrian") return 2.0f;
    return 5.0f;
}

inline RegionKind classifyRegion(const std::string& nat, const std::string& leis,
                                 const std::string& land) noexcept {
    if (nat == "water" || nat == "wetland" || land == "reservoir" || land == "basin") {
        return RegionKind::Water;
    }
    if (leis == "park" || leis == "garden") return RegionKind::Park;
    if (land == "grass" || land == "meadow" || nat == "grassland" || leis == "pitch") {
        return RegionKind::Grass;
    }
    return RegionKind::Generic;
}

inline float barrierThickness(const std::string& kind, float fallback) noexcept {
    if (kind == "wall" || kind == "city_wall" || kind == "retaining_wall") return 0.5f;
    if (kind == "fence" || kind == "guard_rail") return 0.3f;
    if (kind == "hedge") return 0.6f;
    return fallback;
}

inline std::vector<ecs::Vec3> smoothChaikin(std::vector<ecs::Vec3> pts, int passes) {
    for (int p = 0; p < passes && pts.size() >= 3; ++p) {
        std::vector<ecs::Vec3> next;
        next.reserve(pts.size() * 2);
        next.push_back(pts.front());
        for (std::size_t i = 0; i + 1 < pts.size(); ++i) {
            const auto& u = pts[i];
            const auto& v = pts[i + 1];
            next.push_back({0.75f * u.x + 0.25f * v.x, 0.0f, 0.75f * u.z + 0.25f * v.z});
            next.push_back({0.25f * u.x + 0.75f * v.x, 0.0f, 0.25f * u.z + 0.75f * v.z});
        }
        next.push_back(pts.back());
        pts = std::move(next);
    }
    return pts;
}

inline void boundsXZ(const std::vector<ecs::Vec3>& pts, ecs::Vec3& center, ecs::Vec3& size) noexcept {
    if (pts.empty()) return;
    float loX = pts[0].x, hiX = pts[0].x;
    float loZ = pts[0].z, hiZ = pts[0].z;
    for (const auto& p : pts) {
        loX = std::min(loX, p.x);
        hiX = std::max(hiX, p.x);
        loZ = std::min(loZ, p.z);
        hiZ = std::max(hiZ, p.z);
    }
    center = {(loX + hiX) * 0.5f, 0.0f, (loZ + hiZ) * 0.5f};
    size = {hiX - loX, 0.0f, hiZ - loZ};
}

} // namespace detail

inline City importString(const std::string& geojson, const GeoImportOptions& options = {}) {
    using IKore::charta_internal::JsonValue;
    City city;
    JsonValue doc;
    IKore::charta_internal::parseJson(geojson, doc, false);
    const JsonValue& feats = doc.at("features");
    if (!feats.isArr()) return city;

    double lon0 = 0.0, lat0 = 0.0;
    bool hasOrigin = false;
    for (std::size_t i = 0; i < feats.size() && !hasOrigin; ++i) {
        const JsonValue* node = &feats[i].at("geometry").at("coordinates");
        while (node->isArr() && node->size() > 0 && (*node)[0].isArr()) node = &(*node)[0];
        if (node->isArr() && node->size() >= 2) {
            lon0 = (*node)[0].asNumber();
            lat0 = (*node)[1].asNumber();
            hasOrigin = true;
        }
    }

    constexpr double kDegToMetersLat = 111320.0;
    const double degToMetersLon = kDegToMetersLat * std::cos(lat0 * 3.14159265358979323846 / 180.0);
    const float sc = options.scale;
    const auto toXZ = [&](const JsonValue& coord) -> ecs::Vec3 {
        return {static_cast<float>((coord[0].asNumber() - lon0) * degToMetersLon) * sc, 0.0f,
                static_cast<float>((coord[1].asNumber() - lat0) * kDegToMetersLat) * sc};
    };
    const auto toRing = [&](const JsonValue& arr) {
        std::vector<ecs::Vec3> pts;
        pts.reserve(arr.size());
        for (std::size_t i = 0; i < arr.size(); ++i) {
            if (arr[i].isArr() && arr[i].size() >= 2) pts.push_back(toXZ(arr[i]));
        }
        return pts;
    };

    std::map<std::pair<long, long>, std::pair<int, ecs::Vec3>> endpoints;
    static constexpr const char* kPoiKeys[] = {
        "amenity", "shop", "tourism", "leisure", "natural", "historic", "man_made"};

    for (std::size_t i = 0; i < feats.size(); ++i) {
        const JsonValue& geom = feats[i].at("geometry");
        const JsonValue& props = feats[i].at("properties");
        const std::string& gtype = geom.at("type").asStr();
        const JsonValue& coords = geom.at("coordinates");

        const bool building = props.has("building") || props.has("building:levels") ||
                              (gtype == "Polygon" && props.has("height"));
        const RegionKind rkind = detail::classifyRegion(
            props.at("natural").asStr(), props.at("leisure").asStr(), props.at("landuse").asStr());

        if (gtype == "Polygon" && building) {
            auto ring = toRing(coords[0]);
            if (ring.size() < 3) continue;
            float h = options.defaultBuildingHeight;
            if (props.has("height")) h = static_cast<float>(props.at("height").asNumber());
            else if (props.has("building:levels"))
                h = static_cast<float>(props.at("building:levels").asNumber()) * options.floorHeight;
            else if (props.has("levels"))
                h = static_cast<float>(props.at("levels").asNumber()) * options.floorHeight;

            Building b;
            detail::boundsXZ(ring, b.center, b.size);
            b.footprint = std::move(ring);
            b.height = h;
            b.center.y = h * 0.5f;
            b.size.y = h;
            city.buildings.push_back(std::move(b));
        } else if (gtype == "Polygon" && rkind != RegionKind::Generic) {
            auto ring = toRing(coords[0]);
            if (ring.size() < 3) continue;
            Region reg;
            detail::boundsXZ(ring, reg.center, reg.size);
            reg.footprint = std::move(ring);
            reg.kind = rkind;
            reg.center.y = -options.regionThickness * 0.5f;
            reg.size.y = options.regionThickness;
            city.regions.push_back(std::move(reg));
        } else if (gtype == "LineString" && props.has("highway")) {
            auto line = toRing(coords);
            if (line.size() < 2) continue;
            for (const ecs::Vec3& pt : {line.front(), line.back()}) {
                auto& entry = endpoints[{std::lround(pt.x * 100.0f), std::lround(pt.z * 100.0f)}];
                ++entry.first;
                entry.second = pt;
            }
            Road r;
            r.kind = props.at("highway").asStr();
            r.width = detail::highwayWidth(r.kind);
            r.centerline = detail::smoothChaikin(std::move(line), options.roadSmoothingIterations);
            city.roads.push_back(std::move(r));
        } else if (gtype == "LineString" && props.has("barrier")) {
            auto line = toRing(coords);
            if (line.size() < 2) continue;
            Barrier bar;
            bar.kind = props.at("barrier").asStr();
            bar.width = detail::barrierThickness(bar.kind, options.barrierWidth);
            bar.line = detail::smoothChaikin(std::move(line), options.barrierSmoothingIterations);
            city.barriers.push_back(std::move(bar));
        } else if (gtype == "Point" && coords.size() >= 2) {
            Poi poi;
            poi.position = toXZ(coords);
            for (const char* k : kPoiKeys) {
                if (props.has(k)) {
                    poi.category = props.at(k).asStr();
                    break;
                }
            }
            if (poi.category.empty()) poi.category = "poi";
            poi.name = props.at("name").asStr();
            city.pois.push_back(std::move(poi));
        }
    }

    for (const auto& [key, info] : endpoints) {
        if (info.first >= 2) city.intersections.push_back(info.second);
    }
    return city;
}

inline std::size_t emitToRegistry(const City& city, ecs::Registry& reg,
                                  const GeoImportOptions& options = {}) {
    std::size_t total = 0;
    const auto spawn = [&](const ecs::Vec3& pos, const ecs::Vec3& ext, float yaw) {
        const ecs::Entity e = reg.create();
        reg.add<ecs::Transform>(e, ecs::Transform{pos, {0.0f, yaw, 0.0f}, ext});
        ++total;
    };
    for (const auto& b : city.buildings) spawn(b.center, b.size, 0.0f);
    for (const auto& r : city.regions) spawn(r.center, r.size, 0.0f);
    for (const auto& road : city.roads) {
        for (std::size_t i = 0; i + 1 < road.centerline.size(); ++i) {
            const auto& u = road.centerline[i];
            const auto& v = road.centerline[i + 1];
            const float dx = v.x - u.x;
            const float dz = v.z - u.z;
            const float segLen = std::hypot(dx, dz);
            if (segLen <= 0.0f) continue;
            spawn({(u.x + v.x) * 0.5f, options.roadThickness * 0.5f, (u.z + v.z) * 0.5f},
                  {segLen, options.roadThickness, road.width}, std::atan2(dz, dx));
        }
    }
    return total;
}

} // namespace IKore::world
