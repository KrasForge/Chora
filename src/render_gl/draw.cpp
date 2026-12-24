#include "render_gl/draw.h"

#include "DebugFont8x8.h"
#include "chora/core/math.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace chora::render {
namespace {

constexpr Rgb kPaper = 0xffffff, kInk = 0x191919, kSoft = 0x666666, kGrid = 0xe6e6e6, kEdge = 0xd2d6db, kOther = 0xa3a8ae, kSeries = 0x257de0, kAlarm = 0xdc3c3d;
constexpr Rgb kCluster[3] = {0x257de0, 0xf47230, 0x00b894}; // no fourth colour can be told apart from all of these by everyone
constexpr std::array<Rgb, 13> kRamp = {0xcce3fd, 0xb6d5f8, 0x9dc8f7, 0x84b9f3, 0x6aabf1, 0x519ced, 0x338ced, 0x257de0, 0x2370cd, 0x1b64be, 0x1757ac, 0x0f4a96, 0x0e3d7e};
constexpr Rgb kCold = 0x1757ac, kMiddle = 0xefefef, kHot = 0xc22f30;
constexpr double kChar = 8;

struct P {
    double x = 0, y = 0;
};
struct Box {
    double x0, y0, x1, y1;
    double w() const { return x1 - x0; }
    double h() const { return y1 - y0; }
};

struct Pen {
    Frame& f;
    // Snapping to 1/8 pixel keeps every vertex away from a rounding decision in the rasterizer.
    static float snap(double v) { return static_cast<float>(std::floor(v * 8.0 + 0.5) / 8.0); }
    void corner(P p, Rgb c) {
        f.overlay.push_back({snap(p.x), snap(p.y), 0, static_cast<std::uint8_t>(c >> 16), static_cast<std::uint8_t>(c >> 8), static_cast<std::uint8_t>(c), 255});
    }
    void triangle(P a, P b, P c, Rgb col) {
        corner(a, col);
        corner(b, col);
        corner(c, col);
    }
    void rect(double x0, double y0, double x1, double y1, Rgb c) {
        triangle({x0, y0}, {x1, y0}, {x1, y1}, c);
        triangle({x0, y0}, {x1, y1}, {x0, y1}, c);
    }
    void line(P a, P b, double width, Rgb c) {
        const double dx = b.x - a.x, dy = b.y - a.y, len = std::sqrt(dx * dx + dy * dy);
        if (!(len > 1e-6)) return;
        const double ux = 0.5 * width * dx / len, uy = 0.5 * width * dy / len;
        const P p{a.x - ux + uy, a.y - uy - ux}, q{b.x + ux + uy, b.y + uy - ux}, r{b.x + ux - uy, b.y + uy + ux}, s{a.x - ux - uy, a.y - uy + ux};
        triangle(p, q, r, c);
        triangle(p, r, s, c);
    }
    void disc(P at, double r, Rgb c) {
        const int n = r < 5 ? 8 : 24;
        P last{at.x + r, at.y};
        for (int i = 1; i <= n; ++i) {
            const double t = 2 * math::kPi * i / n;
            const P next{at.x + r * math::cos(t), at.y + r * math::sin(t)};
            triangle(at, last, next, c);
            last = next;
        }
    }
    void text(double x, double y, const std::string& s, Rgb c) {
        x = std::floor(x);
        y = std::floor(y);
        for (const char ch : s) {
            const int g = static_cast<unsigned char>(ch) - IKore::render::kDebugFontFirstChar;
            const auto& rows = IKore::render::kDebugFont8x8[g >= 0 && g < 95 ? g : '?' - 32];
            for (int r = 0; r < 8; ++r)
                for (int b = 0; b < 8; ++b) {
                    if (!(rows[r] >> b & 1)) continue;
                    int e = b;
                    while (e + 1 < 8 && rows[r] >> (e + 1) & 1) ++e;
                    rect(x + b, y + r, x + e + 1, y + r + 1, c);
                    b = e;
                }
            x += kChar;
        }
    }
};

double wide(const std::string& s) { return kChar * static_cast<double>(s.size()); }
std::string fitted(const std::string& s, double pixels) {
    const auto n = static_cast<std::size_t>(std::max(0.0, pixels / kChar));
    if (s.size() <= n) return s;
    return n < 4 ? s.substr(0, n) : s.substr(0, n - 2) + "..";
}
std::string number(double v) {
    char raw[32];
    std::snprintf(raw, sizeof raw, "%.4g", v == 0 ? 0.0 : v);
    std::string out = raw;
    std::replace(out.begin(), out.end(), ',', '.'); // a locale may have put it there
    return out;
}

Frame page(int width, int height, const std::string& title) {
    if (width < 240 || height < 160 || width > 2048 || height > 2048) throw Error("render.size", "a picture is 240 x 160 to 2048 x 2048 pixels");
    Frame f;
    f.width = width;
    f.height = height;
    f.background = kPaper;
    Pen{f}.text(12, 12, fitted(title, width - 24), kInk);
    return f;
}

struct Range {
    double low = HUGE_VAL, high = -HUGE_VAL;
    void add(double v) {
        if (!std::isfinite(v)) return;
        low = std::min(low, v);
        high = std::max(high, v);
    }
    void widen(double share) { // never empty, never a width of zero
        if (low > high) low = 0, high = 1;
        double d = (high - low) * share;
        if (!(high - low > 1e-12 * std::max(std::fabs(low), std::fabs(high)))) d = low == 0 ? 0.5 : 0.05 * std::fabs(low);
        if (!std::isfinite(d) || !std::isfinite(high - low)) throw Error("render.range", "the values are too large to draw");
        low -= d;
        high += d;
    }
};

// Whole multiples of 1, 2 or 5 times a power of ten.
std::vector<double> ticks(const Range& r, int about) {
    const double raw = (r.high - r.low) / about;
    double unit = 1;
    while (unit > raw) unit /= 10;
    while (unit * 10 <= raw) unit *= 10;
    const double step = unit * (raw > 5 * unit ? 10 : raw > 2 * unit ? 5 : raw > unit ? 2 : 1);
    std::vector<double> out;
    for (double k = std::ceil(r.low / step); k * step <= r.high && out.size() < 50; ++k) out.push_back(k * step);
    return out;
}

void panel(Pen& pen, const Box& b, const Panel& p, bool names) {
    if (p.xs.size() != p.ys.size()) throw Error("render.data", "x and y differ in length");
    Range rx, ry;
    for (const double v : p.xs) rx.add(v);
    for (const double v : p.ys) ry.add(v);
    for (const double v : p.marks) rx.add(v);
    rx.widen(p.line && names && p.at < 0 ? 0.0 : 0.02);
    ry.widen(0.06);
    const auto at = [&](double x, double y) { return P{b.x0 + (x - rx.low) / (rx.high - rx.low) * b.w(), b.y1 - (y - ry.low) / (ry.high - ry.low) * b.h()}; };

    for (const double v : ticks(ry, std::max(2, static_cast<int>(b.h() / 45)))) {
        const double y = std::floor(at(rx.low, v).y);
        pen.rect(b.x0, y, b.x1, y + 1, kGrid);
        const std::string s = number(v);
        pen.text(b.x0 - 8 - wide(s), y - 4, s, kSoft);
    }
    for (const double v : ticks(rx, std::max(2, static_cast<int>(b.w() / 110)))) {
        const double x = std::floor(at(v, ry.low).x);
        pen.rect(x, b.y0, x + 1, b.y1, kGrid);
        if (!names) continue;
        const std::string s = number(v);
        pen.text(std::clamp(x - wide(s) / 2, b.x0 - 8, b.x1 - wide(s) + 8), b.y1 + 6, s, kSoft);
    }
    pen.rect(b.x0, b.y1, b.x1, b.y1 + 1, kSoft);
    pen.text(b.x0, b.y0 - 14, fitted(p.y, b.w()), kInk);
    if (names) {
        const std::string s = fitted(p.x, b.w());
        pen.text(b.x1 - wide(s), b.y1 + 20, s, kInk);
    }
    for (const double v : p.marks) {
        const double x = std::floor(at(v, ry.low).x);
        for (double y = b.y0; y < b.y1; y += 8) pen.rect(x, y, x + 1, std::min(y + 5, b.y1), p.line ? kAlarm : kSoft);
    }

    const std::size_t n = p.xs.size();
    if (!p.line) {
        for (std::size_t i = 0; i < n; ++i)
            if (std::isfinite(p.xs[i]) && std::isfinite(p.ys[i])) {
                const P q = at(p.xs[i], p.ys[i]);
                pen.rect(q.x - 1, q.y - 1, q.x + 1, q.y + 1, kSeries);
            }
    } else {
        // A long series that runs to the right shrinks to the extremes of each pixel column, so no peak is lost.
        const bool dense = static_cast<double>(n) > 4 * b.w() && std::is_sorted(p.xs.begin(), p.xs.end());
        P last;
        bool have = false;
        double column = -1, top = 0, bottom = 0;
        const auto flush = [&] {
            if (column >= 0 && bottom - top > 1) pen.line({column + 0.5, top}, {column + 0.5, bottom}, 2, kSeries);
        };
        for (std::size_t i = 0; i < n; ++i) {
            if (!std::isfinite(p.xs[i]) || !std::isfinite(p.ys[i])) {
                have = false;
                continue;
            }
            const P q = at(p.xs[i], p.ys[i]);
            if (dense && have && std::floor(q.x) == column) {
                top = std::min(top, q.y);
                bottom = std::max(bottom, q.y);
                last = q;
                continue;
            }
            if (dense) flush();
            if (have) pen.line(last, q, 2, kSeries);
            else pen.disc(q, 1.5, kSeries);
            column = std::floor(q.x);
            top = bottom = q.y;
            last = q;
            have = true;
        }
        if (dense) flush();
    }
    if (p.at >= 0 && static_cast<std::size_t>(p.at) < n) {
        const auto i = static_cast<std::size_t>(p.at);
        if (std::isfinite(p.xs[i]) && std::isfinite(p.ys[i])) {
            const P q = at(p.xs[i], p.ys[i]);
            pen.disc(q, 7, kPaper);
            pen.disc(q, 5, kAlarm);
            const std::string s = number(p.ys[i]);
            const double x = q.x + 12 + wide(s) > b.x1 ? q.x - 12 - wide(s) : q.x + 12, y = q.y - 20 >= b.y0 ? q.y - 20 : q.y + 12;
            pen.text(x, y, s, kInk);
        }
    }
}

Rgb mix(Rgb a, Rgb b, double t) {
    Rgb out = 0;
    for (const int s : {16, 8, 0}) {
        const double x = a >> s & 255, y = b >> s & 255;
        out |= static_cast<Rgb>(std::floor(x + (y - x) * t + 0.5)) << s;
    }
    return out;
}
Rgb colour(double t, bool centred) { // t from 0 to 1, in 64 steps so that a wide area is one run
    t = std::floor(std::clamp(t, 0.0, 1.0) * 64 + 0.5) / 64;
    if (centred) return t < 0.5 ? mix(kCold, kMiddle, 2 * t) : mix(kMiddle, kHot, 2 * t - 1);
    const double at = t * (kRamp.size() - 1);
    const auto i = std::min(static_cast<std::size_t>(at), kRamp.size() - 2);
    return mix(kRamp[i], kRamp[i + 1], at - static_cast<double>(i));
}

} // namespace

