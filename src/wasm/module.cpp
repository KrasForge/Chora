// The C interface of the WebAssembly module. A call returns a count or a handle, or -1 after an error, which
// chora_error() describes as {"code", "detail"}. Texts and arrays stay valid until the next call; every new
// call may move the memory, so JavaScript takes its views after the call. web/kernel.js wraps all of this.
#include "chora/core/version.h"
#include "chora/dynamics/session.h"
#include "chora/graph/layout.h"
#include "chora/graph/structure.h"
#include "chora/io/viewport.h"
#include "chora/sketch/sketch.h"
#include "render_gl/shaders.h"

#include "MiniJson.h"

#include <emscripten/emscripten.h>

#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>

using namespace chora;

namespace {

std::string error, answer;
std::vector<double> doubles;
std::vector<float> floats;
std::vector<std::uint32_t> numbers;

struct Graph {
    graph::Csr csr, both;
};
std::map<int, std::unique_ptr<Graph>> graphs;
std::map<int, std::unique_ptr<dynamics::Session>> runs;
int next = 1;

std::string quoted(const std::string& s) {
    std::string out = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        out += static_cast<unsigned char>(c) < 32 ? ' ' : c;
    }
    return out + "\"";
}
std::string number(double v) {
    if (!std::isfinite(v)) return "null";
    char raw[40];
    std::snprintf(raw, sizeof raw, "%.17g", v);
    return raw;
}
template <typename F>
int guarded(F f) {
    try {
        return f();
    } catch (const Error& e) {
        error = "{\"code\":" + quoted(e.code()) + ",\"detail\":" + quoted(e.detail()) + "}";
    } catch (const std::bad_alloc&) {
        error = R"({"code":"limit.memory","detail":"the browser gives no more memory"})";
    } catch (const std::exception& e) {
        error = "{\"code\":\"internal\",\"detail\":" + quoted(e.what()) + "}";
    }
    return -1;
}
template <typename T>
T& find(std::map<int, std::unique_ptr<T>>& all, int handle) {
    const auto it = all.find(handle);
    if (it == all.end()) throw Error("handle", "it was closed");
    return *it->second;
}
std::string outcome(const dynamics::Session& s) {
    const dynamics::Outcome& o = s.simulator().outcome();
    return "{\"status\":\"" + std::string(dynamics::name(o.status)) + "\",\"reason\":" + quoted(o.reason) + ",\"where\":" + quoted(o.where) + ",\"measured\":" + number(o.measured) + ",\"limit\":" + number(o.limit) +
           ",\"tick\":" + std::to_string(s.simulator().tick()) + ",\"finished\":" + (s.simulator().finished() ? "true" : "false") + "}";
}

} // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE void* chora_alloc(std::size_t n) { return std::malloc(n ? n : 1); }
EMSCRIPTEN_KEEPALIVE void chora_free(void* p) { std::free(p); }
EMSCRIPTEN_KEEPALIVE const char* chora_error() { return error.c_str(); }
EMSCRIPTEN_KEEPALIVE const char* chora_text() { return answer.c_str(); }
EMSCRIPTEN_KEEPALIVE const double* chora_doubles() { return doubles.data(); }
EMSCRIPTEN_KEEPALIVE const float* chora_floats() { return floats.data(); }
EMSCRIPTEN_KEEPALIVE const std::uint32_t* chora_numbers() { return numbers.data(); }
EMSCRIPTEN_KEEPALIVE int chora_version() {
    answer = engineVersion();
    return 0;
}

// Checks a chora.viewport-v1 buffer and describes its sections: name, type, components, count and place in the buffer.
EMSCRIPTEN_KEEPALIVE int chora_viewport(const void* data, std::size_t size) {
    return guarded([&] {
        const viewport::Frame f = viewport::read(data, size);
        static const char* const types[] = {"f32", "u32", "u8"};
        answer = "{\"kind\":" + quoted(f.kind) + ",\"tick\":" + std::to_string(f.tick) + ",\"digest\":" + quoted(f.digest) + ",\"sections\":[";
        const char* comma = "";
        for (const auto& s : f.sections) {
            answer += std::string(comma) + "{\"name\":" + quoted(s.name) + ",\"type\":\"" + types[static_cast<int>(s.type)] + "\",\"components\":" + std::to_string(s.components) + ",\"count\":" + std::to_string(s.count) +
                      ",\"at\":" + std::to_string(static_cast<const char*>(s.data) - static_cast<const char*>(data)) + "}";
            comma = ",";
        }
        answer += "]}";
        return static_cast<int>(f.sections.size());
    });
}

