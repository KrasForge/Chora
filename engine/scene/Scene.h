#pragma once

#include "common/Error.h"
#include "common/Geometry.h"

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

// The geometry part of chora.scene-v1. Every length is an integer count of 0.1 mm in the scene's
// local frame: x east, y north, z up.
namespace chora {

struct Floor {
    std::string id;
    std::int64_t z = 0, height = 0;
    Poly outline; // counter-clockwise; impassable except at exit doors
};
struct Wall {
    std::string id;
    int floor = 0;
    P2 a, b;
    std::int64_t thickness = 0, height = 0;
};
enum class DoorState : std::uint8_t { Open, Closed, Locked, Jammed };
struct Door {
    std::string id;
    int wall = 0;
    std::int64_t offset = 0; // from wall end `a` to the door's centre
    std::int64_t width = 0, height = 0;
    DoorState state = DoorState::Open; // Closed doors can be opened, so only Locked and Jammed block
    bool isExit = false;
    bool passable() const { return state == DoorState::Open || state == DoorState::Closed; }
};
struct Stair {
    std::string id;
    int from = 0, to = 0;
    P2 a, b; // landing points on each floor
    std::int64_t width = 0, length = 0;
    bool blocked = false;
};
struct Mesh {
    std::vector<std::array<std::int64_t, 3>> vertices;
    std::vector<std::array<std::uint32_t, 3>> triangles;
};
struct Obstacle {
    std::string id;
    int floor = 0;
    Poly footprint; // convex
    std::int64_t z0 = 0, z1 = 0;
    Mesh mesh; // optional exact surface; the footprint is extruded when empty
};
struct Corridor {
    std::string id;
    int floor = 0;
    P2 a, b;
    std::int64_t width = 0;
};
struct Building { // surrounding structure from map data
    std::string id;
    Poly ring;
    std::int64_t z0 = 0, z1 = 0;
};

struct Scene {
    std::vector<Floor> floors;
    std::vector<Wall> walls;
    std::vector<Door> doors;
    std::vector<Stair> stairs;
    std::vector<Obstacle> obstacles;
    std::vector<Corridor> corridors;
    std::vector<Building> buildings;
    std::vector<Mesh> terrain;

    int floorIndex(const std::string& id) const;
};

// `geometry` maps mesh digests to mesh JSON ({"v":[...],"t":[...]}). Throws Error on anything invalid.
Scene parseScene(const std::string& json, const std::map<std::string, std::string>& geometry = {});
Obstacle parseObstacle(const std::string& json, const Scene& scene);
void validate(const Scene& scene);

// Frame of a door: unit vector along the wall, unit normal, and centre, in grid units.
struct DoorFrame {
    D2 along, normal, centre;
    double halfWidth = 0, halfThickness = 0;
    int floor = 0;
};
DoorFrame doorFrame(const Scene& scene, const Door& door);
// Point one metre outside an exit door: where occupants count as out.
D2 exitGoal(const Scene& scene, const Door& door);

// A solid that blocks walking on one floor.
struct Blocker {
    enum class Kind : std::uint8_t { Wall, Door, Obstacle, Boundary, Building };
    Kind kind;
    std::string id;
    Poly shape; // convex; two points form a zero-thickness barrier
};
struct FloorBlockers {
    std::vector<Blocker> solids;
    std::vector<Poly> closedRings; // non-convex interiors that are solid
};
struct BlockerOptions {
    bool obstacles = true;
    bool doorsClosed = false; // seal every doorway, used to find rooms
};
FloorBlockers floorBlockers(const Scene& scene, int floor, const BlockerOptions& opt = {});

struct Triangle {
    std::array<double, 3> a, b, c; // metres
    std::int32_t owner = -1;       // index into TriangleSoup::owners
};
struct TriangleSoup {
    std::vector<Triangle> triangles;
    std::vector<std::string> owners;
};
TriangleSoup triangulate(const Scene& scene);

} // namespace chora
