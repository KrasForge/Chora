#include "targets.h"

#include "chora/field/heat.h"
#include "chora/field/voxel.h"
#include "chora/graph/csr.h"
#include "chora/io/viewport.h"
#ifndef CHORA_FUZZ_LOADERS_ONLY
#include "chora/dynamics/session.h"
#include "chora/graph/edit.h"
#include "chora/graph/layout.h"
#include "chora/graph/structure.h"
#include "chora/sketch/sketch.h"
#endif

#include <algorithm>
#include <cstring>
#include <memory>
#include <stdexcept>

using namespace chora;

namespace {

// The input ends where the allocation ends, so that a read past it hits the sanitizer's red zone.
struct Exact {
    std::unique_ptr<std::uint8_t[]> room;
    explicit Exact(const std::uint8_t* from, std::size_t n) : room(new std::uint8_t[n ? n : 1]) {
        if (n) std::memcpy(room.get(), from, n);
    }
};

void viewportTarget(const std::uint8_t* data, std::size_t size) {
    const Exact in(data, size);
    const viewport::Frame f = viewport::read(in.room.get(), size);
    double sum = 0;
    for (const auto& s : f.sections) // touches every byte it promises
        for (std::uint64_t i = 0; i < s.bytes(); ++i) sum += static_cast<const std::uint8_t*>(s.data)[i];
    const std::string again = viewport::write(f);
    if (viewport::read(again.data(), again.size()).sections.size() != f.sections.size() || sum < 0) throw std::logic_error("the round trip lost a section");
}

// The input chooses the structure that a hostile producer could hand over. Lengths that the interface cannot
// express (the size of a buffer) are kept true, because no receiver could check them.
void arrowTarget(const std::uint8_t* data, std::size_t size) {
    std::size_t at = 0;
    const auto byte = [&]() -> int { return at < size ? data[at++] : 0; };
    constexpr std::int64_t kRoom = 64;
    struct State {
        std::vector<std::int64_t> values[3];
        std::vector<char> text;
        std::uint8_t valid[16]{};
        const void* buffers[3][3]{};
        ArrowArray child[3]{};
        ArrowArray* children[3]{};
        ArrowSchema field[3]{};
        ArrowSchema* fields[3]{};
        ArrowSchema schema{};
        ArrowArray batch{};
        int left = 1;
    } st;
    static const char* const formats[] = {"l", "l", "u", "U", "g", "i", "I", "C", "L", "z", "+s", ""};
    static const char* const names[] = {"source", "target", "weight", "source"};
    st.text.assign(256, 'a');
    for (int i = 0; i < 16; ++i) st.valid[i] = static_cast<std::uint8_t>(byte());
    const int shape = byte();
    for (int c = 0; c < 3; ++c) {
        st.values[c].assign(static_cast<std::size_t>(2 * kRoom + 2), 0);
        const int format = byte() % 12;
        for (std::int64_t& v : st.values[c]) v = format == 3 ? byte() % 128 : byte() - (byte() & 8);
        if (format == 2) {
            auto* o = reinterpret_cast<std::int32_t*>(st.values[c].data());
            for (std::int64_t i = 0; i < 4 * kRoom + 4; ++i) o[i] = byte() - (byte() > 250);
        }
        st.buffers[c][0] = byte() & 1 ? st.valid : nullptr;
        st.buffers[c][1] = byte() == 7 ? nullptr : st.values[c].data();
        st.buffers[c][2] = byte() == 7 ? nullptr : st.text.data();
        const auto small = [&] { const int v = byte(); return static_cast<std::int64_t>(v > 250 ? v - 256 : v % (kRoom / 2)); };
        const int count = byte();
        st.child[c] = {small(), byte() % 3 - 1, small(), count > 240 ? count - 245 : (format == 2 || format == 3 ? 3 : 2), 0, st.buffers[c], nullptr, nullptr, nullptr, nullptr};
        st.children[c] = byte() == 7 ? nullptr : &st.child[c];
        st.field[c] = {formats[format], names[c + (byte() == 7 ? 1 : 0)], nullptr, 0, 0, nullptr, nullptr, nullptr, nullptr};
        st.fields[c] = &st.field[c];
    }
    const auto noSchema = [](ArrowSchema* s) { s->release = nullptr; };
    const auto noArray = [](ArrowArray* a) { a->release = nullptr; };
    st.schema = {"+s", "", nullptr, 0, 3, st.fields, nullptr, noSchema, nullptr};
    st.batch = {shape > 250 ? shape - 256 : shape % kRoom, 0, byte() % 32, 1, shape == 9 ? 2 : 3, nullptr, st.children, nullptr, noArray, nullptr};
    ArrowArrayStream stream{[](ArrowArrayStream* s, ArrowSchema* out) { *out = static_cast<State*>(s->private_data)->schema; return 0; },
                            [](ArrowArrayStream* s, ArrowArray* out) {
                                auto* state = static_cast<State*>(s->private_data);
                                *out = state->left-- > 0 ? state->batch : ArrowArray{};
                                return 0;
                            },
                            nullptr, [](ArrowArrayStream* s) { s->release = nullptr; }, &st};
    const arrow::Table t = arrow::importStream(&stream);
    const graph::Csr g = graph::buildCsr(t, "source", "target", t.find("weight") ? "weight" : "");
    if (graph::transpose(graph::transpose(g)).targets != g.targets) throw std::logic_error("transposing twice changes the graph");
}

#ifndef CHORA_FUZZ_LOADERS_ONLY
// A model and a few ticks of it. Its size is bounded by hand: a large but valid model is slow, not wrong.
void modelTarget(const std::uint8_t* data, std::size_t size) {
    const auto model = dynamics::parseModel(std::string(reinterpret_cast<const char*>(data), size));
    std::size_t work = model->layout.size() + model->auxiliary;
    for (const auto& p : model->policies) work += p.count;
    if (work > 20000 || model->substeps > 10) return;
    dynamics::Session s(model, {});
    s.simulator().warnings();
    for (const auto& shock : model->shocks)
        for (const auto& [key, program] : shock.p)
            if (key == "rate" || key == "excitation") return; // arrivals take time in proportion to the rate
    s.forward(3);
    if (s.simulator().tick() > 0) s.rewind(s.simulator().tick() - 1);
}

// Rows of source, target and time, made from the bytes.
arrow::Table edgeTable(const std::uint8_t* data, std::size_t size, std::size_t rows) {
    auto a = std::make_shared<std::vector<std::int64_t>>(), b = std::make_shared<std::vector<std::int64_t>>();
    auto w = std::make_shared<std::vector<double>>();
    for (std::size_t i = 0; i < rows; ++i) {
        a->push_back(data[3 * i % size] % 16);
        b->push_back(data[(3 * i + 1) % size] % 16);
        w->push_back(data[(3 * i + 2) % size]);
    }
    ArrowArrayStream s{};
    arrow::exportStream({arrow::output("source", std::shared_ptr<const std::vector<std::int64_t>>(a)), arrow::output("target", std::shared_ptr<const std::vector<std::int64_t>>(b)),
                         arrow::output("time", std::shared_ptr<const std::vector<double>>(w))}, &s);
    return arrow::importStream(&s);
}

// The text of a filter, over a small table.
void filterTarget(const std::uint8_t* data, std::size_t size) {
    static const std::uint8_t bytes[] = {1, 2, 0, 3, 3, 90, 2, 1, 41, 0, 15, 255};
    static const arrow::Table t = edgeTable(bytes, sizeof bytes, 4);
    static const graph::Csr all = graph::buildCsr(t, "source", "target", "time");
    const auto keep = graph::matching(t, std::string(reinterpret_cast<const char*>(data), size));
    std::size_t kept = 0;
    for (std::uint8_t k : keep) kept += k;
    if (keep.size() != 4 || graph::filtered(all, keep).edges() != kept) throw std::logic_error("a filter lost an edge");
}

// A small graph: its layout and all measures of it.
void graphTarget(const std::uint8_t* data, std::size_t size) {
    if (size == 0) return;
    const graph::Csr g = graph::buildCsr(edgeTable(data, size, std::min<std::size_t>(size / 3, 40)), "source", "target", "time");
    graph::LayoutOptions o;
    o.dimensions = 2 + data[0] / 16 % 2;
    o.iterations = 60;
    for (float x : graph::layoutGraph(g, o).positions)
        if (!(x > -1e6f && x < 1e6f)) throw std::logic_error("a node left the layout");
    const auto parts = graph::components(g);
    graph::cuts(g);
    graph::pagerank(g);
    if (g.nodes() > 0) {
        std::vector<double> seeds(g.nodes(), 0.0);
        seeds[0] = 1.0;
        const auto ppr = graph::personalizedPageRank(g, seeds);
        const auto sub = graph::extractSubgraph(g, ppr, std::min<std::uint32_t>(g.nodes(), 4));
        if (sub.graph.nodes() != sub.originalNodes.size()) throw std::logic_error("subgraph node count mismatch");
    }
    graph::betweenness(g);
    const auto of = graph::communities(g).of;
    for (std::uint32_t v = 0; v < g.nodes(); ++v)
        for (std::uint32_t e = g.offsets[v]; e < g.offsets[v + 1]; ++e)
            if (parts[v] != parts[g.targets[e]]) throw std::logic_error("an edge between two components");
    for (std::uint32_t v = 1; v < g.nodes(); ++v)
        if (of[v] == of[0] && parts[v] != parts[0]) throw std::logic_error("a cluster in two components");
    if (g.nodes() > 1) graph::minCut(g, 0, g.nodes() - 1);
}
#endif

// A mesh of a few corners on a small grid; when it has an inside, that is heated.
void meshTarget(const std::uint8_t* data, std::size_t size) {
    if (size < 40) return;
    std::vector<double> corners(std::size_t{3} * (4 + data[0] % 12));
    for (std::size_t i = 0; i < corners.size(); ++i) {
        const std::uint8_t b = data[1 + i % (size - 1)];
        corners[i] = b == 255 ? 1e300 : b == 254 ? -0.0 : b / 16.0 - 3;
    }
    std::vector<std::uint32_t> triangles;
    for (std::size_t i = 1 + corners.size(); i < size && triangles.size() < 300; ++i) triangles.push_back(data[i] == 255 ? 4000000000u : data[i] % (static_cast<std::uint32_t>(corners.size()) / 3));
    field::HeatProblem p;
    p.grid = {9, 8, 7, 1, 1, 1};
    p.material = field::voxelize(p.grid, {0, 0, 0}, corners, triangles);
    p.solids = {{1.0 + data[1], 1e3}};
    p.air = {field::Surface::Convection, 20, 5};
    p.part.assign(p.material.begin(), p.material.end());
    p.parts = {{static_cast<double>(data[2]), data[3] / 16.0, 25, 10}};
    const field::HeatResult r = field::steadyHeat(p);
    if (r.status != field::HeatStatus::Ok && r.status != field::HeatStatus::Runaway) throw std::logic_error("a small body was not solved");
}

} // namespace

