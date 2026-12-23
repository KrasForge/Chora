// Readers for glTF, STEP headers, WKB, SVG plans and sketches (CHORA-002).
#include "Check.h"
#include "importers/Importers.h"

#include <cstring>

using namespace chora;
using namespace chora::importers;

static void put32(std::string& s, std::uint32_t v) { for (int i = 0; i < 4; ++i) s += static_cast<char>(v >> (8 * i)); }
static void putF(std::string& s, float f) { std::uint32_t v; std::memcpy(&v, &f, 4); put32(s, v); }
static void putD(std::string& s, double d) { std::uint64_t v; std::memcpy(&v, &d, 8); for (int i = 0; i < 8; ++i) s += static_cast<char>(v >> (8 * i)); }

// Box 0.6 m wide (x), 2 m tall (y up), 0.45 m deep.
static std::string glb(const std::string& extraNode = "", const std::string& patch = "") {
    std::string bin;
    for (int i = 0; i < 8; ++i) { putF(bin, i & 1 ? 0.6f : 0.0f); putF(bin, i & 2 ? 2.0f : 0.0f); putF(bin, i & 4 ? 0.45f : 0.0f); }
    const std::uint8_t idx[36] = {0,2,1, 1,2,3, 4,5,6, 5,7,6, 0,1,4, 1,5,4, 2,6,3, 3,6,7, 0,4,2, 2,4,6, 1,3,5, 3,7,5};
    bin.append(reinterpret_cast<const char*>(idx), 36);
    std::string json = R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0)" + extraNode +
        R"(}],"meshes":[{"primitives":[{"attributes":{"POSITION":0},"indices":1}]}],"accessors":[{"bufferView":0,"componentType":5126,"count":8,"type":"VEC3"},{"bufferView":1,"componentType":5121,"count":36,"type":"SCALAR"}],"bufferViews":[{"buffer":0,"byteLength":96},{"buffer":0,"byteOffset":96,"byteLength":36}],"buffers":[{"byteLength":132)" + patch + "}]}";
    while (json.size() % 4) json += ' ';
    std::string out;
    put32(out, 0x46546c67u); put32(out, 2); put32(out, static_cast<std::uint32_t>(28 + json.size() + bin.size()));
    put32(out, static_cast<std::uint32_t>(json.size())); put32(out, 0x4e4f534au); out += json;
    put32(out, static_cast<std::uint32_t>(bin.size())); put32(out, 0x004e4942u); return out + bin;
}
static MeshD gltf(const std::string& s) { return readGltf(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()); }

static std::string step(const std::string& unit) {
    return "ISO-10303-21;\nHEADER;\nFILE_SCHEMA(('AP214'));\nENDSEC;\nDATA;\n/* #9=X; */\n#1=(GEOMETRIC_REPRESENTATION_CONTEXT(3) GLOBAL_UNIT_ASSIGNED_CONTEXT((#2,#3)) REPRESENTATION_CONTEXT('','3D'));\n" + unit +
           "#3=(NAMED_UNIT(*) PLANE_ANGLE_UNIT() SI_UNIT($,.RADIAN.));\nENDSEC;\nEND-ISO-10303-21;\n";
}

