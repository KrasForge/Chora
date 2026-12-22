#include "api/Api.h"

#include "core/Json.h"
#include "navmesh/NavMesh.h"
#include "sim/Colliders.h"
#include "sim/Visibility.h"

#include <set>

namespace chora::api {
namespace {

using IKore::json::Value;

// Writes compact JSON; keys are given in the order wanted.
class Json {
public:
    Json& open(char c) { item(); s_ += c; fresh_ = true; return *this; }
    Json& close(char c) { s_ += c; fresh_ = false; return *this; }
    Json& key(const char* k) { item(); quote(k); s_ += ':'; fresh_ = true; return *this; }
    Json& str(const std::string& v) { item(); quote(v); return *this; }
    Json& num(std::int64_t v) { item(); s_ += std::to_string(v); return *this; }
    Json& flag(bool v) { item(); s_ += v ? "true" : "false"; return *this; }
    Json& null() { item(); s_ += "null"; return *this; }
    Json& point(D2 p) { return open('[').num(roundUnits(p.x)).num(roundUnits(p.y)).close(']'); }
    Json& strings(const std::vector<std::string>& v) {
        open('[');
        for (const auto& s : v) str(s);
        return close(']');
    }
    Json& raw(const std::string& json) { item(); s_ += json; return *this; }
    std::string take() { return std::move(s_); }

private:
    void item() {
        if (!fresh_) s_ += ',';
        fresh_ = false;
    }
    void quote(const std::string& v) {
        static const char* hexDigits = "0123456789abcdef";
        s_ += '"';
        for (char c : v) {
            const auto u = static_cast<unsigned char>(c);
            if (c == '"' || c == '\\') (s_ += '\\') += c;
            else if (u < 0x20) ((s_ += "\\u00") += hexDigits[u >> 4]) += hexDigits[u & 15];
            else s_ += c;
        }
        s_ += '"';
    }
    std::string s_;
    bool fresh_ = true;
};

[[noreturn]] void bad(const std::string& what) { throw Error("request.invalid", what); }
Value parse(const std::string& json) {
    Value v;
    if (!IKore::json::parse(json, v) || !v.isObj()) bad("not a JSON object");
    return v;
}
double number(const Value& o, const char* key, double lo, double hi) {
    const Value& v = o.at(key);
    if (!v.isNum() || !(v.num >= lo && v.num <= hi)) bad(std::string("'") + key + "' is missing or out of range");
    return v.num;
}
V3 position(const Value& o) {
    const Value& p = o.at("at");
    if (p.size() != 3) bad("'at' must be [x, y, z]");
    V3 r;
    for (std::size_t i = 0; i < 3; ++i) {
        if (!p[i].isNum() || !(std::fabs(p[i].num) <= static_cast<double>(kMaxCoord))) bad("'at' is out of range");
        r[i] = p[i].num / kUnitsPerMetre;
    }
    return r;
}
std::int64_t squareCm(double m2) { return roundUnits(m2 * 1e4); }

void width(Json& j, const Scene& s, const ClearWidth& c) {
    j.open('{').key("id").str(c.id).key("width");
    if (c.pinch.width < 0) j.null(); // no way through at all
    else j.num(static_cast<std::int64_t>(std::floor(std::min(c.pinch.width, 1e12)))); // round down: never report more room than there is
    j.key("at").point(c.pinch.at).key("floor").str(s.floors[c.pinch.floor].id).key("causes").strings(c.pinch.causes).close('}');
}

} // namespace

std::string engineVersion() { return "chora-engine " CHORA_VERSION; }

Scene loadScene(const std::string& scene, const Geometry& geometry) {
    for (const auto& [digest, mesh] : geometry)
        if (sha256Hex(mesh) != digest) throw Error("bundle.digest", "mesh " + digest.substr(0, 16) + " does not match its digest");
    return parseScene(scene, geometry);
}

std::string analyze(const Scene& s, std::int64_t bodyRadius, std::int64_t required) {
    if (bodyRadius < 500 || bodyRadius > 50000 || required < 0 || required > 1000000) bad("body radius or required clearance is out of range");
    const Topology t = analyzeTopology(s, {bodyRadius, required, 0.25});
    Json j;
    j.open('{').key("body_radius").num(bodyRadius).key("required_clearance").num(required).key("components").num(t.components);
    j.key("rooms").open('[');
    for (const Room& r : t.rooms) j.open('{').key("id").str(r.id).key("floor").str(s.floors[r.floor].id).key("area_cm2").num(squareCm(r.area)).close('}');
    j.close(']');
    const auto widths = [&](const char* key, const std::vector<ClearWidth>& v) {
        j.key(key).open('[');
        for (const auto& c : v) width(j, s, c);
        j.close(']');
    };
    widths("doors", t.doors);
    widths("corridors", t.corridors);
    widths("egress", t.egress);
    const auto areas = [&](const char* key, const std::vector<StrandedArea>& v) {
        j.key(key).open('[');
        for (const auto& a : v)
            j.open('{').key("floor").str(s.floors[a.floor].id).key("room").str(a.room).key("area_cm2").num(squareCm(a.area)).key("at").point(a.at).close('}');
        j.close(']');
    };
    areas("stranded", t.stranded);
    areas("restricted", t.restricted);
    return j.key("hash").str(t.hash).close('}').take();
}

std::string encroachmentReport(const Scene& s) {
    Json j;
    j.open('[');
    for (const Encroachment& e : encroachments(s)) j.open('{').key("a").str(e.a).key("b").str(e.b).key("depth").num(e.depth).close('}');
    return j.close(']').take();
}

std::string sightlines(const Scene& s, const std::string& request, int threads) {
    const Value rq = parse(request);
    VisibilityOptions opt;
    opt.cell = number(rq, "cell", 200, 100000) / kUnitsPerMetre;
    opt.targetHeight = number(rq, "target_height", 0, 100000) / kUnitsPerMetre;
    opt.threads = threads;
    std::vector<Sensor> sensors;
    std::set<int> floors;
    for (const Value& o : rq.at("sensors").arr) {
        Sensor x;
        x.id = o.at("id").asStr();
        x.floor = s.floorIndex(o.at("floor").asStr());
        if (x.floor < 0) bad("sensor '" + x.id + "' is on an unknown floor");
        x.position = position(o);
        x.yawDeg = number(o, "yaw_mdeg", -360000, 360000) / 1000.0;
        x.pitchDeg = number(o, "pitch_mdeg", -90000, 90000) / 1000.0;
        x.fovDeg = number(o, "fov_mdeg", 1, 360000) / 1000.0;
        x.verticalFovDeg = number(o, "vfov_mdeg", 1, 180000) / 1000.0;
        x.range = number(o, "range", 1, 1e7) / kUnitsPerMetre;
        floors.insert(x.floor);
        sensors.push_back(std::move(x));
        if (sensors.size() > 254) bad("more than 254 sensors");
    }
    const TriangleSoup soup = triangulate(s);
    const Bvh bvh(soup.triangles);
    Json j;
    j.open('{').key("floors").open('[');
    std::int64_t walkable = 0, seen = 0;
    for (const int f : floors) {
        const VisibilityGrid g = visibility(s, bvh, f, sensors, opt);
        walkable += g.walkable;
        seen += g.seen;
        j.open('{').key("floor").str(s.floors[f].id).key("cells").num(g.walkable).key("seen").num(g.seen);
        j.key("coverage_ppm").num(g.walkable ? g.seen * 1000000 / g.walkable : 0).key("grid_sha256").str(gridHash(g)).close('}');
    }
    j.close(']').key("coverage_ppm").num(walkable ? seen * 1000000 / walkable : 0);
    const auto ends = [&](const char* key) {
        std::vector<Endpoint> v;
        for (const Value& o : rq.at(key).arr) v.push_back({o.at("id").asStr(), position(o)});
        if (v.size() > 1000) bad("more than 1000 endpoints");
        return v;
    };
    const auto tx = ends("emitters"), rx = ends("receivers");
    const auto blocked = occlusionMatrix(bvh, tx, rx);
    j.key("occluded").open('[');
    for (std::size_t i = 0; i < tx.size(); ++i)
        for (std::size_t k = 0; k < rx.size(); ++k)
            if (blocked[i * rx.size() + k]) j.open('[').str(tx[i].id).str(rx[k].id).close(']');
    return j.close(']').key("pairs").num(static_cast<std::int64_t>(blocked.size())).close('}').take();
}

Session::Session(const std::string& scene, const Geometry& geometry, const std::string& scenario, std::uint64_t history) {
    Scene s = loadScene(scene, geometry);
    scenario_ = parseScenario(scenario, s);
    sim_ = std::make_unique<EvacuationSim>(std::move(s), scenario_, history);
}

std::string Session::report() const {
    const EvacuationReport r = sim_->report();
    Json j;
    const auto ms = [&](std::int64_t ticks) { return ticks * scenario_.dtMicros / 1000; };
    const auto time = [&](const char* key, std::int64_t t) {
        j.key(key);
        if (t < 0) j.null();
        else j.num(ms(t));
    };
    j.open('{').key("ticks").num(static_cast<std::int64_t>(r.ticks)).key("finished").flag(sim_->finished());
    j.key("agents").num(r.agents).key("out").num(r.out).key("stranded").num(r.stranded).key("remaining").num(r.remaining);
    time("t50_ms", r.t50);
    time("t95_ms", r.t95);
    time("t99_ms", r.t99);
    const auto id = [&](const char* key, const std::string& v) {
        j.key(key);
        if (v.empty()) j.null();
        else j.str(v);
    };
    id("bottleneck_door", r.bottleneck);
    id("bottleneck", r.bottleneckPortal);
    j.key("portals").open('[');
    for (const PortalReport& p : r.portals)
        j.open('{').key("id").str(p.id).key("wait_person_ms").num(roundUnits(p.waitSeconds * 1000)).key("peak_queue").num(static_cast<std::int64_t>(p.peakQueue))
            .key("passed").num(static_cast<std::int64_t>(p.passed)).close('}');
    j.close(']').key("peak_density").num(r.peakDensity).key("crush_person_ms").num(roundUnits(r.crushPersonSeconds * 1000));
    j.key("agent_encroachments").num(static_cast<std::int64_t>(r.encroachments));
    return j.key("state_sha256").str(sim_->stateHash()).key("chain_sha256").str(sim_->chainHash()).close('}').take();
}

std::string Session::snapshot() const {
    static const char* names[] = {"walking", "on_stair", "out", "stranded"};
    Json j;
    j.open('{').key("tick").num(static_cast<std::int64_t>(sim_->tick())).key("time_ms").num(static_cast<std::int64_t>(sim_->tick()) * scenario_.dtMicros / 1000);
    j.key("state_sha256").str(sim_->stateHash()).key("agents").open('[');
    const Scene& s = sim_->scene();
    for (const AgentState& a : sim_->agents())
        j.open('{').key("status").str(names[static_cast<int>(a.status)]).key("floor").str(s.floors[a.floor].id).key("at").point(D2{a.x, a.y} * kUnitsPerMetre).close('}');
    return j.close(']').close('}').take();
}

std::string Session::heat(int floor) const {
    if (floor < 0 || floor >= static_cast<int>(sim_->scene().floors.size())) bad("no such floor");
    const EvacuationSim::Heat h = sim_->heat(floor);
    Json j;
    j.open('{').key("origin").point(D2{h.originX, h.originY} * kUnitsPerMetre).key("cell").num(toUnits(EvacuationSim::kHeatCell));
    j.key("width").num(h.width).key("height").num(h.height).key("person_ms").open('[');
    for (const std::uint32_t v : h.agentTicks) j.num(static_cast<std::int64_t>(v) * scenario_.dtMicros / 1000);
    return j.close(']').close('}').take();
}

Picture renderScene(const Scene& s, const std::string& request) {
    const Value rq = parse(request);
    render::Request r;
    const std::string view = rq.at("view").asStr();
    if (view == "plan") r.view = render::Request::View::Plan;
    else if (view == "isometric") r.view = render::Request::View::Isometric;
    else if (view == "heatmap") r.view = render::Request::View::Heatmap;
    else bad("view must be plan, isometric or heatmap");
    r.floor = s.floorIndex(rq.at("floor").asStr());
    if (r.floor < 0) bad("unknown floor");
    r.width = static_cast<int>(number(rq, "width", 64, 2048));
    r.height = static_cast<int>(number(rq, "height", 160, 2048));
    r.title = rq.at("title").asStr();
    for (const Value& c : rq.at("callouts").arr) {
        if (c.at("at").size() != 2) bad("a callout needs 'at': [x, y]");
        r.callouts.push_back({{c.at("at")[0].asNum(), c.at("at")[1].asNum()}, c.at("label").asStr(), c.at("failed").boolean});
    }
    for (const Value& id : rq.at("failed_rooms").arr) r.failedRooms.push_back(id.asStr());
    if (rq.has("heat")) {
        const Value& h = rq.at("heat");
        r.heat.originX = h.at("origin")[0].asNum() / kUnitsPerMetre;
        r.heat.originY = h.at("origin")[1].asNum() / kUnitsPerMetre;
        r.heat.cell = number(h, "cell", 100, 1000000) / kUnitsPerMetre;
        r.heat.width = static_cast<int>(number(h, "width", 1, 100000));
        r.heat.height = static_cast<int>(number(h, "height", 1, 100000));
        r.heat.unit = "person s";
        for (const Value& v : h.at("person_ms").arr) r.heat.value.push_back(v.asNum() / 1000.0);
    }
    const render::Image im = render::rasterize(render::draw(s, findRooms(s), r));
    return {render::encodePng(im.width, im.height, im.rgb), render::pixelHash(im), im.renderer};
}

std::string planJson(const importers::Plan& p) {
    Json j;
    j.open('{').key("walls").open('[');
    for (const auto& [a, b] : p.walls) j.open('[').point(raw(a)).point(raw(b)).close(']');
    j.close(']').key("doors").open('[');
    for (const auto& d : p.doors) j.open('{').key("wall").num(d.wall).key("offset").num(d.offset).key("width").num(d.width).key("exit").flag(d.exit).close('}');
    j.close(']').key("outline").open('[');
    for (P2 v : p.outline) j.point(raw(v));
    return j.close(']').close('}').take();
}

std::string roomSolids(const Scene& s) {
    Json j;
    j.open('[');
    for (const Room& r : findRooms(s)) {
        const Mesh m = extrudeRoom(s, r);
        if (!isWatertight(m)) throw Error("room.open", "room " + r.id + " does not close");
        j.open('{').key("id").str(r.id).key("floor").str(s.floors[r.floor].id).key("area_cm2").num(squareCm(r.area)).key("mesh").raw(importers::meshJson(m)).close('}');
    }
    return j.close(']').take();
}

std::string stepInfo(const std::string& text) {
    const importers::StepInfo i = importers::scanStep(text);
    Json j;
    return j.open('{').key("schema").str(i.schema).key("unit").str(i.unit).key("nanometres_per_unit").num(roundUnits(i.metresPerUnit * 1e9)).close('}').take();
}

namespace {

// Decodes every row, checks the declared CRS against the values, then hands out local grid points.
struct Layer {
    std::vector<std::vector<std::vector<importers::RingD>>> rows;
    crs::Kind kind;
    Origin origin;
    std::unique_ptr<crs::Enu> enu;

