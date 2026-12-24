#include "chora/io/viewport.h"
#include "check.h"

#include <cmath>

using namespace chora;
using viewport::Type;

int main() {
    const std::vector<float> xy{0, 0, 1, 1, 2, 0};
    const std::vector<std::uint32_t> edges{0, 1, 1, 2}, wrong{0, 3};
    const std::string out = viewport::write({"graph", 42, "0123456789abcdef", {{"node.position", Type::F32, 2, 3, xy.data()}, {"edge.nodes", Type::U32, 2, 2, edges.data()}}});
    CHECK(out.size() % 64 == 0);
    const viewport::Frame f = viewport::read(out.data(), out.size());
    CHECK(f.kind == "graph" && f.tick == 42 && f.digest == "0123456789abcdef" && f.sections.size() == 2);
    const auto* p = static_cast<const float*>(f.find("node.position")->data);
    CHECK(p[4] == 2 && reinterpret_cast<const char*>(p) > out.data() && (reinterpret_cast<const char*>(p) - out.data()) % 64 == 0); // in place

    const auto refused = [&](std::string s) { return rejection([&] { viewport::read(s.data(), s.size()); }); };
    CHECK(refused("nothing") == "viewport.magic" && refused(out.substr(0, out.size() - 64)) == "viewport.size");
    std::string longer = out;
    longer[10] = 1;
    CHECK(refused(longer) == "viewport.header");
    CHECK(rejection([&] { viewport::write({"graph", 0, "", {{"node.position", Type::F32, 2, 3, xy.data()}, {"edge.nodes", Type::U32, 2, 1, wrong.data()}}}); }) == "viewport.edge");
    CHECK(rejection([&] { viewport::write({"graph", 0, "", {{"node.height", Type::F32, 1, 3, xy.data()}}}); }) == "viewport.section");
    CHECK(rejection([&] { viewport::write({"map", 0, "", {}}); }) == "viewport.kind");
    const float nan[2] = {0, NAN};
    CHECK(rejection([&] { viewport::write({"graph", 0, "", {{"node.position", Type::F32, 2, 1, nan}}}); }) == "viewport.value");
    return finish("viewport");
}
