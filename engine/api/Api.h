#pragma once

#include "importers/Importers.h"
#include "render_egl/Frame.h"
#include "sim/Evacuation.h"

#include <map>
#include <memory>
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

class Session {
public:
    Session(const std::string& scene, const Geometry& geometry, const std::string& scenario, std::uint64_t history);
    std::uint64_t run(std::uint64_t steps) { return sim_->run(steps); }
    bool rewind(std::uint64_t tick) { return sim_->rewind(tick); }
    bool finished() const { return sim_->finished(); }
    std::uint64_t tick() const { return sim_->tick(); }
    std::uint64_t oldestTick() const { return sim_->oldestTick(); }
    std::string stateHash() const { return sim_->stateHash(); }
    std::string chainHash() const { return sim_->chainHash(); }
    std::vector<std::string> chain(std::uint64_t from, std::uint64_t to) const { return sim_->chain(from, to); }
    std::string report() const;
    std::string snapshot() const; // where everyone is at this tick
    std::string heat(int floor) const;

private:
    Scenario scenario_;
    std::unique_ptr<EvacuationSim> sim_;
};

struct Picture {
    std::string png, pixelHash, renderer;
};
// `request`: {"view":"plan|isometric|heatmap","floor":"L0","width","height","title","callouts":
// [{"at":[x,y],"label","failed"}],"failed_rooms":[id],"heat":<Session::heat>}
Picture renderScene(const Scene& scene, const std::string& request);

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
