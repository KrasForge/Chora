#include "cv/Rectify.h"
#include "cv/Vectorize.h"
#include "importers/Importers.h"
#include "navmesh/Cdt.h"
#include "world/SvgFloorPlanImporter.h"

#include <map>
#include <set>

namespace chora::importers {
namespace {

struct Line {
    D2 a, b;
};
struct Opening {
    D2 a, b;
    bool exit;
};
constexpr double kCollinear = 1500.0; // 15 cm: how far a door may sit off its wall's centreline
constexpr std::size_t kMaxLines = 20000;

double alongOf(D2 a, D2 u, D2 p) { return dot(p - a, u); }

// Outer boundary of the wall centrelines: everything the outside cannot reach without crossing one.
Poly outerBoundary(const std::vector<std::pair<P2, P2>>& walls) {
    std::vector<Segment> segs;
    P2 lo = walls[0].first, hi = lo;
    for (const auto& [a, b] : walls) {
        segs.push_back({a, b});
        for (P2 p : {a, b}) {
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y)};
        }
    }
    const Cdt cdt({lo.x - 10000, lo.y - 10000}, {hi.x + 10000, hi.y + 10000}, arrange(segs));
    const auto& tris = cdt.triangles();
    const auto& pts = cdt.points();
    std::vector<char> outside(tris.size(), 0);
    std::vector<std::int32_t> stack;
    for (std::size_t t = 0; t < tris.size(); ++t)
        for (int e = 0; e < 3; ++e)
            if (tris[t].n[e] < 0 && !outside[t]) {
                outside[t] = 1;
                stack.push_back(static_cast<std::int32_t>(t));
            }
    while (!stack.empty()) {
        const auto t = stack.back();
        stack.pop_back();
        for (int e = 0; e < 3; ++e) {
            const auto nb = tris[t].n[e];
            if (nb < 0 || tris[t].fixed[e] || outside[nb]) continue;
            outside[nb] = 1;
            stack.push_back(nb);
        }
    }
    // Directed boundary edges with the building on the left. Where the building touches itself at a
    // point, the sharpest right turn keeps the loop simple.
    std::map<P2, std::vector<P2>> next;
    for (std::size_t t = 0; t < tris.size(); ++t) {
        if (outside[t]) continue;
        for (int e = 0; e < 3; ++e)
            if (tris[t].n[e] >= 0 && outside[tris[t].n[e]]) next[pts[tris[t].v[(e + 1) % 3]]].push_back(pts[tris[t].v[(e + 2) % 3]]);
    }
    if (next.empty()) throw Error("plan.open_outline", "outer walls do not close; mark the openings in them as exit doors");
    std::vector<Poly> loops;
    while (!next.empty()) {
        Poly loop;
        P2 at = next.begin()->first;
        const P2 start = at;
        do {
            auto it = next.find(at);
            if (it == next.end()) throw Error("plan.open_outline", "outer boundary cannot be traced");
            auto& outs = it->second;
            std::sort(outs.begin(), outs.end());
            std::size_t pick = 0;
            if (outs.size() > 1 && !loop.empty()) {
                const D2 in = raw(at) - raw(loop.back());
                double best = 10.0;
                for (std::size_t i = 0; i < outs.size(); ++i) {
                    const D2 o = raw(outs[i]) - raw(at);
                    const double turn = det::atan2(cross(in, o), dot(in, o));
                    if (turn < best) {
                        best = turn;
                        pick = i;
                    }
                }
            }
            loop.push_back(at);
            const P2 to = outs[pick];
            outs.erase(outs.begin() + static_cast<std::ptrdiff_t>(pick));
            if (outs.empty()) next.erase(it);
            at = to;
        } while (at != start);
        Poly clean;
        for (std::size_t i = 0; i < loop.size(); ++i)
            if (orient(loop[(i + loop.size() - 1) % loop.size()], loop[i], loop[(i + 1) % loop.size()]) != 0) clean.push_back(loop[i]);
        loops.push_back(std::move(clean));
    }
    std::sort(loops.begin(), loops.end(), [](const Poly& a, const Poly& b) { return twiceArea(a) > twiceArea(b); });
    if (loops.size() > 1 && twiceArea(loops[1]) > 2 * 100000000LL) // over 1 m2
        throw Error("plan.multiple_buildings", "drawing holds more than one separate building");
    return loops[0];
}

