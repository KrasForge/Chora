#pragma once

#include "core/ecs/Registry.h"
#include "core/sim/Simulation.h"
#include "ecs_rewind/TickLog.h"
#include "navmesh/NavMesh.h"
#include "scene/Scene.h"

#include <memory>
#include <string>
#include <vector>

// Fixed-timestep crowd evacuation. The whole state lives in an ECS registry, so any tick can be
// hashed, restored and replayed bit for bit (CHORA-INV-02).
namespace chora {

struct AgentProfile {
    std::string id;
    std::int64_t radius = 2300; // 0.1 mm
    double speed = 1.3;         // m/s
    double stairSpeed = 0.6;    // m/s along the stair
    bool circulate = false;     // return to the start after leaving: keeps long runs busy
};
struct SpawnGroup {
    std::string id;
    int profile = 0, floor = 0, count = 0;
    Poly zone;
};
// A kinematic disc on a fixed looping path (cart, robot). People give way to it, never the reverse.
struct Mover {
    std::string id;
    int floor = 0;
    std::int64_t radius = 3000;
    double speed = 1.0;
    std::vector<P2> path;
};
struct Perturbation {
    enum class Kind : std::uint8_t { BlockStair, JamDoor, AddObstacle };
    Kind kind;
    std::uint64_t tick = 0;
    int target = -1;   // stair or door index
    Obstacle obstacle; // AddObstacle
};
struct Scenario {
    std::uint64_t seed = 0;
    std::int64_t dtMicros = 50000;
    std::uint64_t maxTicks = 12000;
    std::vector<AgentProfile> profiles;
    std::vector<SpawnGroup> groups;
    std::vector<Mover> movers;
    std::vector<Perturbation> perturbations;
    double dt() const { return static_cast<double>(dtMicros) / 1e6; }
};
Scenario parseScenario(const std::string& json, const Scene& scene);

enum class AgentStatus : std::uint8_t { Walking, OnStair, Out, Stranded };

struct AgentState {
    double x = 0, y = 0, vx = 0, vy = 0; // metres
    double startX = 0, startY = 0;
    std::int32_t floor = 0, startFloor = 0, profile = 0;
    std::int32_t stair = -1;
    std::uint64_t arrive = 0; // tick at which it steps off the stair
    std::uint64_t outTick = 0;
    std::uint32_t trips = 0;
    AgentStatus status = AgentStatus::Walking;
    template <typename V>
    void fields(V& v) {
        v(x); v(y); v(vx); v(vy); v(startX); v(startY); v(floor); v(startFloor); v(profile);
        v(stair); v(arrive); v(outTick); v(trips); v(status);
    }
};
struct MoverState {
    double x = 0, y = 0;
    std::int32_t leg = 0;
    template <typename V>
    void fields(V& v) { v(x); v(y); v(leg); }
};
// One per door, then one per stair.
struct PortalState {
    std::uint64_t waitTicks = 0; // agent-ticks spent queueing for this portal
    std::uint64_t peakQueue = 0;
    std::uint64_t passed = 0;
    std::vector<std::uint64_t> laneFree; // stairs: next tick each lane can be entered
    template <typename V>
    void fields(V& v) { v(waitTicks); v(peakQueue); v(passed); v(laneFree); }
};
struct FloorLoad {
    std::vector<std::uint32_t> agentTicks; // per heat cell
    std::uint64_t crushTicks = 0;          // agent-ticks above the crush density
    std::uint32_t peakPerCell = 0;         // most agents in one 1 m2 cell
    std::uint64_t encroachments = 0;       // agent-ticks closer to a solid than the body radius
    template <typename V>
    void fields(V& v) { v(agentTicks); v(crushTicks); v(peakPerCell); v(encroachments); }
};

struct PortalReport {
    std::string id;
    double waitSeconds = 0; // person-seconds
    std::uint64_t peakQueue = 0, passed = 0;
};
struct EvacuationReport {
    std::int64_t agents = 0, out = 0, stranded = 0, remaining = 0;
    std::int64_t t50 = -1, t95 = -1, t99 = -1; // ticks, -1 when that share never got out
    std::uint64_t ticks = 0;
    std::vector<PortalReport> portals; // doors then stairs
    std::string bottleneck;            // door with the longest total wait
    std::string bottleneckPortal;      // same, including stairs
    double crushPersonSeconds = 0;
    std::uint32_t peakDensity = 0; // people per m2
    std::uint64_t encroachments = 0;
};

class EvacuationSim {
public:
    static constexpr double kHeatCell = 0.5;  // metres
    static constexpr int kCrushDensity = 6;   // people per m2

    EvacuationSim(Scene scene, Scenario scenario, std::uint64_t history = 1u << 20);
    ~EvacuationSim();

    void step();
    std::uint64_t run(std::uint64_t maxSteps); // stops early once nobody is moving; returns steps taken
    bool finished() const;
    bool rewind(std::uint64_t tick);

    std::uint64_t tick() const { return tick_; }
    std::string stateHash() const { return hex(state_); }  // SHA-256 of the canonical state
    std::string chainHash() const { return hex(chain_); }  // links every tick back to tick 0
    std::vector<std::string> chain(std::uint64_t from, std::uint64_t to) const;
    std::size_t historyBytes() const { return log_.bytes(); }
    std::uint64_t oldestTick() const { return log_.oldest(); }

    std::vector<AgentState> agents() const;
    EvacuationReport report() const;
    const Scene& scene() const { return *active_; } // with the perturbations applied so far
    struct Heat {
        double originX = 0, originY = 0;
        int width = 0, height = 0;
        std::vector<std::uint32_t> agentTicks;
    };
    Heat heat(int floor) const;

private:
    struct Router;
    void applyPerturbations(bool relocate);
    void capture(bool advanceChain);
    void heatFrame(int floor, D2& lo, int& w, int& h) const;

    Scene base_;
    std::unique_ptr<Scene> active_;
    Scenario scenario_;
    IKore::ecs::Registry reg_;
    IKore::sim::DeterministicRng rng_;
    WorldCodec codec_;
    TickLog log_;
    std::vector<Digest> chainLog_;
    std::uint64_t chainFirst_ = 0;
    Digest state_{}, chain_{};
    std::uint64_t tick_ = 0;
    std::size_t applied_ = 0;
    std::vector<std::unique_ptr<Router>> routers_; // per profile
    std::vector<IKore::ecs::Entity> agentIds_, moverIds_, portalIds_, floorIds_;
};

} // namespace chora
