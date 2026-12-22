// Overlapping solids: what counts as an encroachment and what does not.
#include "Check.h"
#include "Scenes.h"
#include "api/Api.h"
#include "common/Sha256.h"
#include "sim/Colliders.h"

using namespace chora;

static std::vector<Encroachment> of(const std::string& obstacles) { return encroachments(parseScene(scenes::office(obstacles))); }

int main() {
    using scenes::box;
    CHECK(of("").empty());
    CHECK(of(box("a", 10000, 30000, 20000, 40000) + "," + box("b", 20000, 30000, 30000, 40000)).empty()); // touching is fine
    CHECK(of(box("a", 10000, 30000, 20000, 40000) + "," + box("b", 19995, 30000, 30000, 40000)).empty()); // so is 0.5 mm
    const auto pair = of(box("a", 10000, 30000, 20000, 40000) + "," + box("b", 19000, 30000, 30000, 40000));
    CHECK(pair.size() == 1 && pair[0].a == "a" && pair[0].b == "b" && pair[0].depth == 1000);
    const auto wall = of(box("a", 1000, 30000, 9000, 40000));
    CHECK(wall.empty());
    CHECK(of(box("a", 500, 30000, 9000, 40000)).size() == 1);              // 5 cm into the west wall
    CHECK(of(box("a", 26000, 19000, 34000, 21000)).at(0).b == "w-corridor"); // standing in the doorway of d-a
    bool outside = false;
    for (const auto& e : of(box("a", -20000, 30000, -10000, 40000))) outside = outside || e.b == "outline:L0";
    CHECK(outside);
    // A shelf above a cabinet shares the footprint but not the height.
    std::string shelf = box("shelf", 10000, 30000, 20000, 40000, 25000);
    shelf.replace(shelf.find("\"z0\":0"), 6, "\"z0\":21000");
    CHECK(of(box("a", 10000, 30000, 20000, 40000) + "," + shelf).empty());

    // Meshes are checked against the digest they are filed under.
    const std::string mesh = R"({"t":[0,1,2],"v":[0,0,0,1,0,0,0,1,5]})";
    CHECK(rejection([&] { api::loadScene(scenes::office(), {{std::string(64, '0'), mesh}}); }) == "bundle.digest");
    CHECK(rejection([&] { api::loadScene(scenes::office(), {{sha256Hex(mesh), mesh}}); }).empty());
    return finish("colliders");
}