// Puts each opening on a wall, joining the two wall pieces beside it when it was drawn as a gap.
Plan assemble(std::vector<Line> lines, const std::vector<Opening>& openings) {
    if (lines.empty()) throw Error("plan.empty", "drawing has no walls");
    if (lines.size() > kMaxLines || openings.size() > kMaxLines) throw Error("limit.lines", "drawing has too many lines");
    struct Pending {
        std::size_t line;
        Opening o;
    };
    std::vector<Pending> pending;
    for (const Opening& o : openings) {
        const D2 span = o.b - o.a;
        const double width = norm(span);
        if (width < 1000.0) throw Error("plan.door", "a door is narrower than 10 cm");
        const D2 u = span * (1.0 / width), mid = (o.a + o.b) * 0.5;
        // Reach of the walls lined up with this opening, on either side of it.
        long before = -1, after = -1, over = -1;
        double beforeAt = -1e300, afterAt = 1e300;
        for (std::size_t i = 0; i < lines.size(); ++i) {
            const Line& l = lines[i];
            if (std::fabs(cross(u, l.a - mid)) > kCollinear || std::fabs(cross(u, l.b - mid)) > kCollinear) continue;
            double lo = alongOf(mid, u, l.a), hi = alongOf(mid, u, l.b);
            if (lo > hi) std::swap(lo, hi);
            if (hi - lo < 1.0) continue;
            if (lo <= -width * 0.5 + 1.0 && hi >= width * 0.5 - 1.0) over = static_cast<long>(i);
            else if (hi <= 0.0 && hi > beforeAt) beforeAt = hi, before = static_cast<long>(i);
            else if (lo >= 0.0 && lo < afterAt) afterAt = lo, after = static_cast<long>(i);
        }
        std::size_t host;
        if (over >= 0) {
            host = static_cast<std::size_t>(over);
        } else {
            if (before < 0 || after < 0 || std::fabs(beforeAt + width * 0.5) > kCollinear || std::fabs(afterAt - width * 0.5) > kCollinear)
                throw Error("plan.door", "a door does not lie on a wall or between two walls");
            const auto far = [&](long i, bool low) {
                const Line& l = lines[static_cast<std::size_t>(i)];
                return (alongOf(mid, u, l.a) < alongOf(mid, u, l.b)) == low ? l.a : l.b;
            };
            const Line joined{far(before, true), far(after, false)};
            const auto keep = static_cast<std::size_t>(std::min(before, after)), drop = static_cast<std::size_t>(std::max(before, after));
            lines[keep] = joined;
            lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(drop));
            for (Pending& p : pending)
                if (p.line == drop) p.line = keep;
                else if (p.line > drop) --p.line;
            host = keep;
        }
        pending.push_back({host, o});
    }

    Plan plan;
    std::vector<int> where(lines.size(), -1);
    std::set<std::pair<P2, P2>> seen;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        for (D2 p : {lines[i].a, lines[i].b})
            if (!(std::fabs(p.x) < static_cast<double>(kMaxCoord) && std::fabs(p.y) < static_cast<double>(kMaxCoord)))
                throw Error("plan.range", "drawing is larger than 20 km or not finite");
        P2 a{roundUnits(lines[i].a.x), roundUnits(lines[i].a.y)}, b{roundUnits(lines[i].b.x), roundUnits(lines[i].b.y)};
        if (b < a) std::swap(a, b);
        if (a == b) continue;
        const auto [it, fresh] = seen.insert({a, b});
        (void)it;
        if (!fresh) continue; // a line drawn twice
        where[i] = static_cast<int>(plan.walls.size());
        plan.walls.push_back({a, b});
    }
    if (plan.walls.empty()) throw Error("plan.empty", "drawing has no walls");
    for (const Pending& p : pending) {
        int w = where[p.line];
        if (w < 0) throw Error("plan.door", "a door lies on a wall that was drawn twice");
        const D2 a = raw(plan.walls[static_cast<std::size_t>(w)].first), d = raw(plan.walls[static_cast<std::size_t>(w)].second) - a;
        const D2 u = d * (1.0 / norm(d));
        plan.doors.push_back({w, roundUnits(dot((p.o.a + p.o.b) * 0.5 - a, u)), roundUnits(std::fabs(dot(p.o.b - p.o.a, u))), p.o.exit});
    }
    plan.outline = outerBoundary(plan.walls);
    return plan;
}

} // namespace

Plan readSvgPlan(const std::string& svg, const crs::ScaleAnchor& anchor, D2 origin) {
    const double k = crs::metresPerDrawingUnit(anchor) * kUnitsPerMetre;
    if (svg.find("transform=") != std::string::npos)
        throw Error("plan.unsupported", "SVG transforms are not supported; flatten the drawing first"); // ignoring one would move walls
    const auto map = [&](double x, double y) { return D2{(x - anchor.a.x) * k + origin.x * kUnitsPerMetre, (anchor.a.y - y) * k + origin.y * kUnitsPerMetre}; };
    std::vector<Line> walls;
    std::vector<Opening> doors;
    // collectSvgSegments drops the element's class, so ask it about one element at a time.
    std::size_t pos = 0;
    while (pos < svg.size()) {
        const std::size_t lt = svg.find('<', pos);
        if (lt == std::string::npos) break;
        std::size_t gt;
        if (svg.compare(lt, 4, "<!--") == 0) {
            gt = svg.find("-->", lt + 4);
            pos = gt == std::string::npos ? svg.size() : gt + 3;
            continue;
        }
        gt = svg.find('>', lt);
        if (gt == std::string::npos) break;
        const std::string tag = svg.substr(lt, gt - lt + 1);
        pos = gt + 1;
        const std::string mark = IKore::world::detail::xmlAttr(tag, "class") + " " + IKore::world::detail::xmlAttr(tag, "id");
        const bool exit = mark.find("exit") != std::string::npos;
        for (const auto& s : IKore::world::detail::collectSvgSegments(tag)) {
            if (walls.size() + doors.size() > kMaxLines) throw Error("limit.lines", "drawing has too many lines");
            const D2 a = map(s.a.x, s.a.y), b = map(s.b.x, s.b.y);
            if (!std::isfinite(a.x + a.y + b.x + b.y)) throw Error("plan.range", "a coordinate is not finite");
            if (norm(b - a) < 1.0) continue;
            if (s.opening || exit) doors.push_back({a, b, exit});
            else walls.push_back({a, b});
        }
    }
    return assemble(std::move(walls), doors);
}

