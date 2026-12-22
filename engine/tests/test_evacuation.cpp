// Crowd evacuation, hazard perturbations and bottleneck attribution (CHORA-005).
#include "Check.h"
#include "Scenes.h"
#include "sim/Evacuation.h"

#include <chrono>

using namespace chora;

static EvacuationReport simulate(const std::string& scene, const std::string& scenario, std::string* chain = nullptr) {
    const Scene s = parseScene(scene);
    EvacuationSim sim(s, parseScenario(scenario, s));
    const auto t0 = std::chrono::steady_clock::now();
    sim.run(1000000);
    const auto r = sim.report();
    std::printf("  ticks %llu out %lld/%lld stranded %lld t50 %lld t95 %lld t99 %lld bottleneck %s (%s) peak %u/m2 crush %.0f, %.2f s, log %.1f MB\n",
                static_cast<unsigned long long>(r.ticks), static_cast<long long>(r.out), static_cast<long long>(r.agents),
                static_cast<long long>(r.stranded), static_cast<long long>(r.t50), static_cast<long long>(r.t95),
                static_cast<long long>(r.t99), r.bottleneck.c_str(), r.bottleneckPortal.c_str(), r.peakDensity, r.crushPersonSeconds,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), sim.historyBytes() / 1e6);
    CHECK(r.encroachments == 0);
    CHECK(r.agents == r.out + r.stranded + r.remaining);
    if (chain) *chain = sim.chainHash();
    return r;
}

int main() {
    std::string first, second;
    const EvacuationReport open = simulate(scenes::tower(), scenes::crowd(120), &first);
    CHECK(open.out == 120 && open.t50 > 0 && open.t50 <= open.t95 && open.t95 <= open.t99);

    const EvacuationReport blocked = simulate(scenes::tower(), scenes::crowd(120, R"({"tick":0,"kind":"block_stair","target":"st-primary"})"));
    CHECK(blocked.out == 120);
    CHECK(blocked.t99 > open.t99 * 13 / 10);
    CHECK(blocked.bottleneck == "d-lobby");

    // Blocked while people are on their way: those still upstairs have to turn round.
    const EvacuationReport midway = simulate(scenes::tower(), scenes::crowd(120, R"({"tick":60,"kind":"block_stair","target":"st-primary"})"));
    CHECK(midway.out == 120 && midway.t99 > open.t99 && midway.bottleneck == "d-lobby");

    // No way out: nobody leaves and no percentile is reported.
    const EvacuationReport locked = simulate(scenes::tower("locked"), scenes::crowd(20));
    CHECK(locked.out == 0 && locked.stranded == 20 && locked.t50 == -1 && locked.t99 == -1);

    // An obstacle dropped on people moves them aside instead of trapping them inside it.
    const EvacuationReport dropped = simulate(scenes::tower(), scenes::crowd(60, R"({"tick":40,"kind":"add_obstacle","obstacle":)" +
                                                                                    std::string(R"({"id":"debris","floor":"L1","footprint":[[60000,20000],[90000,20000],[90000,80000],[60000,80000]],"z0":35000,"z1":50000})") + "}"));
    CHECK(dropped.out == 60);

    const EvacuationReport cart = simulate(scenes::tower(), scenes::crowd(60, "", 42, R"(,"movers":[{"id":"cart","floor":"L1","radius":4000,"speed_mm_s":800,"path":[[40000,50000],[160000,50000]]}])"));
    CHECK(cart.out == 60);

    simulate(scenes::tower(), scenes::crowd(120), &second);
    CHECK(first == second);
    simulate(scenes::tower(), scenes::crowd(120, "", 43), &second);
    CHECK(first != second);

    const Scene s = parseScene(scenes::tower());
    CHECK(rejection([&] { parseScenario(scenes::crowd(5, R"({"tick":0,"kind":"block_stair","target":"nope"})"), s); }) == "scenario.invalid");
    CHECK(rejection([&] { EvacuationSim(s, parseScenario(scenes::crowd(5000), s)); }) == "scenario.no_space");
    return finish("evacuation");
}
