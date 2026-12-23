#include "chora/io/viewport.h"

#include "MiniJson.h"

#include <cmath>
#include <cstring>

namespace chora::viewport {
namespace {

using Json = IKore::charta_internal::JsonValue;
constexpr char kMagic[] = "CHORAVP1";
constexpr const char* kTypes[] = {"f32", "u32", "u8"};

struct Rule { // the sections that exist, and the shape of each
    const char* name;
    Type type;
    std::uint32_t components;
};
constexpr Rule kRules[] = {{"node.position", Type::F32, 2}, {"node.size", Type::F32, 1}, {"node.color", Type::U8, 4},  {"node.cluster", Type::U32, 1}, {"edge.nodes", Type::U32, 2},
                           {"edge.color", Type::U8, 4},     {"line.value", Type::F32, 1}, {"line.start", Type::U32, 1}, {"field.value", Type::F32, 1},  {"field.size", Type::U32, 1}};

const Rule& ruleOf(const std::string& name) {
    for (const Rule& r : kRules)
        if (name == r.name) return r;
    throw Error("viewport.section", "unknown section '" + name.substr(0, 60) + "'");
}
std::uint64_t whole(const Json& v, std::uint64_t most, const char* what) {
    if (!v.isNum() || !(v.num >= 0) || v.num > static_cast<double>(most) || v.num != std::floor(v.num)) throw Error("viewport.header", std::string(what) + " must be a whole number up to " + std::to_string(most));
    return static_cast<std::uint64_t>(v.num);
}
bool isDigest(const std::string& s) { return s.empty() || (s.size() == 16 && s.find_first_not_of("0123456789abcdef") == std::string::npos); }
bool isKind(const std::string& s) { return s == "graph" || s == "timeline" || s == "field"; }

void check(const Frame& f) {
    if (!isKind(f.kind)) throw Error("viewport.kind", "a viewport shows a graph, a timeline or a field");
    if (!isDigest(f.digest)) throw Error("viewport.digest", "the digest is not 16 hex digits");
    for (const Section& s : f.sections) {
        const Rule& r = ruleOf(s.name);
        if (s.type != r.type || s.components != r.components) throw Error("viewport.section", "'" + s.name + "' has a wrong type");
        if (f.find(s.name) != &s) throw Error("viewport.section", "'" + s.name + "' exists twice");
        if (s.type == Type::F32) {
            const auto* v = static_cast<const float*>(s.data);
            for (std::uint64_t i = 0; i < s.count * s.components; ++i)
                if (!std::isfinite(v[i])) throw Error("viewport.value", "'" + s.name + "' holds a value that is not finite");
        }
    }
    const Section* nodes = f.find("node.position");
    for (const char* name : {"node.size", "node.color", "node.cluster"})
        if (const Section* s = f.find(name); s && (!nodes || s->count != nodes->count)) throw Error("viewport.count", std::string("'") + name + "' needs one entry for each node");
    const Section* edges = f.find("edge.nodes");
    if (edges)
        for (std::uint64_t i = 0; i < 2 * edges->count; ++i)
            if (!nodes || static_cast<const std::uint32_t*>(edges->data)[i] >= nodes->count) throw Error("viewport.edge", "an edge names a node that does not exist");
    if (const Section* s = f.find("edge.color"); s && (!edges || s->count != edges->count)) throw Error("viewport.count", "'edge.color' needs one entry for each edge");
    const Section *lines = f.find("line.start"), *points = f.find("line.value");
    if (!lines != !points) throw Error("viewport.count", "'line.start' and 'line.value' go together");
    if (lines) {
        std::uint64_t before = 0;
        for (std::uint64_t i = 0; i < lines->count; ++i) {
            const std::uint32_t at = static_cast<const std::uint32_t*>(lines->data)[i];
            if (at < before || at > points->count || (i == 0 && at != 0)) throw Error("viewport.line", "the starts of the lines must ascend from 0");
            before = at;
        }
    }
    const Section *size = f.find("field.size"), *cells = f.find("field.value");
    if (!size != !cells) throw Error("viewport.count", "'field.size' and 'field.value' go together");
    if (size) {
        const auto* n = static_cast<const std::uint32_t*>(size->data);
        if (size->count != 2 || static_cast<std::uint64_t>(n[0]) * n[1] != cells->count) throw Error("viewport.count", "'field.size' is width and height of 'field.value'");
    }
}

} // namespace

const Section* Frame::find(const std::string& name) const {
    for (const Section& s : sections)
        if (s.name == name) return &s;
    return nullptr;
}

std::string write(const Frame& f) {
    check(f);
    // Offsets count from the first section, so the header does not depend on its own length.
    std::string header = "{\"digest\":\"" + f.digest + "\",\"kind\":\"" + f.kind + "\",\"schema\":\"chora.viewport-v1\",\"sections\":[";
    std::uint64_t at = 0;
    const char* comma = "";
    for (const Section& s : f.sections) {
        header += std::string(comma) + "{\"components\":" + std::to_string(s.components) + ",\"count\":" + std::to_string(s.count) + ",\"name\":\"" + s.name + "\",\"offset\":" + std::to_string(at) + ",\"type\":\"" + kTypes[static_cast<int>(s.type)] + "\"}";
        at = (at + s.bytes() + 63) / 64 * 64;
        comma = ",";
    }
    header += "],\"tick\":" + std::to_string(f.tick) + "}";
    const std::size_t first = (16 + header.size() + 63) / 64 * 64;
    std::string out(first + static_cast<std::size_t>(at), '\0');
    std::memcpy(&out[0], kMagic, 8);
    const auto length = static_cast<std::uint32_t>(header.size());
    for (int i = 0; i < 4; ++i) out[static_cast<std::size_t>(8 + i)] = static_cast<char>(length >> (8 * i) & 255);
    std::memcpy(&out[16], header.data(), header.size());
    std::size_t to = first;
    for (const Section& s : f.sections) {
        if (s.bytes()) std::memcpy(&out[to], s.data, static_cast<std::size_t>(s.bytes()));
        to += static_cast<std::size_t>((s.bytes() + 63) / 64 * 64);
    }
    return out;
}

Frame read(const void* data, std::size_t size) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    if (size < 16 || std::memcmp(p, kMagic, 8) != 0) throw Error("viewport.magic", "not a chora.viewport-v1 buffer");
    if (reinterpret_cast<std::uintptr_t>(data) % 4) throw Error("viewport.alignment", "the buffer must start at a multiple of 4 bytes");
    const std::uint32_t length = p[8] | p[9] << 8 | p[10] << 16 | static_cast<std::uint32_t>(p[11]) << 24;
    if (p[12] | p[13] | p[14] | p[15]) throw Error("viewport.header", "bytes 12 to 15 must be zero");
    if (length > 65536 || length > size - 16) throw Error("viewport.header", "the header is longer than the buffer or 64 KiB");
    Json h;
    if (!IKore::charta_internal::parseJson(std::string(reinterpret_cast<const char*>(p) + 16, length), h) || !h.isObj()) throw Error("viewport.header", "the header is not JSON");
    if (h.at("schema").asStr() != "chora.viewport-v1") throw Error("viewport.schema", "the schema is not chora.viewport-v1");
    const std::size_t first = (16 + static_cast<std::size_t>(length) + 63) / 64 * 64;
    Frame f;
    f.kind = h.at("kind").asStr();
    f.digest = h.at("digest").asStr();
    f.tick = whole(h.at("tick"), std::uint64_t{1} << 53, "tick");
    const Json& list = h.at("sections");
    if (!list.isArr() || list.size() > 32) throw Error("viewport.header", "sections must be a list of at most 32");
    std::uint64_t expected = 0;
    for (std::size_t i = 0; i < list.size(); ++i) {
        Section s;
        s.name = list[i].at("name").asStr();
        const Rule& r = ruleOf(s.name);
        const std::string& type = list[i].at("type").asStr();
        if (type != kTypes[static_cast<int>(r.type)]) throw Error("viewport.section", "'" + s.name + "' has a wrong type");
        s.type = r.type;
        s.components = static_cast<std::uint32_t>(whole(list[i].at("components"), 4, "components"));
        if (s.components != r.components) throw Error("viewport.section", "'" + s.name + "' has a wrong type");
        s.count = whole(list[i].at("count"), std::uint64_t{1} << 31, "count");
        const std::uint64_t offset = whole(list[i].at("offset"), std::uint64_t{1} << 40, "offset");
        if (offset != expected) throw Error("viewport.offset", "'" + s.name + "' does not follow the section before it");
        if (first > size || offset > size - first || s.bytes() > size - first - offset) throw Error("viewport.size", "'" + s.name + "' leaves the buffer");
        s.data = p + first + offset;
        expected = (offset + s.bytes() + 63) / 64 * 64;
        f.sections.push_back(s);
    }
    check(f);
    return f;
}

} // namespace chora::viewport
