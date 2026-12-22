#include "common/DetMath.h"
#include "render/DebugFont8x8.h"
#include "render_egl/Frame.h"

#include <algorithm>
#include <set>

namespace chora::render {
namespace {

constexpr Rgb kPaper = 0xffffff, kInk = 0x1f2933, kRoom = 0xe4e9ee, kRoomBad = 0xf6c9c4, kWall = 0x3b4754,
              kDoorOpen = 0x2f8f5b, kDoorShut = 0xc9372c, kDoorClosed = 0x7a8794, kObstacle = 0xb08d57, kStair = 0x7d8fb3, kCorridor = 0x9aa5b1,
              kBuilding = 0xcdd3d9, kBad = 0xc9372c, kGood = 0x2f8f5b;
// Light to dark in one hue; the label gives the top value.
constexpr Rgb kHeat[8] = {0xfff3d6, 0xffe0a3, 0xfdc572, 0xf9a24b, 0xef7b33, 0xdb5324, 0xb5321b, 0x7f1d12};
constexpr int kMargin = 28, kHeader = 34, kFooter = 34;

struct Pen {
    Frame& f;
    std::vector<Vertex>* to;
    void vertex(D2 p, double z, Rgb c) {
        // Snapping to 1/8 pixel keeps every vertex far from a rounding decision in the rasterizer.
        const auto snap = [](double v) { return static_cast<float>(std::floor(v * 8.0 + 0.5) / 8.0); };
        to->push_back({snap(p.x), snap(p.y), static_cast<float>(std::floor(std::clamp(z, 0.0, 1.0) * 1048576.0 + 0.5) / 1048576.0),
                       static_cast<std::uint8_t>(c >> 16), static_cast<std::uint8_t>(c >> 8), static_cast<std::uint8_t>(c), 255});
    }
    void tri(D2 a, D2 b, D2 c, Rgb col) {
        vertex(a, 0, col);
        vertex(b, 0, col);
        vertex(c, 0, col);
    }
    void quad(D2 a, D2 b, D2 c, D2 d, Rgb col) {
        tri(a, b, c, col);
        tri(a, c, d, col);
    }
    void rect(double x, double y, double w, double h, Rgb c) { quad({x, y}, {x + w, y}, {x + w, y + h}, {x, y + h}, c); }
    void line(D2 a, D2 b, double width, Rgb c) {
        const D2 d = b - a;
        const double len = norm(d);
        if (len < 1e-6) return;
        const D2 u = d * (0.5 * width / len), n{-u.y, u.x};
        quad(a - u + n, b + u + n, b + u - n, a - u - n, c);
    }
    void ring(D2 at, double radius, double width, Rgb c) {
        const auto on = [&](int i) {
            const double t = i * det::kDegToRad * 15.0;
            return at + D2{det::cos(t), det::sin(t)} * radius;
        };
        for (int i = 0; i < 24; ++i) line(on(i), on(i + 1), width, c);
    }
    double text(double x, double y, const std::string& s, Rgb c) { // 8 px glyphs, returns the end
        x = std::floor(x);
        y = std::floor(y);
        for (char ch : s) {
            const int g = static_cast<unsigned char>(ch) - IKore::render::kDebugFontFirstChar;
            const auto& rows = IKore::render::kDebugFont8x8[g >= 0 && g < 95 ? g : '?' - 32];
            for (int r = 0; r < 8; ++r)
                for (int b = 0; b < 8; ++b) {
                    if (!(rows[r] >> b & 1)) continue;
                    int e = b;
                    while (e + 1 < 8 && rows[r] >> (e + 1) & 1) ++e;
                    rect(x + b, y + r, e - b + 1, 1, c);
                    b = e;
                }
            x += 8;
        }
        return x;
    }
    void tag(D2 at, const std::string& s, Rgb c) { // label on a filled plate that stays inside the picture
        const double w = static_cast<double>(s.size()) * 8.0 + 8.0;
        const double x = std::clamp(at.x, 2.0, std::max(2.0, f.width - w - 2.0)), y = std::clamp(at.y, 2.0, f.height - 16.0);
        rect(x, y, w, 14, c);
        text(x + 4, y + 3, s, kPaper);
    }
};

std::string metresText(double m) { // two decimals without printf's locale
    const auto c = static_cast<std::int64_t>(std::floor(m * 100.0 + 0.5));
    const std::string frac = std::to_string(c % 100);
    return std::to_string(c / 100) + "." + (frac.size() < 2 ? "0" : "") + frac + " m";
}

} // namespace

Frame draw(const Scene& scene, const std::vector<Room>& rooms, const Request& rq) {
    if (rq.floor < 0 || rq.floor >= static_cast<int>(scene.floors.size())) throw Error("render.floor", "no such floor");
    Frame f;
    f.width = rq.width;
    f.height = rq.height;
    f.background = kPaper;
    if (rq.width < 64 || rq.height < 160 || rq.width > 2048 || rq.height > 2048) throw Error("render.size", "picture must be 64 x 160 to 2048 x 2048 pixels");
    const Floor& fl = scene.floors[rq.floor];
    const bool iso = rq.view == Request::View::Isometric;
    const double base = toMetres(fl.z), cut = base + std::min(1.2, toMetres(fl.height)); // walls are cut at 1.2 m
    const auto flat = [&](double x, double y, double z) { return iso ? D2{(x - y) * 0.8660254037844386, -(x + y) * 0.5 - (z - base)} : D2{x, -y}; };

    // Fit the floor, plus the exits outside it, into the picture.
    D2 lo{1e300, 1e300}, hi{-1e300, -1e300};
    const auto grow = [&](D2 p) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y)};
    };
    for (P2 p : fl.outline)
        for (double z : {base, cut}) grow(flat(toMetres(p.x), toMetres(p.y), z));
    if (iso)
        for (const Obstacle& o : scene.obstacles)
            if (o.floor == rq.floor)
                for (P2 p : o.footprint) grow(flat(toMetres(p.x), toMetres(p.y), toMetres(o.z1)));
    const double aw = rq.width - 2.0 * kMargin, ah = rq.height - kHeader - kFooter - 2.0 * kMargin;
    const double k = std::min(aw / std::max(0.1, hi.x - lo.x), ah / std::max(0.1, hi.y - lo.y));
    const D2 shift{kMargin + 0.5 * (aw - k * (hi.x - lo.x)) - k * lo.x, kHeader + kMargin + 0.5 * (ah - k * (hi.y - lo.y)) - k * lo.y};
    const auto px = [&](double x, double y, double z) { return flat(x, y, z) * k + shift; };
    const auto pu = [&](D2 u) { return px(u.x / kUnitsPerMetre, u.y / kUnitsPerMetre, base); };

    Pen pen{f, &f.overlay};
    const std::set<std::string> bad(rq.failedRooms.begin(), rq.failedRooms.end());

    if (iso) {
        pen.to = &f.solid;
        double dLo = 1e300, dHi = -1e300;
        for (P2 p : fl.outline)
            for (double z : {base - 1.0, base + 10.0}) {
                const double d = toMetres(p.x) + toMetres(p.y) - z;
                dLo = std::min(dLo, d - 5.0);
                dHi = std::max(dHi, d + 5.0);
            }
        const auto put = [&](const std::array<double, 3>& v, Rgb c) {
            pen.vertex(px(v[0], v[1], v[2]), (v[0] + v[1] - v[2] - dLo) / (dHi - dLo), c);
        };
        for (const Room& r : rooms)
            if (r.floor == rq.floor)
                for (const auto& t : r.triangles)
                    for (P2 p : t) put({toMetres(p.x), toMetres(p.y), base}, bad.count(r.id) ? kRoomBad : kRoom);
        std::set<std::string> obstacles, doors, shut;
        for (const Obstacle& o : scene.obstacles) obstacles.insert(o.id);
        for (const Door& d : scene.doors) (d.passable() ? doors : shut).insert(d.id);
        Scene low = scene; // lower the walls before meshing, so that the cut shows as a solid cap
        const std::int64_t keep = toUnits(cut - base);
        for (Wall& w : low.walls) w.height = std::min(w.height, keep);
        for (Door& d : low.doors) d.height = std::max(d.height, keep);
        const TriangleSoup soup = triangulate(low);
        for (Triangle t : soup.triangles) {
            const std::string& who = soup.owners[static_cast<std::size_t>(t.owner)];
            const bool thing = obstacles.count(who) > 0;
            const double top = base + toMetres(fl.height), zMin = std::min({t.a[2], t.b[2], t.c[2]}), zMax = std::max({t.a[2], t.b[2], t.c[2]});
            if (zMax <= base + 1e-6 || zMin >= top || (!thing && zMin > cut + 1e-6)) continue;
            bool near = false;
            for (auto* v : {&t.a, &t.b, &t.c}) {
                (*v)[2] = std::clamp((*v)[2], base, thing ? top : cut);
                near = near || insidePolygon(fl.outline, {toUnits((*v)[0]), toUnits((*v)[1])});
            }
            if (!near && !thing && who.rfind("terrain:", 0) == 0) continue;
            const double nx = (t.b[1] - t.a[1]) * (t.c[2] - t.a[2]) - (t.b[2] - t.a[2]) * (t.c[1] - t.a[1]);
            const double ny = (t.b[2] - t.a[2]) * (t.c[0] - t.a[0]) - (t.b[0] - t.a[0]) * (t.c[2] - t.a[2]);
            const double nz = (t.b[0] - t.a[0]) * (t.c[1] - t.a[1]) - (t.b[1] - t.a[1]) * (t.c[0] - t.a[0]);
            const int light = std::fabs(nz) >= std::max(std::fabs(nx), std::fabs(ny)) ? 256 : std::fabs(nx) >= std::fabs(ny) ? 214 : 176;
            const Rgb full = thing ? 0xd2ae78 : shut.count(who) ? 0xd9665c : doors.count(who) ? 0xc3ccd4 : 0x8593a3;
            const Rgb c = (((full >> 16) * static_cast<Rgb>(light)) >> 8) << 16 | (((full >> 8 & 255) * static_cast<Rgb>(light)) >> 8) << 8 | ((full & 255) * static_cast<Rgb>(light)) >> 8;
            put(t.a, c);
            put(t.b, c);
            put(t.c, c);
        }
        pen.to = &f.overlay;
    } else {
        for (const Room& r : rooms)
            if (r.floor == rq.floor)
                for (const auto& t : r.triangles) pen.tri(pu(raw(t[0])), pu(raw(t[1])), pu(raw(t[2])), bad.count(r.id) ? kRoomBad : kRoom);
        if (rq.view == Request::View::Heatmap) {
            const Heat& h = rq.heat;
            if (h.width < 1 || h.height < 1 || h.value.size() != static_cast<std::size_t>(h.width) * static_cast<std::size_t>(h.height))
                throw Error("render.heat", "heatmap has no data");
            const double top = *std::max_element(h.value.begin(), h.value.end());
            for (int y = 0; y < h.height; ++y)
                for (int x = 0; x < h.width; ++x) {
                    const double v = h.value[static_cast<std::size_t>(y) * static_cast<std::size_t>(h.width) + static_cast<std::size_t>(x)];
                    if (!(v > 0.0)) continue;
                    const double x0 = h.originX + x * h.cell, y0 = h.originY + y * h.cell;
                    pen.quad(px(x0, y0, base), px(x0 + h.cell, y0, base), px(x0 + h.cell, y0 + h.cell, base), px(x0, y0 + h.cell, base),
                             kHeat[std::min(7, static_cast<int>(8.0 * v / top))]);
                }
        }
        for (const Building& b : scene.buildings)
            for (std::size_t i = 0; i < b.ring.size(); ++i) pen.line(pu(raw(b.ring[i])), pu(raw(b.ring[(i + 1) % b.ring.size()])), 2, kBuilding);
        for (const Corridor& c : scene.corridors) {
            if (c.floor != rq.floor) continue;
            const D2 a = pu(raw(c.a)), d = pu(raw(c.b)) - a;
            const double len = norm(d);
            for (double s = 0; s < len; s += 12) pen.line(a + d * (s / len), a + d * (std::min(len, s + 6) / len), 1, kCorridor);
        }
        for (const Stair& s : scene.stairs)
            for (int side = 0; side < 2; ++side) {
                if ((side ? s.to : s.from) != rq.floor) continue;
                const D2 p = pu(raw(side ? s.b : s.a));
                const double r = std::max(6.0, 0.5 * k * toMetres(s.width));
                for (int i = -2; i <= 2; ++i) pen.line({p.x - r, p.y + i * r * 0.4}, {p.x + r, p.y + i * r * 0.4}, 2, s.blocked ? kBad : kStair);
            }
        for (const Obstacle& o : scene.obstacles) {
            if (o.floor != rq.floor) continue;
            for (std::size_t i = 1; i + 1 < o.footprint.size(); ++i) pen.tri(pu(raw(o.footprint[0])), pu(raw(o.footprint[i])), pu(raw(o.footprint[i + 1])), kObstacle);
        }
        BlockerOptions only;
        only.obstacles = false;
        for (const Blocker& b : floorBlockers(scene, rq.floor, only).solids) {
            if (b.kind == Blocker::Kind::Building || b.shape.size() < 3) continue;
            for (std::size_t i = 1; i + 1 < b.shape.size(); ++i)
                pen.tri(pu(raw(b.shape[0])), pu(raw(b.shape[i])), pu(raw(b.shape[i + 1])), b.kind == Blocker::Kind::Door ? kDoorShut : kWall);
        }
    }
    for (const Door& d : scene.doors) {
        const DoorFrame fr = doorFrame(scene, d);
        if (fr.floor != rq.floor) continue;
        const Rgb c = !d.passable() ? kDoorShut : d.isExit ? kDoorOpen : kDoorClosed;
        if (!iso) pen.line(pu(fr.centre - fr.along * fr.halfWidth), pu(fr.centre + fr.along * fr.halfWidth), 3, c);
        if (d.isExit) pen.tag(pu(fr.centre + fr.normal * 4000.0) - D2{20, 7}, d.passable() ? "EXIT" : "SHUT", c);
    }
    for (const Callout& c : rq.callouts) {
        const D2 p = pu(c.at);
        const Rgb col = c.failed ? kBad : kGood;
        pen.ring(p, 11, 3, col);
        pen.line(p + D2{8, -8}, p + D2{20, -20}, 2, col);
        pen.tag(p + D2{20, -30}, c.label, col);
    }

    pen.text(kMargin, 14, rq.title.empty() ? "floor " + fl.id : rq.title, kInk);
    const double y = rq.height - kFooter + 8.0;
    if (!iso) { // scale bar: a round length close to 100 px
        double m = 1.0;
        for (double c : {0.1, 0.2, 0.5, 1.0, 2.0, 5.0, 10.0, 20.0, 50.0, 100.0, 200.0, 500.0, 1000.0})
            if (c * k <= 120.0) m = c;
        pen.rect(kMargin, y + 8, m * k, 3, kInk);
        pen.text(kMargin + m * k + 8, y + 5, metresText(m), kInk);
    }
    if (rq.view == Request::View::Heatmap) {
        const double top = *std::max_element(rq.heat.value.begin(), rq.heat.value.end());
        const std::string end = std::to_string(static_cast<std::int64_t>(std::floor(top + 0.5))) + " " + rq.heat.unit;
        double x = rq.width - kMargin - 8.0 * static_cast<double>(end.size()) - 8 * 16 - 24;
        pen.text(x, y + 5, "0", kInk);
        x += 14;
        for (int i = 0; i < 8; ++i) pen.rect(x + 16 * i, y + 2, 16, 12, kHeat[i]);
        pen.text(x + 8 * 16 + 8, y + 5, end, kInk);
    }
    return f;
}

} // namespace chora::render
