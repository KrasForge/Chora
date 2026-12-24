#include "chora/core/sha256.h"
#include "render_gl/draw.h"
#include "check.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

using namespace chora;
using namespace chora::render;

int main() {
    Frame f;
    f.width = f.height = 64;
    for (int i = 0; i < 8; ++i) { // eight bars
        const float x = static_cast<float>(i * 8);
        const auto g = static_cast<std::uint8_t>(i * 32);
        for (auto [dx, y] : {std::pair{0.f, 0.f}, {8.f, 0.f}, {8.f, 64.f}, {0.f, 0.f}, {8.f, 64.f}, {0.f, 64.f}}) f.overlay.push_back({x + dx, y, 0, g, 90, 200, 255});
    }
    try {
        const Image image = rasterize(f);
        CHECK(image.rgb.size() == 64 * 64 * 3 && image.rgb[0] == 0 && image.rgb[63 * 3] == 224);
        CHECK(pixelHash(rasterize(f)) == pixelHash(image));
        CHECK(checkShaders() == 6);
        CHECK(encodePng(64, 64, image.rgb).substr(1, 3) == "PNG");
    } catch (const Error& e) {
        if (e.code() != "render.unavailable" || std::getenv("CHORA_REQUIRE_EGL")) throw;
        std::puts("no EGL here, skipped");
    }
    // Every picture is made of triangles inside sane bounds, whatever the numbers are.
    Panel p{"t", "x", {0, 1, 2, 3}, {1, NAN, 3, 4}, true, {2}, 3};
    CHECK(!drawChart(320, 200, "t", {p, p}).overlay.empty());
    p.ys = {1e308, -1e308, 0, 0};
    CHECK(rejection([&] { drawChart(320, 200, "t", {p}); }) == "render.range");
    p.ys.pop_back();
    CHECK(rejection([&] { drawChart(320, 200, "t", {p}); }) == "render.data");
    Slice s;
    s.nx = 3000, s.ny = 2;
    s.values.assign(6000, 0.0);
    s.values[4321] = 9; // one hot cell among more cells than pixels is still drawn
    s.high = 9;
    const Frame f1 = drawSlice(320, 200, "t", s);
    const Vertex& hot = f1.overlay.front();
    CHECK(f1.overlay.size() < 200000 && hot.a == 255);
    CHECK(std::any_of(f1.overlay.begin(), f1.overlay.end(), [&](const Vertex& v) { return v.x < 200 && v.r == 0x0e && v.g == 0x3d && v.b == 0x7e; }));
    Frame empty;
    empty.width = empty.height = 64;
    CHECK(rejection([&] { rasterize(empty); }).rfind("render.", 0) == 0);
    return finish("render");
}