// `pairs` holds source and target of each edge as node numbers. Returns a handle.
EMSCRIPTEN_KEEPALIVE int chora_graph(const std::uint32_t* pairs, std::uint32_t edges, std::uint32_t nodes) {
    return guarded([&] {
        if (nodes > (1u << 24) || edges > (1u << 26)) throw Error("graph.size", "a browser takes up to 16,777,216 nodes");
        auto g = std::make_unique<Graph>();
        graph::Csr& c = g->csr;
        c.offsets.assign(std::size_t{nodes} + 1, 0);
        for (std::uint32_t e = 0; e < edges; ++e) {
            if (pairs[2 * e] >= nodes || pairs[2 * e + 1] >= nodes) throw Error("graph.node", "an edge names a node that does not exist");
            ++c.offsets[pairs[2 * e] + 1];
        }
        for (std::uint32_t v = 0; v < nodes; ++v) c.offsets[v + 1] += c.offsets[v];
        std::vector<std::pair<std::uint32_t, std::uint32_t>> to(edges); // target, row
        std::vector<std::uint32_t> at(c.offsets.begin(), c.offsets.end() - 1);
        for (std::uint32_t e = 0; e < edges; ++e) to[at[pairs[2 * e]]++] = {pairs[2 * e + 1], e};
        for (std::uint32_t v = 0; v < nodes; ++v) std::sort(to.begin() + c.offsets[v], to.begin() + c.offsets[v + 1]);
        for (const auto& [t, row] : to) c.targets.push_back(t), c.rows.push_back(row);
        c.weights.assign(edges, 1.0);
        for (std::uint32_t v = 0; v < nodes; ++v) c.ids.push_back(v);
        g->both = graph::undirected(c);
        graphs[next] = std::move(g);
        return next++;
    });
}
EMSCRIPTEN_KEEPALIVE int chora_graph_layout(int h, int iterations, std::uint32_t seed) { // floats: x and y of each node
    return guarded([&] {
        graph::LayoutOptions o;
        o.iterations = iterations;
        o.seed = seed;
        graph::Layout l = graph::layoutGraph(find(graphs, h).csr, o);
        floats = std::move(l.positions);
        return l.converged ? 1 : 0;
    });
}
EMSCRIPTEN_KEEPALIVE int chora_graph_clusters(int h) { // numbers: the cluster of each node; returns how many there are
    return guarded([&] {
        graph::Communities c = graph::communities(find(graphs, h).csr);
        numbers = std::move(c.of);
        return static_cast<int>(c.count);
    });
}
EMSCRIPTEN_KEEPALIVE int chora_graph_near(int h, std::uint32_t node, std::uint32_t hops, std::uint32_t limit) { // numbers
    return guarded([&] {
        numbers = graph::neighborhood(find(graphs, h).both, node, hops, limit);
        return static_cast<int>(numbers.size());
    });
}
EMSCRIPTEN_KEEPALIVE int chora_graph_ppr(int h, const double* seedWeights, std::uint32_t count, double alpha, double tol, std::uint32_t maxIter) { // doubles: PPR scores
    return guarded([&] {
        if (count && !seedWeights) throw Error("graph.seed", "seed_weights is missing");
        const std::vector<double> seeds(seedWeights, seedWeights + count);
        doubles = graph::personalizedPageRank(find(graphs, h).csr, seeds, alpha, tol, maxIter, 1);
        return static_cast<int>(doubles.size());
    });
}
EMSCRIPTEN_KEEPALIVE int chora_graph_subgraph(int h, const std::uint32_t* nodeList, std::uint32_t count) { // returns new graph handle; numbers: original node indices; text: {"nodes","edges"}
    return guarded([&] {
        if (count && !nodeList) throw Error("graph.node", "node list is missing");
        const std::vector<std::uint32_t> keep(nodeList, nodeList + count);
        graph::Subgraph sub = graph::extractSubgraph(find(graphs, h).csr, keep);
        auto g = std::make_unique<Graph>();
        g->csr = std::move(sub.graph);
        g->both = graph::undirected(g->csr);
        numbers = std::move(sub.originalNodes);
        answer = "{\"nodes\":" + std::to_string(g->csr.nodes()) + ",\"edges\":" + std::to_string(g->csr.edges()) + "}";
        graphs[next] = std::move(g);
        return next++;
    });
}
EMSCRIPTEN_KEEPALIVE void chora_graph_close(int h) { graphs.erase(h); }

