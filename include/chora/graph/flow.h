#pragma once

#include "chora/graph/csr.h"

#include <cstdint>
#include <vector>

// Quantities and states that move along edges, in their direction.
namespace chora::graph {

// Each step, a node passes the share rate * weight / (sum of its weights) of what it holds along each edge.
// Nothing is made or lost: `residual` is the relative error of the total, and more than 1e-9 is refused.
struct Spread {
    std::vector<double> amount;
    double residual = 0.0;
};
Spread spread(const Csr& graph, std::vector<double> amount, double rate, std::uint32_t steps);

// Losses of defaults. An edge from a to b says that a owes b its weight. A node whose losses reach its capital
// defaults and pays `recovery` of its debts; its creditors lose the rest. Round after round until none falls.
struct Contagion {
    static constexpr std::uint32_t kStands = UINT32_MAX;
    std::vector<std::uint32_t> round; // in which each node defaulted, 0 for the first ones, or kStands
    std::vector<double> loss;
    std::uint32_t defaults = 0;
    double passedOn = 0.0, taken = 0.0; // equal but for rounding: what debtors do not pay, creditors lose
};
Contagion contagion(const Csr& debts, const std::vector<double>& capital, const std::vector<std::uint32_t>& first, double recovery);

// Infection along edges, by chance: in each step an infected node reaches each target with probability
// 1 - (1 - chance)^weight, then recovers with probability `recovery` and is immune. The draw of an edge
// belongs to its row in the table, so removing other edges does not change it.
struct Epidemic {
    static constexpr std::uint32_t kNever = UINT32_MAX;
    std::vector<std::uint32_t> infected; // step at which each node was reached, or kNever
    std::vector<std::uint32_t> active;   // infected nodes after each step
};
Epidemic epidemic(const Csr& graph, const std::vector<std::uint32_t>& first, double chance, double recovery, std::uint32_t steps, std::uint64_t seed);

} // namespace chora::graph
