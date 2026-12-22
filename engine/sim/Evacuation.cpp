#include "sim/Evacuation.h"

#include "core/Json.h"

#include <algorithm>
#include <limits>
#include <map>
#include <queue>
#include <set>

namespace chora {
namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

D2 unit(D2 v) {
    const double n = norm(v);
    return n > 1e-12 ? v * (1.0 / n) : D2{};
}

// ---- scenario parsing ----------------------------------------------------------------------------
using IKore::json::Value;
[[noreturn]] void bad(const std::string& what) { throw Error("scenario.invalid", what); }
std::int64_t num(const Value& o, const char* key, std::int64_t lo, std::int64_t hi) {
    const Value& v = o.at(key);
    if (!v.isNum() || !(v.num >= static_cast<double>(lo) && v.num <= static_cast<double>(hi)) || v.num != std::floor(v.num))
        bad(std::string("'") + key + "' must be an integer from " + std::to_string(lo) + " to " + std::to_string(hi));
    return static_cast<std::int64_t>(v.num);
}
std::int64_t numOr(const Value& o, const char* key, std::int64_t lo, std::int64_t hi, std::int64_t fallback) {
    return o.has(key) ? num(o, key, lo, hi) : fallback;
}
std::string text(const Value& o, const char* key) {
    if (!o.at(key).isStr() || o.at(key).str.empty()) bad(std::string("'") + key + "' must be a string");
    return o.at(key).str;
}
const std::vector<Value>& list(const Value& o, const char* key) {
    static const std::vector<Value> none;
    if (!o.has(key)) return none;
    if (!o.at(key).isArr()) bad(std::string("'") + key + "' must be a list");
    return o.at(key).arr;
}
std::vector<P2> points(const Value& o, const char* key, std::size_t atLeast) {
    std::vector<P2> out;
    for (const Value& p : list(o, key)) {
        if (!p.isArr() || p.size() != 2 || !p[0].isNum() || !p[1].isNum() || std::fabs(p[0].num) > static_cast<double>(kMaxCoord) ||
            std::fabs(p[1].num) > static_cast<double>(kMaxCoord))
            bad(std::string("'") + key + "' must hold [x, y] points");
        out.push_back({roundUnits(p[0].num), roundUnits(p[1].num)});
    }
    if (out.size() < atLeast) bad(std::string("'") + key + "' needs at least " + std::to_string(atLeast) + " points");
    return out;
}
int floorOf(const Scene& s, const Value& o) {
    const int f = s.floorIndex(text(o, "floor"));
    if (f < 0) bad("unknown floor '" + o.at("floor").str + "'");
    return f;
}
std::string dump(const Value& v) { // enough JSON to hand an obstacle to the scene parser
    switch (v.type) {
    case Value::Type::Num: return std::to_string(static_cast<std::int64_t>(v.num));
    case Value::Type::Bool: return v.boolean ? "true" : "false";
    case Value::Type::Str: {
        std::string s = "\"";
        for (char c : v.str) {
            if (c == '"' || c == '\\') s += '\\';
            s += c;
        }
        return s + "\"";
    }
    case Value::Type::Arr: {
        std::string s = "[";
        for (std::size_t i = 0; i < v.arr.size(); ++i) s += (i ? "," : "") + dump(v.arr[i]);
        return s + "]";
    }
    case Value::Type::Obj: {
        std::string s = "{";
        for (const auto& [k, e] : v.obj) s += (s.size() > 1 ? ",\"" : "\"") + k + "\":" + dump(e);
        return s + "}";
    }
    default: return "null";
    }
}

} // namespace