void fuzzOne(const std::string& target, const std::uint8_t* data, std::size_t size) {
    try {
        if (target == "viewport") viewportTarget(data, size);
        else if (target == "arrow") arrowTarget(data, size);
        else if (target == "mesh") meshTarget(data, size);
#ifndef CHORA_FUZZ_LOADERS_ONLY
        else if (target == "model") modelTarget(data, size);
        else if (target == "filter") filterTarget(data, size);
        else if (target == "graph") graphTarget(data, size);
        else if (target == "sketch") sketch::read(std::string(reinterpret_cast<const char*>(data), size));
#endif
        else throw std::logic_error("no such target");
    } catch (const Error&) {
    }
}

std::vector<std::string> fuzzTargets() {
#ifdef CHORA_FUZZ_LOADERS_ONLY
    return {"viewport", "arrow", "mesh"};
#else
    return {"viewport", "arrow", "model", "filter", "graph", "mesh", "sketch"};
#endif
}

std::vector<std::string> fuzzSeeds(const std::string& target) {
    if (target == "viewport") {
        const std::vector<float> xy{0, 0, 1, 1, 2, 0}, cells{1, 2, 3, 4, 5, 6};
        const std::vector<std::uint32_t> edges{0, 1, 1, 2}, starts{0, 3}, size{3, 2};
        const std::vector<std::uint8_t> color(12, 200);
        using viewport::Type;
        return {viewport::write({"graph", 7, "0123456789abcdef", {{"node.position", Type::F32, 2, 3, xy.data()}, {"node.color", Type::U8, 4, 3, color.data()}, {"edge.nodes", Type::U32, 2, 2, edges.data()}}}),
                viewport::write({"timeline", 0, "", {{"line.start", Type::U32, 1, 2, starts.data()}, {"line.value", Type::F32, 1, 6, cells.data()}}}),
                viewport::write({"field", 0, "", {{"field.size", Type::U32, 1, 2, size.data()}, {"field.value", Type::F32, 1, 6, cells.data()}}})};
    }
    if (target == "model")
        return {R"J({"schema":"chora.model-v2","name":"t","units":["usd"],"dt":0.1,"ticks":9,"pools":{"p":{"count":3}},"parameters":{"k":{"value":2,"unit":"1/s","safe":1}},"stocks":{"a":{"unit":"usd","initial":5},"b":{"pool":"p","unit":"usd","initial":"i*1[usd]","debt":true}},"variables":{"x":{"initial":"uniform()","rate":"-k*x","momentum":true}},"shocks":{"o":{"kind":"ornstein_uhlenbeck","mean":0,"reversion":1,"volatility":1},"h":{"kind":"impulse","at":2,"size":1}},"formulas":{"f":{"unit":"usd","is":"sum(max(0,b))+a"}},"flows":{"g":{"from":"a","to":"b","rate":"0.01[1/s]*a*(1+h)"}},"policies":[{"name":"q","pool":"p","every":2,"when":"b<f and not o>9","transfers":[{"from":"b","to":"a","amount":"b/2^2"}],"set":{"x":"if(x>1,0.5,x)"}}],"ledgers":{"l":{"stocks":["a","b"]}},"invariants":[{"name":"n","value":"most(b)","max":"9[usd]"}]})J",
                R"J({"schema":"chora.model-v2","name":"t","dt":1,"ticks":5,"integrator":"dopri5","substeps":2,"variables":{"x":{"initial":3,"rate":"backoff(1,2[s],x*1[s])/1[s]^2+dutch_price(3,1,time,9[s])/1[s]"}},"shocks":{"w":{"kind":"gbm","initial":1,"volatility":"0.1[s^-0.5]"}},"invariants":[{"name":"n","value":"x*w-count(p)","min":0,"from":2}],"pools":{"p":{"count":1}}})J"};
    if (target == "sketch")
        return {R"J({"schema":"chora.sketch-v1","elements":[{"id":"a","shape":"box","points":[[0,0],[90,60]],"text":"Tank = 20"},{"id":"b","shape":"ellipse","points":[[40,100],[80,130]],"text":"k = 0.2"},{"id":"c","shape":"arrow","points":[[90,30],[200,30]]},{"id":"d","shape":"text","points":[[140,20]],"text":"out = k*Tank"}]})J",
                R"J({"schema":"chora.sketch-v1","kind":"field","elements":[{"id":"a","shape":"box","points":[[0,0],[90,60]],"text":"copper 5 W limit 80"},{"id":"b","shape":"line","points":[[0,0],[0,60]],"text":"fixed 20"},{"id":"c","shape":"text","points":[[200,20]],"text":"air 25 width 100 mm"}]})J",
                R"J({"schema":"chora.sketch-v1","elements":[{"id":"a","shape":"ellipse","points":[[0,0],[90,60]],"text":"up"},{"id":"b","shape":"ellipse","points":[[200,0],[290,60]],"text":"down"},{"id":"c","shape":"stroke","points":[[95,30],[195,30]],"text":"5%"}]})J"};
    if (target == "mesh") {
        std::string box("\x04", 1); // eight corners, then twelve triangles
        for (int k = 0; k < 8; ++k)
            for (int a = 0; a < 3; ++a) box.push_back(static_cast<char>(k >> a & 1 ? 122 : 70));
        for (char c : {0, 2, 3, 0, 3, 1, 4, 5, 7, 4, 7, 6, 0, 1, 5, 0, 5, 4, 2, 6, 7, 2, 7, 3, 0, 4, 6, 0, 6, 2, 1, 3, 7, 1, 7, 5}) box.push_back(c);
        return {box};
    }
    if (target == "graph") return {std::string("\x01\x02\x05\x02\x03\x05\x03\x01\x05\x04\x05\x01", 12), std::string("\x11\x01\x00\x01\x01\x09\x02\x01\xff\x07\x02\x03\x02\x07\x03", 15)};
    if (target == "filter") return {"time > 40 and (source != 3 or target^2 <= time)", "abs(time - 60) < min(50, source*9) or not source == target"};
    std::string plain(2000, '\0');
    for (std::size_t i = 0; i < plain.size(); ++i) plain[i] = static_cast<char>(i * 7 % 40);
    return {std::string(600, '\0'), plain};
}
