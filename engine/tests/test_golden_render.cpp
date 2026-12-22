// Golden pictures (CHORA-007). Skipped where there is no EGL, unless CHORA_REQUIRE_EGL is set.
// To accept an intended change: CHORA_UPDATE_GOLDEN=1 ctest -R chora_golden_render, look at the
// pictures in tests/golden, and commit them. A mismatch leaves <name>.actual.png and <name>.diff.png.
#include "Check.h"
#include "Scenes.h"
#include "render_egl/Frame.h"
#include "sim/Evacuation.h"

#include <cstdlib>
#include <fstream>
#include <sstream>

using namespace chora;

namespace {

// Decoder for the encoder's own output: one fixed-Huffman block, unfiltered RGB rows.
std::vector<std::uint8_t> decode(const std::string& png, int& w, int& h) {
    const auto be = [&](std::size_t p) {
        std::uint32_t v = 0;
        for (std::size_t i = 0; i < 4; ++i) v = v << 8 | static_cast<unsigned char>(png.at(p + i));
        return static_cast<int>(v);
    };
    w = be(16);
    h = be(20);
    std::string raw;
    std::size_t bit = (33 + 8 + 2) * 8; // signature + IHDR, IDAT header, zlib header
    const auto bits = [&](int n) {
        int v = 0;
        for (int i = 0; i < n; ++i, ++bit) v |= (static_cast<unsigned char>(png.at(bit / 8)) >> (bit % 8) & 1) << i;
        return v;
    };
    const auto code = [&](int n) {
        int v = 0;
        for (int i = 0; i < n; ++i) v = v << 1 | bits(1);
        return v;
    };
    if (bits(1) != 1 || bits(2) != 1) return {};
    for (;;) {
        int c = code(7), s;
        if (c < 24) s = 256 + c;
        else if ((c = c << 1 | bits(1)) < 192) s = c - 48;
        else if (c < 200) s = 280 + c - 192;
        else s = 144 + (c << 1 | bits(1)) - 400;
        if (s < 256) {
            raw += static_cast<char>(s);
            continue;
        }
        if (s == 256) break;
        int len = 258;
        if (s < 285) {
            const int k = s - 257, extra = k < 8 ? 0 : k / 4 - 1;
            len = k < 8 ? 3 + k : 3 + ((4 + k % 4) << extra);
            len += bits(extra);
        }
        const int d = code(5), extra = d < 4 ? 0 : d / 2 - 1;
        int dist = d < 4 ? 1 + d : 1 + ((2 + d % 2) << extra);
        dist += bits(extra);
        for (int i = 0; i < len; ++i) raw += raw.at(raw.size() - static_cast<std::size_t>(dist));
    }
    std::vector<std::uint8_t> rgb;
    const std::size_t row = static_cast<std::size_t>(w) * 3 + 1;
    for (std::size_t i = 0; i < raw.size(); ++i)
        if (i % row) rgb.push_back(static_cast<std::uint8_t>(raw[i]));
    return rgb;
}

std::string slurp(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

void compare(const std::string& name, const render::Image& im) {
    const std::string png = render::encodePng(im.width, im.height, im.rgb), path = std::string(CHORA_GOLDEN_DIR) + "/" + name + ".png";
    int w = 0, h = 0;
    CHECK(decode(png, w, h) == im.rgb && w == im.width && h == im.height); // the encoder loses nothing
    if (std::getenv("CHORA_UPDATE_GOLDEN")) {
        std::ofstream(path, std::ios::binary) << png;
        return;
    }
    const std::string golden = slurp(path);
    std::printf("%s pixels %s\n", name.c_str(), render::pixelHash(im).c_str());
    if (golden == png) return;
    std::printf("FAIL %s differs from its golden picture; see %s.diff.png\n", name.c_str(), name.c_str());
    ++g_failures;
    std::ofstream(name + ".actual.png", std::ios::binary) << png;
    const auto want = golden.size() > 60 ? decode(golden, w, h) : std::vector<std::uint8_t>{};
    std::vector<std::uint8_t> diff(im.rgb.size());
    std::size_t changed = 0;
    for (std::size_t i = 0; i + 2 < diff.size(); i += 3) {
        const bool same = want.size() == im.rgb.size() && std::equal(want.begin() + static_cast<std::ptrdiff_t>(i), want.begin() + static_cast<std::ptrdiff_t>(i) + 3, im.rgb.begin() + static_cast<std::ptrdiff_t>(i));
        changed += !same;
        for (std::size_t c = 0; c < 3; ++c) diff[i + c] = same ? static_cast<std::uint8_t>(230 + im.rgb[i + c] / 10) : static_cast<std::uint8_t>(c == 0 ? 220 : 0);
    }
    std::printf("  %zu pixels differ\n", changed);
    std::ofstream(name + ".diff.png", std::ios::binary) << render::encodePng(im.width, im.height, diff);
}

} // namespace

int main() {
    using View = render::Request::View;
    const Scene office = parseScene(scenes::office(scenes::box("cab", 24000, 26000, 36000, 30000) + "," + scenes::box("desk", 80000, 40000, 96000, 48000, 7500), "locked"));
    const auto rooms = findRooms(office);
    render::Request q;
    q.title = "Office L0  egress check";
    q.callouts = {{{30000, 23500}, "0.50 m < 1.00 m", true}};
    q.failedRooms = {rooms[1].id};
    const auto shoot = [](const Scene& s, const render::Request& r) { return render::rasterize(render::draw(s, findRooms(s), r)); };
    try {
        compare("office_plan", shoot(office, q));
        q.view = View::Isometric;
        compare("office_isometric", shoot(office, q));

        const Scene tower = parseScene(scenes::tower());
        EvacuationSim sim(tower, parseScenario(scenes::crowd(120), tower));
        sim.run(5000);
        const auto heat = sim.heat(0);
        render::Request r;
        r.view = View::Heatmap;
        r.title = "Tower L0  time spent per cell";
        r.heat = {heat.originX, heat.originY, EvacuationSim::kHeatCell, heat.width, heat.height, {}, "person s"};
        for (const auto v : heat.agentTicks) r.heat.value.push_back(v * 0.05);
        compare("tower_heatmap", shoot(tower, r));
    } catch (const Error& e) {
        if (e.code() == "render.unavailable" && !std::getenv("CHORA_REQUIRE_EGL")) {
            std::printf("skipped: %s\n", e.what());
            return 77;
        }
        std::printf("FAIL %s\n", e.what());
        return 1;
    }
    // Faults are errors, never blank pictures.
    CHECK(rejection([&] { render::rasterize(render::Frame{640, 480, 0xffffff, {}, {}}); }) == "render.empty");
    CHECK(rejection([&] { render::Frame f{640, 480, 0xffffff, {}, {}}; f.overlay.assign(3, {-50, -50, 0, 0, 0, 0, 255}); render::rasterize(f); }) == "render.failed");
    CHECK(rejection([&] { render::Request bad = q; bad.width = 100000; shoot(office, bad); }) == "render.size");
    CHECK(rejection([&] { render::Request bad = q; bad.floor = 7; shoot(office, bad); }) == "render.floor");
    return finish("golden render");
}
