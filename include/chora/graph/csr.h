#pragma once

#include "chora/io/arrow.h"

#include <cstdint>
#include <string>
#include <vector>

namespace chora::graph {

// Outgoing edges of node i are targets[offsets[i]] to targets[offsets[i + 1] - 1], ascending; parallel edges
// stay in table order. Nodes are numbered in ascending order of their ID, so neither the numbering nor the
// order of the neighbours depends on how the table was stored.
struct Csr {
    std::vector<std::uint32_t> offsets{0};
    std::vector<std::uint32_t> targets;
    std::vector<std::uint32_t> rows;      // row of each edge in the table, to fetch further columns
    std::vector<double> weights;          // 1 without a weight column
    std::vector<std::int64_t> ids;        // of the nodes, when IDs are numbers
    std::vector<std::string> names;       // of the nodes, when IDs are text
    std::uint32_t nodes() const { return static_cast<std::uint32_t>(offsets.size() - 1); }
    std::uint32_t edges() const { return static_cast<std::uint32_t>(targets.size()); }
};

Csr buildCsr(const arrow::Table& edges, const std::string& source, const std::string& target, const std::string& weight = "");
// The same edges, seen from their targets; weights and rows go along.
Csr transpose(const Csr& graph);
// Each edge in both directions, without self loops.
Csr undirected(const Csr& graph);

} // namespace chora::graph
