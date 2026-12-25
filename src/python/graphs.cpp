#include "bindings.h"

#include "chora/graph/edit.h"
#include "chora/graph/flow.h"
#include "chora/graph/layout.h"
#include "chora/graph/structure.h"

namespace nb = nanobind;
using namespace chora;
using graph::Csr;

namespace {

struct Graph {
    std::shared_ptr<const Csr> csr;
};
using Nodes = std::vector<std::uint32_t>;

} // namespace

void bindGraphs(nb::module_& m) {
    nb::class_<Graph>(m, "Graph")
        .def("__init__", [](Graph* self, nb::handle edges, const std::string& s, const std::string& t, const std::string& w) {
            const arrow::Table table = tableOf(edges);
            nb::gil_scoped_release free;
            new (self) Graph{std::make_shared<const Csr>(graph::buildCsr(table, s, t, w))};
        }, nb::arg("edges"), nb::arg("source") = "source", nb::arg("target") = "target", nb::arg("weight") = "")
        .def_prop_ro("node_count", [](const Graph& g) { return g.csr->nodes(); })
        .def_prop_ro("edge_count", [](const Graph& g) { return g.csr->edges(); })
        .def("offsets", [](const Graph& g) { return arrayOf(arrow::output("offset", std::shared_ptr<const std::vector<std::uint32_t>>(g.csr, &g.csr->offsets))); })
        .def("edges", [](const Graph& g) { return columnsOf(g.csr); })
        .def("node_ids", [](const Graph& g) -> nb::object {
            if (!g.csr->names.empty()) return nb::cast(g.csr->names);
            return arrayOf(arrow::output("id", std::shared_ptr<const std::vector<std::int64_t>>(g.csr, &g.csr->ids)));
        })
        .def("pairs", [](const Graph& g) {
            Nodes out;
            out.reserve(2u * std::size_t{g.csr->edges()});
            for (std::uint32_t v = 0; v < g.csr->nodes(); ++v)
                for (std::uint32_t e = g.csr->offsets[v]; e < g.csr->offsets[v + 1]; ++e) {
                    out.push_back(v);
                    out.push_back(g.csr->targets[e]);
                }
            return array(std::move(out), 2);
        }, "Source and target of each edge, as node numbers.")
        .def("filtered", [](const Graph& g, nb::handle edges, const std::string& expression) {
            const arrow::Table table = tableOf(edges);
            return freely([&] { return Graph{std::make_shared<const Csr>(graph::filtered(*g.csr, graph::matching(table, expression)))}; });
        }, nb::arg("edges"), nb::arg("expression"), "The same nodes with only those edges whose row in the table meets the condition.")
        .def("layout", [](const Graph& g, int dimensions, int iterations, double tolerance, std::uint64_t seed, int threads) {
            graph::LayoutOptions o;
            o.dimensions = dimensions;
            o.iterations = iterations;
            o.tolerance = tolerance;
            o.seed = seed;
            o.threads = threads;
            graph::Layout l = freely([&] { return graph::layoutGraph(*g.csr, o); });
            nb::dict out;
            out["position"] = array(std::move(l.positions), static_cast<std::size_t>(l.dimensions));
            out["iterations"] = l.iterations;
            out["movement"] = l.movement;
            out["converged"] = l.converged;
            return out;
        }, nb::arg("dimensions") = 2, nb::arg("iterations") = 1000, nb::arg("tolerance") = 0.02, nb::arg("seed") = 0, nb::arg("threads") = 1)
        .def("components", [](const Graph& g) { return array(freely([&] { return graph::components(*g.csr); })); })
        .def("cuts", [](const Graph& g) {
            graph::Cuts c = freely([&] { return graph::cuts(*g.csr); });
            return nb::make_tuple(array(std::move(c.nodes)), array(std::move(c.edges)));
        }, "Nodes and edges whose loss alone splits a component.")
        .def("min_cut", [](const Graph& g, std::uint32_t s, std::uint32_t t) {
            graph::MinCut c = freely([&] { return graph::minCut(*g.csr, s, t); });
            return nb::make_tuple(c.weight, array(std::move(c.edges)));
        }, nb::arg("source"), nb::arg("sink"))
        .def("pagerank", [](const Graph& g, double damping) { return array(freely([&] { return graph::pagerank(*g.csr, damping); })); }, nb::arg("damping") = 0.85)
        .def("personalized_pagerank", [](const Graph& g, const std::vector<double>& seedWeights, double alpha, double tol, std::uint32_t maxIter, int threads) {
            return array(freely([&] { return graph::personalizedPageRank(*g.csr, seedWeights, alpha, tol, maxIter, threads); }));
        }, nb::arg("seed_weights"), nb::arg("alpha") = 0.85, nb::arg("tol") = 1e-7, nb::arg("max_iter") = 200, nb::arg("threads") = 1)
        .def("extract_subgraph", [](const Graph& g, const Nodes& nodes) {
            graph::Subgraph sub = freely([&] { return graph::extractSubgraph(*g.csr, nodes); });
            return nb::make_tuple(Graph{std::make_shared<const Csr>(std::move(sub.graph))}, array(std::move(sub.originalNodes)), array(std::move(sub.originalEdges)));
        }, nb::arg("nodes"), "Induced subgraph on the given node numbers, with original node and edge indices.")
        .def("extract_subgraph", [](const Graph& g, const std::vector<double>& scores, std::uint32_t topK, double minScore) {
            graph::Subgraph sub = freely([&] { return graph::extractSubgraph(*g.csr, scores, topK, minScore); });
            return nb::make_tuple(Graph{std::make_shared<const Csr>(std::move(sub.graph))}, array(std::move(sub.originalNodes)), array(std::move(sub.originalEdges)));
        }, nb::arg("scores"), nb::arg("top_k"), nb::arg("min_score") = 0.0, "Induced subgraph on up to top_k highest-scoring nodes with score >= min_score.")
        .def("betweenness", [](const Graph& g, std::uint32_t samples, std::uint64_t seed, int threads) {
            return array(freely([&] { return graph::betweenness(*g.csr, samples, seed, threads); }));
        }, nb::arg("samples") = 256, nb::arg("seed") = 0, nb::arg("threads") = 1)
        .def("communities", [](const Graph& g) {
            graph::Communities c = freely([&] { return graph::communities(*g.csr); });
            return nb::make_tuple(array(std::move(c.of)), c.count, c.modularity);
        }, "The cluster of each node, their number, and the modularity.")
        .def("spread", [](const Graph& g, std::vector<double> amount, double rate, std::uint32_t steps) {
            graph::Spread s = freely([&] { return graph::spread(*g.csr, std::move(amount), rate, steps); });
            return nb::make_tuple(array(std::move(s.amount)), s.residual);
        }, nb::arg("amount"), nb::arg("rate"), nb::arg("steps"))
        .def("contagion", [](const Graph& g, const std::vector<double>& capital, const Nodes& first, double recovery) {
            graph::Contagion c = freely([&] { return graph::contagion(*g.csr, capital, first, recovery); });
            return nb::make_tuple(array(std::move(c.round)), array(std::move(c.loss)), c.defaults);
        }, nb::arg("capital"), nb::arg("first"), nb::arg("recovery") = 0.0, "An edge from a to b says that a owes b its weight.")
        .def("epidemic", [](const Graph& g, const Nodes& first, double chance, double recovery, std::uint32_t steps, std::uint64_t seed) {
            graph::Epidemic e = freely([&] { return graph::epidemic(*g.csr, first, chance, recovery, steps, seed); });
            return nb::make_tuple(array(std::move(e.infected)), array(std::move(e.active)));
        }, nb::arg("first"), nb::arg("chance"), nb::arg("recovery"), nb::arg("steps"), nb::arg("seed") = 0);

    nb::class_<graph::EditedGraph>(m, "EditedGraph")
        .def("__init__", [](graph::EditedGraph* self, const Graph& g) { new (self) graph::EditedGraph(*g.csr); })
        .def("add", &graph::EditedGraph::add, nb::arg("source"), nb::arg("target"), nb::arg("weight") = 1.0, "Adds an edge between two node numbers and returns its row.")
        .def("remove", &graph::EditedGraph::remove, nb::arg("row"))
        .def("graph", [](graph::EditedGraph& e) { return Graph{std::make_shared<const Csr>(e.graph())}; });
}
