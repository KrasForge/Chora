#include "chora/core/csr_kernel.h"
#include "chora/core/math.h"
#include "chora/core/philox.h"
#include "chora/core/provenance.h"
#include "chora/core/sweep.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <queue>
#include <utility>

namespace chora::core::csr {

void CsrGraph::validate() const {
    if (row_ptr.size() != static_cast<std::size_t>(num_nodes) + 1ULL) {
        throw Error("csr.row_ptr", "row_ptr length must equal num_nodes + 1");
    }
    if (row_ptr.empty() || row_ptr.front() != 0) {
        throw Error("csr.row_ptr", "row_ptr[0] must be 0");
    }
    for (std::uint32_t u = 0; u < num_nodes; ++u) {
        if (row_ptr[u] > row_ptr[u + 1]) {
            throw Error("csr.row_ptr", "row_ptr must be monotonically non-decreasing");
        }
    }
    if (row_ptr.back() != col_idx.size()) {
        throw Error("csr.col_idx", "row_ptr.back() must equal col_idx.size()");
    }
    if (!edge_weights.empty() && edge_weights.size() != col_idx.size()) {
        throw Error("csr.weights", "edge_weights length must match col_idx length");
    }
    for (std::uint32_t dst : col_idx) {
        if (dst >= num_nodes) throw Error("csr.col_idx", "column index out of range");
    }
    for (double w : edge_weights) {
        if (!std::isfinite(w) || w < 0.0) throw Error("csr.weights", "edge weights must be finite and non-negative");
    }
}

std::size_t CsrGraph::estimated_arena_bytes() const {
    const std::size_t n = num_nodes;
    const std::size_t m = col_idx.size();
    // CSR arrays + working buffers (scores, stacks, components, CHORAVP1 records).
    return (n + 1) * sizeof(std::uint32_t) +
           m * (sizeof(std::uint32_t) + sizeof(double)) +
           n * (64ULL + 8ULL * sizeof(double));
}

std::string CsrGraph::graph_sha256() const {
    Sha256 h;
    sha256_update_str(h, "chora.csr-v1");
    sha256_update_str(h, graph_id);
    sha256_update_u64_le(h, num_nodes);
    sha256_update_u64_le(h, directed ? 1ULL : 0ULL);
    sha256_update_u64_le(h, col_idx.size());
    for (std::uint32_t rp : row_ptr) sha256_update_u64_le(h, rp);
    for (std::uint32_t ci : col_idx) sha256_update_u64_le(h, ci);
    for (double w : edge_weights) sha256_update_f64_le(h, w);
    return hex(h.finish());
}

namespace {

inline double edge_w(const CsrGraph& g, std::size_t e) {
    return g.edge_weights.empty() ? 1.0 : g.edge_weights[e];
}

// Build reverse (incoming) CSR adjacency for deterministic pull-based updates & percolation.
struct RevCsr {
    std::vector<std::uint32_t> row_ptr;
    std::vector<std::uint32_t> src_idx;
    std::vector<double> weights;
};

RevCsr build_reverse(const CsrGraph& g) {
    RevCsr rev;
    const std::uint32_t n = g.num_nodes;
    rev.row_ptr.assign(static_cast<std::size_t>(n) + 1, 0);
    for (std::uint32_t dst : g.col_idx) ++rev.row_ptr[dst + 1];
    for (std::uint32_t i = 0; i < n; ++i) rev.row_ptr[i + 1] += rev.row_ptr[i];
    rev.src_idx.resize(g.col_idx.size());
    rev.weights.resize(g.col_idx.size());
    std::vector<std::uint32_t> cur = rev.row_ptr;
    for (std::uint32_t u = 0; u < n; ++u) {
        for (std::uint32_t e = g.row_ptr[u]; e < g.row_ptr[u + 1]; ++e) {
            const std::uint32_t v = g.col_idx[e];
            const std::uint32_t pos = cur[v]++;
            rev.src_idx[pos] = u;
            rev.weights[pos] = edge_w(g, e);
        }
    }
    return rev;
}

} // namespace

PageRankResult personalized_pagerank(const CsrGraph& g,
                                     const std::vector<double>& personalization,
                                     double alpha,
                                     double tol,
                                     std::uint32_t max_iter) {
    g.validate();
    PageRankResult res;
    const std::uint32_t n = g.num_nodes;
    if (n == 0) {
        res.converged = true;
        return res;
    }
    if (!(alpha >= 0.0 && alpha < 1.0)) throw Error("csr.alpha", "alpha must be in [0, 1)");
    if (!(tol > 0.0 && std::isfinite(tol))) throw Error("csr.tol", "tol must be positive and finite");

    std::vector<double> pers(n, 1.0 / static_cast<double>(n));
    if (!personalization.empty()) {
        if (personalization.size() != n) throw Error("csr.personalization", "personalization length must equal num_nodes");
        double sum = fixed_tree_4_sum(personalization);
        if (!(sum > 0.0)) throw Error("csr.personalization", "personalization sum must be positive");
        for (std::uint32_t i = 0; i < n; ++i) pers[i] = personalization[i] / sum;
    }

    std::vector<double> out_w(n, 0.0);
    for (std::uint32_t u = 0; u < n; ++u) {
        double s = 0.0;
        for (std::uint32_t e = g.row_ptr[u]; e < g.row_ptr[u + 1]; ++e) s += edge_w(g, e);
        out_w[u] = s;
    }

    std::vector<double> r = pers;
    std::vector<double> next_r(n, 0.0);
    std::vector<double> dangling_terms(n, 0.0);
    std::vector<double> diffs(n, 0.0);

    for (std::uint32_t iter = 0; iter < max_iter; ++iter) {
        for (std::uint32_t u = 0; u < n; ++u) {
            dangling_terms[u] = (out_w[u] == 0.0) ? r[u] : 0.0;
        }
        const double dangling = fixed_tree_4_sum(dangling_terms);
        for (std::uint32_t v = 0; v < n; ++v) {
            next_r[v] = (1.0 - alpha + alpha * dangling) * pers[v];
        }
        for (std::uint32_t u = 0; u < n; ++u) {
            if (out_w[u] <= 0.0) continue;
            const double scale = alpha * r[u] / out_w[u];
            for (std::uint32_t e = g.row_ptr[u]; e < g.row_ptr[u + 1]; ++e) {
                next_r[g.col_idx[e]] += scale * edge_w(g, e);
            }
        }
        for (std::uint32_t i = 0; i < n; ++i) diffs[i] = std::fabs(next_r[i] - r[i]);
        const double l1 = fixed_tree_4_sum(diffs);
        r.swap(next_r);
        res.iterations = iter + 1;
        res.residual_l1 = l1;
        if (l1 <= tol) {
            res.converged = true;
            break;
        }
    }
    res.scores = std::move(r);
    return res;
}

std::vector<double> eigenvector_centrality(const CsrGraph& g, double tol, std::uint32_t max_iter) {
    g.validate();
    const std::uint32_t n = g.num_nodes;
    if (n == 0) return {};

    const double inv_sqrt_n = 1.0 / std::sqrt(static_cast<double>(n));
    std::vector<double> x(n, inv_sqrt_n);
    std::vector<double> y(n, 0.0);
    std::vector<double> sq(n, 0.0);
    std::vector<double> diffs(n, 0.0);

    for (std::uint32_t iter = 0; iter < max_iter; ++iter) {
        std::fill(y.begin(), y.end(), 0.0);
        for (std::uint32_t u = 0; u < n; ++u) {
            const double xu = x[u];
            for (std::uint32_t e = g.row_ptr[u]; e < g.row_ptr[u + 1]; ++e) {
                y[g.col_idx[e]] += xu * edge_w(g, e);
            }
        }
        // Add small self-regularization if all zero (DAG with no cycles)
        for (std::uint32_t i = 0; i < n; ++i) sq[i] = y[i] * y[i];
        const double norm = std::sqrt(fixed_tree_4_sum(sq));
        if (!(norm > 0.0)) break;
        const double inv = 1.0 / norm;
        for (std::uint32_t i = 0; i < n; ++i) {
            y[i] *= inv;
            diffs[i] = std::fabs(y[i] - x[i]);
        }
        const double l1 = fixed_tree_4_sum(diffs);
        x.swap(y);
        if (l1 <= tol) break;
    }
    return x;
}

std::vector<double> betweenness_centrality_approx(const CsrGraph& g,
                                                  std::uint32_t sample_sources,
                                                  std::uint64_t master_seed) {
    g.validate();
    const std::uint32_t n = g.num_nodes;
    std::vector<double> bc(n, 0.0);
    if (n == 0) return bc;

    std::vector<std::uint32_t> sources;
    if (sample_sources == 0 || sample_sources >= n) {
        sources.resize(n);
        std::iota(sources.begin(), sources.end(), 0u);
    } else {
        sources.reserve(sample_sources);
        std::vector<std::uint8_t> chosen(n, 0);
        for (std::uint32_t i = 0; sources.size() < sample_sources && i < sample_sources * 8u + 32u; ++i) {
            const auto d = philox_draw(master_seed, 0x42435352ULL, i, 0);
            const std::uint32_t s = static_cast<std::uint32_t>(d[0] % n);
            if (!chosen[s]) {
                chosen[s] = 1;
                sources.push_back(s);
            }
        }
        std::sort(sources.begin(), sources.end());
    }

    std::vector<std::int32_t> dist(n);
    std::vector<double> sigma(n);
    std::vector<double> delta(n);
    std::vector<std::vector<std::uint32_t>> preds(n);
    std::vector<std::uint32_t> order;
    order.reserve(n);
    std::vector<std::uint32_t> q;
    q.reserve(n);

    for (std::uint32_t s : sources) {
        std::fill(dist.begin(), dist.end(), -1);
        std::fill(sigma.begin(), sigma.end(), 0.0);
        std::fill(delta.begin(), delta.end(), 0.0);
        for (auto& p : preds) p.clear();
        order.clear();
        q.clear();

        dist[s] = 0;
        sigma[s] = 1.0;
        q.push_back(s);
        for (std::size_t qi = 0; qi < q.size(); ++qi) {
            const std::uint32_t v = q[qi];
            order.push_back(v);
            for (std::uint32_t e = g.row_ptr[v]; e < g.row_ptr[v + 1]; ++e) {
                const std::uint32_t w = g.col_idx[e];
                if (dist[w] < 0) {
                    dist[w] = dist[v] + 1;
                    q.push_back(w);
                }
                if (dist[w] == dist[v] + 1) {
                    sigma[w] += sigma[v];
                    preds[w].push_back(v);
                }
            }
        }
        for (std::size_t idx = order.size(); idx > 0; --idx) {
            const std::uint32_t w = order[idx - 1];
            for (std::uint32_t v : preds[w]) {
                if (sigma[w] > 0.0) delta[v] += (sigma[v] / sigma[w]) * (1.0 + delta[w]);
            }
            if (w != s) bc[w] += delta[w];
        }
    }

    const double scale = (sources.size() < n && !sources.empty())
                             ? (static_cast<double>(n) / static_cast<double>(sources.size()))
                             : 1.0;
    for (double& v : bc) v *= scale;
    return bc;
}

ComponentsResult weakly_connected_components(const CsrGraph& g) {
    g.validate();
    const std::uint32_t n = g.num_nodes;
    ComponentsResult res;
    res.component_id.resize(n);
    std::vector<std::uint32_t> parent(n);
    std::iota(parent.begin(), parent.end(), 0u);

    auto find = [&](std::uint32_t x) {
        while (parent[x] != x) {
            parent[x] = parent[parent[x]];
            x = parent[x];
        }
        return x;
    };
    auto unite = [&](std::uint32_t a, std::uint32_t b) {
        a = find(a);
        b = find(b);
        if (a != b) {
            if (a < b) parent[b] = a;
            else parent[a] = b;
        }
    };

    for (std::uint32_t u = 0; u < n; ++u) {
        for (std::uint32_t e = g.row_ptr[u]; e < g.row_ptr[u + 1]; ++e) {
            unite(u, g.col_idx[e]);
        }
    }

    std::vector<std::int32_t> remap(n, -1);
    std::uint32_t next_id = 0;
    for (std::uint32_t u = 0; u < n; ++u) {
        const std::uint32_t r = find(u);
        if (remap[r] < 0) remap[r] = static_cast<std::int32_t>(next_id++);
        res.component_id[u] = static_cast<std::uint32_t>(remap[r]);
    }
    res.count = next_id;
    return res;
}

ComponentsResult strongly_connected_components(const CsrGraph& g) {
    g.validate();
    const std::uint32_t n = g.num_nodes;
    ComponentsResult res;
    res.component_id.assign(n, 0);
    if (n == 0) return res;

    // Iterative Tarjan SCC (zero recursion: safe on 500k+ node chains).
    std::vector<std::int32_t> disc(n, -1);
    std::vector<std::int32_t> low(n, 0);
    std::vector<std::uint8_t> on_stack(n, 0);
    std::vector<std::uint32_t> tarjan_stack;
    tarjan_stack.reserve(n);

    struct Frame {
        std::uint32_t u;
        std::uint32_t edge_idx;
    };
    std::vector<Frame> call_stack;
    call_stack.reserve(n);

    std::int32_t timer = 0;
    std::uint32_t scc_count = 0;

    for (std::uint32_t start = 0; start < n; ++start) {
        if (disc[start] != -1) continue;
        disc[start] = low[start] = timer++;
        tarjan_stack.push_back(start);
        on_stack[start] = 1;
        call_stack.push_back({start, g.row_ptr[start]});

        while (!call_stack.empty()) {
            Frame& f = call_stack.back();
            const std::uint32_t u = f.u;
            if (f.edge_idx < g.row_ptr[u + 1]) {
                const std::uint32_t v = g.col_idx[f.edge_idx++];
                if (disc[v] == -1) {
                    disc[v] = low[v] = timer++;
                    tarjan_stack.push_back(v);
                    on_stack[v] = 1;
                    call_stack.push_back({v, g.row_ptr[v]});
                } else if (on_stack[v]) {
                    if (disc[v] < low[u]) low[u] = disc[v];
                }
            } else {
                if (low[u] == disc[u]) {
                    while (true) {
                        const std::uint32_t w = tarjan_stack.back();
                        tarjan_stack.pop_back();
                        on_stack[w] = 0;
                        res.component_id[w] = scc_count;
                        if (w == u) break;
                    }
                    ++scc_count;
                }
                const std::int32_t finished_low = low[u];
                call_stack.pop_back();
                if (!call_stack.empty()) {
                    const std::uint32_t parent_u = call_stack.back().u;
                    if (finished_low < low[parent_u]) low[parent_u] = finished_low;
                }
            }
        }
    }

    // Canonicalize component IDs in first-appearance node order for deterministic numbering.
    std::vector<std::int32_t> remap(scc_count, -1);
    std::uint32_t next_id = 0;
    for (std::uint32_t u = 0; u < n; ++u) {
        const std::uint32_t raw = res.component_id[u];
        if (remap[raw] < 0) remap[raw] = static_cast<std::int32_t>(next_id++);
        res.component_id[u] = static_cast<std::uint32_t>(remap[raw]);
    }
    res.count = next_id;
    return res;
}

PathResult shortest_path_dijkstra(const CsrGraph& g, std::uint32_t source) {
    g.validate();
    const std::uint32_t n = g.num_nodes;
    if (source >= n) throw Error("csr.source", "source node out of range");

    PathResult res;
    res.values.assign(n, std::numeric_limits<double>::infinity());
    res.prev.assign(n, -1);

    using Entry = std::pair<double, std::uint32_t>;
    auto cmp = [](const Entry& a, const Entry& b) {
        if (a.first != b.first) return a.first > b.first;
        return a.second > b.second;
    };
    std::priority_queue<Entry, std::vector<Entry>, decltype(cmp)> pq(cmp);
    res.values[source] = 0.0;
    pq.push({0.0, source});

    while (!pq.empty()) {
        const auto [d, u] = pq.top();
        pq.pop();
        if (d > res.values[u]) continue;
        for (std::uint32_t e = g.row_ptr[u]; e < g.row_ptr[u + 1]; ++e) {
            const std::uint32_t v = g.col_idx[e];
            const double nd = d + edge_w(g, e);
            if (nd < res.values[v] || (nd == res.values[v] && (res.prev[v] < 0 || static_cast<std::int32_t>(u) < res.prev[v]))) {
                res.values[v] = nd;
                res.prev[v] = static_cast<std::int32_t>(u);
                pq.push({nd, v});
            }
        }
    }
    return res;
}

PathResult widest_path_exposure(const CsrGraph& g, std::uint32_t source) {
    g.validate();
    const std::uint32_t n = g.num_nodes;
    if (source >= n) throw Error("csr.source", "source node out of range");

    PathResult res;
    res.values.assign(n, 0.0);
    res.prev.assign(n, -1);

    using Entry = std::pair<double, std::uint32_t>;
    auto cmp = [](const Entry& a, const Entry& b) {
        if (a.first != b.first) return a.first < b.first; // max-heap
        return a.second > b.second;                       // smallest node id wins ties
    };
    std::priority_queue<Entry, std::vector<Entry>, decltype(cmp)> pq(cmp);
    res.values[source] = std::numeric_limits<double>::infinity();
    pq.push({res.values[source], source});

    while (!pq.empty()) {
        const auto [cap, u] = pq.top();
        pq.pop();
        if (cap < res.values[u]) continue;
        for (std::uint32_t e = g.row_ptr[u]; e < g.row_ptr[u + 1]; ++e) {
            const std::uint32_t v = g.col_idx[e];
            const double bottleneck = std::min(cap, edge_w(g, e));
            if (bottleneck > res.values[v] ||
                (bottleneck == res.values[v] && bottleneck > 0.0 && (res.prev[v] < 0 || static_cast<std::int32_t>(u) < res.prev[v]))) {
                res.values[v] = bottleneck;
                res.prev[v] = static_cast<std::int32_t>(u);
                pq.push({bottleneck, v});
            }
        }
    }
    return res;
}

PercolationResult threshold_percolation(const CsrGraph& g,
                                        const std::vector<std::uint32_t>& seed_nodes,
                                        const std::vector<double>& thresholds,
                                        std::uint32_t max_rounds) {
    g.validate();
    const std::uint32_t n = g.num_nodes;
    PercolationResult res;
    res.activation_round.assign(n, -1);
    if (n == 0) return res;

    const RevCsr rev = build_reverse(g);
    std::vector<double> in_total(n, 0.0);
    for (std::uint32_t v = 0; v < n; ++v) {
        double s = 0.0;
        for (std::uint32_t e = rev.row_ptr[v]; e < rev.row_ptr[v + 1]; ++e) s += rev.weights[e];
        in_total[v] = s;
    }

    std::vector<std::uint8_t> active(n, 0);
    for (std::uint32_t s : seed_nodes) {
        if (s < n && !active[s]) {
            active[s] = 1;
            res.activation_round[s] = 0;
            ++res.total_activated;
        }
    }

    std::vector<std::uint32_t> newly_active;
    for (std::uint32_t round = 1; round <= max_rounds; ++round) {
        newly_active.clear();
        for (std::uint32_t v = 0; v < n; ++v) {
            if (active[v]) continue;
            if (in_total[v] <= 0.0) continue;
            double active_w = 0.0;
            for (std::uint32_t e = rev.row_ptr[v]; e < rev.row_ptr[v + 1]; ++e) {
                if (active[rev.src_idx[e]]) active_w += rev.weights[e];
            }
            const double thresh = (v < thresholds.size()) ? thresholds[v] : 0.5;
            if (active_w / in_total[v] >= thresh) {
                newly_active.push_back(v);
            }
        }
        if (newly_active.empty()) break;
        for (std::uint32_t v : newly_active) {
            active[v] = 1;
            res.activation_round[v] = static_cast<std::int32_t>(round);
            ++res.total_activated;
        }
        res.rounds = round;
    }
    return res;
}

LayoutResult layout_force_directed(const CsrGraph& g, std::uint32_t iterations, std::uint64_t master_seed) {
    g.validate();
    const std::uint32_t n = g.num_nodes;
    LayoutResult res;
    res.x.resize(n, 0.0f);
    res.y.resize(n, 0.0f);
    res.layer.assign(n, 0u);
    if (n == 0) return res;

    // Deterministic golden-angle sunflower initial layout (zero NaN, deterministic).
    constexpr double kGoldenAngle = 2.39996322972865332;
    std::vector<double> px(n), py(n), dx(n), dy(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        const double r = std::sqrt(static_cast<double>(i) + 0.5);
        const double theta = static_cast<double>(i) * kGoldenAngle;
        const double jitter = (philox_uniform(master_seed, i, 0x4C4159ULL, 0) - 0.5) * 1e-3;
        px[i] = r * chora::math::cos(theta) + jitter;
        py[i] = r * chora::math::sin(theta) - jitter;
    }

    const double k = std::sqrt(static_cast<double>(n));
    const double k_sq = k * k;
    const std::uint32_t iters = std::min<std::uint32_t>(iterations, n > 20000 ? 15u : iterations);
    double temp = std::max(1.0, k * 0.25);

    for (std::uint32_t iter = 0; iter < iters; ++iter) {
        std::fill(dx.begin(), dx.end(), 0.0);
        std::fill(dy.begin(), dy.end(), 0.0);

        if (n <= 256) {
            // Exact all-pairs repulsion
            for (std::uint32_t i = 0; i < n; ++i) {
                for (std::uint32_t j = i + 1; j < n; ++j) {
                    const double vx = px[i] - px[j];
                    const double vy = py[i] - py[j];
                    const double dist_sq = vx * vx + vy * vy + 1e-6;
                    const double dist = std::sqrt(dist_sq);
                    const double f = k_sq / dist_sq;
                    const double fx = (vx / dist) * f;
                    const double fy = (vy / dist) * f;
                    dx[i] += fx; dy[i] += fy;
                    dx[j] -= fx; dy[j] -= fy;
                }
            }
        } else {
            // Deterministic Philox-sampled repulsion (O(N * 8), scalable to 500k+ edges within milliseconds).
            constexpr std::uint32_t kSamples = 8;
            for (std::uint32_t i = 0; i < n; ++i) {
                for (std::uint32_t s = 0; s < kSamples; ++s) {
                    const auto draw = philox_draw(master_seed, i, iter, s);
                    const std::uint32_t j = static_cast<std::uint32_t>(draw[0] % n);
                    if (j == i) continue;
                    const double vx = px[i] - px[j];
                    const double vy = py[i] - py[j];
                    const double dist_sq = vx * vx + vy * vy + 1e-4;
                    const double dist = std::sqrt(dist_sq);
                    const double f = (k_sq / static_cast<double>(kSamples)) / dist_sq;
                    dx[i] += (vx / dist) * f;
                    dy[i] += (vy / dist) * f;
                }
            }
        }

        // Attractive spring forces along edges
        for (std::uint32_t u = 0; u < n; ++u) {
            for (std::uint32_t e = g.row_ptr[u]; e < g.row_ptr[u + 1]; ++e) {
                const std::uint32_t v = g.col_idx[e];
                if (u == v) continue;
                const double vx = px[u] - px[v];
                const double vy = py[u] - py[v];
                const double dist = std::sqrt(vx * vx + vy * vy + 1e-6);
                const double f = (dist * dist) / (k + 1e-6);
                const double fx = (vx / dist) * f;
                const double fy = (vy / dist) * f;
                dx[u] -= fx; dy[u] -= fy;
                dx[v] += fx; dy[v] += fy;
            }
        }

        for (std::uint32_t i = 0; i < n; ++i) {
            const double disp = std::sqrt(dx[i] * dx[i] + dy[i] * dy[i]);
            if (disp > 1e-12) {
                const double step = std::min(disp, temp);
                px[i] += (dx[i] / disp) * step;
                py[i] += (dy[i] / disp) * step;
            }
        }
        temp *= 0.90;
    }

    for (std::uint32_t i = 0; i < n; ++i) {
        res.x[i] = static_cast<float>(px[i]);
        res.y[i] = static_cast<float>(py[i]);
    }
    return res;
}

LayoutResult layout_hierarchical(const CsrGraph& g) {
    g.validate();
    const std::uint32_t n = g.num_nodes;
    LayoutResult res;
    res.x.resize(n, 0.0f);
    res.y.resize(n, 0.0f);
    res.layer.assign(n, 0u);
    if (n == 0) return res;

    std::vector<std::uint32_t> in_deg(n, 0);
    for (std::uint32_t dst : g.col_idx) ++in_deg[dst];

    std::vector<std::uint32_t> q;
    q.reserve(n);
    std::vector<std::uint8_t> visited(n, 0);
    for (std::uint32_t u = 0; u < n; ++u) {
        if (in_deg[u] == 0) {
            q.push_back(u);
            visited[u] = 1;
            res.layer[u] = 0;
        }
    }
    for (std::uint32_t u = 0; u < n; ++u) {
        if (q.empty() && !visited[u]) {
            q.push_back(u);
            visited[u] = 1;
            res.layer[u] = 0;
        }
        for (std::size_t qi = 0; qi < q.size(); ++qi) {
            const std::uint32_t cur = q[qi];
            for (std::uint32_t e = g.row_ptr[cur]; e < g.row_ptr[cur + 1]; ++e) {
                const std::uint32_t v = g.col_idx[e];
                if (!visited[v]) {
                    visited[v] = 1;
                    res.layer[v] = res.layer[cur] + 1;
                    q.push_back(v);
                }
            }
        }
        q.clear();
    }

    std::uint32_t max_layer = 0;
    for (std::uint32_t l : res.layer) if (l > max_layer) max_layer = l;
    std::vector<std::uint32_t> layer_counts(max_layer + 1, 0);
    for (std::uint32_t u = 0; u < n; ++u) {
        const std::uint32_t l = res.layer[u];
        res.x[u] = static_cast<float>(layer_counts[l]++);
        res.y[u] = static_cast<float>(l);
    }
    return res;
}

CsrAnalyzeResult analyze_csr(const CsrGraph& g, const CsrAnalyzeOptions& opts) {
    g.validate();
    CsrAnalyzeResult out;
    out.graph_id = g.graph_id;
    out.num_nodes = g.num_nodes;
    out.num_edges = g.num_edges();
    out.graph_sha256 = g.graph_sha256();
    out.arena_estimate_bytes = g.estimated_arena_bytes();

    if (out.arena_estimate_bytes > opts.arena_cap_bytes) {
        out.status = "budget_exceeded";
        Sha256 h;
        sha256_update_str(h, "budget_exceeded");
        sha256_update_str(h, out.graph_sha256);
        out.output_sha256 = hex(h.finish());
        return out;
    }

    auto has_op = [&](const char* name) {
        for (const auto& op : opts.operators) {
            if (op == name) return true;
        }
        return false;
    };

    const bool want_vp = has_op("choravp1");
    if (has_op("pagerank") || want_vp) {
        out.has_pagerank = true;
        out.pagerank = personalized_pagerank(g, opts.personalization, opts.alpha, opts.tol, opts.max_iter);
    }
    if (has_op("eigenvector_centrality")) {
        out.has_eigenvector = true;
        out.eigenvector = eigenvector_centrality(g, opts.tol, opts.max_iter);
    }
    if (has_op("betweenness_centrality")) {
        out.has_betweenness = true;
        out.betweenness = betweenness_centrality_approx(g, opts.betweenness_samples, opts.master_seed);
    }
    if (has_op("wcc") || want_vp) {
        out.has_wcc = true;
        out.wcc = weakly_connected_components(g);
    }
    if (has_op("scc")) {
        out.has_scc = true;
        out.scc = strongly_connected_components(g);
    }
    if (has_op("shortest_path") && g.num_nodes > 0) {
        out.has_shortest_path = true;
        out.shortest_path = shortest_path_dijkstra(g, std::min(opts.source_node, g.num_nodes - 1));
    }
    if (has_op("widest_path") && g.num_nodes > 0) {
        out.has_widest_path = true;
        out.widest_path = widest_path_exposure(g, std::min(opts.source_node, g.num_nodes - 1));
    }
    if (has_op("threshold_percolation")) {
        out.has_percolation = true;
        out.percolation = threshold_percolation(g, opts.seed_nodes, opts.thresholds);
    }
    if (has_op("layout_hierarchical")) {
        out.has_layout = true;
        out.layout = layout_hierarchical(g);
    } else if (has_op("layout_force") || want_vp) {
        out.has_layout = true;
        out.layout = layout_force_directed(g, opts.layout_iters, opts.master_seed);
    }

    if (want_vp) {
        std::vector<ChoraVp1Record> recs(g.num_nodes);
        for (std::uint32_t u = 0; u < g.num_nodes; ++u) {
            auto& r = recs[u];
            r.record_type = 0; // node
            r.id = u;
            r.aux_id = out.has_wcc ? out.wcc.component_id[u] : 0u;
            r.flags = 0;
            r.x = out.has_layout ? out.layout.x[u] : 0.0f;
            r.y = out.has_layout ? out.layout.y[u] : 0.0f;
            r.z = 0.0f;
            r.score = out.has_pagerank ? static_cast<float>(out.pagerank.scores[u]) : 0.0f;
            r.radius = 1.0f + std::sqrt(std::max(0.0f, r.score) * static_cast<float>(g.num_nodes));
            r.secondary = out.has_eigenvector ? static_cast<float>(out.eigenvector[u]) : 0.0f;
            r.weight = 1.0f;
            r.margin = 0.0f;
            r.cluster_id = out.has_wcc ? out.wcc.component_id[u] : 0u;
            r.color_rgba = 0xFF3B82F6u;
            r.degree = g.row_ptr[u + 1] - g.row_ptr[u];
            r.reserved0 = 0;
        }
        const Digest gdig = Sha256::of(out.graph_sha256.data(), out.graph_sha256.size());
        out.choravp1_bytes = encode_choravp1_records(recs, gdig, 0);
        out.choravp1_sha256 = hex(Sha256::of(out.choravp1_bytes.data(), out.choravp1_bytes.size()));
        out.has_choravp1 = true;
    }

    // Deterministic output_sha256 over all computed operator outputs.
    Sha256 oh;
    sha256_update_str(oh, "chora.csr.result-v1");
    sha256_update_str(oh, out.status);
    sha256_update_str(oh, out.graph_sha256);
    if (out.has_pagerank) {
        sha256_update_str(oh, "pagerank");
        for (double s : out.pagerank.scores) sha256_update_f64_le(oh, s);
    }
    if (out.has_eigenvector) {
        sha256_update_str(oh, "eigenvector");
        for (double s : out.eigenvector) sha256_update_f64_le(oh, s);
    }
    if (out.has_betweenness) {
        sha256_update_str(oh, "betweenness");
        for (double s : out.betweenness) sha256_update_f64_le(oh, s);
    }
    if (out.has_wcc) {
        sha256_update_str(oh, "wcc");
        sha256_update_u64_le(oh, out.wcc.count);
        for (std::uint32_t c : out.wcc.component_id) sha256_update_u64_le(oh, c);
    }
    if (out.has_scc) {
        sha256_update_str(oh, "scc");
        sha256_update_u64_le(oh, out.scc.count);
        for (std::uint32_t c : out.scc.component_id) sha256_update_u64_le(oh, c);
    }
    if (out.has_shortest_path) {
        sha256_update_str(oh, "shortest_path");
        for (double v : out.shortest_path.values) sha256_update_f64_le(oh, v);
    }
    if (out.has_widest_path) {
        sha256_update_str(oh, "widest_path");
        for (double v : out.widest_path.values) sha256_update_f64_le(oh, v);
    }
    if (out.has_percolation) {
        sha256_update_str(oh, "percolation");
        sha256_update_u64_le(oh, out.percolation.total_activated);
        for (std::int32_t r : out.percolation.activation_round) sha256_update_u64_le(oh, static_cast<std::uint64_t>(r));
    }
    if (out.has_layout) {
        sha256_update_str(oh, "layout");
        for (float v : out.layout.x) sha256_update_f64_le(oh, static_cast<double>(v));
        for (float v : out.layout.y) sha256_update_f64_le(oh, static_cast<double>(v));
    }
    if (out.has_choravp1) {
        sha256_update_str(oh, out.choravp1_sha256);
    }
    out.output_sha256 = hex(oh.finish());
    return out;
}

} // namespace chora::core::csr
