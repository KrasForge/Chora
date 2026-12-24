#pragma once

#include "chora/graph/csr.h"

#include <cstdint>
#include <vector>

// What a graph is made of. Numbers of parts follow the lowest node in them, so they do not depend on the
// order of the work.
namespace chora::graph {

// Ignoring directions: the component of each node.
std::vector<std::uint32_t> components(const Csr& graph);

// Nodes and edges whose loss alone splits a component, ignoring directions.
struct Cuts {
    std::vector<std::uint32_t> nodes; // ascending
    std::vector<std::uint32_t> edges; // positions in graph.targets, ascending
};
Cuts cuts(const Csr& graph);

// The fewest edges (by weight) whose loss leaves no path from source to sink, along the directions.
struct MinCut {
    double weight = 0.0;
    std::vector<std::uint32_t> edges;
};
MinCut minCut(const Csr& graph, std::uint32_t source, std::uint32_t sink);

// PageRank with weights, until the sum of changes is below 1e-12 or 200 rounds have passed; sums to 1.
std::vector<double> pagerank(const Csr& graph, double damping = 0.85);
// Share of shortest paths (by number of edges, along the directions) through each node, from `samples` start
// nodes drawn with the seed and scaled up; all start nodes when there are at most that many.
std::vector<double> betweenness(const Csr& graph, std::uint32_t samples = 256, std::uint64_t seed = 0, int threads = 1);

// Clusters by modularity (Louvain), ignoring directions. Nodes are visited in their order.
struct Communities {
    std::vector<std::uint32_t> of;
    std::uint32_t count = 0;
    double modularity = 0.0;
};
Communities communities(const Csr& graph);

// The node and all that at most `hops` edges reach from it, nearest first and then ascending. Stops at `limit` nodes. Expects
// each edge in both directions, as `undirected` gives them.
std::vector<std::uint32_t> neighborhood(const Csr& both, std::uint32_t node, std::uint32_t hops, std::uint32_t limit);

} // namespace chora::graph
