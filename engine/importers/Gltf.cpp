#include "core/Json.h"
#include "importers/Importers.h"

#include <cstring>
#include <map>

namespace chora::importers {
namespace {

using IKore::json::Value;
[[noreturn]] void bad(const std::string& what) { throw Error("gltf.invalid", what); }

std::size_t index(const Value& v, std::size_t limit, const char* what) {
    if (!v.isNum() || !(v.num >= 0.0 && v.num < static_cast<double>(limit)) || v.num != std::floor(v.num))
        bad(std::string(what) + " is out of range");
    return static_cast<std::size_t>(v.num);
}
std::size_t countOr(const Value& o, const char* key, std::size_t fallback) {
    return o.has(key) ? index(o.at(key), std::size_t{1} << 40, key) : fallback;
}

std::uint32_t u32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 | static_cast<std::uint32_t>(p[2]) << 16 |
           static_cast<std::uint32_t>(p[3]) << 24;
}
float f32(const std::uint8_t* p) {
    const std::uint32_t v = u32(p);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

std::vector<std::uint8_t> base64(const std::string& s, std::size_t from) {
    std::vector<std::uint8_t> out;
    std::uint32_t acc = 0;
    int bits = 0;
    for (std::size_t i = from; i < s.size() && s[i] != '='; ++i) {
        const char c = s[i];
        std::uint32_t v;
        if (c >= 'A' && c <= 'Z') v = static_cast<std::uint32_t>(c - 'A');
        else if (c >= 'a' && c <= 'z') v = static_cast<std::uint32_t>(c - 'a') + 26;
        else if (c >= '0' && c <= '9') v = static_cast<std::uint32_t>(c - '0') + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else bad("buffer is not base64");
        acc = (acc << 6 | v) & 0xffffffu;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>(acc >> bits));
        }
    }
    return out;
}

struct Mat {
    double m[12]; // row-major 3 x 4
    static Mat identity() { return {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}}; }
    crs::Vec3d apply(const crs::Vec3d& p) const {
        return {m[0] * p.x + m[1] * p.y + m[2] * p.z + m[3], m[4] * p.x + m[5] * p.y + m[6] * p.z + m[7],
                m[8] * p.x + m[9] * p.y + m[10] * p.z + m[11]};
    }
    Mat operator*(const Mat& o) const {
        Mat r;
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 4; ++j)
                r.m[i * 4 + j] = m[i * 4] * o.m[j] + m[i * 4 + 1] * o.m[4 + j] + m[i * 4 + 2] * o.m[8 + j] + (j == 3 ? m[i * 4 + 3] : 0.0);
        return r;
    }
};

double number(const Value& v) {
    if (!v.isNum() || !std::isfinite(v.num)) bad("transform holds something other than finite numbers");
    return v.num;
}
Mat localTransform(const Value& node) {
    if (node.has("matrix")) {
        const Value& a = node.at("matrix");
        if (a.size() != 16) bad("matrix needs 16 numbers");
        Mat r;
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 4; ++j) r.m[i * 4 + j] = number(a[static_cast<std::size_t>(j * 4 + i)]);
        return r;
    }
    double t[3] = {0, 0, 0}, q[4] = {0, 0, 0, 1}, s[3] = {1, 1, 1};
    const auto read = [&](const char* key, double* out, std::size_t n) {
        if (!node.has(key)) return;
        if (node.at(key).size() != n) bad(std::string(key) + " has the wrong length");
        for (std::size_t i = 0; i < n; ++i) out[i] = number(node.at(key)[i]);
    };
    read("translation", t, 3);
    read("rotation", q, 4);
    read("scale", s, 3);
    const double x = q[0], y = q[1], z = q[2], w = q[3];
    if (std::fabs(x * x + y * y + z * z + w * w - 1.0) > 1e-3) bad("rotation is not a unit quaternion");
    return {{(1 - 2 * (y * y + z * z)) * s[0], 2 * (x * y - z * w) * s[1], 2 * (x * z + y * w) * s[2], t[0],
             2 * (x * y + z * w) * s[0], (1 - 2 * (x * x + z * z)) * s[1], 2 * (y * z - x * w) * s[2], t[1],
             2 * (x * z - y * w) * s[0], 2 * (y * z + x * w) * s[1], (1 - 2 * (x * x + y * y)) * s[2], t[2]}};
}

struct Reader {
    const Value& doc;
    std::vector<std::vector<std::uint8_t>> buffers;
    MeshD out;

