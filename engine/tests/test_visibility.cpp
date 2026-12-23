// BVH raycasting, sensor coverage and direct-path occlusion (CHORA-004).
#include "Check.h"
#include "Scenes.h"
#include "core/sim/Simulation.h"
#include "sim/Visibility.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>

using namespace chora;

static std::vector<Triangle> field(int count, double extent, std::uint64_t seed) {
    IKore::sim::DeterministicRng rng(seed);
    std::vector<Triangle> out;
    const auto r = [&](double k) { return (rng.nextDouble() - 0.5) * k; };
    for (int i = 0; i < count; ++i) {
        const V3 c{rng.nextDouble() * extent, rng.nextDouble() * extent, rng.nextDouble() * 3.0};
        Triangle t;
        t.a = {c[0] + r(0.6), c[1] + r(0.6), c[2] + r(0.6)};
        t.b = {c[0] + r(0.6), c[1] + r(0.6), c[2] + r(0.6)};
        t.c = {c[0] + r(0.6), c[1] + r(0.6), c[2] + r(0.6)};
        out.push_back(t);
    }
    return out;
}

int main() {
    const auto tris = field(3000, 20.0, 5);
    const Bvh bvh(tris);
    IKore::sim::DeterministicRng rng(9);
    int hits = 0;
    for (int i = 0; i < 4000; ++i) {
        const V3 o{rng.nextDouble() * 20, rng.nextDouble() * 20, rng.nextDouble() * 3};
        V3 d{rng.nextDouble() - 0.5, rng.nextDouble() - 0.5, (rng.nextDouble() - 0.5) * 0.2};
        if (i % 7 == 0) d[2] = 0.0; // axis-parallel rays
        if (i % 11 == 0) d[0] = 0.0;
        RayHit brute{30.0, -1};
        for (std::size_t k = 0; k < tris.size(); ++k) {
            double t;
            if (Bvh::intersect(tris[k], o, d, t) && t > 1e-9 && t < brute.t) brute = {t, static_cast<std::int32_t>(k)};
        }
        const RayHit fast = bvh.nearest(o, d, 1e-9, 30.0);
        CHECK(fast.triangle == brute.triangle && fast.t == brute.t);
        hits += fast.triangle >= 0;
    }
    CHECK(hits > 1000);

    // Rays aimed exactly at shared edges and vertices of a closed wall must never leak through.
    std::vector<Triangle> wall;
    for (int y = 0; y < 8; ++y)
        for (int z = 0; z < 8; ++z) {
            const V3 a{5, y * 0.3, z * 0.3}, b{5, (y + 1) * 0.3, z * 0.3}, c{5, (y + 1) * 0.3, (z + 1) * 0.3}, d{5, y * 0.3, (z + 1) * 0.3};
            wall.push_back({a, b, c, 0});
            wall.push_back({a, c, d, 0});
        }
    const Bvh wallBvh(wall);
    for (int y = 1; y < 16; ++y)
        for (int z = 1; z < 16; ++z)
            for (int s = 0; s < 5; ++s) {
                const V3 from{0.1 * s, 0.37 * s, 1.1}, mid{5, y * 0.15, z * 0.15};
                const V3 to{2 * mid[0] - from[0], 2 * mid[1] - from[1], 2 * mid[2] - from[2]};
                CHECK(wallBvh.occluded(from, to));
            }

    // A camera in office A sees that office but nothing behind the closed door.
    const Scene scene = parseScene(scenes::office());
    const TriangleSoup soup = triangulate(scene);
    const Bvh sceneBvh(soup.triangles);
    const Sensor cam{"cam", 0, {0.3, 5.7, 2.6}, -45, -20, 100, 80, 20};
    VisibilityOptions opt;
    const VisibilityGrid one = visibility(scene, sceneBvh, 0, {cam}, opt);
    CHECK(one.coverage() > 0.25 && one.coverage() < 0.36);
    opt.threads = 7;
    CHECK(gridHash(visibility(scene, sceneBvh, 0, {cam}, opt)) == gridHash(one));
    const auto blocked = occlusionMatrix(sceneBvh, {{"tx", {1, 4, 1}}}, {{"same-room", {4, 4, 1}}, {"next-room", {8, 4, 1}}, {"corridor", {1, 1, 1}}});
    CHECK((blocked == std::vector<std::uint8_t>{0, 1, 1}));
    CHECK(rejection([&] { visibility(scene, sceneBvh, 0, {{"bad", 0, {}, 0, 0, 0, 60, 5}}, {}); }) == "sensor.invalid");

    // Reference scene: 50,000 triangles over 40 m x 40 m, four sensors, 0.25 m grid, BVH build included.
    const Scene hall = parseScene(R"({"schema":"chora.scene-v1","floors":[{"id":"L0","z":0,"height":30000,"outline":[[0,0],[400000,0],[400000,400000],[0,400000]]}]})");
    const auto big = field(50000, 40.0, 77);
    std::vector<Sensor> sensors;
    for (int i = 0; i < 4; ++i) sensors.push_back({"s" + std::to_string(i), 0, {10.0 + 20.0 * (i & 1), 10.0 + 20.0 * (i >> 1), 2.5}, 90.0 * i, -10, 360, 120, 30});
    std::string hash;
    const auto measure = [&](int threads) {
        double best = 1e9;
        for (int i = 0; i < 3; ++i) {
            const auto t0 = std::chrono::steady_clock::now();
            const Bvh b(big);
            const VisibilityGrid g = visibility(hall, b, 0, sensors, {0.25, 1.0, threads});
            best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            CHECK(hash.empty() || hash == gridHash(g));
            hash = gridHash(g);
            CHECK(g.walkable == 160 * 160);
        }
        return best;
    };
    const double single = measure(1), four = measure(4); // the checks use four, see native.py
    std::printf("50k triangles, 25600 cells, 4 sensors, BVH build included: %.1f ms, with 4 threads %.1f ms\n", single, four);

    // Trying the last blocking leaf first never changes an answer.
    const Bvh fieldBvh(big);
    std::int32_t leaf = -1;
    int blockedRays = 0;
    for (int i = 0; i < 20000; ++i) {
        const double part = (i % 1000 + 1) / 1000.0; // short rays are mostly free, long ones blocked
        const V3 from{10.0, 10.0, 2.5};
        const V3 to{from[0] + part * (0.0015 * i - 10.0), from[1] + part * (28.0 - 0.0018 * i), from[2] - part * 0.1 * (i % 23)};
        const bool full = fieldBvh.occluded(from, to);
        CHECK(fieldBvh.occluded(from, to, leaf) == full);
        blockedRays += full;
    }
    std::printf("%d of 20000 rays blocked\n", blockedRays);
    CHECK(blockedRays > 1000 && blockedRays < 19000);
    // Timing is only meaningful in an optimised build without sanitizers on a known machine.
    if (std::getenv("CHORA_CHECK_TIMING")) CHECK(four < 200.0);
    return finish("visibility");
}
