#include "scene/Scene.h"

#include "core/Json.h"

#include <set>

namespace chora {
namespace {

using IKore::json::Value;

[[noreturn]] void bad(const std::string& what) { throw Error("scene.invalid", what); }

const Value& need(const Value& v, const char* key) {
    if (!v.has(key)) bad(std::string("missing field '") + key + "'");
    return v.at(key);
}
std::int64_t integer(const Value& v, const char* what, std::int64_t lo = -kMaxCoord, std::int64_t hi = kMaxCoord) {
    if (!v.isNum() || !(v.num >= static_cast<double>(lo) && v.num <= static_cast<double>(hi)) ||
        v.num != std::floor(v.num))
        bad(std::string(what) + " must be an integer in range");
    return static_cast<std::int64_t>(v.num);
}
std::int64_t num(const Value& o, const char* key, std::int64_t lo = -kMaxCoord) { return integer(need(o, key), key, lo); }
std::string text(const Value& o, const char* key) {
    const Value& v = need(o, key);
    if (!v.isStr() || v.str.empty() || v.str.size() > 200) bad(std::string("'") + key + "' must be a short string");
    return v.str;
}
bool flag(const Value& o, const char* key) {
    if (!o.has(key)) return false;
    if (o.at(key).type != Value::Type::Bool) bad(std::string("'") + key + "' must be true or false");
    return o.at(key).boolean;
}
P2 point(const Value& v) {
    if (!v.isArr() || v.size() != 2) bad("a point must be [x, y]");
    return {integer(v[0], "x"), integer(v[1], "y")};
}
Poly polygon(const Value& v, bool convex) {
    if (!v.isArr() || v.size() < 3 || v.size() > 100000) bad("a polygon needs at least 3 points");
    Poly p;
    for (std::size_t i = 0; i < v.size(); ++i) {
        const P2 q = point(v[i]);
        if (p.empty() || p.back() != q) p.push_back(q);
    }
    if (p.size() > 1 && p.front() == p.back()) p.pop_back();
    if (p.size() < 3) bad("a polygon needs 3 distinct points");
    const std::int64_t area = twiceArea(p);
    if (area == 0) bad("a polygon has no area");
    if (area < 0) std::reverse(p.begin(), p.end());
    if (convex) {
        for (std::size_t i = 0; i < p.size(); ++i)
            if (orient(p[i], p[(i + 1) % p.size()], p[(i + 2) % p.size()]) < 0) bad("an obstacle footprint must be convex");
        if (convexHull(p).size() < 3) bad("a polygon has no area");
        p = convexHull(p);
    }
    return p;
}
const std::vector<Value>& list(const Value& doc, const char* key) {
    static const std::vector<Value> none;
    if (!doc.has(key)) return none;
    if (!doc.at(key).isArr()) bad(std::string("'") + key + "' must be a list");
    return doc.at(key).arr;
}
Value parseDoc(const std::string& json) {
    Value doc;
    if (!IKore::json::parse(json, doc) || !doc.isObj()) bad("not a JSON object");
    return doc;
}
Mesh parseMesh(const std::string& json) {
    const Value doc = parseDoc(json);
    const auto& v = list(doc, "v");
    const auto& t = list(doc, "t");
    if (v.size() % 3 || t.size() % 3 || v.empty() || t.empty()) bad("mesh arrays must hold triples");
    Mesh m;
    for (std::size_t i = 0; i < v.size(); i += 3)
        m.vertices.push_back({integer(v[i], "mesh x"), integer(v[i + 1], "mesh y"), integer(v[i + 2], "mesh z")});
    const auto n = static_cast<std::int64_t>(m.vertices.size()) - 1;
    for (std::size_t i = 0; i < t.size(); i += 3)
        m.triangles.push_back({static_cast<std::uint32_t>(integer(t[i], "mesh index", 0, n)),
                               static_cast<std::uint32_t>(integer(t[i + 1], "mesh index", 0, n)),
                               static_cast<std::uint32_t>(integer(t[i + 2], "mesh index", 0, n))});
    return m;
}
int floorRef(const Scene& s, const Value& o, const char* key) {
    const std::string id = text(o, key);
    const int i = s.floorIndex(id);
    if (i < 0) bad("unknown floor '" + id + "'");
    return i;
}
Obstacle obstacle(const Value& o, const Scene& s, const std::map<std::string, std::string>& geometry) {
    Obstacle r;
    r.id = text(o, "id");
    r.floor = floorRef(s, o, "floor");
    r.footprint = polygon(need(o, "footprint"), true);
    r.z0 = num(o, "z0");
    r.z1 = num(o, "z1");
    if (r.z1 <= r.z0) bad("obstacle '" + r.id + "' has no height");
    if (o.has("mesh") && o.at("mesh").isStr()) {
        const auto it = geometry.find(o.at("mesh").str);
        if (it == geometry.end()) bad("obstacle '" + r.id + "' names a mesh that is not in the bundle");
        r.mesh = parseMesh(it->second);
    }
    return r;
}

Poly wallPiece(const Wall& w, double s0, double s1) {
    const D2 a = raw(w.a), d = raw(w.b) - a;
    const double len = norm(d);
    const D2 u = d * (1.0 / len), n{-u.y, u.x};
    const double h = static_cast<double>(w.thickness) * 0.5;
    const auto at = [&](double s, double side) {
        const D2 p = a + u * s + n * side;
        return P2{roundUnits(p.x), roundUnits(p.y)};
    };
    return convexHull({at(s0, -h), at(s1, -h), at(s1, h), at(s0, h)});
}

} // namespace

int Scene::floorIndex(const std::string& id) const {
    for (std::size_t i = 0; i < floors.size(); ++i)
        if (floors[i].id == id) return static_cast<int>(i);
    return -1;
}

Obstacle parseObstacle(const std::string& json, const Scene& scene) { return obstacle(parseDoc(json), scene, {}); }

Scene parseScene(const std::string& json, const std::map<std::string, std::string>& geometry) {
    const Value doc = parseDoc(json);
    if (!need(doc, "schema").isStr() || doc.at("schema").str != "chora.scene-v1") bad("schema must be chora.scene-v1");
    Scene s;
    for (const Value& o : list(doc, "floors")) {
        Floor f;
        f.id = text(o, "id");
        f.z = num(o, "z");
        f.height = num(o, "height", 1);
        f.outline = polygon(need(o, "outline"), false);
        s.floors.push_back(std::move(f));
    }
    for (const Value& o : list(doc, "walls")) {
        Wall w;
        w.id = text(o, "id");
        w.floor = floorRef(s, o, "floor");
        w.a = point(need(o, "a"));
        w.b = point(need(o, "b"));
        w.thickness = num(o, "thickness", 10);
        w.height = num(o, "height", 1);
        s.walls.push_back(std::move(w));
    }
    for (const Value& o : list(doc, "doors")) {
        Door d;
        d.id = text(o, "id");
        const std::string wall = text(o, "wall");
        d.wall = -1;
        for (std::size_t i = 0; i < s.walls.size(); ++i)
            if (s.walls[i].id == wall) d.wall = static_cast<int>(i);
        if (d.wall < 0) bad("door '" + d.id + "' names unknown wall '" + wall + "'");
        d.offset = num(o, "offset", 0);
        d.width = num(o, "width", 1);
        d.height = num(o, "height", 1);
        const std::string st = text(o, "state");
        if (st == "open") d.state = DoorState::Open;
        else if (st == "closed") d.state = DoorState::Closed;
        else if (st == "locked") d.state = DoorState::Locked;
        else if (st == "jammed") d.state = DoorState::Jammed;
        else bad("door '" + d.id + "' has unknown state '" + st + "'");
        d.isExit = flag(o, "exit");
        s.doors.push_back(std::move(d));
    }
    for (const Value& o : list(doc, "stairs")) {
        Stair t;
        t.id = text(o, "id");
        t.from = floorRef(s, o, "from_floor");
        t.to = floorRef(s, o, "to_floor");
        t.a = point(need(o, "from"));
        t.b = point(need(o, "to"));
        t.width = num(o, "width", 1);
        t.length = num(o, "length", 1);
        t.blocked = flag(o, "blocked");
        s.stairs.push_back(std::move(t));
    }
    for (const Value& o : list(doc, "obstacles")) s.obstacles.push_back(obstacle(o, s, geometry));
    for (const Value& o : list(doc, "corridors")) {
        Corridor c;
        c.id = text(o, "id");
        c.floor = floorRef(s, o, "floor");
        c.a = point(need(o, "a"));
        c.b = point(need(o, "b"));
        c.width = num(o, "width", 1);
        s.corridors.push_back(std::move(c));
    }
    for (const Value& o : list(doc, "buildings")) {
        Building b;
        b.id = text(o, "id");
        b.ring = polygon(need(o, "ring"), false);
        b.z0 = num(o, "z0");
        b.z1 = num(o, "z1");
        s.buildings.push_back(std::move(b));
    }
    for (const Value& o : list(doc, "terrain")) {
        const auto it = geometry.find(text(o, "mesh"));
        if (it == geometry.end()) bad("a terrain mesh is not in the bundle");
        s.terrain.push_back(parseMesh(it->second));
    }
    validate(s);
    return s;
}

void validate(const Scene& s) {
    if (s.floors.empty()) bad("a scene needs at least one floor");
    std::set<std::string> ids;
    const auto unique = [&](const std::string& id) {
        if (!ids.insert(id).second) bad("duplicate id '" + id + "'");
    };
    for (const auto& f : s.floors) unique(f.id);
    for (const auto& w : s.walls) {
        unique(w.id);
        if (w.a == w.b) bad("wall '" + w.id + "' has no length");
    }
    for (const auto& d : s.doors) {
        unique(d.id);
        const double len = norm(raw(s.walls[d.wall].b) - raw(s.walls[d.wall].a));
        if (static_cast<double>(2 * d.offset - d.width) < -1.0 || static_cast<double>(2 * d.offset + d.width) > 2 * len + 1.0)
            bad("door '" + d.id + "' does not fit in its wall");
    }
    for (std::size_t i = 0; i < s.doors.size(); ++i)
        for (std::size_t j = i + 1; j < s.doors.size(); ++j)
            if (s.doors[i].wall == s.doors[j].wall &&
                2 * std::abs(s.doors[i].offset - s.doors[j].offset) < s.doors[i].width + s.doors[j].width)
                bad("doors '" + s.doors[i].id + "' and '" + s.doors[j].id + "' overlap");
    for (const auto& t : s.stairs) {
        unique(t.id);
        if (t.from == t.to) bad("stair '" + t.id + "' must join two floors");
    }
    for (const auto& o : s.obstacles) unique(o.id);
    for (const auto& c : s.corridors) {
        unique(c.id);
        if (c.a == c.b) bad("corridor '" + c.id + "' has no length");
    }
    for (const auto& b : s.buildings) unique(b.id);
}

DoorFrame doorFrame(const Scene& scene, const Door& door) {
    const Wall& w = scene.walls[door.wall];
    DoorFrame f;
    const D2 d = raw(w.b) - raw(w.a);
    f.along = d * (1.0 / norm(d));
    f.normal = {-f.along.y, f.along.x};
    f.centre = raw(w.a) + f.along * static_cast<double>(door.offset);
    f.halfWidth = static_cast<double>(door.width) * 0.5;
    f.halfThickness = static_cast<double>(w.thickness) * 0.5;
    f.floor = w.floor;
    if (door.isExit) { // make the normal point out of the building
        const D2 probe = f.centre + f.normal * (f.halfThickness + 1000.0);
        if (insidePolygon(scene.floors[w.floor].outline, {roundUnits(probe.x), roundUnits(probe.y)})) f.normal = f.normal * -1.0;
    }
    return f;
}

D2 exitGoal(const Scene& scene, const Door& door) {
    const DoorFrame f = doorFrame(scene, door);
    return f.centre + f.normal * (f.halfThickness + kUnitsPerMetre);
}

FloorBlockers floorBlockers(const Scene& s, int floor, const BlockerOptions& opt) {
    FloorBlockers out;
    const Floor& f = s.floors[floor];
    const auto add = [&](Blocker::Kind k, const std::string& id, Poly p) {
        if (p.size() >= 2) out.solids.push_back({k, id, std::move(p)});
    };
    for (std::size_t wi = 0; wi < s.walls.size(); ++wi) {
        const Wall& w = s.walls[wi];
        if (w.floor != floor) continue;
        std::vector<const Door*> gaps;
        for (const Door& d : s.doors)
            if (d.wall == static_cast<int>(wi)) gaps.push_back(&d);
        std::sort(gaps.begin(), gaps.end(), [](const Door* a, const Door* b) { return a->offset < b->offset; });
        const double len = norm(raw(w.b) - raw(w.a));
        double pos = 0.0;
        for (const Door* d : gaps) {
            const double lo = static_cast<double>(d->offset) - static_cast<double>(d->width) * 0.5;
            const double hi = lo + static_cast<double>(d->width);
            if (lo > pos + 0.5) add(Blocker::Kind::Wall, w.id, wallPiece(w, pos, lo));
            if (opt.doorsClosed || !d->passable()) add(Blocker::Kind::Door, d->id, wallPiece(w, lo, hi));
            pos = hi;
        }
        if (len > pos + 0.5) add(Blocker::Kind::Wall, w.id, wallPiece(w, pos, len));
    }

    // The outline is a barrier wherever no usable exit door pierces it.
    for (std::size_t i = 0; i < f.outline.size(); ++i) {
        const P2 a = f.outline[i], b = f.outline[(i + 1) % f.outline.size()];
        const D2 da = raw(a), d = raw(b) - da;
        std::vector<std::pair<double, double>> cuts;
        for (const Door& door : s.doors) {
            if (!door.isExit || !door.passable() || opt.doorsClosed || s.walls[door.wall].floor != floor) continue;
            const DoorFrame fr = doorFrame(s, door);
            double t0 = 0.0, t1 = 1.0;
            const auto clip = [&](D2 axis, double half) {
                const double p = dot(da - fr.centre, axis), v = dot(d, axis);
                if (std::fabs(v) < 1e-9) {
                    if (std::fabs(p) > half) t1 = -1.0;
                    return;
                }
                double lo = (-half - p) / v, hi = (half - p) / v;
                if (lo > hi) std::swap(lo, hi);
                t0 = std::max(t0, lo);
                t1 = std::min(t1, hi);
            };
            clip(fr.along, fr.halfWidth);
            clip(fr.normal, fr.halfThickness + 500.0); // tolerate an outline up to 5 cm off the wall face
            if (t1 > t0) cuts.push_back({t0, t1});
        }
        std::sort(cuts.begin(), cuts.end());
        const std::string id = "outline:" + f.id + ":" + std::to_string(i);
        double pos = 0.0;
        const auto emit = [&](double t0, double t1) {
            const D2 p = da + d * t0, q = da + d * t1;
            const P2 u{roundUnits(p.x), roundUnits(p.y)}, v{roundUnits(q.x), roundUnits(q.y)};
            if (u != v) add(Blocker::Kind::Boundary, id, {u, v});
        };
        for (const auto& c : cuts) {
            if (c.first > pos) emit(pos, c.first);
            pos = std::max(pos, c.second);
        }
        if (pos < 1.0) emit(pos, 1.0);
    }

    if (opt.obstacles) {
        const std::int64_t headroom = f.z + 20000; // anything hanging above 2 m does not block walking
        for (const Obstacle& o : s.obstacles)
            if (o.floor == floor && o.z0 < headroom && o.z1 > f.z + 100) add(Blocker::Kind::Obstacle, o.id, o.footprint);
        for (const Building& b : s.buildings) {
            if (b.z0 >= headroom || b.z1 <= f.z + 100) continue;
            for (std::size_t i = 0; i < b.ring.size(); ++i)
                add(Blocker::Kind::Building, b.id, {b.ring[i], b.ring[(i + 1) % b.ring.size()]});
            out.closedRings.push_back(b.ring);
        }
    }
    return out;
}

TriangleSoup triangulate(const Scene& s) {
    TriangleSoup soup;
    const auto owner = [&](const std::string& id) {
        soup.owners.push_back(id);
        return static_cast<std::int32_t>(soup.owners.size() - 1);
    };
    using A3 = std::array<double, 3>;
    const auto at = [](P2 p, std::int64_t z) { return A3{toMetres(p.x), toMetres(p.y), toMetres(z)}; };
    const auto prism = [&](const Poly& p, std::int64_t z0, std::int64_t z1, std::int32_t who) {
        for (std::size_t i = 0; i < p.size(); ++i) {
            const P2 a = p[i], b = p[(i + 1) % p.size()];
            soup.triangles.push_back({at(a, z0), at(b, z0), at(b, z1), who});
            soup.triangles.push_back({at(a, z0), at(b, z1), at(a, z1), who});
        }
        for (std::size_t i = 1; i + 1 < p.size(); ++i) {
            soup.triangles.push_back({at(p[0], z1), at(p[i], z1), at(p[i + 1], z1), who});
            soup.triangles.push_back({at(p[0], z0), at(p[i + 1], z0), at(p[i], z0), who});
        }
    };
    const auto mesh = [&](const Mesh& m, std::int32_t who) {
        const auto v = [&](std::uint32_t i) {
            const auto& p = m.vertices[i];
            return A3{toMetres(p[0]), toMetres(p[1]), toMetres(p[2])};
        };
        for (const auto& t : m.triangles) soup.triangles.push_back({v(t[0]), v(t[1]), v(t[2]), who});
    };
    for (std::size_t wi = 0; wi < s.walls.size(); ++wi) {
        const Wall& w = s.walls[wi];
        const std::int32_t who = owner(w.id);
        const std::int64_t z = s.floors[w.floor].z;
        std::vector<const Door*> gaps;
        for (const Door& d : s.doors)
            if (d.wall == static_cast<int>(wi)) gaps.push_back(&d);
        std::sort(gaps.begin(), gaps.end(), [](const Door* a, const Door* b) { return a->offset < b->offset; });
        const double len = norm(raw(w.b) - raw(w.a));
        double pos = 0.0;
        for (const Door* d : gaps) {
            const double lo = static_cast<double>(d->offset) - static_cast<double>(d->width) * 0.5;
            const double hi = lo + static_cast<double>(d->width);
            if (lo > pos + 0.5) prism(wallPiece(w, pos, lo), z, z + w.height, who);
            if (d->height < w.height) prism(wallPiece(w, lo, hi), z + d->height, z + w.height, who);
            if (d->state != DoorState::Open) prism(wallPiece(w, lo, hi), z, z + std::min(d->height, w.height), owner(d->id));
            pos = hi;
        }
        if (len > pos + 0.5) prism(wallPiece(w, pos, len), z, z + w.height, who);
    }
    for (const Obstacle& o : s.obstacles) {
        const std::int32_t who = owner(o.id);
        if (o.mesh.triangles.empty()) prism(o.footprint, o.z0, o.z1, who);
        else mesh(o.mesh, who);
    }
    for (const Building& b : s.buildings) {
        const std::int32_t who = owner(b.id);
        for (std::size_t i = 0; i < b.ring.size(); ++i) {
            const P2 p = b.ring[i], q = b.ring[(i + 1) % b.ring.size()];
            soup.triangles.push_back({at(p, b.z0), at(q, b.z0), at(q, b.z1), who});
            soup.triangles.push_back({at(p, b.z0), at(q, b.z1), at(p, b.z1), who});
        }
    }
    for (std::size_t i = 0; i < s.terrain.size(); ++i) mesh(s.terrain[i], owner("terrain:" + std::to_string(i)));
    return soup;
}

} // namespace chora