    struct View {
        const std::uint8_t* data;
        std::size_t stride, count;
        int componentType;
    };
    View accessor(const Value& ref, const char* type, std::size_t components) {
        const Value& a = doc.at("accessors")[index(ref, doc.at("accessors").size(), "accessor")];
        if (a.has("sparse")) throw Error("gltf.unsupported", "sparse accessors are not supported");
        if (a.at("type").asStr() != type) bad("accessor has the wrong type");
        const std::size_t ct = index(a.at("componentType"), 6000, "componentType");
        const std::size_t width = ct == 5121 ? 1 : ct == 5123 ? 2 : (ct == 5125 || ct == 5126) ? 4 : 0;
        if (!width) bad("unsupported component type");
        const Value& bv = doc.at("bufferViews")[index(a.at("bufferView"), doc.at("bufferViews").size(), "bufferView")];
        const auto& buf = buffers[index(bv.at("buffer"), buffers.size(), "buffer")];
        const std::size_t viewAt = countOr(bv, "byteOffset", 0), viewLen = index(bv.at("byteLength"), buf.size() + 1, "byteLength");
        const std::size_t offset = countOr(a, "byteOffset", 0), count = index(a.at("count"), kMaxVertices * 3 + 1, "count");
        const std::size_t element = width * components, stride = countOr(bv, "byteStride", element);
        if (viewAt > buf.size() || viewLen > buf.size() - viewAt || stride < element || stride > 255 || offset > viewLen) bad("accessor lies outside its buffer");
        if (count && (count - 1) * stride + element > viewLen - offset) bad("accessor lies outside its buffer");
        return {buf.data() + viewAt + offset, stride, count, static_cast<int>(ct)};
    }

    void primitive(const Value& p, const Mat& xf) {
        if (countOr(p, "mode", 4) != 4) throw Error("gltf.unsupported", "only triangle lists are supported");
        if (p.at("extensions").has("KHR_draco_mesh_compression")) throw Error("gltf.unsupported", "compressed meshes are not supported");
        const View pos = accessor(p.at("attributes").at("POSITION"), "VEC3", 3);
        if (pos.componentType != 5126) bad("positions must be floats");
        const std::size_t base = out.vertices.size();
        if (base + pos.count > kMaxVertices) throw Error("limit.vertices", "mesh has too many vertices");
        for (std::size_t i = 0; i < pos.count; ++i) {
            const std::uint8_t* q = pos.data + i * pos.stride;
            const crs::Vec3d v = xf.apply({static_cast<double>(f32(q)), static_cast<double>(f32(q + 4)), static_cast<double>(f32(q + 8))});
            if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) bad("a vertex is not finite");
            out.vertices.push_back({v.x, -v.z, v.y});
        }
        std::vector<std::uint32_t> idx;
        if (p.has("indices")) {
            const View v = accessor(p.at("indices"), "SCALAR", 1);
            for (std::size_t i = 0; i < v.count; ++i) {
                const std::uint8_t* q = v.data + i * v.stride;
                const std::uint32_t k = v.componentType == 5121 ? q[0]
                                        : v.componentType == 5123 ? static_cast<std::uint32_t>(q[0] | q[1] << 8)
                                        : v.componentType == 5125 ? u32(q) : 0xffffffffu;
                if (k >= pos.count) bad("an index is out of range");
                idx.push_back(k);
            }
        } else {
            for (std::size_t i = 0; i < pos.count; ++i) idx.push_back(static_cast<std::uint32_t>(i));
        }
        if (idx.size() % 3) bad("triangle list is not a multiple of three");
        if (out.triangles.size() + idx.size() / 3 > kMaxVertices) throw Error("limit.vertices", "mesh has too many triangles");
        for (std::size_t i = 0; i < idx.size(); i += 3)
            out.triangles.push_back({static_cast<std::uint32_t>(base) + idx[i], static_cast<std::uint32_t>(base) + idx[i + 1],
                                     static_cast<std::uint32_t>(base) + idx[i + 2]});
    }

    std::size_t visited = 0;
    void node(const Value& ref, const Mat& parent, int depth) {
        if (depth > 64 || ++visited > 100000) bad("node hierarchy is cyclic or too deep");
        const Value& n = doc.at("nodes")[index(ref, doc.at("nodes").size(), "node")];
        const Mat xf = parent * localTransform(n);
        if (n.has("mesh"))
            for (const Value& p : doc.at("meshes")[index(n.at("mesh"), doc.at("meshes").size(), "mesh")].at("primitives").arr) primitive(p, xf);
        for (const Value& c : n.at("children").arr) node(c, xf, depth + 1);
    }
};

} // namespace

