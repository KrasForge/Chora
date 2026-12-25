#include "chora/graph/structure.h"

#include "chora/core/parallel.h"
#include "chora/core/rng.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace chora::graph {
namespace {

using Index = std::vector<std::uint32_t>;
constexpr std::uint32_t kNone = UINT32_MAX;

void checkWeights(const Csr& g) {
    for (double w : g.weights)
        if (!(w >= 0.0) || !std::isfinite(w)) throw Error("graph.weight", "this needs weights of zero or more");
}

// Numbers labels anew, in the order in which nodes first show them.
std::uint32_t renumber(Index& of) {
    Index number(of.size(), kNone);
    std::uint32_t count = 0;
    for (std::uint32_t& c : of) {
        if (number[c] == kNone) number[c] = count++;
        c = number[c];
    }
    return count;
}

} // namespace

Index components(const Csr& g) {
    Index up(g.nodes());
    for (std::uint32_t v = 0; v < g.nodes(); ++v) up[v] = v;
    const auto root = [&](std::uint32_t v) {
        while (up[v] != v) v = up[v] = up[up[v]];
        return v;
    };
    for (std::uint32_t v = 0; v < g.nodes(); ++v)
        for (std::uint32_t e = g.offsets[v]; e < g.offsets[v + 1]; ++e) {
            const std::uint32_t a = root(v), b = root(g.targets[e]);
            up[std::max(a, b)] = std::min(a, b);
        }
    for (std::uint32_t v = 0; v < g.nodes(); ++v) up[v] = root(v);
    renumber(up);
    return up;
}

// Hopcroft and Tarjan, with a stack of its own: a path of 100,000 nodes would overflow the program's.
Cuts cuts(const Csr& g) {
    // Both directions, each with the edge's position, so that parallel edges count as two ways.
    Csr both = g;
    for (std::uint32_t e = 0; e < g.edges(); ++e) both.rows[e] = e;
    both = undirected(both);
    const std::uint32_t n = g.nodes();
    Index seen(n), low(n), at(both.offsets.begin(), both.offsets.end() - 1), via(n, kNone), stack;
    std::vector<char> cut(n);
    Cuts out;
    std::uint32_t clock = 0;
    for (std::uint32_t start = 0; start < n; ++start) {
        if (seen[start]) continue;
        seen[start] = low[start] = ++clock;
        stack.assign(1, start);
        std::uint32_t branches = 0;
        while (!stack.empty()) {
            const std::uint32_t v = stack.back();
            if (at[v] < both.offsets[v + 1]) {
                const std::uint32_t e = at[v]++, t = both.targets[e];
                if (both.rows[e] == via[v]) continue;
                if (seen[t]) {
                    low[v] = std::min(low[v], seen[t]);
                    continue;
                }
                seen[t] = low[t] = ++clock;
                via[t] = both.rows[e];
                stack.push_back(t);
                continue;
            }
            stack.pop_back();
            if (stack.empty()) break;
            const std::uint32_t p = stack.back();
            low[p] = std::min(low[p], low[v]);
            if (low[v] > seen[p]) out.edges.push_back(via[v]);
            if (p == start) ++branches;
            else if (low[v] >= seen[p]) cut[p] = 1;
        }
        if (branches > 1) cut[start] = 1;
    }
    for (std::uint32_t v = 0; v < n; ++v)
        if (cut[v]) out.nodes.push_back(v);
    std::sort(out.edges.begin(), out.edges.end());
    return out;
}