Plan readSketchPlan(const std::uint8_t* pixels, int width, int height, const SketchOptions& opt, const crs::ScaleAnchor& anchor, D2 origin) {
    const double k = crs::metresPerDrawingUnit(anchor) * kUnitsPerMetre;
    if (width < 16 || height < 16 || width > 4096 || height > 4096 || (opt.channels != 1 && opt.channels != 3))
        throw Error("sketch.size", "sketch must be 16 to 4096 pixels a side, grey or RGB");
    if (!(opt.gridPixels >= 1.0 && opt.gridPixels <= 200.0)) throw Error("sketch.size", "snap grid must be 1 to 200 pixels");
    IKore::cv::Image img(width, height, opt.channels);
    img.data.assign(pixels, pixels + img.data.size());
    IKore::cv::VectorizeOptions vo;
    vo.gridSize = static_cast<float>(opt.gridPixels);
    const auto polylines = IKore::cv::vectorizeWalls(img, vo);
    std::vector<Line> walls;
    const auto map = [&](const IKore::cv::Point& p) {
        return D2{(static_cast<double>(p.x) - anchor.a.x) * k + origin.x * kUnitsPerMetre, (anchor.a.y - static_cast<double>(p.y)) * k + origin.y * kUnitsPerMetre};
    };
    for (const auto& line : polylines)
        for (std::size_t i = 0; i + 1 < line.size(); ++i) {
            const Line l{map(line[i]), map(line[i + 1])};
            if (norm(l.b - l.a) >= 1.0) walls.push_back(l);
        }
    if (walls.size() > 2000) throw Error("limit.lines", "sketch has too many lines");

    // A door is a gap between two wall ends that face each other along one line.
    std::vector<Opening> doors;
    const double maxGap = opt.maxDoorMetres * kUnitsPerMetre;
    std::vector<std::pair<D2, D2>> ends; // free end, outward direction
    for (std::size_t i = 0; i < walls.size(); ++i)
        for (int side = 0; side < 2; ++side) {
            const D2 p = side ? walls[i].b : walls[i].a, q = side ? walls[i].a : walls[i].b;
            bool joined = false;
            for (std::size_t j = 0; j < walls.size() && !joined; ++j)
                joined = j != i && norm(closestOnSegment(walls[j].a, walls[j].b, p) - p) < 0.5 * opt.gridPixels * k;
            if (!joined) ends.push_back({p, (p - q) * (1.0 / norm(p - q))});
        }
    std::vector<char> used(ends.size(), 0);
    for (std::size_t i = 0; i < ends.size(); ++i) {
        std::size_t best = ends.size();
        double bestGap = maxGap;
        for (std::size_t j = i + 1; j < ends.size() && !used[i]; ++j) {
            const D2 d = ends[j].first - ends[i].first;
            const double gap = norm(d);
            if (used[j] || gap < 1000.0 || gap >= bestGap || dot(ends[i].second, ends[j].second) > -0.99) continue;
            if (dot(d, ends[i].second) < 0.99 * gap) continue;
            best = j;
            bestGap = gap;
        }
        if (best == ends.size()) continue;
        used[i] = used[best] = 1;
        doors.push_back({ends[i].first, ends[best].first, false});
    }
    Plan plan = assemble(std::move(walls), doors);
    for (auto& d : plan.doors) { // on the outer boundary: an exit
        const D2 a = raw(plan.walls[static_cast<std::size_t>(d.wall)].first), v = raw(plan.walls[static_cast<std::size_t>(d.wall)].second) - a;
        const D2 mid = a + v * (static_cast<double>(d.offset) / norm(v));
        for (std::size_t i = 0; i < plan.outline.size(); ++i)
            if (norm(closestOnSegment(raw(plan.outline[i]), raw(plan.outline[(i + 1) % plan.outline.size()]), mid) - mid) < 20.0) d.exit = true;
    }
    return plan;
}

} // namespace chora::importers
