#pragma once

#include "chora/graph/csr.h"

#include <cstdint>
#include <vector>

namespace chora::graph {

// A force layout: nodes repel each other as in Hu, "Efficient, High-Quality Force-Directed Graph Drawing"
// (2005), edges pull like springs, and a weak pull to the origin keeps separate parts together. Far groups of
// nodes act as one (Barnes and Hut). It starts on a coarse version of the graph and refines it.
//
// Lengths are in units of the ideal edge length, which is 1. Each node's force is computed alone, from a tree
// that all threads only read, so the result has the same bits for any number of threads.
struct LayoutOptions {
    int dimensions = 2;        // or 3
    int iterations = 1000;     // at most, over all levels
    double tolerance = 0.02;   // stops when nodes move less than this on average
    double theta = 1.1;        // a cell acts as one when it is smaller than theta times its distance
    double repulsion = 0.2;
    double gravity = 0.02;     // relative to the repulsion
    std::uint64_t seed = 0;
    int threads = 1;
};
struct Layout {
    int dimensions = 2;
    std::vector<float> positions;     // dimensions values for each node
    int iterations = 0;               // over all levels
    int levels = 0;
    double movement = 0.0;            // mean of the last iteration
    bool converged = false;           // false when `iterations` ran out first
};

// Weights are strengths of the springs, relative to the mean; negative ones are refused.
Layout layoutGraph(const Csr& graph, const LayoutOptions& options);

} // namespace chora::graph
