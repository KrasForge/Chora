#include "importers/Importers.h"

#include <cstring>
#include <map>
#include <set>

namespace chora::importers {
namespace {

[[noreturn]] void badStep(const std::string& what) { throw Error("step.invalid", what); }

// One DATA section entity: `#id = body ;` with comments removed and strings kept.
using Entities = std::map<long, std::string>;

std::vector<long> refs(const std::string& s) {
    std::vector<long> out;
    bool quoted = false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\'') quoted = !quoted;
        if (quoted || s[i] != '#') continue;
        long v = 0;
        std::size_t k = i + 1;
        while (k < s.size() && s[k] >= '0' && s[k] <= '9' && v < 100000000) v = v * 10 + (s[k++] - '0');
        if (k > i + 1) out.push_back(v);
        i = k - 1;
    }
    return out;
}
// Arguments of `keyword(...)` inside an entity, or npos-style empty optional through `found`.
std::string args(const std::string& s, const std::string& keyword, bool& found) {
    found = false;
    for (std::size_t at = s.find(keyword); at != std::string::npos; at = s.find(keyword, at + 1)) {
        const auto word = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; };
        if (at > 0 && word(s[at - 1])) continue;
        const std::size_t open = at + keyword.size();
        if (open >= s.size() || s[open] != '(') continue;
        int depth = 0;
        bool quoted = false;
        for (std::size_t i = open; i < s.size(); ++i) {
            if (s[i] == '\'') quoted = !quoted;
            if (quoted) continue;
            if (s[i] == '(') ++depth;
            if (s[i] == ')' && --depth == 0) {
                found = true;
                return s.substr(open + 1, i - open - 1);
            }
        }
        return {};
    }
    return {};
}

} // namespace

StepInfo scanStep(const std::string& text) {
    if (text.compare(0, 13, "ISO-10303-21;") != 0) badStep("not a STEP file");
    // Strip comments and white space outside strings, and split into statements.
    std::vector<std::string> statements(1);
    bool quoted = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (!quoted && c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
            const std::size_t end = text.find("*/", i + 2);
            if (end == std::string::npos) badStep("comment never ends");
            i = end + 1;
            continue;
        }
        if (c == '\'') quoted = !quoted;
        if (!quoted && c == ';') {
            statements.emplace_back();
            continue;
        }
        if (quoted || (c != ' ' && c != '\n' && c != '\r' && c != '\t')) statements.back() += c;
    }
    if (quoted) badStep("string never ends");

    StepInfo info;
    Entities e;
    bool data = false, ended = false;
    for (const std::string& s : statements) {
        if (s == "DATA" || s.compare(0, 5, "DATA(") == 0) data = true;
        else if (s == "ENDSEC") data = false;
        else if (s == "END-ISO-10303-21") ended = true;
        else if (!data) {
            bool found;
            const std::string a = args(s, "FILE_SCHEMA", found);
            if (found) {
                const std::size_t q = a.find('\''), r = a.find('\'', q + 1);
                if (q != std::string::npos && r != std::string::npos) info.schema = a.substr(q + 1, r - q - 1);
            }
        } else if (!s.empty() && s[0] == '#') {
            const std::size_t eq = s.find('=');
            const std::vector<long> id = refs(s.substr(0, eq));
            if (eq == std::string::npos || id.size() != 1) badStep("malformed entity");
            if (!e.emplace(id[0], s.substr(eq + 1)).second) badStep("duplicate entity number");
        }
    }
    if (!ended || e.empty()) badStep("file is truncated or has no data");

    static const std::map<std::string, double> prefixes{
        {"$", 1.0}, {"*", 1.0}, {".KILO.", 1e3}, {".DECI.", 1e-1}, {".CENTI.", 1e-2}, {".MILLI.", 1e-3}, {".MICRO.", 1e-6}};
    // Length unit entity -> metres. Conversion-based units refer to another length unit.
    const auto unitOf = [&](long id, auto&& self, int depth) -> std::pair<double, std::string> {
        const auto it = e.find(id);
        if (it == e.end() || depth > 4) return {0.0, ""};
        bool length, si, conv, found;
        args(it->second, "LENGTH_UNIT", length);
        if (!length) return {0.0, ""};
        const std::string siArgs = args(it->second, "SI_UNIT", si);
        if (si) {
            const std::size_t comma = siArgs.find(',');
            const auto p = prefixes.find(siArgs.substr(0, comma));
            if (comma == std::string::npos || siArgs.substr(comma + 1) != ".METRE." || p == prefixes.end())
                throw Error("step.unit", "unknown SI length unit");
            std::string name = p->first.size() > 1 ? p->first.substr(1, p->first.size() - 2) + " METRE" : "METRE";
            return {p->second, name};
        }
        const std::string c = args(it->second, "CONVERSION_BASED_UNIT", conv);
        const std::vector<long> to = refs(c);
        if (!conv || to.size() != 1 || !e.count(to[0])) throw Error("step.unit", "length unit has no conversion to metres");
        const std::string& m = e.at(to[0]);
        std::string value = args(m, "LENGTH_MEASURE", found);
        if (!found) value = args(m, "POSITIVE_LENGTH_MEASURE", found);
        if (!found) { // some writers leave the measure's type out: LENGTH_MEASURE_WITH_UNIT(25.4,#n)
            value = args(m, "LENGTH_MEASURE_WITH_UNIT", found);
            value = value.substr(0, value.find(','));
            found = found && !value.empty() && value.find_first_not_of("0123456789.E+-") == std::string::npos;
        }
        const std::vector<long> base = refs(m);
        if (!found || base.size() != 1) throw Error("step.unit", "length unit has no conversion to metres");
        const double k = std::strtod(value.c_str(), nullptr);
        const auto under = self(base[0], self, depth + 1);
        const std::size_t q = c.find('\''), r = c.find('\'', q + 1);
        return {k * under.first, q != std::string::npos && r != std::string::npos ? c.substr(q + 1, r - q - 1) : "UNIT"};
    };
    bool any = false;
    for (const auto& [id, body] : e) {
        (void)id;
        bool found;
        const std::string a = args(body, "GLOBAL_UNIT_ASSIGNED_CONTEXT", found);
        if (!found) continue;
        std::pair<double, std::string> unit{0.0, ""};
        for (const long r : refs(a)) {
            const auto u = unitOf(r, unitOf, 0);
            if (u.first > 0.0) unit = u;
        }
        if (!(unit.first > 0.0)) throw Error("step.unit", "a geometry context declares no length unit");
        if (any && unit.first != info.metresPerUnit) throw Error("step.unit", "geometry contexts disagree about the length unit");
        any = true;
        info.metresPerUnit = unit.first;
        info.unit = unit.second;
    }
    if (!any) throw Error("step.unit", "file declares no length unit");
    if (!(info.metresPerUnit >= 1e-7 && info.metresPerUnit <= 1e4)) throw Error("step.unit", "length unit is implausible");
    return info;
}