Scenario parseScenario(const std::string& json, const Scene& scene) {
    Value doc;
    if (!IKore::json::parse(json, doc) || !doc.isObj()) bad("not a JSON object");
    if (doc.at("schema").asStr() != "chora.scenario-v1") bad("schema must be chora.scenario-v1");
    Scenario s;
    s.seed = static_cast<std::uint64_t>(num(doc, "seed", 0, (1LL << 53) - 1));
    s.dtMicros = num(doc, "dt_us", 1000, 100000);
    s.maxTicks = static_cast<std::uint64_t>(num(doc, "max_ticks", 1, 1000000));
    for (const Value& o : list(doc, "profiles")) {
        AgentProfile p;
        p.id = text(o, "id");
        p.radius = num(o, "radius", 1000, 20000);
        p.speed = static_cast<double>(num(o, "speed_mm_s", 50, 5000)) / 1000.0;
        p.stairSpeed = static_cast<double>(numOr(o, "stair_speed_mm_s", 50, 5000, 600)) / 1000.0;
        p.circulate = o.at("circulate").boolean;
        for (const auto& q : s.profiles)
            if (q.id == p.id) bad("duplicate profile '" + p.id + "'");
        s.profiles.push_back(p);
    }
    std::int64_t total = 0;
    for (const Value& o : list(doc, "groups")) {
        SpawnGroup g;
        g.id = text(o, "id");
        const std::string profile = text(o, "profile");
        g.profile = -1;
        for (std::size_t i = 0; i < s.profiles.size(); ++i)
            if (s.profiles[i].id == profile) g.profile = static_cast<int>(i);
        if (g.profile < 0) bad("unknown profile '" + profile + "'");
        g.floor = floorOf(scene, o);
        g.count = static_cast<int>(num(o, "count", 1, 20000));
        total += g.count;
        g.zone = points(o, "zone", 3);
        s.groups.push_back(std::move(g));
    }
    if (total > 20000) bad("more than 20000 agents");
    for (const Value& o : list(doc, "movers")) {
        Mover m;
        m.id = text(o, "id");
        m.floor = floorOf(scene, o);
        m.radius = num(o, "radius", 500, 50000);
        m.speed = static_cast<double>(num(o, "speed_mm_s", 1, 5000)) / 1000.0;
        m.path = points(o, "path", 2);
        for (std::size_t i = 0; i < m.path.size(); ++i)
            if (m.path[i] == m.path[(i + 1) % m.path.size()]) bad("mover '" + m.id + "' repeats a path point");
        s.movers.push_back(std::move(m));
    }
    std::set<std::string> added;
    for (const Value& o : list(doc, "perturbations")) {
        Perturbation p;
        p.tick = static_cast<std::uint64_t>(num(o, "tick", 0, 1000000));
        const std::string kind = text(o, "kind");
        if (kind == "add_obstacle") {
            p.kind = Perturbation::Kind::AddObstacle;
            p.obstacle = parseObstacle(dump(o.at("obstacle")), scene);
            Scene probe = scene;
            probe.obstacles.push_back(p.obstacle);
            validate(probe);
            if (!added.insert(p.obstacle.id).second) bad("duplicate obstacle '" + p.obstacle.id + "'");
        } else if (kind == "block_stair") {
            p.kind = Perturbation::Kind::BlockStair;
            const std::string id = text(o, "target");
            for (std::size_t i = 0; i < scene.stairs.size(); ++i)
                if (scene.stairs[i].id == id) p.target = static_cast<int>(i);
            if (p.target < 0) bad("unknown stair '" + id + "'");
        } else if (kind == "jam_door") {
            p.kind = Perturbation::Kind::JamDoor;
            const std::string id = text(o, "target");
            for (std::size_t i = 0; i < scene.doors.size(); ++i)
                if (scene.doors[i].id == id) p.target = static_cast<int>(i);
            if (p.target < 0) bad("unknown door '" + id + "'");
        } else {
            bad("unknown perturbation '" + kind + "'");
        }
        s.perturbations.push_back(std::move(p));
    }
    std::stable_sort(s.perturbations.begin(), s.perturbations.end(), [](const auto& a, const auto& b) { return a.tick < b.tick; });
    return s;
}

// Shortest-path tree to the exits over the eroded meshes of all floors, for one body size. Metres.
struct EvacuationSim::Router {
    struct Node {
        double dist = kInf;
        std::int32_t next = -1; // triangle on the same floor
        std::int32_t edge = -1; // edge leading to `next`
        std::int32_t stair = -1;
        std::int32_t portal = -1; // next door or stair on the way
        D2 at{};                  // where the path enters `next`, or the goal itself
    };
    std::vector<FloorMesh> meshes;
    std::vector<std::vector<Node>> nodes;
    std::vector<std::vector<D2>> pts;
    double radius;