int main() {
    const Mesh cab = placeMesh(gltf(glb()), {1, 2, 0}, 90);
    CHECK(cab.vertices.size() == 8 && cab.triangles.size() == 12);
    std::int64_t lo[3] = {1 << 30, 1 << 30, 1 << 30}, hi[3] = {-(1 << 30), -(1 << 30), -(1 << 30)};
    for (const auto& v : cab.vertices) for (int k = 0; k < 3; ++k) { lo[k] = std::min(lo[k], v[k]); hi[k] = std::max(hi[k], v[k]); }
    CHECK(hi[0] - lo[0] == 4500 && hi[1] - lo[1] == 6000 && lo[2] == 0 && hi[2] == 20000); // turned by 90 degrees, z up
    CHECK(rejection([] { gltf(glb(R"(,"children":[0])")); }) == "gltf.invalid");
    CHECK(rejection([] { gltf(glb("", R"(,"uri":"other.bin")")); }) == "gltf.external_buffer");
    CHECK(rejection([] { gltf(glb().substr(0, 300)); }) == "gltf.invalid");
    CHECK(rejection([] { gltf(std::string(100000, '[')); }) == "gltf.invalid"); // nesting must not overflow the stack
    CHECK(rejection([&] { placeMesh(gltf(glb()), {1e9, 0, 0}, 0); }) == "mesh.invalid");

    CHECK(scanStep(step("#2=(LENGTH_UNIT() NAMED_UNIT(*) SI_UNIT(.MILLI.,.METRE.));\n")).metresPerUnit == 1e-3);
    CHECK(scanStep(step("#2=(LENGTH_UNIT() NAMED_UNIT(*) SI_UNIT($,.METRE.));\n")).metresPerUnit == 1.0);
    const std::string inch = "#2=(CONVERSION_BASED_UNIT('INCH',#4) LENGTH_UNIT() NAMED_UNIT(#6));\n#4=LENGTH_MEASURE_WITH_UNIT(LENGTH_MEASURE(25.4),#5);\n#5=(LENGTH_UNIT() NAMED_UNIT(*) SI_UNIT(.MILLI.,.METRE.));\n";
    CHECK(std::fabs(scanStep(step(inch)).metresPerUnit - 0.0254) < 1e-15 && scanStep(step(inch)).unit == "INCH");
    std::string bare = inch;
    bare.replace(bare.find("LENGTH_MEASURE(25.4)"), 20, "25.4");
    CHECK(std::fabs(scanStep(step(bare)).metresPerUnit - 0.0254) < 1e-15);
    CHECK(rejection([] { scanStep(step("")); }) == "step.unit");
    CHECK(rejection([] { scanStep(step("#2=(NAMED_UNIT(*) SI_UNIT($,.STERADIAN.) SOLID_ANGLE_UNIT());\n")); }) == "step.unit");
    CHECK(rejection([] { scanStep("solid x"); }) == "step.invalid");

    std::string wkb("\x01", 1); put32(wkb, 3); put32(wkb, 1); put32(wkb, 5);
    for (const auto& p : {D2{0, 0}, D2{4, 0}, D2{4, 3}, D2{0, 3}, D2{0, 0}}) { putD(wkb, p.x); putD(wkb, p.y); }
    const auto poly = readWkbPolygons(reinterpret_cast<const std::uint8_t*>(wkb.data()), wkb.size());
    CHECK(poly.size() == 1 && poly[0].size() == 1 && poly[0][0].points.size() == 4 && poly[0][0].points[2].y == 3);
    for (std::size_t n = 0; n < wkb.size(); ++n)
        CHECK(rejection([&] { readWkbPolygons(reinterpret_cast<const std::uint8_t*>(wkb.data()), n); }) == "wkb.invalid");

    // 200 units = 10 m. A gap with a door mark, a door drawn over a wall, and an exit.
    const std::string svg = R"(<svg><rect x="0" y="0" width="200" height="120"/><line x1="100" y1="0" x2="100" y2="50"/><line x1="100" y1="70" x2="100" y2="120"/>
      <line class="door" x1="100" y1="50" x2="100" y2="70"/><line id="exit-door" x1="0" y1="20" x2="0" y2="40"/></svg>)";
    const crs::ScaleAnchor anchor{{0, 0}, {200, 0}, 10.0};
    const Plan plan = readSvgPlan(svg, anchor, {0, 6});
    CHECK(plan.walls.size() == 5 && plan.doors.size() == 2);
    CHECK(plan.outline.size() == 4 && twiceArea(plan.outline) == 2LL * 100000 * 60000);
    CHECK(plan.doors[0].width == 10000 && !plan.doors[0].exit && plan.doors[1].exit && plan.doors[1].width == 10000);
    CHECK(rejection([&] { readSvgPlan(svg, {{0, 0}, {0, 0}, 10}, {}); }) == "scale.unanchored");
    CHECK(rejection([&] { readSvgPlan(R"(<svg><line x1="0" y1="0" x2="9" y2="0"/></svg>)", anchor, {}); }) == "plan.open_outline");
    CHECK(rejection([&] { readSvgPlan(R"x(<g transform="scale(2)"/>)x", anchor, {}); }) == "plan.unsupported");
    CHECK(rejection([&] { readSvgPlan("", anchor, {}); }) == "plan.empty");

    // Fuzzing found that a small drawing of long crossing lines kept the reader busy for minutes.
    std::string tangle = "<polyline points=\"";
    std::uint32_t r = 1;
    for (int i = 0; i < 10000; ++i) {
        for (const char* end : {",", " "}) tangle += std::to_string((r = r * 1664525u + 1013904223u) >> 20) + end;
    }
    CHECK(rejection([&] { readSvgPlan(tangle + "\"/>", anchor, {}); }) == "limit.crossings");
    std::string rooms; // 70 x 70 rooms, which meet at their corners, are fine
    for (int i = 0; i <= 70; ++i) {
        const std::string at = std::to_string(i * 80);
        rooms += "<line x1=\"0\" x2=\"5600\" y1=\"" + at + "\" y2=\"" + at + "\"/><line y1=\"0\" y2=\"5600\" x1=\"" + at + "\" x2=\"" + at + "\"/>";
    }
    CHECK(readSvgPlan(rooms, anchor, {}).walls.size() == 142);

    // Sketch: 400 x 300 px, 5 px strokes, a dividing wall with a gap and an opening to the outside.
    const int w = 400, h = 300;
    std::vector<std::uint8_t> px(static_cast<std::size_t>(w * h), 245);
    const auto stroke = [&](int x0, int y0, int x1, int y1) { for (int y = y0 - 2; y <= y1 + 2; ++y) for (int x = x0 - 2; x <= x1 + 2; ++x) px[static_cast<std::size_t>(y * w + x)] = 25; };
    stroke(40, 40, 360, 40); stroke(360, 40, 360, 260); stroke(40, 260, 360, 260); stroke(40, 40, 40, 120); stroke(40, 160, 40, 260);
    stroke(200, 40, 200, 130); stroke(200, 170, 200, 260);
    const Plan sk = readSketchPlan(px.data(), w, h, {}, {{40, 40}, {360, 40}, 8.0}, {0, 0});
    int exits = 0;
    for (const auto& d : sk.doors) { exits += d.exit; CHECK(d.width > 7000 && d.width < 13000); }
    CHECK(sk.doors.size() == 2 && exits == 1);
    CHECK(std::llabs(twiceArea(sk.outline) - 2LL * 80000 * 55000) < 2LL * 80000 * 55000 / 20);
    return finish("importers");
}