MeshD readGltf(const std::uint8_t* data, std::size_t size) {
    std::string json;
    std::vector<std::uint8_t> bin;
    bool hasBin = false;
    if (size >= 12 && u32(data) == 0x46546c67u) {
        if (u32(data + 4) != 2) throw Error("gltf.unsupported", "only glTF 2.0 is supported");
        if (u32(data + 8) != size) bad("file length does not match its header");
        std::size_t at = 12;
        while (at < size) {
            if (size - at < 8) bad("truncated chunk");
            const std::size_t len = u32(data + at), type = u32(data + at + 4);
            at += 8;
            if (len > size - at) bad("truncated chunk");
            if (type == 0x4e4f534au && json.empty()) json.assign(reinterpret_cast<const char*>(data + at), len);
            else if (type == 0x004e4942u && !hasBin) {
                bin.assign(data + at, data + at + len);
                hasBin = true;
            }
            at += len;
        }
    } else {
        json.assign(reinterpret_cast<const char*>(data), size);
    }
    while (!json.empty() && json.back() == '\0') json.pop_back();
    Value doc;
    if (!IKore::json::parse(json, doc) || !doc.isObj()) bad("not a glTF file");
    if (doc.at("asset").at("version").asStr() != "2.0") throw Error("gltf.unsupported", "only glTF 2.0 is supported");
    for (const Value& e : doc.at("extensionsRequired").arr)
        throw Error("gltf.unsupported", "file requires extension " + e.asStr());

    Reader r{doc, {}, {}};
    for (const Value& b : doc.at("buffers").arr) {
        const std::size_t need = index(b.at("byteLength"), std::size_t{1} << 31, "byteLength");
        std::vector<std::uint8_t> bytes;
        if (!b.has("uri")) {
            if (!r.buffers.empty() || !hasBin) bad("buffer has no data");
            bytes = std::move(bin);
        } else {
            const std::string& uri = b.at("uri").asStr();
            const std::size_t comma = uri.find(";base64,");
            if (uri.rfind("data:", 0) != 0 || comma == std::string::npos)
                throw Error("gltf.external_buffer", "buffers must be embedded, so that one digest covers the whole model");
            bytes = base64(uri, comma + 8);
        }
        if (bytes.size() < need) bad("buffer is shorter than declared");
        r.buffers.push_back(std::move(bytes));
    }
    if (doc.at("scenes").size() == 0) bad("file has no scene");
    const Value& scene = doc.at("scenes")[index(doc.has("scene") ? doc.at("scene") : Value{Value::Type::Num, false, 0.0, {}, {}, {}}, doc.at("scenes").size(), "scene")];
    for (const Value& n : scene.at("nodes").arr) r.node(n, Mat::identity(), 0);
    if (r.out.triangles.empty()) bad("file has no triangles");
    return std::move(r.out);
}

MeshD meshFromArrays(const double* xyz, std::size_t vertices, const std::uint32_t* idx, std::size_t triangles) {
    if (vertices > kMaxVertices || triangles > kMaxVertices) throw Error("limit.vertices", "mesh is too large");
    MeshD m;
    for (std::size_t i = 0; i < vertices; ++i) m.vertices.push_back({xyz[3 * i], xyz[3 * i + 1], xyz[3 * i + 2]});
    for (std::size_t i = 0; i < triangles; ++i) {
        for (int k = 0; k < 3; ++k)
            if (idx[3 * i + static_cast<std::size_t>(k)] >= vertices) throw Error("mesh.invalid", "an index is out of range");
        m.triangles.push_back({idx[3 * i], idx[3 * i + 1], idx[3 * i + 2]});
    }
    return m;
}

Mesh placeMesh(const MeshD& mesh, const crs::Vec3d& at, double yawDeg) {
    if (!std::isfinite(yawDeg) || std::fabs(yawDeg) > 3600.0) throw Error("mesh.invalid", "yaw is out of range");
    const double c = det::cos(yawDeg * det::kDegToRad), s = det::sin(yawDeg * det::kDegToRad);
    Mesh out;
    std::map<std::array<std::int64_t, 3>, std::uint32_t> ids;
    std::vector<std::uint32_t> remap;
    for (const auto& v : mesh.vertices) {
        const double w[3] = {c * v.x - s * v.y + at.x, s * v.x + c * v.y + at.y, v.z + at.z};
        std::array<std::int64_t, 3> g;
        for (int k = 0; k < 3; ++k) {
            if (!(std::fabs(w[k]) * kUnitsPerMetre <= static_cast<double>(kMaxCoord))) throw Error("mesh.invalid", "a vertex is not finite or too far away");
            g[static_cast<std::size_t>(k)] = toUnits(w[k]);
        }
        const auto [it, fresh] = ids.emplace(g, static_cast<std::uint32_t>(out.vertices.size()));
        if (fresh) out.vertices.push_back(g);
        remap.push_back(it->second);
    }
    for (const auto& t : mesh.triangles) {
        const std::array<std::uint32_t, 3> r{remap[t[0]], remap[t[1]], remap[t[2]]};
        if (r[0] != r[1] && r[1] != r[2] && r[2] != r[0]) out.triangles.push_back(r);
    }
    if (out.triangles.empty()) throw Error("mesh.invalid", "mesh has no triangle larger than 0.1 mm");
    return out;
}

std::string meshJson(const Mesh& m) {
    std::string s = "{\"t\":[";
    const auto list = [&](const auto& rows) {
        bool first = true;
        for (const auto& row : rows)
            for (const auto v : row) {
                if (!first) s += ',';
                first = false;
                s += std::to_string(v);
            }
    };
    list(m.triangles);
    s += "],\"v\":[";
    list(m.vertices);
    return s + "]}";
}

} // namespace chora::importers