    Router(const Scene& s, const AgentProfile& p) : radius(toMetres(p.radius)) {
        for (std::size_t f = 0; f < s.floors.size(); ++f) {
            meshes.push_back(FloorMesh::build(s, static_cast<int>(f), p.radius));
            nodes.emplace_back(meshes.back().triangles().size());
            pts.emplace_back();
            for (P2 q : meshes.back().points()) pts.back().push_back(metres(q));
        }
        struct DoorLine {
            D2 a, b;
            int floor, door;
        };
        std::vector<DoorLine> lines;
        for (std::size_t d = 0; d < s.doors.size(); ++d) {
            const DoorFrame fr = doorFrame(s, s.doors[d]);
            const double k = 1.0 / kUnitsPerMetre;
            lines.push_back({(fr.centre - fr.along * fr.halfWidth) * k, (fr.centre + fr.along * fr.halfWidth) * k, fr.floor, static_cast<int>(d)});
        }
        const auto doorOn = [&](int f, D2 p0, D2 p1) {
            for (const DoorLine& l : lines) {
                if (l.floor != f) continue;
                const double o1 = cross(l.b - l.a, p0 - l.a), o2 = cross(l.b - l.a, p1 - l.a);
                const double o3 = cross(p1 - p0, l.a - p0), o4 = cross(p1 - p0, l.b - p0);
                if ((o1 > 0) != (o2 > 0) && (o3 > 0) != (o4 > 0)) return l.door;
            }
            return -1;
        };
        struct Link {
            int stair, floor;
            std::int32_t tri;
            D2 here, there;
        };
        std::map<std::pair<int, std::int32_t>, std::vector<Link>> links; // keyed by the far landing
        for (std::size_t i = 0; i < s.stairs.size(); ++i) {
            const Stair& st = s.stairs[i];
            if (st.blocked) continue;
            const std::int32_t ta = meshes[st.from].locate(raw(st.a)), tb = meshes[st.to].locate(raw(st.b));
            if (ta < 0 || tb < 0) continue;
            links[{st.to, tb}].push_back({static_cast<int>(i), st.from, ta, metres(st.a), metres(st.b)});
            links[{st.from, ta}].push_back({static_cast<int>(i), st.to, tb, metres(st.b), metres(st.a)});
        }
        using Item = std::pair<double, std::pair<int, std::int32_t>>;
        std::priority_queue<Item, std::vector<Item>, std::greater<Item>> pq;
        for (const Door& d : s.doors) {
            if (!d.isExit || !d.passable()) continue;
            const int f = s.walls[d.wall].floor;
            const D2 g = exitGoal(s, d);
            const std::int32_t t = meshes[f].locate(g);
            if (t < 0 || nodes[f][t].dist == 0.0) continue;
            nodes[f][t].dist = 0.0;
            nodes[f][t].at = g * (1.0 / kUnitsPerMetre);
            pq.push({0.0, {f, t}});
        }
        while (!pq.empty()) {
            const auto [dist, key] = pq.top();
            pq.pop();
            const auto [f, t] = key;
            if (dist > nodes[f][t].dist) continue;
            const Node here = nodes[f][t];
            const auto& tri = meshes[f].triangles()[t];
            for (int e = 0; e < 3; ++e) {
                const std::int32_t nb = tri.n[e];
                if (nb < 0) continue;
                const D2 mid = (pts[f][tri.v[(e + 1) % 3]] + pts[f][tri.v[(e + 2) % 3]]) * 0.5;
                const double cand = dist + norm(mid - here.at);
                if (cand >= nodes[f][nb].dist) continue;
                int back = 0;
                while (meshes[f].triangles()[nb].n[back] != t) ++back;
                const int door = doorOn(f, mid, here.at);
                nodes[f][nb] = {cand, t, back, -1, door >= 0 ? door : here.portal, mid};
                pq.push({cand, {f, nb}});
            }
            const auto it = links.find(key);
            if (it == links.end()) continue;
            for (const Link& l : it->second) {
                const Stair& st = s.stairs[l.stair];
                const double cand = dist + norm(l.there - here.at) + toMetres(st.length) * p.speed / p.stairSpeed;
                if (cand >= nodes[l.floor][l.tri].dist) continue;
                nodes[l.floor][l.tri] = {cand, -1, -1, l.stair, static_cast<std::int32_t>(s.doors.size()) + l.stair, l.here};
                pq.push({cand, {l.floor, l.tri}});
            }
        }
    }

    std::int32_t locate(int f, D2 p) const { return meshes[f].locate(p * kUnitsPerMetre); }

    // First corner on the shortest way out from p (funnel algorithm over the triangle path).
    D2 steerTarget(int f, std::int32_t t, D2 p) const {
        D2 left{}, right{};
        bool open = false;
        for (int hops = 0; hops < 256; ++hops) {
            const Node& n = nodes[f][t];
            D2 l, r;
            if (n.next < 0) {
                l = r = n.at;
            } else {
                const auto& tri = meshes[f].triangles()[t];
                r = pts[f][tri.v[(n.edge + 1) % 3]];
                l = pts[f][tri.v[(n.edge + 2) % 3]];
                const D2 w = l - r;
                const double len = norm(w), pull = std::min(0.05, 0.25 * len); // do not aim at the bare corner
                if (len > 0.0) {
                    r = r + w * (pull / len);
                    l = l - w * (pull / len);
                }
            }
            if (!open) {
                left = l;
                right = r;
                open = true;
            } else {
                if (cross(right - p, l - p) < 0.0) return right; // everything ahead is right of the funnel
                if (cross(left - p, r - p) > 0.0) return left;
                if (cross(right - p, r - p) >= 0.0) right = r;
                if (cross(left - p, l - p) <= 0.0) left = l;
            }
            if (n.next < 0) return n.at;
            t = n.next;
        }
        return (left + right) * 0.5;
    }