// Dinic's algorithm.
MinCut minCut(const Csr& g, std::uint32_t source, std::uint32_t sink) {
    checkWeights(g);
    if (source >= g.nodes() || sink >= g.nodes() || source == sink) throw Error("graph.node", "a cut needs two different nodes of the graph");
    const Csr back = [&] {
        Csr numbered = g;
        for (std::uint32_t e = 0; e < g.edges(); ++e) numbered.rows[e] = e;
        return transpose(numbered);
    }();
    std::vector<double> flow(g.edges());
    Index depth(g.nodes()), at(g.nodes()), queue, path;
    std::vector<char> forward;
    // Edges of v: first those out of it, then those into it, whose flow can be taken back.
    const auto degree = [&](std::uint32_t v) { return g.offsets[v + 1] - g.offsets[v] + back.offsets[v + 1] - back.offsets[v]; };
    const auto edge = [&](std::uint32_t v, std::uint32_t k) {
        const std::uint32_t out = g.offsets[v + 1] - g.offsets[v];
        struct E {
            std::uint32_t id, to;
            bool ahead;
        };
        if (k < out) return E{g.offsets[v] + k, g.targets[g.offsets[v] + k], true};
        const std::uint32_t b = back.offsets[v] + k - out;
        return E{back.rows[b], back.targets[b], false};
    };
    const auto left = [&](const auto& e) { return e.ahead ? g.weights[e.id] - flow[e.id] : flow[e.id]; };
    const auto search = [&] {
        depth.assign(g.nodes(), kNone);
        depth[source] = 0;
        queue.assign(1, source);
        for (std::size_t i = 0; i < queue.size(); ++i)
            for (std::uint32_t k = 0; k < degree(queue[i]); ++k) {
                const auto e = edge(queue[i], k);
                if (depth[e.to] == kNone && left(e) > 0.0) {
                    depth[e.to] = depth[queue[i]] + 1;
                    queue.push_back(e.to);
                }
            }
        return depth[sink] != kNone;
    };
    while (search()) {
        at.assign(g.nodes(), 0);
        path.assign(1, source);
        while (!path.empty()) {
            const std::uint32_t v = path.back();
            if (v == sink) {
                double most = std::numeric_limits<double>::infinity();
                for (std::size_t i = 0; i + 1 < path.size(); ++i) most = std::min(most, left(edge(path[i], at[path[i]])));
                std::size_t keep = path.size();
                for (std::size_t i = path.size() - 1; i-- > 0;) {
                    const auto e = edge(path[i], at[path[i]]);
                    const bool full = left(e) == most;
                    if (e.ahead) flow[e.id] = full ? g.weights[e.id] : flow[e.id] + most;
                    else flow[e.id] = full ? 0.0 : flow[e.id] - most;
                    if (full) keep = i + 1;
                }
                path.resize(keep);
                continue;
            }
            while (at[v] < degree(v)) {
                const auto e = edge(v, at[v]);
                if (left(e) > 0.0 && depth[e.to] == depth[v] + 1) break;
                ++at[v];
            }
            if (at[v] < degree(v)) {
                path.push_back(edge(v, at[v]).to);
            } else {
                path.pop_back();
                if (!path.empty()) ++at[path.back()];
            }
        }
    }
    MinCut out;
    for (std::uint32_t v = 0; v < g.nodes(); ++v)
        for (std::uint32_t e = g.offsets[v]; e < g.offsets[v + 1]; ++e)
            if (depth[v] != kNone && depth[g.targets[e]] == kNone && g.weights[e] > 0.0) {
                out.edges.push_back(e);
                out.weight += g.weights[e];
            }
    return out;
}

std::vector<double> pagerank(const Csr& g, double damping) {
    checkWeights(g);
    if (!(damping >= 0.0 && damping < 1.0)) throw Error("graph.damping", "damping must be at least 0 and below 1");
    const std::uint32_t n = g.nodes();
    std::vector<double> rank(n, n ? 1.0 / n : 0.0), next(n), out(n);
    for (std::uint32_t v = 0; v < n; ++v)
        for (std::uint32_t e = g.offsets[v]; e < g.offsets[v + 1]; ++e) out[v] += g.weights[e];
    for (int round = 0; round < 200 && n; ++round) {
        double idle = 0.0;
        std::fill(next.begin(), next.end(), 0.0);
        for (std::uint32_t v = 0; v < n; ++v) {
            if (!(out[v] > 0.0)) {
                idle += rank[v];
                continue;
            }
            for (std::uint32_t e = g.offsets[v]; e < g.offsets[v + 1]; ++e) next[g.targets[e]] += rank[v] * (g.weights[e] / out[v]);
        }
        double change = 0.0, sum = 0.0;
        for (double& x : next) sum += x = (1.0 - damping) / n + damping * (x + idle / n);
        for (std::uint32_t v = 0; v < n; ++v) {
            next[v] /= sum;
            change += std::abs(next[v] - rank[v]);
        }
        rank.swap(next);
        if (change < 1e-12) break;
    }
    return rank;
}

