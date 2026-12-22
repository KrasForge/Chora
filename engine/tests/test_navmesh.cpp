// Constrained Delaunay triangulation and the rooms found with it (CHORA-002).
#include "Check.h"
#include "Scenes.h"
#include "core/sim/Simulation.h"
#include "navmesh/NavMesh.h"

using namespace chora;
using IKore::sim::DeterministicRng;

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

int main() {
    checkTriangulation();

    const Scene plain = parseScene(scenes::office());
    const auto plan = findRooms(plain);
    CHECK(plan.size() == 3);
    for (const Room& r : plan) {
        const Mesh solid = extrudeRoom(plain, r);
        CHECK(isWatertight(solid));
        CHECK(std::fabs(r.area - (r.area < 22 ? 11.8 * 1.8 : 5.8 * 3.8)) < 1e-6);
    }

    // Rooms keep their ids when furniture moves in and doors lock.
    const auto rooms = findRooms(parseScene(scenes::office(scenes::box("a", 10000, 30000, 18000, 36000), "locked")));
    CHECK(rooms.size() == 3);
    for (std::size_t i = 0; i < rooms.size(); ++i) CHECK(rooms[i].id == plan[i].id);

    CHECK(rejection([] { parseScene("{}"); }) == "scene.invalid");
    CHECK(rejection([] { parseScene(scenes::office(scenes::box("w-south", 1, 1, 9000, 9000))); }) == "scene.invalid");
    return finish("navmesh");
}