    Layer(const std::uint8_t* data, std::size_t size, const std::int64_t* offsets, std::size_t n, const std::string& crsName, const Origin& o)
        : kind(crs::classify(crsName)), origin(o) {
        std::vector<D2> all;
        std::size_t total = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (offsets[i] < 0 || offsets[i] > offsets[i + 1] || static_cast<std::uint64_t>(offsets[i + 1]) > size) throw Error("wkb.invalid", "row offsets are out of range");
            rows.push_back(importers::readWkbPolygons(data + offsets[i], static_cast<std::size_t>(offsets[i + 1] - offsets[i])));
            for (const auto& poly : rows.back())
                for (const auto& ring : poly)
                    for (const auto& p : ring.points) all.push_back({p.x, p.y});
            if ((total = all.size()) > importers::kMaxVertices) throw Error("limit.vertices", "layer has too many points");
        }
        crs::requirePlausible(kind, all);
        if (kind == crs::Kind::Geographic) enu = std::make_unique<crs::Enu>(crs::Geodetic{o.a, o.b, o.height});
    }
    std::array<std::int64_t, 3> local(const crs::Vec3d& p, bool flat) const {
        crs::Vec3d v;
        if (enu) v = enu->forward({p.y, p.x, flat ? origin.height : p.z}); // GeoParquet stores longitude first
        else if (kind == crs::Kind::LocalEnu) v = p;
        else v = {p.x - origin.a, p.y - origin.b, p.z - origin.height};
        std::array<std::int64_t, 3> g{};
        const double c[3] = {v.x, v.y, flat ? 0.0 : v.z};
        for (std::size_t k = 0; k < 3; ++k) {
            if (!(std::fabs(c[k]) * kUnitsPerMetre <= static_cast<double>(kMaxCoord))) throw Error("crs.far_from_origin", "layer reaches more than 20 km from the scene origin");
            g[k] = toUnits(c[k]);
        }
        return g;
    }
};

} // namespace

