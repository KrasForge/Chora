#pragma once

#include "importers/Importers.h"

#include <map>
#include <string>
#include <vector>

// String-in, string-out facade used by the Python package. All documents are JSON with integer
// numbers only: lengths in 0.1 mm, times in ms, areas in cm2, ratios in parts per million.
namespace chora::api {

using Geometry = std::map<std::string, std::string>; // mesh digest -> canonical mesh JSON

std::string engineVersion();
// parseScene plus a check that every mesh has the digest it is filed under.
Scene loadScene(const std::string& scene, const Geometry& geometry);

std::string analyze(const Scene& scene, std::int64_t bodyRadius, std::int64_t requiredClearance);
std::string encroachmentReport(const Scene& scene);
// `request`: {"cell":2500,"target_height":10000,"sensors":[{"id","floor","at":[x,y,z],"yaw_mdeg",
// "pitch_mdeg","fov_mdeg","vfov_mdeg","range"}],"emitters":[...],"receivers":[{"id","at"}]}
std::string sightlines(const Scene& scene, const std::string& request, int threads);

std::string planJson(const importers::Plan& plan);
// Rooms as watertight solids: [{"id","floor","area_cm2","mesh":{"t","v"}}]
std::string roomSolids(const Scene& scene);
std::string stepInfo(const std::string& text);

struct Origin {
    double a = 0, b = 0, height = 0; // latitude, longitude, height; or easting, northing, height
};
// One WKB value per row, addressed the way Arrow stores them: a data buffer and row offsets.
// Buildings give [[outer ring, holes...] per polygon] per row; terrain gives one triangle mesh.
std::string projectPolygons(const std::uint8_t* data, std::size_t size, const std::int64_t* offsets, std::size_t rows,
                            const std::string& crs, const Origin& origin);
std::string projectTerrain(const std::uint8_t* data, std::size_t size, const std::int64_t* offsets, std::size_t rows,
                           const std::string& crs, const Origin& origin);

} // namespace chora::api
