// Constrained Delaunay navmesh, rooms, clearances and stranded areas (CHORA-003).
#include "Check.h"
#include "Scenes.h"
#include "core/sim/Simulation.h"
#include "navmesh/NavMesh.h"

#include <algorithm>

using namespace chora;
using IKore::sim::DeterministicRng;

static const ClearWidth& byId(const std::vector<ClearWidth>& v, const std::string& id) {
    for (const auto& c : v)
        if (c.id == id) return c;
    throw Error("test", "no " + id);
}

static void checkTriangulation() {
    DeterministicRng rng(11);
    for (int round = 0; round < 60; ++round) {
        std::vector<Segment> segs;
        const int n = 5 + round;
        const int span = round % 3 == 0 ? 40 : 100000; // tiny spans force collinear and touching input
        for (int i = 0; i < n; ++i)
            segs.push_back({{rng.nextInt(0, span), rng.nextInt(0, span)}, {rng.nextInt(0, span), rng.nextInt(0, span)}});
        const auto arranged = arrange(segs);
        const Cdt cdt({-10, -10}, {span + 10, span + 10}, arranged);
        const auto& p = cdt.points();
        std::int64_t area = 0;
        std::size_t fixed = 0;
        for (std::size_t t = 0; t < cdt.triangles().size(); ++t) {
            const auto& tri = cdt.triangles()[t];
            const std::int64_t a = cross64(p[tri.v[0]], p[tri.v[1]], p[tri.v[2]]);
            CHECK(a > 0);
            area += a;
            for (int i = 0; i < 3; ++i) {
                fixed += tri.fixed[i];
                const auto nb = tri.n[i];
                if (nb < 0) continue;
                const auto& o = cdt.triangles()[nb];
                int back = 0;
                while (back < 3 && o.n[back] != static_cast<std::int32_t>(t)) ++back;
                CHECK(back < 3);
                if (back < 3 && !tri.fixed[i]) CHECK(inCircle(p[tri.v[0]], p[tri.v[1]], p[tri.v[2]], p[o.v[back]]) <= 0);
            }
        }
        CHECK(area == 2LL * (span + 20) * (span + 20));
        CHECK(fixed == 2 * arranged.size());
    }
}

// The widest route found on the bare mesh must match what erosion says: a disc slightly smaller
// passes, a disc slightly larger does not.
static void checkWidthsAgainstErosion() {
    DeterministicRng rng(23);
    int measured = 0;
    for (int round = 0; round < 40; ++round) {
        std::string obs;
        for (int i = 0; i < 9; ++i) {
            const int x = rng.nextInt(3000, 105000), y = rng.nextInt(3000, 50000);
            // Triangles at odd angles, so that corners face each other as well as walls.
            const auto p = [&] { return "[" + std::to_string(x + rng.nextInt(0, 12000)) + "," + std::to_string(y + rng.nextInt(0, 9000)) + "]"; };
            obs += std::string(i ? "," : "") + R"({"id":"o)" + std::to_string(i) + R"(","floor":"L0","z0":0,"z1":9000,"footprint":[)" + p() + "," + p() + "," + p() + "]}";
        }
        Scene s;
        try {
            s = parseScene(R"({"schema":"chora.scene-v1","floors":[{"id":"L0","z":0,"height":30000,"outline":[[0,0],[120000,0],[120000,60000],[0,60000]]}],
              "walls":[{"id":"e","floor":"L0","a":[120000,0],"b":[120000,60000],"thickness":2000,"height":30000}],
              "doors":[{"id":"x","wall":"e","offset":30000,"width":15000,"height":21000,"state":"open","exit":true}],"obstacles":[)" + obs + "]}");
        } catch (const Error&) {
            continue; // degenerate random triangle
        }
        const D2 start{4000, 30000};
        const Pinch route = widestRoute(s, 0, start);
        if (route.width < 100) continue;
        const auto passes = [&](double radius) {
            const FloorMesh m = FloorMesh::build(s, 0, static_cast<std::int64_t>(radius));
            const auto a = m.locate(start), b = m.locate(exitGoal(s, s.doors[0]));
            return a >= 0 && b >= 0 && m.triangles()[a].component == m.triangles()[b].component;
        };
        if (!passes(100)) continue;
        ++measured;
        const double r = route.width / 2;
        const bool startFree = FloorMesh::build(s, 0, static_cast<std::int64_t>(r * 0.97)).locate(start) >= 0;
        if (startFree) CHECK(passes(r * 0.97)); // corners are rounded outward by up to 2 %
        CHECK(!passes(r + 3));
        CHECK(!route.causes.empty());
    }
    CHECK(measured > 20);
}

int main() {
    checkTriangulation();
    checkWidthsAgainstErosion();

    const Scene plain = parseScene(scenes::office());
    const Topology t = analyzeTopology(plain, {2500, 8000, 0.25});
    CHECK(t.rooms.size() == 3);
    for (const Room& r : t.rooms) {
        const Mesh solid = extrudeRoom(plain, r);
        CHECK(isWatertight(solid));
        CHECK(std::fabs(r.area - (r.area < 22 ? 11.8 * 1.8 : 5.8 * 3.8)) < 1e-6);
    }
    CHECK(t.stranded.empty());
    CHECK(t.restricted.empty());
    CHECK(byId(t.doors, "d-a").pinch.width == 9000);
    CHECK(byId(t.corridors, "c-main").pinch.width == 18000);
    for (const auto& e : t.egress) CHECK(e.pinch.width == (e.id.find("_1000") != std::string::npos ? 10000 : 9000));

    // Order of obstacles in the file must not matter.
    const std::string a = scenes::box("a", 10000, 30000, 18000, 36000), b = scenes::box("b", 40000, 41000, 47000, 59000),
                      c = scenes::box("c", 15000, 33000, 30000, 38000);
    const auto hashOf = [](const std::string& o) { return analyzeTopology(parseScene(scenes::office(o))).hash; };
    CHECK(hashOf(a + "," + b + "," + c) == hashOf(c + "," + a + "," + b));
    CHECK(hashOf(a) != hashOf(b));

    // Rooms keep their ids when furniture moves in and doors lock.
    const auto rooms = findRooms(parseScene(scenes::office(a, "locked")));
    CHECK(rooms.size() == 3);
    for (std::size_t i = 0; i < rooms.size(); ++i) CHECK(rooms[i].id == t.rooms[i].id);

    // A cabinet in front of a door narrows it even though the opening itself is untouched.
    const Topology blocked = analyzeTopology(parseScene(scenes::office(scenes::box("cab", 24000, 26000, 36000, 30000))));
    CHECK(std::fabs(byId(blocked.doors, "d-a").pinch.width - 5000) < 1);
    CHECK((byId(blocked.doors, "d-a").pinch.causes == std::vector<std::string>{"cab", "d-a"}));

    CHECK(rejection([] { parseScene("{}"); }) == "scene.invalid");
    CHECK(rejection([] { parseScene(scenes::office(scenes::box("w-south", 1, 1, 9000, 9000))); }) == "scene.invalid");
    return finish("navmesh");
}