std::vector<double> personalizedPageRank(const Csr& g, const std::vector<double>& seedWeights, double alpha, double tol, std::uint32_t maxIter, int threads) {
    checkWeights(g);
    if (!(alpha >= 0.0 && alpha < 1.0)) throw Error("graph.damping", "alpha must be at least 0 and below 1");
    if (!(tol > 0.0) || !std::isfinite(tol)) throw Error("graph.tolerance", "tolerance must be positive and finite");
    if (maxIter == 0) throw Error("graph.iterations", "max_iter must be at least 1");
    const std::uint32_t n = g.nodes();
    if (seedWeights.size() != n) throw Error("graph.size", "seed_weights must match the number of nodes");
    if (n == 0) return {};

    double maxSeed = 0.0;
    for (double w : seedWeights) {
        if (!(w >= 0.0) || !std::isfinite(w)) throw Error("graph.seed", "seed weights must be finite and non-negative");
        if (w > maxSeed) maxSeed = w;
    }
    if (!(maxSeed > 0.0)) throw Error("graph.seed", "seed weights must have a positive sum");
    double scaledSum = 0.0;
    for (double w : seedWeights) scaledSum += w / maxSeed;
    std::vector<double> teleport(n);
    for (std::uint32_t v = 0; v < n; ++v) teleport[v] = (seedWeights[v] / maxSeed) / scaledSum;

    constexpr std::uint32_t kChunk = 256;
    const std::size_t blocks = (static_cast<std::size_t>(n) + kChunk - 1) / kChunk;
    std::vector<double> out(n, 0.0);
    parallel(blocks, threads, [&](std::size_t b) {
        const std::uint32_t begin = static_cast<std::uint32_t>(b * kChunk);
        const std::uint32_t end = std::min<std::uint32_t>(n, begin + kChunk);
        for (std::uint32_t v = begin; v < end; ++v) {
            double s = 0.0;
            for (std::uint32_t e = g.offsets[v]; e < g.offsets[v + 1]; ++e) s += g.weights[e];
            out[v] = s;
        }
    });

    // Pull formulation over transposed CSR: each node sums its incoming edges in fixed ascending source order,
    // independent of thread scheduling (CHORA-INV-01).
    const Csr in = transpose(g);
    std::vector<double> rank = teleport;
    std::vector<double> next(n, 0.0);
    for (std::uint32_t round = 0; round < maxIter; ++round) {
        double idle = 0.0;
        for (std::uint32_t v = 0; v < n; ++v)
            if (!(out[v] > 0.0)) idle += rank[v];
        parallel(blocks, threads, [&](std::size_t b) {
            const std::uint32_t begin = static_cast<std::uint32_t>(b * kChunk);
            const std::uint32_t end = std::min<std::uint32_t>(n, begin + kChunk);
            for (std::uint32_t u = begin; u < end; ++u) {
                double acc = 0.0;
                for (std::uint32_t e = in.offsets[u]; e < in.offsets[u + 1]; ++e) {
                    const std::uint32_t src = in.targets[e];
                    if (out[src] > 0.0) acc += rank[src] * (in.weights[e] / out[src]);
                }
                next[u] = (1.0 - alpha) * teleport[u] + alpha * (acc + idle * teleport[u]);
            }
        });
        double sum = 0.0;
        for (std::uint32_t u = 0; u < n; ++u) sum += next[u];
        double change = 0.0;
        for (std::uint32_t u = 0; u < n; ++u) {
            next[u] /= sum;
            change += std::abs(next[u] - rank[u]);
        }
        rank.swap(next);
        if (change < tol) break;
    }
    return rank;
}

// Brandes (2001). Blocks of start nodes are summed up in order, whatever thread did them.
std::vector<double> betweenness(const Csr& g, std::uint32_t samples, std::uint64_t seed, int threads) {
    const std::uint32_t n = g.nodes();
    Index starts(n);
    for (std::uint32_t v = 0; v < n; ++v) starts[v] = v;
    if (samples < n) {
        for (std::uint32_t k = 0; k < samples; ++k) {
            Rng r(seed, streamId("graph.betweenness"), k, 0);
            std::swap(starts[k], starts[k + std::min(n - k - 1, static_cast<std::uint32_t>(r.uniform() * (n - k)))]);
        }
        starts.resize(samples);
    }
    constexpr std::size_t kBlocks = 16; // bounds the memory
    std::vector<std::vector<double>> part(kBlocks);
    parallel(kBlocks, threads, [&](std::size_t b) {
        std::vector<double>& sum = part[b];
        sum.assign(n, 0.0);
        std::vector<double> paths(n), share(n);
        Index depth(n, kNone), order;
        for (std::size_t s = b; s < starts.size(); s += kBlocks) {
            order.assign(1, starts[s]);
            depth[starts[s]] = 0;
            paths[starts[s]] = 1.0;
            for (std::size_t i = 0; i < order.size(); ++i) {
                const std::uint32_t v = order[i];
                for (std::uint32_t e = g.offsets[v]; e < g.offsets[v + 1]; ++e) {
                    const std::uint32_t t = g.targets[e];
                    if (depth[t] == kNone) {
                        depth[t] = depth[v] + 1;
                        order.push_back(t);
                    }
                    if (depth[t] == depth[v] + 1) paths[t] += paths[v];
                }
            }
            for (std::size_t i = order.size(); i-- > 0;) {
                const std::uint32_t v = order[i];
                for (std::uint32_t e = g.offsets[v]; e < g.offsets[v + 1]; ++e)
                    if (depth[g.targets[e]] == depth[v] + 1) share[v] += paths[v] / paths[g.targets[e]] * (1.0 + share[g.targets[e]]);
                if (i) sum[v] += share[v];
            }
            for (std::uint32_t v : order) {
                depth[v] = kNone;
                paths[v] = share[v] = 0.0;
            }
        }
    });
    std::vector<double> out(n);
    const double scale = starts.empty() || n < 3 ? 0.0 : static_cast<double>(n) / static_cast<double>(starts.size()) / (static_cast<double>(n - 1) * static_cast<double>(n - 2));
    for (const auto& p : part)
        for (std::uint32_t v = 0; v < n; ++v) out[v] += p[v];
    for (double& x : out) x *= scale;
    return out;
}

