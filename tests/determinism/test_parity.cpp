// A coupled nonlinear system with noise over 10,000 ticks. Every compiler and WASM32 must print the digests
// in expected.txt, also after 50 jumps back in time.

#include "chora/core/rewind.h"
#include "chora/core/rng.h"
#include "chora/dynamics/session.h"
#include "chora/field/heat.h"
#include "chora/field/wave.h"
#include "chora/graph/flow.h"
#include "chora/graph/layout.h"
#include "chora/graph/structure.h"
#include "check.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <sstream>

using namespace chora;

namespace {

constexpr std::size_t kCount = 64;
constexpr std::uint64_t kTicks = 10000;

struct System { // Lorenz-96 with a pendulum on each site, noise and saturation
    Layout layout;
    int x = layout.add("x", kCount), angle = layout.add("angle", kCount), speed = layout.add("speed", kCount);

    Cells start() const {
        Cells s(layout.size());
        for (std::size_t i = 0; i < kCount; ++i) s[layout[x].offset + i] = 8.0 + 0.01 * static_cast<double>(i % 7);
        return s;
    }
    void step(Cells& s, std::uint64_t tick, double drive) const {
        const Cells was = s;
        const double *px = &was[layout[x].offset], *pa = &was[layout[angle].offset], *ps = &was[layout[speed].offset];
        const double dt = 0.005;
        double mean = 0;
        for (std::size_t i = 0; i < kCount; ++i) mean += px[i];
        mean /= kCount;
        for (std::size_t i = 0; i < kCount; ++i) {
            const double l2 = px[(i + kCount - 2) % kCount], l1 = px[(i + kCount - 1) % kCount], r1 = px[(i + 1) % kCount];
            const double z = Rng(2026, streamId("noise"), i, tick).normal();
            s[layout[x].offset + i] = px[i] + dt * ((r1 - l2) * l1 - px[i] + drive + math::sin(pa[i])) + 0.05 * math::tanh(z);
            const double v = ps[i] + dt * (-math::sin(pa[i]) - 0.1 * ps[i] + 0.2 * math::log(1.0 + px[i] * px[i]) * math::exp(-mean * mean * 0.01));
            s[layout[speed].offset + i] = v;
            s[layout[angle].offset + i] = pa[i] + dt * v;
        }
    }
};

// A model from examples/models, run to its end, rewound and run again.
std::string modelDigest(const std::string& path, std::uint64_t seed) {
    std::ifstream file(path);
    std::stringstream json;
    json << file.rdbuf();
    const auto model = dynamics::parseModel(json.str());
    dynamics::Options o;
    o.seed = seed;
    dynamics::Session s(model, o);
    std::uint64_t chain = 0;
    for (std::uint64_t t = 1; !s.simulator().finished(); ++t) {
        s.forward(t);
        const std::uint64_t h = stateXxh64(s.simulator().state(), t);
        chain = xxh64(&h, 8, chain);
    }
    const Digest end = stateSha256(s.simulator().state());
    const std::uint64_t last = s.simulator().tick();
    s.rewind(last / 2);
    s.forward(last);
    CHECK(stateSha256(s.simulator().state()) == end);
    return std::string(dynamics::name(s.simulator().outcome().status)) + " " + std::to_string(last) + " " + hex64(chain);
}

// A chip with leakage on a cooled plate, and a click in a box with absorbing sides.
void fields(std::ostream& out) {
    const auto hash = [](const std::vector<double>& v) { return hex64(xxh64(v.data(), v.size() * sizeof(double))); };
    field::HeatProblem h;
    h.grid = {20, 16, 6, 0.002, 0.002, 0.001};
    h.material.assign(h.grid.cells(), 1);
    h.part.assign(h.grid.cells(), 0);
    for (std::uint32_t y = 0; y < 16; ++y)
        for (std::uint32_t x = 0; x < 20; ++x)
            for (std::uint32_t z = 3; z < 6; ++z) {
                const bool chip = x >= 5 && x < 11 && y >= 4 && y < 9;
                h.material[h.grid.at(x, y, z)] = chip ? 2 : 0;
                h.part[h.grid.at(x, y, z)] = chip;
            }
    h.solids = {{20, 2e6}, {120, 1.6e6}};
    h.sides[field::kBottom] = {field::Surface::Convection, 25, 100};
    h.air = {field::Surface::Convection, 25, 30};
    h.parts = {{1.5, 0.1, 25, 12}};
    field::HeatResult steady = field::steadyHeat(h), later = field::stepHeat(h, 25, 0.5, 60);
    CHECK(steady.status == field::HeatStatus::Ok && later.status == field::HeatStatus::Ok);
    for (auto* r : {&steady, &later})
        for (double& t : r->temperature)
            if (std::isnan(t)) t = 0; // a NaN has no one bit pattern
    out << "field heat " << hash(steady.temperature) << "\nfield heat steps " << hash(later.temperature) << '\n';
    field::WaveProblem w;
    w.grid = {36, 32, 30, 0.01, 0.01, 0.012};
    w.material.assign(w.grid.cells(), 1);
    for (std::uint32_t y = 12; y < 20; ++y) w.material[w.grid.at(24, y, 15)] = 0;
    w.media = {{1.2, 343}};
    w.absorbing.fill(true);
    w.layer = 8;
    w.sources = {{w.grid.at(14, 14, 14), {0.001, 0.002, 0.001, -0.001, -0.002, -0.001}}};
    w.receivers = {w.grid.at(22, 16, 15)};
    w.steps = 200;
    const field::WaveResult r = field::runWave(w);
    CHECK(r.status == field::WaveStatus::Ok);
    out << "field wave " << hash(r.pressure) << ' ' << hash(r.received[0]) << '\n';
}

// Layout, clusters, ranks and flows of a graph with 5,000 nodes in groups of 50.
void graphs(std::ostream& out) {
    graph::Csr g;
    const std::uint32_t n = 5000;
    for (std::uint32_t v = 0; v < n; ++v) {
        std::vector<std::uint32_t> to;
        for (std::uint32_t k = 0; k < 4; ++k) {
            Rng r(1, streamId("parity.graph"), v, k);
            to.push_back(k < 3 ? v / 50 * 50 + r.next() % 50 : r.next() % n);
        }
        std::sort(to.begin(), to.end());
        for (std::uint32_t t : to) {
            g.rows.push_back(g.edges());
            g.targets.push_back(t);
            g.weights.push_back(1.0 + 0.1 * (t % 7));
        }
        g.offsets.push_back(g.edges());
    }
    const auto put = [&](const char* name, const auto& v) { out << "graph " << name << " " << hex64(xxh64(v.data(), v.size() * sizeof v[0])) << "\n"; };
    for (int d : {2, 3}) {
        graph::LayoutOptions o;
        o.dimensions = d;
        put(d == 2 ? "layout2" : "layout3", graph::layoutGraph(g, o).positions);
    }
    put("communities", graph::communities(g).of);
    const auto pr = graph::pagerank(g);
    put("pagerank", pr);
    std::vector<double> seeds(n, 0.0);
    seeds[0] = 3.0;
    seeds[77] = 1.0;
    seeds[2500] = 0.5;
    const auto ppr1 = graph::personalizedPageRank(g, seeds, 0.85, 1e-7, 200, 1);
    const auto ppr8 = graph::personalizedPageRank(g, seeds, 0.85, 1e-7, 200, 8);
    CHECK(ppr1.size() == n && ppr8.size() == n);
    CHECK(std::memcmp(ppr1.data(), ppr8.data(), n * sizeof(double)) == 0);
    const auto pprUniform1 = graph::personalizedPageRank(g, std::vector<double>(n, 1.0), 0.85, 1e-12, 200, 1);
    const auto pprUniform8 = graph::personalizedPageRank(g, std::vector<double>(n, 1.0), 0.85, 1e-12, 200, 8);
    CHECK(std::memcmp(pprUniform1.data(), pprUniform8.data(), n * sizeof(double)) == 0);
    double maxDiff = 0.0, l1Diff = 0.0;
    for (std::uint32_t v = 0; v < n; ++v) {
        const double d = std::abs(pprUniform1[v] - pr[v]);
        maxDiff = std::max(maxDiff, d);
        l1Diff += d;
    }
    CHECK(maxDiff < 1e-12 && l1Diff < 1e-12);
    const graph::Subgraph sub = graph::extractSubgraph(g, ppr1, 100);
    CHECK(sub.graph.nodes() == 100 && sub.originalNodes.size() == 100 && sub.originalEdges.size() == sub.graph.edges());
    for (std::uint32_t i = 0; i < sub.graph.nodes(); ++i) {
        const std::uint32_t u = sub.originalNodes[i];
        for (std::uint32_t e = sub.graph.offsets[i]; e < sub.graph.offsets[i + 1]; ++e) {
            const std::uint32_t origE = sub.originalEdges[e];
            CHECK(origE >= g.offsets[u] && origE < g.offsets[u + 1]);
            CHECK(sub.originalNodes[sub.graph.targets[e]] == g.targets[origE]);
            CHECK(sub.graph.weights[e] == g.weights[origE] && sub.graph.rows[e] == g.rows[origE]);
        }
    }
    put("ppr", ppr1);
    put("betweenness", graph::betweenness(g, 100, 1));
    put("epidemic", graph::epidemic(g, {0, 77}, 0.2, 0.3, 40, 5).infected);
    std::vector<double> amount(n);
    amount[0] = 1.0;
    put("spread", graph::spread(g, amount, 0.4, 100).amount);
}

} // namespace

