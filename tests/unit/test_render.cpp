#include "chora/core/sha256.h"
#include "render_gl/frame.h"
#include "check.h"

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
        CHECK(encodePng(64, 64, image.rgb).substr(1, 3) == "PNG");
    } catch (const Error& e) {
        if (e.code() != "render.unavailable" || std::getenv("CHORA_REQUIRE_EGL")) throw;
        std::puts("no EGL here, skipped");
    }
    Frame empty;
    empty.width = empty.height = 64;
    CHECK(rejection([&] { rasterize(empty); }).rfind("render.", 0) == 0);
    return finish("render");
}
