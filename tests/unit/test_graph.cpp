#include "chora/graph/edit.h"
#include "chora/graph/flow.h"
#include "chora/graph/layout.h"
#include "chora/graph/structure.h"

#include "chora/core/rng.h"
#include "check.h"

#include <algorithm>
#include <cmath>
#include <set>

using namespace chora;
using namespace chora::graph;

namespace {

struct Edge {
    std::int64_t from, to;
    double weight = 1.0;
};
arrow::Table tableOf(const std::vector<Edge>& edges) {
    auto a = std::make_shared<std::vector<std::int64_t>>(), b = std::make_shared<std::vector<std::int64_t>>(), t = std::make_shared<std::vector<std::int64_t>>();
    auto w = std::make_shared<std::vector<double>>();
    for (const Edge& e : edges) {
        t->push_back(static_cast<std::int64_t>(10 * a->size()));
        a->push_back(e.from);
        b->push_back(e.to);
        w->push_back(e.weight);
    }
    ArrowArrayStream s{};
    arrow::exportStream({arrow::output("source", std::shared_ptr<const std::vector<std::int64_t>>(a)), arrow::output("target", std::shared_ptr<const std::vector<std::int64_t>>(b)),
                         arrow::output("weight", std::shared_ptr<const std::vector<double>>(w)), arrow::output("time", std::shared_ptr<const std::vector<std::int64_t>>(t))}, &s);
    return arrow::importStream(&s);
}
Csr graphOf(const std::vector<Edge>& edges) { return buildCsr(tableOf(edges), "source", "target", "weight"); }
bool same(const Csr& a, const Csr& b) { return a.offsets == b.offsets && a.targets == b.targets && a.weights == b.weights; }

double distance(const Layout& l, std::uint32_t a, std::uint32_t b) {
    double sum = 0;
    for (int d = 0; d < l.dimensions; ++d) {
        const double x = static_cast<double>(l.positions[a * l.dimensions + d]) - static_cast<double>(l.positions[b * l.dimensions + d]);
        sum += x * x;
    }
    return std::sqrt(sum);
}

void layouts() {
    std::vector<Edge> ring, grid;
    for (int i = 0; i < 600; ++i) ring.push_back({i, (i + 1) % 600});
    for (int y = 0; y < 40; ++y)
        for (int x = 0; x < 40; ++x) {
            if (x < 39) grid.push_back({y * 40 + x, y * 40 + x + 1});
            if (y < 39) grid.push_back({y * 40 + x, y * 40 + x + 40});
        }
    // Distances on paper follow distances in the graph.
    for (int dimensions : {2, 3}) {
        LayoutOptions o;
        o.dimensions = dimensions;
        const Layout r = layoutGraph(graphOf(ring), o), g = layoutGraph(graphOf(grid), o);
        CHECK(r.converged && g.converged && r.movement < o.tolerance && g.movement < o.tolerance);
        double near = 0, opposite = 0;
        for (std::uint32_t i = 0; i < 600; ++i) {
            near += distance(r, i, (i + 1) % 600) / 600;
            opposite += distance(r, i, (i + 300) % 600) / 600;
        }
        CHECK(opposite > 20 * near);
        double paper = 0, steps = 0, both = 0, paper2 = 0, steps2 = 0;
        const int pairs = 20000;
        for (int k = 0; k < pairs; ++k) {
            Rng rng(1, 2, static_cast<std::uint64_t>(k), 0);
            const std::uint32_t a = rng.next() % 1600, b = rng.next() % 1600;
            const double p = distance(g, a, b), q = std::hypot(double(a % 40) - double(b % 40), double(a / 40) - double(b / 40));
            paper += p / pairs;
            steps += q / pairs;
            both += p * q / pairs;
            paper2 += p * p / pairs;
            steps2 += q * q / pairs;
        }
        CHECK((both - paper * steps) / std::sqrt((paper2 - paper * paper) * (steps2 - steps * steps)) > 0.97);
        o.threads = 4;
        CHECK(layoutGraph(graphOf(grid), o).positions == g.positions);
        o.seed = 1;
        CHECK(layoutGraph(graphOf(grid), o).positions != g.positions);
    }
    // Separate parts, a star, a lone loop, and nothing at all.
    std::vector<Edge> parts;
    for (int i = 1; i < 300; ++i) parts.push_back({0, i});
    for (int i = 0; i < 50; ++i) parts.push_back({1000 + 2 * i, 1001 + 2 * i});
    parts.push_back({5000, 5000});
    const Layout p = layoutGraph(graphOf(parts), {});
    std::set<std::pair<float, float>> places;
    float far = 0;
    for (std::size_t v = 0; v < p.positions.size() / 2; ++v) {
        places.insert({p.positions[2 * v], p.positions[2 * v + 1]});
        far = std::max({far, std::abs(p.positions[2 * v]), std::abs(p.positions[2 * v + 1])});
    }
    CHECK(p.converged && places.size() == p.positions.size() / 2 && far < 200);
    CHECK(layoutGraph(Csr{}, {}).converged && layoutGraph(graphOf({{1, 1}}), {}).positions.size() == 2);
    LayoutOptions few;
    few.iterations = 3;
    CHECK(!layoutGraph(graphOf(grid), few).converged && layoutGraph(graphOf(grid), few).iterations == 3);
    CHECK(rejection([] { layoutGraph(graphOf({{1, 2, -1}}), {}); }) == "graph.weight");
    LayoutOptions flat;
    flat.dimensions = 1;
    CHECK(rejection([&] { layoutGraph(Csr{}, flat); }) == "graph.layout");
}

std::vector<Edge> randomEdges(std::uint64_t seed, std::uint32_t nodes, std::uint32_t edges) {
    std::vector<Edge> out;
    Rng r(seed, 7, 0, 0);
    for (std::uint32_t v = 0; v < nodes; ++v) out.push_back({v, v, 0}); // so that every node exists
    for (std::uint32_t e = 0; e < edges; ++e) out.push_back({r.next() % nodes, r.next() % nodes, static_cast<double>(1 + r.next() % 5)});
    return out;
}
std::uint32_t parts(const Csr& g) {
    const auto c = components(g);
    return c.empty() ? 0 : *std::max_element(c.begin(), c.end()) + 1;
}

// Against trying everything out, on 60 small random graphs.
void structure() {
    for (std::uint64_t seed = 0; seed < 60; ++seed) {
        const std::uint32_t n = 9;
        const Csr g = graphOf(randomEdges(seed, n, 6 + static_cast<std::uint32_t>(seed % 9)));
        const Cuts c = cuts(g);
        std::vector<std::uint32_t> nodes, edges;
        for (std::uint32_t e = 0; e < g.edges(); ++e) {
            std::vector<std::uint8_t> keep(g.edges(), 1);
            keep[g.rows[e]] = 0;
            if (parts(filtered(g, keep)) > parts(g)) edges.push_back(e);
        }
        for (std::uint32_t v = 0; v < n; ++v) {
            std::vector<std::uint8_t> keep(g.edges(), 1);
            bool tied = false;
            for (std::uint32_t s = 0; s < n; ++s)
                for (std::uint32_t e = g.offsets[s]; e < g.offsets[s + 1]; ++e)
                    if (s == v || g.targets[e] == v) {
                        keep[g.rows[e]] = 0;
                        tied = tied || s != g.targets[e];
                    }
            if (tied && parts(filtered(g, keep)) > parts(g) + 1) nodes.push_back(v); // v itself is one more part
        }
        CHECK(c.edges == edges && c.nodes == nodes);
        double best = 1e9;
        for (std::uint32_t side = 0; side < (1u << n); ++side) {
            if (!(side & 1) || (side >> (n - 1) & 1)) continue;
            double w = 0;
            for (std::uint32_t s = 0; s < n; ++s)
                for (std::uint32_t e = g.offsets[s]; e < g.offsets[s + 1]; ++e)
                    if ((side >> s & 1) && !(side >> g.targets[e] & 1)) w += g.weights[e];
            best = std::min(best, w);
        }
        const MinCut m = minCut(g, 0, n - 1);
        CHECK(m.weight == best);
        std::vector<std::uint8_t> keep(g.edges(), 1);
        for (std::uint32_t e : m.edges) keep[g.rows[e]] = 0;
        CHECK(minCut(filtered(g, keep), 0, n - 1).weight == 0);
    }
    const Csr path = graphOf({{0, 1}, {1, 2}, {2, 3}, {3, 4}});
    const auto b = betweenness(path);
    CHECK(b[0] == 0 && std::abs(b[1] - 3.0 / 12) < 1e-15 && std::abs(b[2] - 4.0 / 12) < 1e-15);
    const Csr big = graphOf(randomEdges(3, 500, 3000));
    CHECK(betweenness(big, 1000, 0, 1) == betweenness(big, 1000, 0, 4) && betweenness(big, 50, 1) == betweenness(big, 50, 1, 3));
    const auto exact = betweenness(big, 1000), some = betweenness(big, 250, 5);
    double off = 0, all = 0;
    for (std::size_t v = 0; v < exact.size(); ++v) {
        off += std::abs(exact[v] - some[v]);
        all += exact[v];
    }
    CHECK(off < 0.15 * all);
    const auto rank = pagerank(big);
    double sum = 0;
    for (double x : rank) sum += x;
    CHECK(std::abs(sum - 1) < 1e-12);
    CHECK(pagerank(graphOf({{0, 1}, {1, 0}, {2, 0}}))[0] > pagerank(graphOf({{0, 1}, {1, 0}, {2, 0}}))[2]);
    // Twenty groups of fifty, planted.
    std::vector<Edge> planted;
    Rng r(4, 4, 4, 4);
    for (std::int64_t v = 0; v < 1000; ++v)
        for (int k = 0; k < 8; ++k) planted.push_back({v, k < 7 ? v / 50 * 50 + r.next() % 50 : r.next() % 1000});
    const Communities found = communities(graphOf(planted));
    std::uint32_t wrong = 0;
    for (std::uint32_t v = 0; v < 1000; ++v) wrong += found.of[v] != found.of[v / 50 * 50 + 25];
    CHECK(found.count == 20 && wrong < 10 && found.modularity > 0.7);
    CHECK(communities(graphOf({{1, 1}})).count == 1 && components(graphOf({{1, 2}, {5, 6}, {2, 3}})) == (std::vector<std::uint32_t>{0, 0, 0, 1, 1}));
}

void flows() {
    const Csr g = graphOf(randomEdges(9, 200, 900));
    std::vector<double> amount(200);
    amount[3] = 1e6;
    amount[7] = 0.1;
    const Spread s = spread(g, amount, 0.3, 500);
    CHECK(s.residual < 1e-12 && *std::max_element(s.amount.begin(), s.amount.end()) < 1e6);
    CHECK(rejection([&] { spread(g, amount, 1.5, 1); }) == "graph.share" && rejection([&] { spread(g, {1.0}, 0.5, 1); }) == "graph.size");
    // 0 owes 1, 1 owes 2, 2 owes 3: 3 is strong enough.
    const Csr debts = graphOf({{0, 1, 10}, {1, 2, 10}, {2, 3, 10}, {0, 3, 1}});
    const Contagion c = contagion(debts, {1, 5, 6, 9}, {0}, 0.4);
    CHECK(c.defaults == 3 && c.round == (std::vector<std::uint32_t>{0, 1, 2, Contagion::kStands}));
    CHECK(std::abs(c.loss[3] - 6.6) < 1e-12 && std::abs(c.passedOn - c.taken) < 1e-12);
    CHECK(contagion(debts, {1, 7, 6, 9}, {0}, 0.4).defaults == 1);
    const Epidemic all = epidemic(debts, {0}, 1, 0, 5, 1), none = epidemic(debts, {0}, 0, 1, 5, 1);
    CHECK(all.infected == (std::vector<std::uint32_t>{0, 1, 2, 1}) && all.active.back() == 4);
    CHECK(none.active.back() == 0 && none.infected[1] == Epidemic::kNever);
    // A tenth of 20,000 neighbours, within five standard errors.
    std::vector<Edge> star;
    for (int i = 1; i <= 20000; ++i) star.push_back({0, i});
    const double hit = epidemic(graphOf(star), {0}, 0.1, 1, 1, 3).active[0];
    CHECK(std::abs(hit - 2000) < 5 * std::sqrt(20000 * 0.09));
    CHECK(rejection([&] { epidemic(debts, {9}, 0.5, 0.5, 1, 1); }) == "graph.node");
}

void edits() {
    std::vector<Edge> edges = randomEdges(5, 40, 300);
    const arrow::Table t = tableOf(edges);
    const auto heavy = matching(t, "weight > 2 and not (weight == 4) or source == target");
    for (std::size_t i = 0; i < edges.size(); ++i) CHECK(heavy[i] == ((edges[i].weight > 2 && edges[i].weight != 4) || edges[i].from == edges[i].to));
    const auto window = matching(t, "time >= 100 and time < 200");
    CHECK(std::count(window.begin(), window.end(), 1) == 10 && window[10] && !window[20]);
    for (const char* bad : {"weight", "nothing > 1", "tick > 1", "dt > 1", "uniform() > 0.5", "sum(weight) > 1", "weight > ", "weight > 1; 2", "__import__(1) > 0"}) CHECK(!rejection([&] { matching(t, bad); }).empty());
    CHECK(filtered(graphOf(edges), window).nodes() == 40 && filtered(graphOf(edges), window).edges() == 10);

    // After any changes, the graph is the one built from the changed table.
    EditedGraph live(graphOf(edges));
    std::vector<char> there(edges.size(), 1);
    Rng r(8, 8, 8, 8);
    for (int k = 0; k < 600; ++k) {
        if (r.next() % 2) {
            const std::uint32_t row = 40 + r.next() % (static_cast<std::uint32_t>(edges.size()) - 40); // the loops keep every node
            CHECK((rejection([&] { live.remove(row); }) == "graph.edge") == !there[row]);
            there[row] = 0;
        } else {
            const Edge e{r.next() % 40, r.next() % 40, static_cast<double>(r.next() % 9)};
            CHECK(live.add(static_cast<std::uint32_t>(e.from), static_cast<std::uint32_t>(e.to), e.weight) == edges.size());
            edges.push_back(e);
            there.push_back(1);
        }
        if (k % 97 == 0 || k == 599) {
            std::vector<Edge> left;
            for (std::size_t i = 0; i < edges.size(); ++i)
                if (there[i]) left.push_back(edges[i]);
            CHECK(same(live.graph(), graphOf(left)) && live.pending() == 0);
        }
    }
    CHECK(rejection([&] { live.add(40, 0); }) == "graph.node");
}

} // namespace

int main() {
    layouts();
    structure();
    flows();
    edits();
    return finish("graph");
}