    // Moves from p (in t) towards q without leaving the mesh, sliding along its boundary.
    D2 walk(int f, std::int32_t t, D2 p, D2 q) const {
        const D2 start = p;
        const auto& mesh = meshes[f].triangles();
        const auto& v = pts[f];
        int came = -1;
        for (int steps = 0; steps < 96; ++steps) {
            const auto& tri = mesh[t];
            double first = 2.0;
            int exit = -1;
            for (int e = 0; e < 3; ++e) {
                if (e == came) continue;
                const D2 a = v[tri.v[(e + 1) % 3]], b = v[tri.v[(e + 2) % 3]];
                const double sq = cross(b - a, q - a);
                if (sq >= 0.0) continue;
                const double sp = std::max(0.0, cross(b - a, p - a));
                const double s = sp / (sp - sq);
                if (s < first) {
                    first = s;
                    exit = e;
                }
            }
            if (exit < 0) return meshes[f].locate(q * kUnitsPerMetre) >= 0 ? q : start;
            p = p + (q - p) * first;
            const std::int32_t nb = tri.n[exit];
            if (nb >= 0) {
                came = 0;
                while (mesh[nb].n[came] != t) ++came;
                t = nb;
                continue;
            }
            const D2 a = v[tri.v[(exit + 1) % 3]], b = v[tri.v[(exit + 2) % 3]];
            const D2 along = unit(b - a), inward{-along.y, along.x};
            q = p + along * dot(q - p, along) + inward * 1e-7;
            p = p + inward * 1e-7;
            came = -1;
            if (norm(q - p) < 1e-9) break;
        }
        return meshes[f].locate(p * kUnitsPerMetre) >= 0 ? p : start;
    }

    D2 nearestFree(int f, D2 p) const {
        double best = kInf;
        D2 out = p;
        const auto& mesh = meshes[f].triangles();
        for (std::size_t t = 0; t < mesh.size(); ++t) {
            const D2 g = meshes[f].centroid(static_cast<std::int32_t>(t)) * (1.0 / kUnitsPerMetre);
            for (int e = 0; e < 3; ++e) {
                const D2 c = closestOnSegment(pts[f][mesh[t].v[e]], pts[f][mesh[t].v[(e + 1) % 3]], p);
                if (norm(c - p) >= best) continue;
                const D2 q = c + unit(g - c) * std::min(1e-4, 0.5 * norm(g - c));
                if (meshes[f].locate(q * kUnitsPerMetre) < 0) continue;
                best = norm(c - p);
                out = q;
            }
        }
        return out;
    }
};

EvacuationSim::~EvacuationSim() = default;

void EvacuationSim::heatFrame(int floor, D2& lo, int& w, int& h) const {
    const Poly& o = base_.floors[floor].outline;
    P2 a = o[0], b = o[0];
    for (P2 p : o) {
        a = {std::min(a.x, p.x), std::min(a.y, p.y)};
        b = {std::max(b.x, p.x), std::max(b.y, p.y)};
    }
    lo = metres(a);
    w = 2 * static_cast<int>(std::ceil(toMetres(b.x - a.x))); // an even count, so 2 x 2 cells make 1 m2
    h = 2 * static_cast<int>(std::ceil(toMetres(b.y - a.y)));
}

EvacuationSim::EvacuationSim(Scene scene, Scenario scenario, std::uint64_t history)
    : base_(std::move(scene)), scenario_(std::move(scenario)), rng_(scenario_.seed), log_(history) {
    codec_.component<AgentState>("agent").component<MoverState>("mover").component<PortalState>("portal").component<FloorLoad>("floor");
    applyPerturbations(false);

    for (std::size_t f = 0; f < base_.floors.size(); ++f) {
        D2 lo;
        int w, h;
        heatFrame(static_cast<int>(f), lo, w, h);
        if (static_cast<double>(w) * h > 4e6) throw Error("scenario.invalid", "floor is too large to simulate");
        FloorLoad load;
        load.agentTicks.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
        const auto e = reg_.create();
        reg_.add<FloorLoad>(e, std::move(load));
        floorIds_.push_back(e);
    }
    for (std::size_t i = 0; i < base_.doors.size() + base_.stairs.size(); ++i) {
        PortalState p;
        if (i >= base_.doors.size())
            p.laneFree.assign(static_cast<std::size_t>(std::max<std::int64_t>(1, base_.stairs[i - base_.doors.size()].width / 6000)), 0);
        const auto e = reg_.create();
        reg_.add<PortalState>(e, std::move(p));
        portalIds_.push_back(e);
    }
    for (const Mover& m : scenario_.movers) {
        const D2 p = metres(m.path[0]);
        const auto e = reg_.create();
        reg_.add<MoverState>(e, {p.x, p.y, 0});
        moverIds_.push_back(e);
    }

    struct Placed {
        D2 p;
        double r;
        int floor;
    };
    std::vector<Placed> placed;
    for (const SpawnGroup& g : scenario_.groups) {
        const Router& router = *routers_[g.profile];
        P2 lo = g.zone[0], hi = lo;
        for (P2 p : g.zone) {
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y)};
        }
        for (int i = 0; i < g.count; ++i) {
            bool ok = false;
            for (int attempt = 0; attempt < 4000 && !ok; ++attempt) {
                const D2 u{static_cast<double>(lo.x) + rng_.nextDouble() * static_cast<double>(hi.x - lo.x),
                           static_cast<double>(lo.y) + rng_.nextDouble() * static_cast<double>(hi.y - lo.y)};
                if (!insidePolygon(g.zone, {roundUnits(u.x), roundUnits(u.y)}) || router.meshes[g.floor].locate(u) < 0) continue;
                const D2 p = u * (1.0 / kUnitsPerMetre);
                ok = std::none_of(placed.begin(), placed.end(), [&](const Placed& q) {
                    return q.floor == g.floor && norm(q.p - p) < q.r + router.radius;
                });
                if (!ok) continue;
                placed.push_back({p, router.radius, g.floor});
                AgentState a;
                a.x = a.startX = p.x;
                a.y = a.startY = p.y;
                a.floor = a.startFloor = g.floor;
                a.profile = g.profile;
                const auto e = reg_.create();
                reg_.add<AgentState>(e, a);
                agentIds_.push_back(e);
            }
            if (!ok) throw Error("scenario.no_space", "group '" + g.id + "' does not fit in its zone");
        }
    }
    capture(false);
}

