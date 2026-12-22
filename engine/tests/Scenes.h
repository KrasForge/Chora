#pragma once

#include "scene/Scene.h"

#include <string>

// Small scenes shared by the engine tests. Lengths are 0.1 mm.
namespace scenes {

// 12 m x 6 m floor: a corridor along the south side, two offices north of it, one exit at each end.
inline std::string office(const std::string& obstacles = "", const std::string& eastExit = "open",
                          const std::string& westExit = "open") {
    return R"({"schema":"chora.scene-v1",
 "floors":[{"id":"L0","z":0,"height":30000,"outline":[[0,0],[120000,0],[120000,60000],[0,60000]]}],
 "walls":[
  {"id":"w-south","floor":"L0","a":[0,0],"b":[120000,0],"thickness":2000,"height":30000},
  {"id":"w-east","floor":"L0","a":[120000,0],"b":[120000,60000],"thickness":2000,"height":30000},
  {"id":"w-north","floor":"L0","a":[120000,60000],"b":[0,60000],"thickness":2000,"height":30000},
  {"id":"w-west","floor":"L0","a":[0,60000],"b":[0,0],"thickness":2000,"height":30000},
  {"id":"w-corridor","floor":"L0","a":[0,20000],"b":[120000,20000],"thickness":2000,"height":30000},
  {"id":"w-mid","floor":"L0","a":[60000,20000],"b":[60000,60000],"thickness":2000,"height":30000}],
 "doors":[
  {"id":"d-west-exit","wall":"w-west","offset":50000,"width":10000,"height":21000,"state":")" + westExit + R"(","exit":true},
  {"id":"d-east-exit","wall":"w-east","offset":10000,"width":10000,"height":21000,"state":")" + eastExit + R"(","exit":true},
  {"id":"d-a","wall":"w-corridor","offset":30000,"width":9000,"height":21000,"state":"closed"},
  {"id":"d-b","wall":"w-corridor","offset":90000,"width":9000,"height":21000,"state":"closed"}],
 "corridors":[{"id":"c-main","floor":"L0","a":[2000,10000],"b":[118000,10000],"width":18000}],
 "obstacles":[)" + obstacles + "]}";
}

inline std::string box(const std::string& id, long x0, long y0, long x1, long y1, long z1 = 20000,
                       const std::string& floor = "L0") {
    const auto p = [](long x, long y) { return "[" + std::to_string(x) + "," + std::to_string(y) + "]"; };
    return R"({"id":")" + id + R"(","floor":")" + floor + R"(","footprint":[)" + p(x0, y0) + "," + p(x1, y0) + "," +
           p(x1, y1) + "," + p(x0, y1) + R"(],"z0":0,"z1":)" + std::to_string(z1) + "}";
}

} // namespace scenes

namespace scenes {

// Two storeys, 20 m x 10 m. Upstairs is one hall; the wide primary stair lands next to the main exit,
// the narrow secondary stair in a side lobby whose door d-lobby is the only way on.
inline std::string tower(const std::string& mainExit = "open") {
    const auto shell = [](const std::string& f) {
        const auto w = [&](const char* n, const char* a, const char* b) {
            return R"({"id":")" + f + n + R"(","floor":")" + f + R"(","a":)" + a + R"(,"b":)" + b + R"(,"thickness":2000,"height":30000})";
        };
        return w("-s", "[0,0]", "[200000,0]") + "," + w("-e", "[200000,0]", "[200000,100000]") + "," +
               w("-n", "[200000,100000]", "[0,100000]") + "," + w("-w", "[0,100000]", "[0,0]");
    };
    const std::string outline = "[[0,0],[200000,0],[200000,100000],[0,100000]]";
    return R"({"schema":"chora.scene-v1","floors":[{"id":"L0","z":0,"height":30000,"outline":)" + outline +
           R"(},{"id":"L1","z":35000,"height":30000,"outline":)" + outline + R"(}],"walls":[)" + shell("L0") + "," + shell("L1") +
           R"(,{"id":"lobby","floor":"L0","a":[150000,0],"b":[150000,100000],"thickness":2000,"height":30000}],
  "doors":[{"id":"d-main","wall":"L0-w","offset":50000,"width":18000,"height":21000,"state":")" + mainExit + R"(","exit":true},
           {"id":"d-lobby","wall":"lobby","offset":50000,"width":8000,"height":21000,"state":"open"}],
  "stairs":[{"id":"st-primary","from_floor":"L1","to_floor":"L0","from":[20000,20000],"to":[40000,20000],"width":24000,"length":70000},
            {"id":"st-secondary","from_floor":"L1","to_floor":"L0","from":[180000,80000],"to":[180000,60000],"width":12000,"length":70000}]})";
}

inline std::string crowd(int count, const std::string& perturbations = "", int seed = 42, const std::string& extra = "",
                         int maxTicks = 12000, bool circulate = false) {
    return R"({"schema":"chora.scenario-v1","seed":)" + std::to_string(seed) + R"(,"dt_us":50000,"max_ticks":)" + std::to_string(maxTicks) +
           R"(,"profiles":[{"id":"adult","radius":2300,"speed_mm_s":1300,"stair_speed_mm_s":700,"circulate":)" + (circulate ? "true" : "false") +
           R"(}],"groups":[{"id":"hall","profile":"adult","floor":"L1","count":)" + std::to_string(count) +
           R"(,"zone":[[30000,5000],[170000,5000],[170000,95000],[30000,95000]]}],"perturbations":[)" + perturbations + "]" + extra + "}";
}

} // namespace scenes