namespace {
struct Wkb {
    const std::uint8_t* p;
    std::size_t left;
    std::size_t total = 0;
    [[noreturn]] static void bad(const std::string& what) { throw Error("wkb.invalid", what); }
    void take(std::uint8_t* out, std::size_t n, bool little) {
        if (left < n) bad("value is truncated");
        for (std::size_t i = 0; i < n; ++i) out[little ? i : n - 1 - i] = p[i];
        p += n;
        left -= n;
    }
    std::uint32_t u32(bool little) {
        std::uint8_t b[4];
        take(b, 4, little);
        return static_cast<std::uint32_t>(b[0]) | static_cast<std::uint32_t>(b[1]) << 8 | static_cast<std::uint32_t>(b[2]) << 16 | static_cast<std::uint32_t>(b[3]) << 24;
    }
    double f64(bool little) {
        std::uint8_t b[8];
        take(b, 8, little);
        std::uint64_t v = 0;
        for (int i = 7; i >= 0; --i) v = v << 8 | b[i];
        double d;
        std::memcpy(&d, &v, 8);
        if (!std::isfinite(d)) bad("coordinate is not finite");
        return d;
    }
    void geometry(std::vector<std::vector<RingD>>& out, int depth) {
        std::uint8_t order;
        take(&order, 1, true);
        if (order > 1) bad("unknown byte order");
        const bool little = order == 1;
        std::uint32_t type = u32(little);
        bool z = false;
        if (type & 0x80000000u) z = true;
        if (type & 0x40000000u) throw Error("wkb.unsupported", "measured geometry is not supported");
        if (type & 0x20000000u) u32(little); // EWKB SRID; the layer's CRS metadata decides
        type &= 0x0fffffffu;
        if (type >= 1000 && type < 2000) {
            z = true;
            type -= 1000;
        }
        if (type == 6 && depth == 0) {
            const std::uint32_t n = u32(little);
            if (n > left / 9) bad("value is truncated");
            for (std::uint32_t i = 0; i < n; ++i) geometry(out, 1);
            return;
        }
        if (type != 3) throw Error("wkb.unsupported", "only polygons and multipolygons are supported");
        const std::uint32_t rings = u32(little);
        if (rings > left / 4) bad("value is truncated");
        std::vector<RingD> poly;
        for (std::uint32_t r = 0; r < rings; ++r) {
            const std::uint32_t n = u32(little);
            if (n > left / (z ? 24 : 16)) bad("value is truncated");
            if ((total += n) > kMaxVertices) throw Error("limit.vertices", "geometry has too many points");
            RingD ring;
            for (std::uint32_t i = 0; i < n; ++i) {
                crs::Vec3d v;
                v.x = f64(little);
                v.y = f64(little);
                if (z) v.z = f64(little);
                ring.points.push_back(v);
            }
            if (ring.points.size() < 4) bad("a ring needs at least four points");
            const auto &a = ring.points.front(), &b = ring.points.back();
            if (a.x != b.x || a.y != b.y || a.z != b.z) bad("a ring is not closed");
            ring.points.pop_back();
            poly.push_back(std::move(ring));
        }
        if (!poly.empty()) out.push_back(std::move(poly));
    }
};
} // namespace

std::vector<std::vector<RingD>> readWkbPolygons(const std::uint8_t* data, std::size_t size) {
    Wkb r{data, size};
    std::vector<std::vector<RingD>> out;
    r.geometry(out, 0);
    if (r.left) Wkb::bad("trailing bytes");
    return out;
}

} // namespace chora::importers