Communities communities(const Csr& graph) {
    checkWeights(graph);
    // A level's graph, both directions; a self loop holds twice the weight inside.
    struct Level {
        Index offsets, targets;
        std::vector<double> weights;
    };
    Level g;
    {
        const Csr u = undirected(graph);
        g = {u.offsets, u.targets, u.weights};
    }
    Communities out;
    out.of.resize(graph.nodes());
    for (std::uint32_t v = 0; v < graph.nodes(); ++v) out.of[v] = v;
    double all = 0.0;
    for (double w : g.weights) all += w;
    out.count = graph.nodes();
    if (!(all > 0.0)) return out;
    for (int round = 0; round < 50; ++round) {
        const auto n = static_cast<std::uint32_t>(g.offsets.size() - 1);
        Index of(n), near;
        std::vector<double> degree(n), total(n), link(n);
        for (std::uint32_t v = 0; v < n; ++v) {
            of[v] = v;
            for (std::uint32_t e = g.offsets[v]; e < g.offsets[v + 1]; ++e) degree[v] += g.weights[e];
            total[v] = degree[v];
        }
        bool any = false;
        for (int pass = 0; pass < 50; ++pass) {
            std::uint32_t moved = 0;
            for (std::uint32_t v = 0; v < n; ++v) {
                near.assign(1, of[v]);
                for (std::uint32_t e = g.offsets[v]; e < g.offsets[v + 1]; ++e) {
                    const std::uint32_t t = g.targets[e], c = of[t];
                    if (t == v || !(g.weights[e] > 0.0)) continue;
                    if (link[c] == 0.0 && c != of[v]) near.push_back(c);
                    link[c] += g.weights[e];
                }
                const std::uint32_t old = of[v];
                total[old] -= degree[v];
                std::uint32_t best = old;
                double gain = link[old] - total[old] * degree[v] / all;
                for (std::uint32_t c : near) {
                    const double x = link[c] - total[c] * degree[v] / all;
                    if (x > gain + 1e-12 * all || (x == gain && c < best)) {
                        gain = x;
                        best = c;
                    }
                }
                total[best] += degree[v];
                of[v] = best;
                moved += best != old;
                for (std::uint32_t c : near) link[c] = 0.0;
            }
            any = any || moved;
            if (moved <= n / 1000) break;
        }
        const std::uint32_t count = renumber(of);
        for (std::uint32_t& c : out.of) c = of[c];
        // Joins each cluster to one node.
        Index start(count + 1u), members(n), slot(count, kNone);
        for (std::uint32_t c : of) ++start[c + 1];
        for (std::uint32_t c = 0; c < count; ++c) start[c + 1] += start[c];
        Index fill(start.begin(), start.end() - 1);
        for (std::uint32_t v = 0; v < n; ++v) members[fill[of[v]]++] = v;
        Level next;
        next.offsets.assign(1, 0);
        for (std::uint32_t c = 0; c < count; ++c) {
            const std::size_t from = next.targets.size();
            for (std::uint32_t m = start[c]; m < start[c + 1]; ++m)
                for (std::uint32_t e = g.offsets[members[m]]; e < g.offsets[members[m] + 1]; ++e) {
                    const std::uint32_t t = of[g.targets[e]];
                    if (slot[t] == kNone) {
                        slot[t] = static_cast<std::uint32_t>(next.targets.size());
                        next.targets.push_back(t);
                        next.weights.push_back(0.0);
                    }
                    next.weights[slot[t]] += g.weights[e];
                }
            for (std::size_t i = from; i < next.targets.size(); ++i) slot[next.targets[i]] = kNone;
            next.offsets.push_back(static_cast<std::uint32_t>(next.targets.size()));
        }
        g = std::move(next);
        if (!any || count == n) break;
    }
    out.count = renumber(out.of);
    for (std::uint32_t c = 0; c + 1 < g.offsets.size(); ++c) {
        double inside = 0.0, degree = 0.0;
        for (std::uint32_t e = g.offsets[c]; e < g.offsets[c + 1]; ++e) {
            degree += g.weights[e];
            if (g.targets[e] == c) inside += g.weights[e];
        }
        out.modularity += inside / all - (degree / all) * (degree / all);
    }
    return out;
}

