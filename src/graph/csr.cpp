#include "chora/graph/csr.h"

#include "chora/core/xxhash.h"

#include <algorithm>
#include <cmath>

namespace chora::graph {
namespace {

using arrow::Chunk;
using arrow::Column;
using arrow::Type;
using Index = std::vector<std::uint32_t>;

bool isText(Type t) { return t == Type::Utf8 || t == Type::LargeUtf8; }

template <typename T, typename F>
void eachTyped(const Column& c, F f) {
    for (const Chunk& k : c.chunks) {
        const T* v = static_cast<const T*>(k.data);
        for (std::int64_t i = 0; i < k.length; ++i) f(static_cast<std::int64_t>(v[i]));
    }
}
template <typename F>
void eachId(const Column& c, F f) {
    switch (c.type) {
    case Type::Int64: return eachTyped<std::int64_t>(c, f);
    case Type::Int32: return eachTyped<std::int32_t>(c, f);
    case Type::UInt32: return eachTyped<std::uint32_t>(c, f);
    case Type::UInt8: return eachTyped<std::uint8_t>(c, f);
    case Type::UInt64:
        eachTyped<std::uint64_t>(c, [&](std::int64_t v) {
            if (v < 0) throw Error("graph.id", "column '" + c.name + "' has an ID above 2^63");
            f(v);
        });
        return;
    default: throw Error("graph.id", "column '" + c.name + "' must hold integers or text");
    }
}

// Node numbers for integer IDs: a table over the range where that is small, otherwise sorting.
void numberIntegers(const Column& a, const Column& b, Csr& g, Index& from, Index& to) {
    std::int64_t lo = INT64_MAX, hi = INT64_MIN;
    const auto range = [&](std::int64_t v) {
        lo = std::min(lo, v);
        hi = std::max(hi, v);
    };
    eachId(a, range);
    eachId(b, range);
    const std::uint64_t span = static_cast<std::uint64_t>(hi) - static_cast<std::uint64_t>(lo);
    if (span < 16 * (from.capacity() + 1024)) {
        Index number(static_cast<std::size_t>(span) + 1);
        const auto mark = [&](std::int64_t v) { number[static_cast<std::size_t>(v - lo)] = 1; };
        eachId(a, mark);
        eachId(b, mark);
        for (std::size_t i = 0; i < number.size(); ++i)
            if (number[i]) {
                number[i] = static_cast<std::uint32_t>(g.ids.size());
                g.ids.push_back(lo + static_cast<std::int64_t>(i));
            }
        eachId(a, [&](std::int64_t v) { from.push_back(number[static_cast<std::size_t>(v - lo)]); });
        eachId(b, [&](std::int64_t v) { to.push_back(number[static_cast<std::size_t>(v - lo)]); });
        return;
    }
    g.ids.reserve(2 * from.capacity());
    const auto add = [&](std::int64_t v) { g.ids.push_back(v); };
    eachId(a, add);
    eachId(b, add);
    std::sort(g.ids.begin(), g.ids.end());
    g.ids.erase(std::unique(g.ids.begin(), g.ids.end()), g.ids.end());
    g.ids.shrink_to_fit();
    const auto number = [&](std::int64_t v) { return static_cast<std::uint32_t>(std::lower_bound(g.ids.begin(), g.ids.end(), v) - g.ids.begin()); };
    eachId(a, [&](std::int64_t v) { from.push_back(number(v)); });
    eachId(b, [&](std::int64_t v) { to.push_back(number(v)); });
}

void numberText(const Column& a, const Column& b, Csr& g, Index& from, Index& to) {
    std::vector<std::string_view> seen;
    std::size_t slots = 1024;
    std::vector<std::uint32_t> table(slots, UINT32_MAX);
    const auto place = [&](std::string_view s) {
        std::size_t i = xxh64(s.data(), s.size()) & (slots - 1);
        while (table[i] != UINT32_MAX && seen[table[i]] != s) i = (i + 1) & (slots - 1);
        return i;
    };
    const auto intern = [&](std::string_view s) {
        std::size_t i = place(s);
        if (table[i] == UINT32_MAX) {
            if (2 * (seen.size() + 1) > slots) {
                slots *= 2;
                table.assign(slots, UINT32_MAX);
                for (std::size_t k = 0; k < seen.size(); ++k) table[place(seen[k])] = static_cast<std::uint32_t>(k);
                i = place(s);
            }
            table[i] = static_cast<std::uint32_t>(seen.size());
            seen.push_back(s);
        }
        return table[i];
    };
    for (const auto& [column, out] : {std::pair{&a, &from}, std::pair{&b, &to}})
        for (const Chunk& c : column->chunks)
            for (std::int64_t i = 0; i < c.length; ++i) out->push_back(intern(c.string(i)));
    Index order(seen.size()), rank(seen.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = static_cast<std::uint32_t>(i);
    std::sort(order.begin(), order.end(), [&](std::uint32_t x, std::uint32_t y) { return seen[x] < seen[y]; });
    g.names.reserve(order.size());
    for (std::size_t i = 0; i < order.size(); ++i) {
        rank[order[i]] = static_cast<std::uint32_t>(i);
        g.names.emplace_back(seen[order[i]]);
    }
    for (Index* out : {&from, &to})
        for (std::uint32_t& v : *out) v = rank[v];
}

// Two stable counting sorts, by target and then by source.
void arrange(Csr& g, std::uint32_t nodes, const Index& from, const Index& to, const std::vector<double>& weight, const Index* rows) {
    const std::size_t m = from.size();
    Index byTarget(m), at(static_cast<std::size_t>(nodes) + 1);
    for (std::uint32_t t : to) ++at[t + 1];
    for (std::size_t i = 0; i < nodes; ++i) at[i + 1] += at[i];
    for (std::size_t e = 0; e < m; ++e) byTarget[at[to[e]]++] = static_cast<std::uint32_t>(e);
    g.offsets.assign(static_cast<std::size_t>(nodes) + 1, 0);
    for (std::uint32_t f : from) ++g.offsets[f + 1];
    for (std::size_t i = 0; i < nodes; ++i) g.offsets[i + 1] += g.offsets[i];
    at.assign(g.offsets.begin(), g.offsets.end());
    g.targets.resize(m);
    g.rows.resize(m);
    g.weights.assign(m, 1.0);
    for (std::uint32_t e : byTarget) {
        const std::uint32_t slot = at[from[e]]++;
        g.targets[slot] = to[e];
        g.rows[slot] = rows ? (*rows)[e] : e;
        if (!weight.empty()) g.weights[slot] = weight[e];
    }
}

Index sources(const Csr& g) {
    Index out(g.edges());
    for (std::uint32_t i = 0; i < g.nodes(); ++i)
        for (std::uint32_t e = g.offsets[i]; e < g.offsets[i + 1]; ++e) out[e] = i;
    return out;
}

} // namespace

Csr buildCsr(const arrow::Table& edges, const std::string& source, const std::string& target, const std::string& weight) {
    const Column &a = edges.at(source), &b = edges.at(target);
    if (edges.rows > 100'000'000) throw Error("graph.size", "a graph has at most 100 million edges");
    if (isText(a.type) != isText(b.type)) throw Error("graph.id", "'" + source + "' and '" + target + "' must both be numbers or both be text");
    if (a.hasNulls() || b.hasNulls()) throw Error("graph.null", "an edge lacks its source or target");
    Csr g;
    const auto m = static_cast<std::size_t>(edges.rows);
    if (m == 0) return g;
    Index from, to;
    from.reserve(m);
    to.reserve(m);
    if (isText(a.type)) numberText(a, b, g, from, to);
    else numberIntegers(a, b, g, from, to);
    std::vector<double> weights;
    if (!weight.empty()) {
        const Column& w = edges.at(weight);
        if (isText(w.type) || w.hasNulls()) throw Error("graph.weight", "'" + weight + "' must hold a number for each edge");
        weights.reserve(m);
        for (const Chunk& c : w.chunks)
            for (std::int64_t i = 0; i < c.length; ++i) weights.push_back(c.number(i));
        for (double v : weights)
            if (!std::isfinite(v)) throw Error("graph.weight", "'" + weight + "' holds a value that is not finite");
    }
    arrange(g, static_cast<std::uint32_t>(g.ids.size() + g.names.size()), from, to, weights, nullptr);
    return g;
}

Csr transpose(const Csr& g) {
    Csr out;
    out.ids = g.ids;
    out.names = g.names;
    arrange(out, g.nodes(), g.targets, sources(g), g.weights, &g.rows);
    return out;
}

Csr undirected(const Csr& g) {
    const Index src = sources(g);
    Index from, to, rows;
    std::vector<double> weight;
    for (auto* v : {&from, &to, &rows}) v->reserve(2 * src.size());
    weight.reserve(2 * src.size());
    for (std::size_t e = 0; e < src.size(); ++e) {
        if (src[e] == g.targets[e]) continue;
        for (const auto& [x, y] : {std::pair{src[e], g.targets[e]}, std::pair{g.targets[e], src[e]}}) {
            from.push_back(x);
            to.push_back(y);
            rows.push_back(g.rows[e]);
            weight.push_back(g.weights[e]);
        }
    }
    Csr out;
    out.ids = g.ids;
    out.names = g.names;
    arrange(out, g.nodes(), from, to, weight, &rows);
    return out;
}

} // namespace chora::graph