std::string projectPolygons(const std::uint8_t* data, std::size_t size, const std::int64_t* offsets, std::size_t n, const std::string& crs, const Origin& origin) {
    const Layer layer(data, size, offsets, n, crs, origin);
    Json j;
    j.open('[');
    for (const auto& row : layer.rows) {
        j.open('[');
        for (const auto& poly : row) {
            j.open('[');
            for (const auto& ring : poly) {
                j.open('[');
                for (const auto& p : ring.points) {
                    const auto g = layer.local(p, true);
                    j.open('[').num(g[0]).num(g[1]).close(']');
                }
                j.close(']');
            }
            j.close(']');
        }
        j.close(']');
    }
    return j.close(']').take();
}

std::string projectTerrain(const std::uint8_t* data, std::size_t size, const std::int64_t* offsets, std::size_t n, const std::string& crs, const Origin& origin) {
    const Layer layer(data, size, offsets, n, crs, origin);
    Mesh m;
    std::map<std::array<std::int64_t, 3>, std::uint32_t> ids;
    for (const auto& row : layer.rows)
        for (const auto& poly : row) {
            if (poly.size() != 1 || poly[0].points.size() != 3) throw Error("terrain.invalid", "terrain must consist of triangles with heights");
            std::array<std::uint32_t, 3> t{};
            for (std::size_t k = 0; k < 3; ++k) {
                const auto g = layer.local(poly[0].points[k], false);
                const auto [it, fresh] = ids.emplace(g, static_cast<std::uint32_t>(m.vertices.size()));
                if (fresh) m.vertices.push_back(g);
                t[k] = it->second;
            }
            if (t[0] != t[1] && t[1] != t[2] && t[2] != t[0]) m.triangles.push_back(t);
        }
    if (m.triangles.empty()) throw Error("terrain.invalid", "terrain has no triangles");
    return importers::meshJson(m);
}

} // namespace chora::api