std::vector<std::uint32_t> neighborhood(const Csr& both, std::uint32_t node, std::uint32_t hops, std::uint32_t limit) {
    if (node >= both.nodes()) throw Error("graph.node", "there is no node " + std::to_string(node));
    std::vector<std::uint32_t> out{node};
    std::vector<char> seen(both.nodes(), 0);
    seen[node] = 1;
    std::size_t begin = 0;
    for (std::uint32_t h = 0; h < hops && begin < out.size() && out.size() < limit; ++h) {
        const std::size_t end = out.size();
        for (std::size_t k = begin; k < end; ++k)
            for (std::uint32_t e = both.offsets[out[k]]; e < both.offsets[out[k] + 1]; ++e)
                if (!seen[both.targets[e]]) seen[both.targets[e]] = 1, out.push_back(both.targets[e]);
        std::sort(out.begin() + static_cast<std::ptrdiff_t>(end), out.end());
        begin = end;
    }
    if (out.size() > limit) out.resize(std::max<std::uint32_t>(1, limit));
    return out;
}

Subgraph extractSubgraph(const Csr& g, const std::vector<std::uint32_t>& nodes) {
    const std::uint32_t n = g.nodes();
    Index keep = nodes;
    for (std::uint32_t v : keep)
        if (v >= n) throw Error("graph.node", "there is no node " + std::to_string(v));
    std::sort(keep.begin(), keep.end());
    keep.erase(std::unique(keep.begin(), keep.end()), keep.end());

    Subgraph out;
    out.originalNodes = std::move(keep);
    const auto k = static_cast<std::uint32_t>(out.originalNodes.size());
    if (k == 0) return out;

    Index remap(n, kNone);
    for (std::uint32_t i = 0; i < k; ++i) remap[out.originalNodes[i]] = i;

    if (!g.ids.empty()) {
        out.graph.ids.reserve(k);
        for (std::uint32_t orig : out.originalNodes) out.graph.ids.push_back(g.ids[orig]);
    }
    if (!g.names.empty()) {
        out.graph.names.reserve(k);
        for (std::uint32_t orig : out.originalNodes) out.graph.names.push_back(g.names[orig]);
    }

    out.graph.offsets.reserve(static_cast<std::size_t>(k) + 1);
    for (std::uint32_t i = 0; i < k; ++i) {
        const std::uint32_t orig = out.originalNodes[i];
        for (std::uint32_t e = g.offsets[orig]; e < g.offsets[orig + 1]; ++e) {
            const std::uint32_t mapped = remap[g.targets[e]];
            if (mapped == kNone) continue;
            out.graph.targets.push_back(mapped);
            out.graph.rows.push_back(g.rows[e]);
            out.graph.weights.push_back(g.weights[e]);
            out.originalEdges.push_back(e);
        }
        out.graph.offsets.push_back(static_cast<std::uint32_t>(out.graph.targets.size()));
    }
    return out;
}

Subgraph extractSubgraph(const Csr& g, const std::vector<double>& scores, std::uint32_t topK, double minScore) {
    const std::uint32_t n = g.nodes();
    if (scores.size() != n) throw Error("graph.size", "scores must match the number of nodes");
    if (!std::isfinite(minScore)) throw Error("graph.score", "min_score must be finite");
    Index candidates;
    candidates.reserve(n);
    for (std::uint32_t v = 0; v < n; ++v) {
        if (!std::isfinite(scores[v])) throw Error("graph.score", "scores must be finite");
        if (scores[v] >= minScore) candidates.push_back(v);
    }
    if (topK == 0 || candidates.empty()) return Subgraph{};
    if (candidates.size() > topK) {
        const auto cmp = [&](std::uint32_t a, std::uint32_t b) { return scores[a] != scores[b] ? scores[a] > scores[b] : a < b; };
        std::partial_sort(candidates.begin(), candidates.begin() + topK, candidates.end(), cmp);
        candidates.resize(topK);
    }
    return extractSubgraph(g, candidates);
}

} // namespace chora::graph
