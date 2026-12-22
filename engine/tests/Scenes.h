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
