#pragma once

#include "api/Api.h"
#include "common/Error.h"
#include "importers/Importers.h"
#include "sim/Evacuation.h"
#include "world/GeoJsonImporter.h"

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

// One function per reader of untrusted files. Refusing an input is fine, everything else is a bug:
// crashes, undefined behaviour, exceptions other than the documented ones, and endless loops.
namespace chora::fuzz {

inline void geojson(const std::uint8_t* d, std::size_t n) {
    IKore::world::importString(std::string(reinterpret_cast<const char*>(d), n));
}
inline void gltf(const std::uint8_t* d, std::size_t n) {
    importers::meshJson(importers::placeMesh(importers::readGltf(d, n), {1.0, 2.0, 0.0}, 30.0));
}
inline void step(const std::uint8_t* d, std::size_t n) { importers::scanStep(std::string(reinterpret_cast<const char*>(d), n)); }
inline void wkb(const std::uint8_t* d, std::size_t n) { importers::readWkbPolygons(d, n); }
inline void svg(const std::uint8_t* d, std::size_t n) {
    importers::readSvgPlan(std::string(reinterpret_cast<const char*>(d), n), {{0, 0}, {200, 0}, 10.0}, {0, 0});
}
// Two bytes of size, then pixels; missing ones are paper.
inline void sketch(const std::uint8_t* d, std::size_t n) {
    if (n < 2) return;
    const int w = 1 + d[0] % 96, h = 1 + d[1] % 96;
    std::vector<std::uint8_t> px(static_cast<std::size_t>(w * h), 255);
    std::memcpy(px.data(), d + 2, std::min(px.size(), n - 2));
    importers::readSketchPlan(px.data(), w, h, {}, {{0, 0}, {50, 0}, 10.0}, {0, 0});
}
// A scene, optionally followed by a zero byte and a scenario for it.
inline void scene(const std::uint8_t* d, std::size_t n) {
    const std::string all(reinterpret_cast<const char*>(d), n);
    const std::size_t cut = all.find('\0');
    const Scene s = parseScene(all.substr(0, cut));
    if (cut != std::string::npos) parseScenario(all.substr(cut + 1), s);
}

using Target = void (*)(const std::uint8_t*, std::size_t);
struct Named {
    const char* name;
    Target run;
};
inline constexpr Named kTargets[] = {{"geojson", geojson}, {"gltf", gltf}, {"scene", scene}, {"sketch", sketch},
                                     {"step", step},       {"svg", svg},   {"wkb", wkb}};

inline Target find(const std::string& name) {
    for (const auto& t : kTargets)
        if (name == t.name) return t.run;
    return nullptr;
}

inline void once(Target t, const std::uint8_t* d, std::size_t n) {
    try {
        t(d, n);
    } catch (const Error&) {
    }
}

} // namespace chora::fuzz