int main(int argc, char** argv) {
    const System sys;
    RingBufferRewind log(kTicks + 1, 100);
    std::vector<std::uint64_t> seen;
    Cells s = sys.start();
    std::uint64_t chain = 0;
    const auto record = [&](std::uint64_t t) {
        seen.push_back(stateXxh64(s, t));
        chain = xxh64(&seen.back(), 8, chain);
    };
    log.push(0, s);
    record(0);
    for (std::uint64_t t = 1; t <= kTicks; ++t) {
        sys.step(s, t, 8.0);
        log.push(t, s);
        record(t);
    }
    std::ostringstream out;
    out << "chain_xxh64 " << hex64(chain) << "\nlast_xxh64 " << hex64(seen.back()) << "\nlast_sha256 " << hex(stateSha256(s)) << "\n";

    for (std::uint64_t jump = 0; jump < 50; ++jump) {
        const std::uint64_t to = Rng(9, streamId("jumps"), jump, 0).next() % kTicks;
        Cells again = log.at(to);
        CHECK(stateXxh64(again, to) == seen[to]);
        for (std::uint64_t t = to + 1; t <= std::min(kTicks, to + 200); ++t) {
            sys.step(again, t, 8.0);
            CHECK(stateXxh64(again, t) == seen[t]);
        }
    }
    // A branch goes its own way and leaves the original alone.
    RingBufferRewind branch = log.fork(7000);
    Cells other = branch.at(7000);
    for (std::uint64_t t = 7001; t <= 7100; ++t) {
        sys.step(other, t, 8.5);
        branch.push(t, other);
    }
    CHECK(stateXxh64(other, 7100) != seen[7100] && stateXxh64(log.at(7100), 7100) == seen[7100]);
    out << "branch_xxh64 " << hex64(stateXxh64(other, 7100)) << "\n";
    CHECK(stateXxh64(branch.truncate(7000), 7000) == seen[7000] && branch.newest() == 7000);
    // Old history goes first, and what is gone is refused.
    RingBufferRewind shortLog(500, 100);
    for (std::uint64_t t = 0; t <= 2000; ++t) shortLog.push(t, log.at(t));
    CHECK(shortLog.oldest() == 1500 && stateXxh64(shortLog.at(1600), 1600) == seen[1600]);
    CHECK(rejection([&] { shortLog.at(100); }) == "rewind.out_of_range");
    CHECK(rejection([&] { shortLog.push(5000, s); }) == "rewind.gap");

    if (argc > 2)
        for (const char* name : {"coupled_tanks", "lending_cascade"})
            for (std::uint64_t seed : {1, 2, 3}) out << name << " " << seed << " " << modelDigest(std::string(argv[2]) + "/" + name + ".json", seed) << "\n";

    graphs(out);
    fields(out);
    std::printf("%s", out.str().c_str());
    if (argc > 1) {
        std::ifstream file(argv[1]);
        std::stringstream want;
        want << file.rdbuf();
        CHECK(file && want.str() == out.str());
    }
    return finish("parity");
}