void EvacuationSim::applyPerturbations(bool stepping) {
    std::size_t n = 0;
    while (n < scenario_.perturbations.size() &&
           (scenario_.perturbations[n].tick < tick_ || (stepping && scenario_.perturbations[n].tick == tick_)))
        ++n;
    if (active_ && n == applied_) return;
    applied_ = n;
    active_ = std::make_unique<Scene>(base_);
    for (std::size_t i = 0; i < n; ++i) {
        const Perturbation& p = scenario_.perturbations[i];
        if (p.kind == Perturbation::Kind::BlockStair) active_->stairs[p.target].blocked = true;
        if (p.kind == Perturbation::Kind::JamDoor) active_->doors[p.target].state = DoorState::Jammed;
        if (p.kind == Perturbation::Kind::AddObstacle) active_->obstacles.push_back(p.obstacle);
    }
    routers_.clear();
    for (const AgentProfile& p : scenario_.profiles) routers_.push_back(std::make_unique<Router>(*active_, p));
}

void EvacuationSim::capture(bool advanceChain) {
    Bytes state;
    Writer w(state);
    w(tick_);
    w(rng_.state());
    codec_.encode(reg_, state);
    state_ = Sha256::of(state.data(), state.size());
    Sha256 link;
    if (advanceChain) link.update(chain_.data(), chain_.size());
    else link.update("chora.chain-v1");
    link.update(state_.data(), state_.size());
    chain_ = link.finish();
    if (chainLog_.empty()) chainFirst_ = tick_;
    chainLog_.push_back(chain_);
    log_.push(tick_, state);
}

bool EvacuationSim::rewind(std::uint64_t tick) {
    if (!log_.holds(tick)) return false;
    const Bytes state = log_.truncate(tick);
    Reader r(state.data(), state.size());
    std::uint64_t rng;
    r(tick_);
    r(rng);
    rng_.setState(rng);
    codec_.decode(r, reg_);
    state_ = Sha256::of(state.data(), state.size());
    chainLog_.resize(static_cast<std::size_t>(tick - chainFirst_ + 1));
    chain_ = chainLog_.back();
    applyPerturbations(false);
    return true;
}

std::vector<std::string> EvacuationSim::chain(std::uint64_t from, std::uint64_t to) const {
    std::vector<std::string> out;
    for (std::uint64_t t = std::max(from, chainFirst_); t <= to && t - chainFirst_ < chainLog_.size(); ++t)
        out.push_back(hex(chainLog_[static_cast<std::size_t>(t - chainFirst_)]));
    return out;
}

