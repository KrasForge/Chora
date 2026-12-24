#include "chora/graph/edit.h"

#include "chora/dynamics/expr.h"

#include <algorithm>
#include <cmath>
#include <map>

namespace chora::graph {

std::vector<std::uint8_t> matching(const arrow::Table& edges, const std::string& expression) {
    using dynamics::Symbol;
    const dynamics::Units units({});
    std::map<std::string, Symbol> symbols;
    std::vector<const arrow::Column*> used;
    dynamics::Scope scope{&units, {}, "filter", {}, {}, [](const std::string&) { return -1; }, -1, false, true};
    scope.find = [&](const std::string& name) -> const Symbol* {
        const auto known = symbols.find(name);
        if (known != symbols.end()) return &known->second;
        const auto c = std::find_if(edges.columns.begin(), edges.columns.end(), [&](const arrow::Column& x) { return x.name == name; });
        if (c == edges.columns.end()) return nullptr;
        if (c->type == arrow::Type::Utf8 || c->type == arrow::Type::LargeUtf8) throw Error("model.name", "filter: column '" + name + "' holds text");
        if (c->hasNulls()) throw Error("graph.null", "filter: column '" + name + "' has missing values");
        used.push_back(&*c);
        return &symbols.emplace(name, Symbol{Symbol::Kind::State, static_cast<std::uint32_t>(used.size() - 1), -1, {}}).first->second;
    };
    const dynamics::Program program = dynamics::compile(expression, scope);
    if (!program.truth) throw Error("model.formula", "filter: the expression must be a condition, such as weight > 2");
    // "time" is a word of the language, so it does not reach `find`.
    const auto clock = std::find_if(edges.columns.begin(), edges.columns.end(), [](const arrow::Column& x) { return x.name == "time"; });
    bool timed = false;
    for (const auto& i : program.code) {
        if (i.op == dynamics::Op::Time) timed = true;
        if (i.op == dynamics::Op::Tick || i.op == dynamics::Op::Step) throw Error("model.name", "filter: 'tick' and 'dt' belong to models");
    }
    if (timed && clock == edges.columns.end()) throw Error("model.name", "filter: there is no column 'time'");
    if (timed && (clock->hasNulls() || clock->type == arrow::Type::Utf8 || clock->type == arrow::Type::LargeUtf8)) throw Error("graph.null", "filter: column 'time' must hold a number in each row");

    const auto rows = static_cast<std::size_t>(edges.rows);
    std::vector<std::vector<double>> values;
    const auto load = [&](const arrow::Column& c) {
        std::vector<double> v;
        v.reserve(rows);
        for (const arrow::Chunk& k : c.chunks)
            for (std::int64_t i = 0; i < k.length; ++i) v.push_back(k.number(i));
        return v;
    };
    for (const arrow::Column* c : used) values.push_back(load(*c));
    const std::vector<double> times = timed ? load(*clock) : std::vector<double>{};
    std::vector<double> row(used.size() + 1);
    std::vector<std::uint8_t> keep(rows);
    dynamics::Context context{row.data(), nullptr, nullptr, 0.0, 0.0, 0, 0};
    for (std::size_t r = 0; r < rows; ++r) {
        for (std::size_t c = 0; c < values.size(); ++c) row[c] = values[c][r];
        if (timed) context.time = times[r];
        keep[r] = dynamics::evaluate(program, context, 0) != 0.0;
    }
    return keep;
}

Csr filtered(const Csr& g, const std::vector<std::uint8_t>& keep) {
    Csr out;
    out.ids = g.ids;
    out.names = g.names;
    out.offsets.reserve(g.offsets.size());
    for (std::uint32_t v = 0; v < g.nodes(); ++v) {
        for (std::uint32_t e = g.offsets[v]; e < g.offsets[v + 1]; ++e) {
            if (g.rows[e] >= keep.size()) throw Error("graph.size", "the filter does not cover every edge");
            if (!keep[g.rows[e]]) continue;
            out.targets.push_back(g.targets[e]);
            out.rows.push_back(g.rows[e]);
            out.weights.push_back(g.weights[e]);
        }
        out.offsets.push_back(static_cast<std::uint32_t>(out.targets.size()));
    }
    return out;
}

EditedGraph::EditedGraph(Csr base) : base_(std::move(base)) {
    std::uint32_t rows = 0;
    for (std::uint32_t r : base_.rows) rows = std::max(rows, r + 1);
    state_.assign(rows, 0);
    for (std::uint32_t r : base_.rows) state_[r] = 1;
}

std::uint32_t EditedGraph::add(std::uint32_t source, std::uint32_t target, double weight) {
    if (source >= base_.nodes() || target >= base_.nodes()) throw Error("graph.node", "an edge needs two nodes of the graph");
    if (!std::isfinite(weight)) throw Error("graph.weight", "a weight must be finite");
    if (state_.size() >= 100'000'000) throw Error("graph.size", "a graph has at most 100 million edges");
    const auto row = static_cast<std::uint32_t>(state_.size());
    added_.push_back({source, target, row, weight});
    state_.push_back(1);
    return row;
}

void EditedGraph::remove(std::uint32_t row) {
    if (row >= state_.size() || state_[row] != 1) throw Error("graph.edge", "there is no edge with row " + std::to_string(row));
    state_[row] = 2;
    ++removed_;
}

const Csr& EditedGraph::graph() {
    if (!pending()) return base_;
    // New rows are higher than all old ones, so among edges to the same target they come last.
    std::sort(added_.begin(), added_.end(), [](const Added& a, const Added& b) {
        return a.source != b.source ? a.source < b.source : a.target != b.target ? a.target < b.target : a.row < b.row;
    });
    Csr out;
    out.ids = std::move(base_.ids);
    out.names = std::move(base_.names);
    out.offsets.reserve(base_.offsets.size());
    auto next = added_.begin();
    const auto put = [&](std::uint32_t target, std::uint32_t row, double weight) {
        if (state_[row] != 1) return;
        out.targets.push_back(target);
        out.rows.push_back(row);
        out.weights.push_back(weight);
    };
    for (std::uint32_t v = 0; v < base_.nodes(); ++v) {
        for (std::uint32_t e = base_.offsets[v]; e < base_.offsets[v + 1]; ++e) {
            for (; next != added_.end() && next->source == v && next->target < base_.targets[e]; ++next) put(next->target, next->row, next->weight);
            put(base_.targets[e], base_.rows[e], base_.weights[e]);
        }
        for (; next != added_.end() && next->source == v; ++next) put(next->target, next->row, next->weight);
        out.offsets.push_back(static_cast<std::uint32_t>(out.targets.size()));
    }
    base_ = std::move(out);
    added_.clear();
    removed_ = 0;
    return base_;
}

} // namespace chora::graph
