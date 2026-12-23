#pragma once

#include "chora/graph/csr.h"

#include <cstdint>
#include <string>
#include <vector>

namespace chora::graph {

// Which rows of an edge table hold for an expression over its columns, such as "weight > 2 and kind != 3" or
// "time >= 100 and time < 200". The language is that of the models, without units and random draws; it is
// parsed into a list of instructions and nothing else can run. Text columns cannot be used.
std::vector<std::uint8_t> matching(const arrow::Table& edges, const std::string& expression);
// The graph without the edges whose rows are not marked. Its nodes stay, and so do their numbers.
Csr filtered(const Csr& graph, const std::vector<std::uint8_t>& keep);

// Edges added and removed since a graph was built. Its nodes are fixed; a new node needs a new graph.
class EditedGraph {
public:
    explicit EditedGraph(Csr base);
    // The new edge gets the next free row and returns it.
    std::uint32_t add(std::uint32_t source, std::uint32_t target, double weight = 1.0);
    void remove(std::uint32_t row);
    std::size_t pending() const { return added_.size() + removed_; } // changes since the last merge
    // The graph with all changes: the same as if it had been built from the changed table. Merges the buffer.
    const Csr& graph();

private:
    struct Added {
        std::uint32_t source, target, row;
        double weight;
    };
    Csr base_;
    std::vector<Added> added_;     // since the last merge
    std::vector<std::uint8_t> state_; // of each row: 0 never seen, 1 there, 2 removed
    std::size_t removed_ = 0;
};

} // namespace chora::graph