Frame drawChart(int width, int height, const std::string& title, const std::vector<Panel>& panels) {
    if (panels.empty() || panels.size() > 8) throw Error("render.panels", "a chart has 1 to 8 panels");
    std::size_t points = 0;
    for (const Panel& p : panels) points += p.xs.size();
    if (points > 2000000) throw Error("render.data", "a chart has at most 2,000,000 points");
    Frame f = page(width, height, title);
    Pen pen{f};
    const double top = 32, bottom = height - 40.0, gap = 26, each = (bottom - top - gap * static_cast<double>(panels.size())) / static_cast<double>(panels.size());
    if (each < 24) throw Error("render.size", "the picture is too low for so many panels");
    double y = top + gap;
    for (std::size_t i = 0; i < panels.size(); ++i, y += each + gap) panel(pen, {92, y, width - 20.0, y + each}, panels[i], i + 1 == panels.size());
    return f;
}

Frame drawSlice(int width, int height, const std::string& title, const Slice& s) {
    if (!s.nx || !s.ny || s.nx > 4096 || s.ny > 4096 || s.values.size() != std::size_t{s.nx} * s.ny) throw Error("render.data", "a slice has up to 4096 x 4096 cells");
    if (!(s.dx > 0 && s.dy > 0) || !std::isfinite(s.dx * s.nx) || !std::isfinite(s.dy * s.ny)) throw Error("render.data", "cells have a positive size");
    if (!std::isfinite(s.low) || !std::isfinite(s.high) || !std::isfinite(s.high - s.low)) throw Error("render.range", "the values are too large to draw");
    Frame f = page(width, height, title);
    Pen pen{f};
    const Box room{92, 44, width - 130.0, height - 48.0};
    const double k = std::min(room.w() / (s.nx * s.dx), room.h() / (s.ny * s.dy)), w = k * s.nx * s.dx, h = k * s.ny * s.dy;
    const Box b{room.x0, room.y0 + (room.h() - h) / 2, room.x0 + w, room.y0 + (room.h() + h) / 2};
    const double span = s.high > s.low ? s.high - s.low : 1;

    // More cells than sample points: draw one value for each half pixel, the one farthest from the low end (or from zero).
    const std::uint32_t columns = std::min(s.nx, static_cast<std::uint32_t>(std::max(1.0, std::ceil(2 * w)))), rows = std::min(s.ny, static_cast<std::uint32_t>(std::max(1.0, std::ceil(2 * h))));
    const auto part = [](std::uint32_t i, std::uint32_t of, std::uint32_t n) { return static_cast<std::uint32_t>(std::uint64_t{i} * n / of); };
    bool holes = false;
    for (std::uint32_t r = 0; r < rows; ++r) {
        const double y1 = b.y1 - h * r / rows, y0 = b.y1 - h * (r + 1) / rows;
        std::uint32_t from = 0;
        Rgb run = kPaper;
        for (std::uint32_t c = 0; c <= columns; ++c) {
            Rgb now = kPaper;
            if (c < columns) {
                double best = NAN;
                for (std::uint32_t j = part(r, rows, s.ny); j < part(r + 1, rows, s.ny); ++j)
                    for (std::uint32_t i = part(c, columns, s.nx); i < part(c + 1, columns, s.nx); ++i) {
                        const double v = s.values[std::size_t{j} * s.nx + i];
                        if (std::isfinite(v) && (std::isnan(best) || (s.centred ? std::fabs(v) > std::fabs(best) : v > best))) best = v;
                    }
                holes = holes || std::isnan(best);
                if (!std::isnan(best)) now = colour((best - s.low) / span, s.centred);
            }
            if (c == columns || now != run) {
                if (run != kPaper) pen.rect(b.x0 + w * from / columns, y0, b.x0 + w * c / columns, y1, run);
                from = c;
                run = now;
            }
        }
    }
    pen.rect(b.x0 - 1, b.y0 - 1, b.x1 + 1, b.y0, kSoft);
    pen.rect(b.x0 - 1, b.y1, b.x1 + 1, b.y1 + 1, kSoft);
    pen.rect(b.x0 - 1, b.y0, b.x0, b.y1, kSoft);
    pen.rect(b.x1, b.y0, b.x1 + 1, b.y1, kSoft);
    const Range across{0, s.nx * s.dx}, up{0, s.ny * s.dy};
    for (const double v : ticks(across, std::max(2, static_cast<int>(w / 110)))) {
        const double x = std::floor(b.x0 + v * k);
        const std::string t = number(v);
        pen.rect(x, b.y1 + 1, x + 1, b.y1 + 5, kSoft);
        pen.text(x - wide(t) / 2, b.y1 + 8, t, kSoft);
    }
    for (const double v : ticks(up, std::max(2, static_cast<int>(h / 45)))) {
        const double y = std::floor(b.y1 - v * k);
        const std::string t = number(v);
        pen.rect(b.x0 - 5, y, b.x0 - 1, y + 1, kSoft);
        pen.text(b.x0 - 9 - wide(t), y - 4, t, kSoft);
    }
    pen.text(b.x0, b.y1 + 22, fitted(s.x + " in m" + (holes ? ", white: open air" : ""), width - b.x0 - 8), kInk);
    pen.text(b.x0, b.y0 - 14, fitted(s.y + " in m", w), kInk);

    const double bx = width - 108.0, by0 = room.y0 + 14, by1 = room.y1;
    for (int i = 0; i < 64; ++i) pen.rect(bx, by1 - (by1 - by0) * (i + 1) / 64, bx + 14, by1 - (by1 - by0) * i / 64, colour((i + 0.5) / 64, s.centred));
    pen.text(bx, by0 - 14, fitted(s.unit, 100), kInk);
    for (int i = 0; i <= 4; ++i) pen.text(bx + 20, by1 - (by1 - by0) * i / 4 - 4, number(s.low + span * i / 4), kSoft);
    return f;
}