// Opens a chora.model-v2. `parameters` is a JSON object with other values for some of them. Returns a handle.
EMSCRIPTEN_KEEPALIVE int chora_run(const char* model, double seed, const char* parameters, double history) {
    return guarded([&] {
        IKore::charta_internal::JsonValue given;
        if (!IKore::charta_internal::parseJson(parameters, given) || !given.isObj()) throw Error("run.parameters", "parameters are a JSON object");
        if (!(seed >= 0 && seed <= 9007199254740991.0)) throw Error("run.seed", "a seed is a whole number from 0");
        dynamics::Options o;
        o.seed = static_cast<std::uint64_t>(seed);
        for (const auto& [name, v] : given.obj) o.parameters.emplace_back(name, v.asNum());
        runs[next] = std::make_unique<dynamics::Session>(dynamics::parseModel(model), o, static_cast<std::uint64_t>(history));
        return next++;
    });
}
EMSCRIPTEN_KEEPALIVE int chora_run_about(int h) {
    return guarded([&] {
        dynamics::Session& s = find(runs, h);
        const dynamics::Model& m = s.simulator().model();
        answer = "{\"name\":" + quoted(m.name) + ",\"dt\":" + number(m.dt) + ",\"ticks\":" + std::to_string(m.ticks) + ",\"time_unit\":" + quoted(m.unitNames[0]) + ",\"quantities\":[";
        const char* comma = "";
        const auto add = [&](const auto& list, const auto& what) {
            for (const auto& q : list) {
                answer += std::string(comma) + "{\"name\":" + quoted(q.name) + ",\"what\":\"" + what(q) + "\",\"count\":" + std::to_string(q.count) + ",\"unit\":" + quoted(m.unitOf(q.unit)) + "}";
                comma = ",";
            }
        };
        add(m.quantities, [](const auto& q) { return q.stock ? "stock" : "variable"; });
        add(m.shocks, [](const auto&) { return "shock"; });
        add(m.formulas, [](const auto&) { return "formula"; });
        answer += "],\"parameters\":{";
        comma = "";
        for (const auto& p : m.parameters) answer += std::string(comma) + quoted(p.name) + ":" + number(p.value), comma = ",";
        answer += "}}";
        return 0;
    });
}
EMSCRIPTEN_KEEPALIVE int chora_run_go(int h, double tick) { // forward or back; text: how the run stands there
    return guarded([&] {
        dynamics::Session& s = find(runs, h);
        const auto to = static_cast<std::uint64_t>(std::max(0.0, tick));
        if (to < s.simulator().tick()) s.rewind(to);
        else s.forward(to);
        answer = outcome(s);
        return 0;
    });
}
EMSCRIPTEN_KEEPALIVE double chora_run_oldest(int h) { return runs.count(h) ? static_cast<double>(runs[h]->oldest()) : -1; }
EMSCRIPTEN_KEEPALIVE int chora_run_digest(int h) {
    return guarded([&] {
        const auto& sim = find(runs, h).simulator();
        answer = hex(stateSha256(sim.state()));
        return 0;
    });
}
EMSCRIPTEN_KEEPALIVE int chora_run_value(int h, const char* name, std::uint32_t entity) { // doubles: one value
    return guarded([&] {
        doubles.assign(1, find(runs, h).simulator().value(name, entity));
        return 1;
    });
}
// doubles: the quantity at each kept tick from `from` to `to`; returns their number.
EMSCRIPTEN_KEEPALIVE int chora_run_past(int h, const char* name, std::uint32_t entity, double from, double to) {
    return guarded([&] {
        dynamics::Session& s = find(runs, h);
        dynamics::Simulator reader(s.simulator().shared(), s.options());
        const std::uint64_t a = std::max(static_cast<std::uint64_t>(std::max(0.0, from)), s.oldest()), b = std::min(static_cast<std::uint64_t>(std::max(0.0, to)), s.simulator().tick());
        doubles.clear();
        for (std::uint64_t k = a; k <= b; ++k) {
            reader.resume(s.at(k), k);
            doubles.push_back(reader.value(name, entity));
        }
        return static_cast<int>(doubles.size());
    });
}
EMSCRIPTEN_KEEPALIVE void chora_run_close(int h) { runs.erase(h); }

EMSCRIPTEN_KEEPALIVE int chora_sketch(const char* json) { // text: chora.sketch-reading-v1
    return guarded([&] {
        answer = sketch::read(json);
        return 0;
    });
}
EMSCRIPTEN_KEEPALIVE int chora_shader(const char* name, int fragment) {
    return guarded([&] {
        for (const auto& s : render::shaders::kAll)
            if (std::strcmp(s.name, name) == 0) {
                answer = fragment ? s.fragment : s.vertex;
                return 0;
            }
        throw Error("shader.name", "there is no such shader");
    });
}

} // extern "C"
