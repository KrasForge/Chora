#pragma once

#include "crs/Crs.h"
#include "scene/Scene.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Readers for untrusted files. They only parse and convert; nothing here touches the file system,
// and everything malformed or ambiguous ends in an Error.
namespace chora::importers {

inline constexpr std::size_t kMaxVertices = 2000000;

// Triangle mesh in metres, z up.
struct MeshD {
    std::vector<crs::Vec3d> vertices;
    std::vector<std::array<std::uint32_t, 3>> triangles;
};

// glTF 2.0, binary (.glb) or JSON with embedded base64 buffers. Units are metres and the axes are
// turned from y-up to z-up. External buffers, sparse accessors and compression are refused.
MeshD readGltf(const std::uint8_t* data, std::size_t size);

// Little-endian raw arrays, as handed over by the STEP tessellator.
MeshD meshFromArrays(const double* xyz, std::size_t vertices, const std::uint32_t* indices, std::size_t triangles);

// Turns a mesh by yaw degrees about z, moves it to `at` (metres) and puts it on the scene grid.
// Vertices that land on the same grid point are merged and triangles without area dropped.
Mesh placeMesh(const MeshD& mesh, const crs::Vec3d& at, double yawDeg);
std::string meshJson(const Mesh& mesh); // canonical form, the bytes that a mesh digest covers

// What a STEP file says about itself, read without a CAD kernel.
struct StepInfo {
    std::string schema;
    double metresPerUnit = 0;
    std::string unit; // e.g. "MILLI METRE" or "INCH"
};
StepInfo scanStep(const std::string& text);

// Polygons from one WKB or EWKB value (Polygon or MultiPolygon, 2D or Z, either byte order).
struct RingD {
    std::vector<crs::Vec3d> points;
};
std::vector<std::vector<RingD>> readWkbPolygons(const std::uint8_t* data, std::size_t size);

// Walls and doors of one storey, drawn to scale. `x east, y north` in grid units.
struct Plan {
    struct DoorMark {
        int wall;
        std::int64_t offset, width;
        bool exit;
    };
    std::vector<std::pair<P2, P2>> walls;
    std::vector<DoorMark> doors;
    Poly outline;
};
// SVG drawing. Elements whose id or class contains "door" or "opening" are doors, and those that
// also contain "exit" lead outside. The drawing's y axis points down and is flipped.
Plan readSvgPlan(const std::string& svg, const crs::ScaleAnchor& anchor, D2 originMetres);

struct SketchOptions {
    int channels = 1;
    double gridPixels = 10.0; // corner snapping
    double maxDoorMetres = 2.5;
};
// Photo or scan of a hand-drawn plan. Gaps between walls that line up become doors; those on the
// outer boundary count as exits.
Plan readSketchPlan(const std::uint8_t* pixels, int width, int height, const SketchOptions& opt,
                    const crs::ScaleAnchor& anchor, D2 originMetres);

} // namespace chora::importers