Frame drawGraph(int width, int height, const std::string& title, const GraphView& g) {
    if (!g.nodes || g.nodes > 1000000 || g.edges > 4000000) throw Error("render.data", "a graph to draw has up to 1,000,000 nodes and 4,000,000 edges");
    // The three largest clusters get a colour; ties go to the smaller number.
    std::vector<std::pair<std::size_t, std::uint32_t>> count;
    if (g.cluster)
        for (std::size_t i = 0; i < g.nodes; ++i) {
            if (g.cluster[i] >= g.nodes) throw Error("render.data", "a cluster has a number beyond the nodes");
            if (g.cluster[i] >= count.size()) count.resize(std::size_t{g.cluster[i]} + 1);
            ++count[g.cluster[i]].first;
        }
    for (std::size_t i = 0; i < count.size(); ++i) count[i].second = static_cast<std::uint32_t>(i);
    if (g.focus >= 0 && (static_cast<std::size_t>(g.focus) >= count.size() || !count[static_cast<std::size_t>(g.focus)].first)) throw Error("render.focus", "there is no cluster " + std::to_string(g.focus));
    std::vector<Rgb> paint(count.size(), kOther);
    std::sort(count.begin(), count.end(), [](const auto& a, const auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
    if (g.focus >= 0) paint[static_cast<std::size_t>(g.focus)] = kCluster[0];
    else
        for (std::size_t i = 0; i < std::min<std::size_t>(3, count.size()); ++i) paint[count[i].second] = kCluster[i];
    const auto shown = [&](std::size_t i) { return g.focus < 0 || g.cluster[i] == static_cast<std::uint32_t>(g.focus); };

    Range rx, ry;
    for (std::size_t i = 0; i < g.nodes; ++i) {
        if (!std::isfinite(g.position[2 * i]) || !std::isfinite(g.position[2 * i + 1])) throw Error("render.data", "a position is not a number");
        if (shown(i)) rx.add(g.position[2 * i]), ry.add(g.position[2 * i + 1]);
    }
    rx.widen(0.02);
    ry.widen(0.02);
    Frame f = page(width, height, title);
    Pen pen{f};
    const Box b{16, 32, width - 16.0, height - 28.0};
    const double k = std::min(b.w() / (rx.high - rx.low), b.h() / (ry.high - ry.low));
    const double cx = (b.x0 + b.x1) / 2, cy = (b.y0 + b.y1) / 2, mx = (rx.low + rx.high) / 2, my = (ry.low + ry.high) / 2;
    const auto at = [&](std::size_t i) { return P{cx + (g.position[2 * i] - mx) * k, cy - (g.position[2 * i + 1] - my) * k}; };
    const auto inside = [&](P p) { return p.x >= b.x0 - 8 && p.x <= b.x1 + 8 && p.y >= b.y0 - 8 && p.y <= b.y1 + 8; };
    for (std::size_t e = 0; e < g.edges; ++e) {
        const std::uint32_t s = g.edge[2 * e], t = g.edge[2 * e + 1];
        if (s >= g.nodes || t >= g.nodes) throw Error("render.data", "an edge names a node that does not exist");
        if (g.focus >= 0 && !(shown(s) && shown(t))) continue;
        pen.line(at(s), at(t), g.edges > 5000 ? 0.5 : 1, kEdge);
    }
    const double base = std::clamp(0.35 * std::sqrt(b.w() * b.h() / static_cast<double>(g.nodes)), 0.75, 6.0);
    for (const bool front : {false, true}) // coloured clusters on top of the grey rest
        for (std::size_t i = 0; i < g.nodes; ++i) {
            const Rgb c = g.cluster ? paint[g.cluster[i]] : kCluster[0];
            if ((c != kOther) != front || !shown(i) || !inside(at(i))) continue;
            const double r = base * std::clamp(g.size ? std::sqrt(static_cast<double>(g.size[i])) : 1.0, 0.6, 3.0);
            if (r < 1.25) pen.rect(at(i).x - r, at(i).y - r, at(i).x + r, at(i).y + r, c);
            else pen.disc(at(i), r, c);
        }
    // Which colour is which cluster, and how many nodes it has.
    double x = 16;
    const double y = height - 18.0;
    const auto entry = [&](Rgb c, const std::string& s) {
        if (x + 14 + wide(s) > width - 8) return;
        pen.rect(x, y - 1, x + 10, y + 9, c);
        pen.text(x + 14, y, s, kInk);
        x += 14 + wide(s) + 18;
    };
    std::size_t rest = 0;
    for (std::size_t i = 0; i < count.size(); ++i) {
        const Rgb c = paint[count[i].second];
        if (c != kOther) entry(c, "cluster " + std::to_string(count[i].second) + ": " + std::to_string(count[i].first));
        else rest += count[i].first;
    }
    if (rest && g.focus < 0) entry(kOther, "others: " + std::to_string(rest));
    return f;
}

} // namespace chora::render
