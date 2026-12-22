#pragma once

#include "common/Sha256.h"
#include "navmesh/Cdt.h"
#include "scene/Scene.h"

#include <array>
#include <string>
#include <vector>

namespace chora {

// Free walking space of one floor for a disc of radius r (0 gives the bare free space). Faces are
// offset by exactly r; convex corners are rounded outward by at most 2 %, never inward.
class FloorMesh {
public:
    static FloorMesh build(const Scene& scene, int floor, std::int64_t radius, const BlockerOptions& opt = {});

    struct Tri {
        std::array<std::int32_t, 3> v;
        std::array<std::int32_t, 3> n; // neighbour triangle, -1 when the edge cannot be crossed
        std::int32_t component;
    };
    const std::vector<P2>& points() const { return pts_; }
    const std::vector<Tri>& triangles() const { return tris_; }
    int components() const { return components_; }

    std::int32_t locate(D2 units) const; // triangle holding the point, -1 when it is not free
    D2 centroid(std::int32_t t) const;   // grid units
    double area(std::int32_t t) const;   // m2
    void hashInto(Sha256& h) const;

private:
    std::vector<P2> pts_;
    std::vector<Tri> tris_;
    int components_ = 0;
    // uniform bins over the bounding box for point location
    double binX_ = 0, binY_ = 0, binSize_ = 1;
    int binsW_ = 0, binsH_ = 0;
    std::vector<std::vector<std::int32_t>> bins_;
};

Poly offsetConvex(const Poly& p, std::int64_t radius);

struct Room {
    std::string id; // from the room's lowest-left wall corner, so obstacles and door states do not change it
    int floor = 0;
    double area = 0; // m2
    Poly outline;    // outer boundary, counter-clockwise
    std::vector<Poly> holes;
    std::vector<std::array<P2, 3>> triangles;
    bool contains(D2 units) const;
};
std::vector<Room> findRooms(const Scene& scene);

// Closed, outward-facing solid of a room's air volume.
Mesh extrudeRoom(const Scene& scene, const Room& room);
bool isWatertight(const Mesh& mesh);

struct Pinch {
    double width = 0;      // grid units
    D2 at{};               // midpoint, grid units
    int floor = 0;
    std::vector<std::string> causes; // ids of the geometry on both sides, sorted
};
struct ClearWidth {
    std::string id;
    Pinch pinch;
};
struct StrandedArea {
    int floor = 0;
    std::string room; // "" when it lies in no room
    double area = 0;  // m2
    D2 at{};
};
struct Topology {
    std::vector<Room> rooms;
    std::vector<ClearWidth> doors, corridors;
    std::vector<ClearWidth> egress;       // per room: widest route to any exit; width < 0 when there is none
    std::vector<StrandedArea> stranded;   // cannot reach an exit at the body radius
    std::vector<StrandedArea> restricted; // reachable at the body radius, but not at the required clearance
    int components = 0;
    std::string hash;
};
struct TopologyOptions {
    std::int64_t bodyRadius = 2500;       // 0.25 m
    std::int64_t requiredClearance = 0;   // 0 skips the `restricted` analysis
    double minArea = 0.25;                // m2; smaller leftovers behind furniture are not reported
};
Topology analyzeTopology(const Scene& scene, const TopologyOptions& opt = {});

// Diameter of the largest disc that can travel from `from` to an exit, with where it gets stuck.
Pinch widestRoute(const Scene& scene, int floor, D2 from);

} // namespace chora
