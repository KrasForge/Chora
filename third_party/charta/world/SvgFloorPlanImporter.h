#pragma once

#include "core/ecs/Registry.h"
#include "core/ecs/components/Components.h"
#include "world/detail/XmlScan.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <string>
#include <vector>

namespace IKore::world {

struct Box {
    ecs::Vec3 center{};
    ecs::Vec3 size{1.0f, 1.0f, 1.0f};
    float yaw = 0.0f; // radians around +Y
};

struct FloorPlan {
    std::vector<Box> walls;
    std::vector<Box> doors;
    Box floor{};
    bool hasFloor = false;
};

struct ImportOptions {
    float scale = 1.0f;
    float wallHeight = 3.0f;
    float wallThickness = 0.2f;
    float floorThickness = 0.1f;
    bool generateFloor = true;
};

namespace detail {

struct SvgPt {
    double x = 0.0;
    double y = 0.0;
};

struct SvgSeg {
    SvgPt a{};
    SvgPt b{};
    bool opening = false;
};

inline bool isOpeningTag(const std::string& attrs) {
    const std::string tag = xmlAttr(attrs, "class") + " " + xmlAttr(attrs, "id");
    return tag.find("door") != std::string::npos || tag.find("opening") != std::string::npos;
}

inline std::vector<SvgPt> parsePointList(const std::string& text) {
    std::vector<double> coords;
    std::size_t idx = 0;
    while (idx < text.size()) {
        if (std::isspace(static_cast<unsigned char>(text[idx])) || text[idx] == ',') {
            ++idx;
            continue;
        }
        char* stop = nullptr;
        const double num = std::strtod(text.c_str() + idx, &stop);
        if (stop == text.c_str() + idx) {
            ++idx;
            continue;
        }
        coords.push_back(num);
        idx = static_cast<std::size_t>(stop - text.c_str());
    }
    std::vector<SvgPt> pts;
    pts.reserve(coords.size() / 2);
    for (std::size_t i = 0; i + 1 < coords.size(); i += 2) pts.push_back({coords[i], coords[i + 1]});
    return pts;
}

inline void parseSvgPath(const std::string& d, bool opening, std::vector<SvgSeg>& out) {
    std::size_t idx = 0;
    const auto skip = [&] {
        while (idx < d.size() && (std::isspace(static_cast<unsigned char>(d[idx])) || d[idx] == ',')) ++idx;
    };
    const auto takeNum = [&](double& val) -> bool {
        skip();
        if (idx >= d.size()) return false;
        char* stop = nullptr;
        const double parsed = std::strtod(d.c_str() + idx, &stop);
        if (stop == d.c_str() + idx) return false;
        val = parsed;
        idx = static_cast<std::size_t>(stop - d.c_str());
        return true;
    };

    SvgPt pen{};
    SvgPt subStart{};
    bool started = false;
    char op = 0;
    while (idx < d.size()) {
        skip();
        if (idx >= d.size()) break;
        if (std::isalpha(static_cast<unsigned char>(d[idx]))) op = d[idx++];
        if (!op) break;

        const bool relative = op >= 'a' && op <= 'z';
        const char upper = static_cast<char>(std::toupper(static_cast<unsigned char>(op)));
        if (upper == 'M') {
            double x = 0.0, y = 0.0;
            if (!takeNum(x) || !takeNum(y)) break;
            if (relative && started) {
                x += pen.x;
                y += pen.y;
            }
            pen = subStart = {x, y};
            started = true;
            op = relative ? 'l' : 'L';
        } else if (upper == 'L') {
            double x = 0.0, y = 0.0;
            if (!takeNum(x) || !takeNum(y)) break;
            const SvgPt dst = relative ? SvgPt{pen.x + x, pen.y + y} : SvgPt{x, y};
            out.push_back({pen, dst, opening});
            pen = dst;
        } else if (upper == 'H') {
            double x = 0.0;
            if (!takeNum(x)) break;
            const SvgPt dst{relative ? pen.x + x : x, pen.y};
            out.push_back({pen, dst, opening});
            pen = dst;
        } else if (upper == 'V') {
            double y = 0.0;
            if (!takeNum(y)) break;
            const SvgPt dst{pen.x, relative ? pen.y + y : y};
            out.push_back({pen, dst, opening});
            pen = dst;
        } else if (upper == 'Z') {
            if (started) {
                out.push_back({pen, subStart, opening});
                pen = subStart;
            }
            op = 0;
        } else {
            break;
        }
    }
}

inline std::vector<SvgSeg> collectSvgSegments(const std::string& svg) {
    std::vector<SvgSeg> segs;
    std::size_t pos = 0;
    while (pos < svg.size()) {
        const std::size_t lt = svg.find('<', pos);
        if (lt == std::string::npos) break;
        if (svg.compare(lt, 4, "<!--") == 0) {
            const std::size_t close = svg.find("-->", lt + 4);
            pos = close == std::string::npos ? svg.size() : close + 3;
            continue;
        }
        const std::size_t p = lt + 1;
        if (p < svg.size() && (svg[p] == '/' || svg[p] == '!' || svg[p] == '?')) {
            const std::size_t gt = svg.find('>', p);
            pos = gt == std::string::npos ? svg.size() : gt + 1;
            continue;
        }
        std::size_t nameEnd = p;
        while (nameEnd < svg.size() &&
               (std::isalnum(static_cast<unsigned char>(svg[nameEnd])) || svg[nameEnd] == '_')) {
            ++nameEnd;
        }
        const std::string elem = svg.substr(p, nameEnd - p);
        const std::size_t gt = svg.find('>', nameEnd);
        if (gt == std::string::npos) break;
        std::size_t attrEnd = gt;
        if (attrEnd > nameEnd && svg[attrEnd - 1] == '/') --attrEnd;
        const std::string attrs = svg.substr(nameEnd, attrEnd - nameEnd);
        pos = gt + 1;

        const bool opening = isOpeningTag(attrs);
        if (elem == "line") {
            segs.push_back({{xmlDouble(xmlAttr(attrs, "x1")), xmlDouble(xmlAttr(attrs, "y1"))},
                            {xmlDouble(xmlAttr(attrs, "x2")), xmlDouble(xmlAttr(attrs, "y2"))},
                            opening});
        } else if (elem == "rect") {
            const double x = xmlDouble(xmlAttr(attrs, "x"));
            const double y = xmlDouble(xmlAttr(attrs, "y"));
            const double w = xmlDouble(xmlAttr(attrs, "width"));
            const double h = xmlDouble(xmlAttr(attrs, "height"));
            const SvgPt corners[4] = {{x, y}, {x + w, y}, {x + w, y + h}, {x, y + h}};
            for (int k = 0; k < 4; ++k) segs.push_back({corners[k], corners[(k + 1) & 3], opening});
        } else if (elem == "polyline" || elem == "polygon") {
            const auto pts = parsePointList(xmlAttr(attrs, "points"));
            for (std::size_t k = 0; k + 1 < pts.size(); ++k) segs.push_back({pts[k], pts[k + 1], opening});
            if (elem == "polygon" && pts.size() > 2) segs.push_back({pts.back(), pts.front(), opening});
        } else if (elem == "path") {
            parseSvgPath(xmlAttr(attrs, "d"), opening, segs);
        }
    }
    return segs;
}

} // namespace detail

inline FloorPlan importString(const std::string& svg, const ImportOptions& options = {}) {
    FloorPlan plan;
    const auto segs = detail::collectSvgSegments(svg);
    if (segs.empty()) return plan;

    double loX = segs[0].a.x, hiX = segs[0].a.x;
    double loY = segs[0].a.y, hiY = segs[0].a.y;
    const auto expand = [&](const detail::SvgPt& pt) {
        loX = std::min(loX, pt.x);
        hiX = std::max(hiX, pt.x);
        loY = std::min(loY, pt.y);
        hiY = std::max(hiY, pt.y);
    };

    const float sc = options.scale;
    const float midY = options.wallHeight * 0.5f;
    for (const auto& seg : segs) {
        expand(seg.a);
        expand(seg.b);
        const double dx = seg.b.x - seg.a.x;
        const double dy = seg.b.y - seg.a.y;
        const double dist = std::hypot(dx, dy);
        if (dist <= 0.0) continue;

        Box box;
        box.center = {static_cast<float>((seg.a.x + seg.b.x) * 0.5) * sc, midY,
                      static_cast<float>((seg.a.y + seg.b.y) * 0.5) * sc};
        box.size = {static_cast<float>(dist) * sc, options.wallHeight, options.wallThickness};
        box.yaw = static_cast<float>(std::atan2(dy, dx));
        (seg.opening ? plan.doors : plan.walls).push_back(box);
    }

    if (options.generateFloor) {
        plan.floor.center = {static_cast<float>((loX + hiX) * 0.5) * sc, -options.floorThickness * 0.5f,
                             static_cast<float>((loY + hiY) * 0.5) * sc};
        plan.floor.size = {static_cast<float>(hiX - loX) * sc, options.floorThickness,
                           static_cast<float>(hiY - loY) * sc};
        plan.hasFloor = true;
    }
    return plan;
}

inline std::size_t emitToRegistry(const FloorPlan& plan, ecs::Registry& reg) {
    std::size_t total = 0;
    const auto spawn = [&](const Box& b) {
        const ecs::Entity e = reg.create();
        reg.add<ecs::Transform>(e, ecs::Transform{b.center, {0.0f, b.yaw, 0.0f}, b.size});
        ++total;
    };
    for (const auto& wall : plan.walls) spawn(wall);
    if (plan.hasFloor) spawn(plan.floor);
    return total;
}

} // namespace IKore::world