void EvacuationSim::step() {
    applyPerturbations(true);
    const double dt = scenario_.dt();
    const std::size_t doors = base_.doors.size();
    const std::size_t n = agentIds_.size();
    std::vector<AgentState*> agent(n);
    for (std::size_t i = 0; i < n; ++i) agent[i] = &reg_.get<AgentState>(agentIds_[i]);

    // Discs that take part in contacts: agents on a floor, then movers.
    struct Disc {
        D2 p;
        double r;
        std::int32_t floor;
        std::int32_t who; // agent index, or n + mover index
    };
    std::vector<Disc> discs;
    std::vector<std::int32_t> slot(n, -1);
    std::vector<D2> desired(n);

    for (std::size_t i = 0; i < n; ++i) {
        AgentState& a = *agent[i];
        const AgentProfile& prof = scenario_.profiles[a.profile];
        const Router& router = *routers_[a.profile];
        if (a.status == AgentStatus::OnStair && a.arrive <= tick_) {
            const Stair& s = active_->stairs[a.stair];
            const bool down = a.floor == s.from;
            const D2 p = metres(down ? s.b : s.a);
            a.floor = down ? s.to : s.from;
            a.x = p.x;
            a.y = p.y;
            a.stair = -1;
            a.status = AgentStatus::Walking;
        }
        if (a.status == AgentStatus::OnStair || a.status == AgentStatus::Out) continue;
        std::int32_t t = router.locate(a.floor, {a.x, a.y});
        if (t < 0) { // something was put down on top of this person
            const D2 p = router.nearestFree(a.floor, {a.x, a.y});
            a.x = p.x;
            a.y = p.y;
            t = router.locate(a.floor, p);
        }
        const bool routed = t >= 0 && router.nodes[a.floor][t].dist < kInf;
        a.status = routed ? AgentStatus::Walking : AgentStatus::Stranded;
        const D2 p{a.x, a.y};
        if (routed) {
            const Router::Node& node = router.nodes[a.floor][t];
            if (node.stair >= 0 && norm(node.at - p) < 0.6) {
                PortalState& portal = reg_.get<PortalState>(portalIds_[doors + static_cast<std::size_t>(node.stair)]);
                const auto lane = std::min_element(portal.laneFree.begin(), portal.laneFree.end());
                if (*lane <= tick_) {
                    const Stair& s = active_->stairs[node.stair];
                    a.arrive = tick_ + static_cast<std::uint64_t>(std::ceil(toMetres(s.length) / prof.stairSpeed / dt));
                    *lane = tick_ + static_cast<std::uint64_t>(std::ceil(0.7 / prof.stairSpeed / dt)); // people 0.7 m apart
                    a.stair = node.stair;
                    a.status = AgentStatus::OnStair;
                    a.vx = a.vy = 0.0;
                    ++portal.passed;
                    continue;
                }
            }
            const D2 dir = unit(router.steerTarget(a.floor, t, p) - p);
            const double wobble = (rng_.nextDouble() - 0.5) * 0.3; // breaks symmetric jams
            desired[i] = unit(dir + D2{-dir.y, dir.x} * wobble) * prof.speed;
        }
        slot[i] = static_cast<std::int32_t>(discs.size());
        discs.push_back({p, router.radius, a.floor, static_cast<std::int32_t>(i)});
    }
    for (std::size_t m = 0; m < moverIds_.size(); ++m) {
        MoverState& s = reg_.get<MoverState>(moverIds_[m]);
        const Mover& def = scenario_.movers[m];
        double left = def.speed * dt;
        D2 p{s.x, s.y};
        for (int guard = 0; left > 0.0 && guard < 64; ++guard) {
            const D2 to = metres(def.path[static_cast<std::size_t>(s.leg + 1) % def.path.size()]);
            const double d = norm(to - p);
            if (d > left) {
                p = p + (to - p) * (left / d);
                break;
            }
            p = to;
            left -= d;
            s.leg = static_cast<std::int32_t>(static_cast<std::size_t>(s.leg + 1) % def.path.size());
        }
        s.x = p.x;
        s.y = p.y;
        discs.push_back({p, toMetres(def.radius), def.floor, static_cast<std::int32_t>(n + m)});
    }

    // Sweep and prune along x, ties by index, so the pair list never depends on memory layout.
    constexpr double kPersonalSpace = 0.3;
    std::vector<std::int32_t> order(discs.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = static_cast<std::int32_t>(i);
    std::sort(order.begin(), order.end(), [&](std::int32_t a, std::int32_t b) {
        const double xa = discs[a].p.x - discs[a].r, xb = discs[b].p.x - discs[b].r;
        return xa != xb ? xa < xb : a < b;
    });
    std::vector<std::pair<std::int32_t, std::int32_t>> pairs;
    for (std::size_t i = 0; i < order.size(); ++i) {
        const Disc& a = discs[order[i]];
        for (std::size_t j = i + 1; j < order.size(); ++j) {
            const Disc& b = discs[order[j]];
            if (b.p.x - b.r > a.p.x + a.r + kPersonalSpace) break;
            if (a.floor != b.floor || std::fabs(a.p.y - b.p.y) > a.r + b.r + kPersonalSpace) continue;
            pairs.push_back(std::minmax(order[i], order[j]));
        }
    }
    std::sort(pairs.begin(), pairs.end());

    // Social force: relax to the desired velocity, keep distance, resist contact.
    std::vector<D2> force(discs.size());
    for (const auto& [i, j] : pairs) {
        const D2 d = discs[i].p - discs[j].p;
        const double dist = norm(d), touch = discs[i].r + discs[j].r;
        if (dist >= touch + kPersonalSpace) continue;
        const D2 dir = dist > 1e-9 ? d * (1.0 / dist) : D2{1.0, 0.0};
        const double near = std::min(1.0, (touch + kPersonalSpace - dist) / kPersonalSpace);
        const D2 f = dir * (1.5 * near * near + 60.0 * std::max(0.0, touch - dist));
        force[i] = force[i] + f;
        force[j] = force[j] - f;
    }
    const auto place = [&](std::size_t i, D2 to) {
        const AgentState& a = *agent[i];
        const Router& router = *routers_[a.profile];
        const D2 from = discs[slot[i]].p;
        const std::int32_t t = router.locate(a.floor, from);
        return t < 0 ? from : router.walk(a.floor, t, from, to);
    };
    for (std::size_t i = 0; i < n; ++i) {
        if (slot[i] < 0) continue;
        AgentState& a = *agent[i];
        const double speed = scenario_.profiles[a.profile].speed;
        const D2 v0{a.vx, a.vy};
        D2 v = v0 + ((desired[i] - v0) * 2.0 + force[slot[i]]) * dt;
        const double mag = norm(v);
        if (mag > 1.3 * speed) v = v * (1.3 * speed / mag);
        discs[slot[i]].p = place(i, discs[slot[i]].p + v * dt);
    }
    // Remaining overlap is shared out over a few passes, all read before any is written.
    for (int pass = 0; pass < 4; ++pass) {
        std::vector<D2> push(discs.size());
        bool any = false;
        for (const auto& [i, j] : pairs) {
            const D2 d = discs[i].p - discs[j].p;
            const double dist = norm(d), over = discs[i].r + discs[j].r - dist;
            if (over <= 0.0) continue;
            const D2 dir = dist > 1e-9 ? d * (1.0 / dist) : D2{1.0, 0.0};
            const bool jMoves = discs[j].who < static_cast<std::int32_t>(n), iMoves = discs[i].who < static_cast<std::int32_t>(n);
            if (iMoves) push[i] = push[i] + dir * (jMoves ? 0.5 * over : over);
            if (jMoves) push[j] = push[j] - dir * (iMoves ? 0.5 * over : over);
            any = true;
        }
        if (!any) break;
        for (std::size_t i = 0; i < n; ++i)
            if (slot[i] >= 0 && dot(push[slot[i]], push[slot[i]]) > 0.0) discs[slot[i]].p = place(i, discs[slot[i]].p + push[slot[i]] * 0.7);
    }

    std::vector<std::uint64_t> queue(portalIds_.size(), 0);
    std::vector<std::vector<std::uint32_t>> density(base_.floors.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (slot[i] < 0) continue;
        AgentState& a = *agent[i];
        const AgentProfile& prof = scenario_.profiles[a.profile];
        const Router& router = *routers_[a.profile];
        const D2 p = discs[slot[i]].p;
        a.vx = (p.x - a.x) / dt;
        a.vy = (p.y - a.y) / dt;
        a.x = p.x;
        a.y = p.y;

        FloorLoad& load = reg_.get<FloorLoad>(floorIds_[a.floor]);
        D2 lo;
        int w, h;
        heatFrame(a.floor, lo, w, h);
        const int cx = static_cast<int>(std::floor((p.x - lo.x) / kHeatCell)), cy = static_cast<int>(std::floor((p.y - lo.y) / kHeatCell));
        if (cx >= 0 && cy >= 0 && cx < w && cy < h) {
            ++load.agentTicks[static_cast<std::size_t>(cy) * static_cast<std::size_t>(w) + static_cast<std::size_t>(cx)];
            auto& d = density[a.floor];
            d.resize(static_cast<std::size_t>(w / 2) * static_cast<std::size_t>(h / 2), 0);
            ++d[static_cast<std::size_t>(cy / 2) * static_cast<std::size_t>(w / 2) + static_cast<std::size_t>(cx / 2)];
        }
        const std::int32_t t = router.locate(a.floor, p);
        if (t < 0) ++load.encroachments;
        if (a.status != AgentStatus::Walking || t < 0) continue;

        const std::int32_t portal = router.nodes[a.floor][t].portal;
        if (portal >= 0 && norm({a.vx, a.vy}) < 0.4 * prof.speed) {
            D2 at;
            if (portal < static_cast<std::int32_t>(doors)) {
                at = doorFrame(*active_, active_->doors[portal]).centre * (1.0 / kUnitsPerMetre);
            } else {
                const Stair& s = active_->stairs[static_cast<std::size_t>(portal) - doors];
                at = metres(s.from == a.floor ? s.a : s.b);
            }
            if (norm(at - p) < 4.0) ++queue[portal];
        }
        for (std::size_t d = 0; d < doors; ++d) {
            const Door& door = active_->doors[d];
            if (!door.isExit || !door.passable() || active_->walls[door.wall].floor != a.floor) continue;
            const DoorFrame f = doorFrame(*active_, door);
            const D2 rel = p * kUnitsPerMetre - f.centre;
            if (std::fabs(dot(rel, f.along)) > f.halfWidth + 5000.0 || dot(rel, f.normal) < f.halfThickness + 2000.0) continue;
            ++reg_.get<PortalState>(portalIds_[d]).passed;
            ++a.trips;
            a.vx = a.vy = 0.0;
            if (prof.circulate) {
                a.x = a.startX;
                a.y = a.startY;
                a.floor = a.startFloor;
            } else {
                a.status = AgentStatus::Out;
                a.outTick = tick_ + 1;
            }
            break;
        }
    }
    for (std::size_t i = 0; i < queue.size(); ++i) {
        PortalState& p = reg_.get<PortalState>(portalIds_[i]);
        p.waitTicks += queue[i];
        p.peakQueue = std::max(p.peakQueue, queue[i]);
    }
    for (std::size_t f = 0; f < density.size(); ++f) {
        FloorLoad& load = reg_.get<FloorLoad>(floorIds_[f]);
        for (std::uint32_t d : density[f]) {
            load.peakPerCell = std::max(load.peakPerCell, d);
            if (d >= static_cast<std::uint32_t>(kCrushDensity)) load.crushTicks += d;
        }
    }
    // Independent check of the mesh: measure real distances to the solids once a second.
    if (tick_ % static_cast<std::uint64_t>(std::max<std::int64_t>(1, 1000000 / scenario_.dtMicros)) == 0) {
        for (std::size_t f = 0; f < base_.floors.size(); ++f) {
            const FloorBlockers solids = floorBlockers(*active_, static_cast<int>(f));
            for (std::size_t i = 0; i < n; ++i) {
                const AgentState& a = *agent[i];
                if (a.floor != static_cast<std::int32_t>(f) || a.status != AgentStatus::Walking) continue;
                const D2 p = D2{a.x, a.y} * kUnitsPerMetre;
                const double r = static_cast<double>(scenario_.profiles[a.profile].radius);
                for (const Blocker& b : solids.solids)
                    if (convexGap(toD2(b.shape), {p}).distance < r - 10.0) ++reg_.get<FloorLoad>(floorIds_[f]).encroachments;
            }
        }
    }
    ++tick_;
    capture(true);
}

bool EvacuationSim::finished() const {
    for (const auto e : agentIds_) {
        const AgentStatus s = reg_.get<AgentState>(e).status;
        if (s == AgentStatus::Walking || s == AgentStatus::OnStair) return false;
    }
    return applied_ == scenario_.perturbations.size() || agentIds_.empty() ||
           std::all_of(agentIds_.begin(), agentIds_.end(), [&](auto e) { return reg_.get<AgentState>(e).status == AgentStatus::Out; });
}

std::uint64_t EvacuationSim::run(std::uint64_t maxSteps) {
    std::uint64_t done = 0;
    while (done < maxSteps && tick_ < scenario_.maxTicks && !finished()) {
        step();
        ++done;
    }
    return done;
}

std::vector<AgentState> EvacuationSim::agents() const {
    std::vector<AgentState> out;
    for (const auto e : agentIds_) out.push_back(reg_.get<AgentState>(e));
    return out;
}

EvacuationSim::Heat EvacuationSim::heat(int floor) const {
    Heat h;
    D2 lo;
    heatFrame(floor, lo, h.width, h.height);
    h.originX = lo.x;
    h.originY = lo.y;
    h.agentTicks = reg_.get<FloorLoad>(floorIds_[floor]).agentTicks;
    return h;
}

EvacuationReport EvacuationSim::report() const {
    EvacuationReport r;
    r.ticks = tick_;
    r.agents = static_cast<std::int64_t>(agentIds_.size());
    std::vector<std::int64_t> times;
    for (const auto e : agentIds_) {
        const AgentState& a = reg_.get<AgentState>(e);
        if (a.status == AgentStatus::Out) times.push_back(static_cast<std::int64_t>(a.outTick));
        else if (a.status == AgentStatus::Stranded) ++r.stranded;
        else ++r.remaining;
    }
    std::sort(times.begin(), times.end());
    r.out = static_cast<std::int64_t>(times.size());
    // Shares are of everyone, so people who never get out push the percentile to "never".
    const auto share = [&](std::int64_t percent) {
        const std::int64_t k = (r.agents * percent + 99) / 100;
        return k >= 1 && k <= r.out ? times[static_cast<std::size_t>(k - 1)] : std::int64_t{-1};
    };
    r.t50 = share(50);
    r.t95 = share(95);
    r.t99 = share(99);
    std::uint64_t worstDoor = 0, worst = 0;
    for (std::size_t i = 0; i < portalIds_.size(); ++i) {
        const PortalState& p = reg_.get<PortalState>(portalIds_[i]);
        const bool door = i < base_.doors.size();
        const std::string& id = door ? base_.doors[i].id : base_.stairs[i - base_.doors.size()].id;
        r.portals.push_back({id, static_cast<double>(p.waitTicks) * scenario_.dt(), p.peakQueue, p.passed});
        if (door && p.waitTicks > worstDoor) {
            worstDoor = p.waitTicks;
            r.bottleneck = id;
        }
        if (p.waitTicks > worst) {
            worst = p.waitTicks;
            r.bottleneckPortal = id;
        }
    }
    for (const auto e : floorIds_) {
        const FloorLoad& l = reg_.get<FloorLoad>(e);
        r.crushPersonSeconds += static_cast<double>(l.crushTicks) * scenario_.dt();
        r.peakDensity = std::max(r.peakDensity, l.peakPerCell);
        r.encroachments += l.encroachments;
    }
    return r;
}

} // namespace chora
