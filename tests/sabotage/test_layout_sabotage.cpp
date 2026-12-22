// Known-bad inputs that must be caught: a locked fire exit, a 5 cm pinch, the 1.20 m -> 0.75 m aisle,
// and degrees passed off as metres. Each has a clean twin that passes.
#include "Check.h"
#include "Scenes.h"
#include "crs/Crs.h"
#include "navmesh/NavMesh.h"

#include <algorithm>

using namespace chora;

static double corridorWidth(const Topology& t, const std::string& id, std::vector<std::string>* causes = nullptr) {
    for (const auto& c : t.corridors)
        if (c.id == id) {
            if (causes) *causes = c.pinch.causes;
            return c.pinch.width;
        }
    return -1;
}

int main() {
    const TopologyOptions ada{2500, 10000, 0.25}; // 0.25 m body, 1.00 m required

    // One exit, and it is locked.
    const Topology ok = analyzeTopology(parseScene(scenes::office("", "open", "locked")), ada);
    CHECK(ok.stranded.empty());
    const Topology locked = analyzeTopology(parseScene(scenes::office("", "locked", "locked")), ada);
    CHECK(locked.stranded.size() == 1); // the inner doors open, so the floor is one trapped area
    CHECK(locked.egress.size() == 3);
    for (const auto& s : locked.stranded) CHECK(!s.room.empty());
    for (const auto& e : locked.egress) CHECK(e.pinch.width < 0);

    // Aisle of 1.20 m between two racks, declared as a corridor. A cabinet takes 0.45 m of it.
    const auto aisle = [&](const std::string& cabinet) {
        return R"({"schema":"chora.scene-v1","floors":[{"id":"L0","z":0,"height":30000,"outline":[[0,0],[100000,0],[100000,80000],[0,80000]]}],
          "walls":[{"id":"e","floor":"L0","a":[100000,0],"b":[100000,80000],"thickness":2000,"height":30000}],
          "doors":[{"id":"exit","wall":"e","offset":40000,"width":12000,"height":21000,"state":"open","exit":true}],
          "corridors":[{"id":"aisle","floor":"L0","a":[20000,36000],"b":[80000,36000],"width":12000}],
          "obstacles":[)" + scenes::box("rack-a", 20000, 10000, 80000, 30000) + "," + scenes::box("rack-b", 20000, 42000, 80000, 60000) + cabinet + "]}";
    };
    const Topology clear = analyzeTopology(parseScene(aisle("")), ada);
    CHECK(corridorWidth(clear, "aisle") == 12000);
    const std::string cabinet = "," + scenes::box("cabinet", 45000, 30000, 51000, 34500);
    std::vector<std::string> causes;
    const Topology narrowed = analyzeTopology(parseScene(aisle(cabinet)), ada);
    CHECK(corridorWidth(narrowed, "aisle", &causes) == 7500);
    CHECK((causes == std::vector<std::string>{"aisle", "cabinet"}) || (causes == std::vector<std::string>{"cabinet", "rack-b"}));
    CHECK(narrowed.hash == analyzeTopology(parseScene(aisle(cabinet)), ada).hash);

    // The same aisle as a dead end, not declared as a corridor: the part behind the cabinet becomes unreachable at 1.00 m.
    const std::string plug = "," + scenes::box("plug", 10000, 28000, 20000, 44000);
    CHECK(analyzeTopology(parseScene(aisle(plug)), ada).restricted.empty());
    const Topology behind = analyzeTopology(parseScene(aisle(plug + cabinet)), ada);
    CHECK(behind.restricted.size() == 1 && behind.stranded.empty());

    // 5 cm below the threshold is enough to fail, 5 cm above is not.
    CHECK(corridorWidth(analyzeTopology(parseScene(aisle("," + scenes::box("post", 45000, 30000, 47000, 32500))), ada), "aisle") == 9500);
    CHECK(corridorWidth(analyzeTopology(parseScene(aisle("," + scenes::box("post", 45000, 30000, 47000, 31500))), ada), "aisle") == 10500);
    // A 5 cm slit is no passage at all.
    const Topology slit = analyzeTopology(parseScene(aisle("," + scenes::box("post", 45000, 30000, 47000, 41500))), ada);
    CHECK(corridorWidth(slit, "aisle") == 500);

    CHECK(rejection([] { crs::requirePlausible(crs::classify("ENU"), {{13.4049, 52.5201}, {13.4052, 52.5203}}); }) == "crs.degrees_as_metres");
    CHECK(rejection([] { crs::classify(""); }) == "crs.unanchored");
    return finish("layout sabotage");
}
