#include "chora/graph/layout.h"

#include "chora/core/parallel.h"
#include "chora/core/rng.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>

namespace chora::graph {
namespace {

constexpr std::uint32_t kLeaf = 24;      // nodes that share one list of cells
constexpr std::uint32_t kCoarsest = 60;
constexpr std::size_t kBatch = 512;
constexpr std::uint32_t kNone = UINT32_MAX;

// A level: undirected edges without duplicates, and how many original nodes each node stands for.
struct Level {
    std::vector<std::uint32_t> offsets{0}, targets;
    std::vector<float> weights, mass;
    std::vector<std::uint32_t> parent; // of each node in the next coarser level
    std::uint32_t nodes() const { return static_cast<std::uint32_t>(offsets.size() - 1); }
};

struct Half {
    std::uint32_t to;
    float weight;
};
// Joins edges to the same target. `rows` calls its argument with every (target, weight) of a node.
template <typename Rows>
void join(Level& out, std::uint32_t nodes, Rows rows) {
    std::vector<std::uint32_t> slot(nodes, kNone);
    std::vector<Half> row;
    for (std::uint32_t v = 0; v < nodes; ++v) {
        row.clear();
        rows(v, [&](std::uint32_t t, float w) {
            if (t == v) return;
            if (slot[t] == kNone) {
                slot[t] = static_cast<std::uint32_t>(row.size());
                row.push_back({t, w});
            } else {
                row[slot[t]].weight += w;
            }
        });
        for (const Half& h : row) {
            slot[h.to] = kNone;
            out.targets.push_back(h.to);
            out.weights.push_back(h.weight);
        }
        out.offsets.push_back(static_cast<std::uint32_t>(out.targets.size()));
    }
}

Level finest(const Csr& g) {
    double sum = 0.0;
    std::size_t used = 0;
    for (double w : g.weights) {
        if (!(w >= 0.0)) throw Error("graph.weight", "a layout needs weights of zero or more");
        sum += w;
        used += w > 0.0;
    }
    const double scale = used ? static_cast<double>(used) / sum : 1.0;
    if (used && !std::isfinite(scale)) throw Error("graph.weight", "the weights are too large or too small to add up");
    const Csr back = transpose(g);
    Level out;
    out.offsets.reserve(g.nodes() + 1u);
    out.targets.reserve(2u * std::size_t{g.edges()});
    out.weights.reserve(2u * std::size_t{g.edges()});
    join(out, g.nodes(), [&](std::uint32_t v, auto add) {
        for (const Csr* side : {&g, &back})
            for (std::uint32_t e = side->offsets[v]; e < side->offsets[v + 1]; ++e)
                if (side->weights[e] > 0.0) add(side->targets[e], static_cast<float>(side->weights[e] * scale));
    });
    out.mass.assign(g.nodes(), 1.0f);
    return out;
}

// Pairs each node with its most strongly tied free neighbour, relative to size. Nodes left over at the same
// neighbour are paired with each other, or stars would never shrink. Ties go to the lower number.
Level coarser(Level& fine) {
    const std::uint32_t n = fine.nodes();
    fine.parent.assign(n, kNone);
    std::uint32_t count = 0;
    std::vector<std::uint32_t> waiting(n, kNone), order(n);
    std::iota(order.begin(), order.end(), 0u);
    std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) { return fine.offsets[a + 1] - fine.offsets[a] < fine.offsets[b + 1] - fine.offsets[b]; });
    for (std::uint32_t v : order) {
        if (fine.parent[v] != kNone) continue;
        std::uint32_t best = kNone, strongest = kNone;
        float score = -1.0f, strength = -1.0f;
        for (std::uint32_t e = fine.offsets[v]; e < fine.offsets[v + 1]; ++e) {
            const std::uint32_t t = fine.targets[e];
            const float s = fine.weights[e] / fine.mass[t];
            if (s > strength || (s == strength && t < strongest)) {
                strength = s;
                strongest = t;
            }
            if (fine.parent[t] == kNone && (s > score || (s == score && t < best))) {
                score = s;
                best = t;
            }
        }
        if (best != kNone) {
            fine.parent[v] = fine.parent[best] = count++;
        } else if (strongest != kNone) {
            std::uint32_t& other = waiting[strongest];
            if (other == kNone) {
                other = v;
            } else {
                fine.parent[v] = fine.parent[other] = count++;
                other = kNone;
            }
        }
    }
    for (std::uint32_t v = 0; v < n; ++v)
        if (fine.parent[v] == kNone) fine.parent[v] = count++;
    std::vector<std::array<std::uint32_t, 2>> children(count, {kNone, kNone});
    for (std::uint32_t v = 0; v < n; ++v) children[fine.parent[v]][children[fine.parent[v]][0] != kNone] = v;
    Level out;
    out.mass.assign(count, 0.0f);
    for (std::uint32_t v = 0; v < n; ++v) out.mass[fine.parent[v]] += fine.mass[v];
    join(out, count, [&](std::uint32_t p, auto add) {
        for (std::uint32_t c : children[p])
            if (c != kNone)
                for (std::uint32_t e = fine.offsets[c]; e < fine.offsets[c + 1]; ++e) add(fine.parent[fine.targets[e]], fine.weights[e]);
    });
    return out;
}

template <int D>
struct Cell {
    std::array<float, D> centre; // of mass
    float mass;
    float size;                  // longest side of the box around its nodes
    std::uint32_t first, last;   // nodes in tree order
    std::uint32_t next;          // cell after this one and everything in it
    bool leaf;
};

template <int D>
std::uint64_t interleave(const std::array<std::uint32_t, D>& q) {
    std::uint64_t key = 0;
    for (int d = 0; d < D; ++d) {
        std::uint64_t x = q[static_cast<std::size_t>(d)];
        if constexpr (D == 2) {
            x = (x | (x << 16)) & 0x0000ffff0000ffffull;
            x = (x | (x << 8)) & 0x00ff00ff00ff00ffull;
            x = (x | (x << 4)) & 0x0f0f0f0f0f0f0f0full;
            x = (x | (x << 2)) & 0x3333333333333333ull;
            x = (x | (x << 1)) & 0x5555555555555555ull;
        } else {
            x = (x | (x << 32)) & 0x001f00000000ffffull;
            x = (x | (x << 16)) & 0x001f0000ff0000ffull;
            x = (x | (x << 8)) & 0x100f00f00f00f00full;
            x = (x | (x << 4)) & 0x10c30c30c30c30c3ull;
            x = (x | (x << 2)) & 0x1249249249249249ull;
        }
        key |= x << d;
    }
    return key;
}

template <int D>
class Engine {
public:
    Engine(const LayoutOptions& o) : o_(o) {}

    // One iteration; returns the mean movement.
    double step(const Level& level, std::vector<float>& p, float limit) {
        level_ = &level;
        const std::uint32_t n = level.nodes();
        build(p);
        move_.resize(p.size());
        length_.resize(n);
        parallel((groups_.size() + 15) / 16, o_.threads, [&](std::size_t batch) {
            Lists lists;
            for (std::size_t g = batch * 16; g < std::min(groups_.size(), (batch + 1) * 16); ++g) repel(cells_[groups_[g]], lists);
        });
        parallel((n + kBatch - 1) / kBatch, o_.threads, [&](std::size_t batch) {
            for (std::uint32_t v = static_cast<std::uint32_t>(batch * kBatch); v < std::min<std::size_t>(n, (batch + 1) * kBatch); ++v) finish(p, v, limit);
        });
        double sum = 0.0;
        for (std::uint32_t v = 0; v < n; ++v) sum += static_cast<double>(length_[v]) * static_cast<double>(level.mass[v]);
        for (std::size_t i = 0; i < p.size(); ++i) p[i] += move_[i];
        return sum / total_;
    }

private:
    struct Lists {
        std::vector<std::uint32_t> far, near;
    };

    void build(const std::vector<float>& p) {
        const std::uint32_t n = level_->nodes();
        std::array<float, D> lo, hi;
        lo.fill(p[0]);
        hi.fill(p[0]);
        for (std::uint32_t v = 0; v < n; ++v)
            for (std::size_t d = 0; d < D; ++d) {
                lo[d] = std::min(lo[d], p[v * D + d]);
                hi[d] = std::max(hi[d], p[v * D + d]);
            }
        float side = 1e-6f;
        for (std::size_t d = 0; d < D; ++d) side = std::max(side, hi[d] - lo[d]);
        const double cells = D == 2 ? 65536.0 : 2097152.0, scale = (cells - 1.0) / static_cast<double>(side);
        keys_.resize(n);
        order_.resize(n);
        parallel((n + kBatch - 1) / kBatch, o_.threads, [&](std::size_t batch) {
            for (std::size_t v = batch * kBatch; v < std::min<std::size_t>(n, (batch + 1) * kBatch); ++v) {
                std::array<std::uint32_t, D> q;
                for (std::size_t d = 0; d < D; ++d) q[d] = static_cast<std::uint32_t>((static_cast<double>(p[v * D + d]) - static_cast<double>(lo[d])) * scale);
                keys_[v] = {interleave<D>(q), static_cast<std::uint32_t>(v)};
            }
        });
        sort();
        for (auto& a : at_) a.resize(n);
        mass_.resize(n);
        for (std::uint32_t k = 0; k < n; ++k) {
            const std::uint32_t v = order_[k] = keys_[k].node;
            for (std::size_t d = 0; d < D; ++d) at_[d][k] = p[v * D + d];
            mass_[k] = level_->mass[v];
        }
        cells_.clear();
        groups_.clear();
        divide(0, n, (D == 2 ? 32 : 63) - D);
        total_ = static_cast<double>(cells_[0].mass);
    }

    // Stable, so nodes with equal keys stay in the order of their numbers.
    void sort() {
        spare_.resize(keys_.size());
        constexpr int bits = 11, passes = D == 2 ? 3 : 6;
        for (int pass = 0; pass < passes; ++pass) {
            std::array<std::uint32_t, (1u << bits) + 1> at{};
            const int shift = pass * bits;
            for (const Key& k : keys_) ++at[((k.key >> shift) & ((1u << bits) - 1)) + 1];
            for (std::size_t i = 1; i < at.size(); ++i) at[i] += at[i - 1];
            for (const Key& k : keys_) spare_[at[(k.key >> shift) & ((1u << bits) - 1)]++] = k;
            keys_.swap(spare_);
        }
    }

    std::uint32_t divide(std::uint32_t first, std::uint32_t last, int shift) {
        const auto me = static_cast<std::uint32_t>(cells_.size());
        cells_.push_back({});
        std::array<double, D> centre{};
        double mass = 0.0;
        std::array<float, D> lo, hi;
        const bool leaf = last - first <= kLeaf || shift < 0;
        const auto widen = [&](std::size_t d, float a, float b) {
            lo[d] = std::min(lo[d], a);
            hi[d] = std::max(hi[d], b);
        };
        lo.fill(std::numeric_limits<float>::max());
        hi.fill(std::numeric_limits<float>::lowest());
        if (leaf) {
            for (std::uint32_t k = first; k < last; ++k) {
                const double m = static_cast<double>(mass_[k]);
                mass += m;
                for (std::size_t d = 0; d < D; ++d) {
                    centre[d] += m * static_cast<double>(at_[d][k]);
                    widen(d, at_[d][k], at_[d][k]);
                }
            }
            groups_.push_back(me);
            boxes_.resize(cells_.size());
        } else {
            for (std::uint32_t from = first; from < last;) {
                const std::uint64_t digit = keys_[from].key >> shift;
                const auto end = std::partition_point(keys_.begin() + from, keys_.begin() + last, [&](const Key& k) { return (k.key >> shift) == digit; });
                const auto to = static_cast<std::uint32_t>(end - keys_.begin());
                const std::uint32_t child = divide(from, to, shift - D);
                const double m = static_cast<double>(cells_[child].mass);
                mass += m;
                for (std::size_t d = 0; d < D; ++d) {
                    centre[d] += m * static_cast<double>(cells_[child].centre[d]);
                    widen(d, boxes_[child][d], boxes_[child][D + d]);
                }
                from = to;
            }
        }
        Cell<D>& c = cells_[me];
        c.mass = static_cast<float>(mass);
        c.size = 0.0f;
        if (boxes_.size() < cells_.size()) boxes_.resize(cells_.size());
        for (std::size_t d = 0; d < D; ++d) {
            c.centre[d] = static_cast<float>(centre[d] / mass);
            c.size = std::max(c.size, hi[d] - lo[d]);
            boxes_[me][d] = lo[d];
            boxes_[me][D + d] = hi[d];
        }
        c.first = first;
        c.last = last;
        c.leaf = leaf;
        c.next = static_cast<std::uint32_t>(cells_.size());
        return me;
    }

    // All nodes of a leaf get their forces from the same list of cells and nodes. The inner loops go over the
    // nodes of the leaf: no sum runs across a vector register, so compilers may use them without a change of bits.
    void repel(const Cell<D>& group, Lists& lists) {
        lists.far.clear();
        lists.near.clear();
        const auto& box = boxes_[static_cast<std::size_t>(&group - cells_.data())];
        const float open = 1.0f / static_cast<float>(o_.theta * o_.theta);
        for (std::uint32_t c = 0; c < cells_.size();) {
            const Cell<D>& cell = cells_[c];
            float away = 0.0f;
            for (std::size_t d = 0; d < D; ++d) {
                const float gap = std::max(0.0f, std::max(box[d] - cell.centre[d], cell.centre[d] - box[D + d]));
                away += gap * gap;
            }
            if (cell.size * cell.size * open < away) {
                lists.far.push_back(c);
                c = cell.next;
            } else if (cell.leaf) {
                lists.near.push_back(c);
                c = cell.next;
            } else {
                ++c;
            }
        }
        const std::uint32_t first = group.first, count = group.last - group.first;
        std::array<std::vector<float>, D> big; // only a leaf of nodes that cannot be told apart is this large
        std::array<std::array<float, kLeaf>, D> small{};
        std::array<float*, D> f;
        std::array<const float*, D> x;
        for (std::size_t d = 0; d < D; ++d) {
            if (count > kLeaf) big[d].assign(count, 0.0f);
            f[d] = count > kLeaf ? big[d].data() : small[d].data();
            x[d] = at_[d].data() + first;
        }
        const auto push = [&](const std::array<float, D>& from, float mass) {
            if constexpr (D == 2) {
                float *fx = f[0], *fy = f[1];
                const float *px = x[0], *py = x[1];
                const float cx = from[0], cy = from[1];
                for (std::uint32_t k = 0; k < count; ++k) {
                    const float dx = px[k] - cx, dy = py[k] - cy;
                    const float s = mass / (dx * dx + dy * dy + 1e-4f);
                    fx[k] += dx * s;
                    fy[k] += dy * s;
                }
            } else {
                float *fx = f[0], *fy = f[1], *fz = f[2];
                const float *px = x[0], *py = x[1], *pz = x[2];
                const float cx = from[0], cy = from[1], cz = from[2];
                for (std::uint32_t k = 0; k < count; ++k) {
                    const float dx = px[k] - cx, dy = py[k] - cy, dz = pz[k] - cz;
                    const float s = mass / (dx * dx + dy * dy + dz * dz + 1e-4f);
                    fx[k] += dx * s;
                    fy[k] += dy * s;
                    fz[k] += dz * s;
                }
            }
        };
        for (std::uint32_t c : lists.far) push(cells_[c].centre, cells_[c].mass);
        for (std::uint32_t c : lists.near)
            for (std::uint32_t j = cells_[c].first; j < cells_[c].last; ++j) {
                std::array<float, D> from;
                for (std::size_t d = 0; d < D; ++d) from[d] = at_[d][j];
                push(from, mass_[j]);
            }
        for (std::uint32_t k = 0; k < count; ++k)
            for (std::size_t d = 0; d < D; ++d) move_[order_[first + k] * D + d] = f[d][k];
    }

    void finish(const std::vector<float>& p, std::uint32_t v, float limit) {
        const float repulsion = static_cast<float>(o_.repulsion), pull = static_cast<float>(o_.repulsion * o_.gravity);
        std::array<float, D> f;
        for (std::size_t d = 0; d < D; ++d) f[d] = repulsion * move_[v * D + d] - pull * p[v * D + d];
        float stiff = 0.0f;
        for (std::uint32_t e = level_->offsets[v]; e < level_->offsets[v + 1]; ++e) {
            const std::uint32_t t = level_->targets[e];
            std::array<float, D> to;
            float square = 0.0f;
            for (std::size_t d = 0; d < D; ++d) {
                to[d] = p[t * D + d] - p[v * D + d];
                square += to[d] * to[d];
            }
            const float s = std::sqrt(square) * level_->weights[e] / level_->mass[v];
            stiff += s;
            for (std::size_t d = 0; d < D; ++d) f[d] += to[d] * s;
        }
        // Towards the point where the forces balance, at most `limit` far.
        const float gain = 1.0f / (2.0f * stiff + pull + repulsion);
        float square = 0.0f;
        for (std::size_t d = 0; d < D; ++d) {
            f[d] *= gain;
            square += f[d] * f[d];
        }
        const float length = std::sqrt(square), cut = length > limit ? limit / length : 1.0f;
        length_[v] = length * cut;
        for (std::size_t d = 0; d < D; ++d) move_[v * D + d] = f[d] * cut;
    }

    struct Key {
        std::uint64_t key;
        std::uint32_t node;
    };
    const LayoutOptions& o_;
    const Level* level_ = nullptr;
    std::vector<Key> keys_, spare_;
    std::vector<std::uint32_t> order_, groups_;
    std::array<std::vector<float>, D> at_;
    std::vector<float> mass_, move_, length_;
    std::vector<Cell<D>> cells_;
    std::vector<std::array<float, 2 * D>> boxes_;
    double total_ = 1.0;
};

template <int D>
Layout run(const Csr& graph, const LayoutOptions& o) {
    Layout out;
    out.dimensions = D;
    if (!graph.nodes()) {
        out.converged = true;
        return out;
    }
    std::vector<Level> levels;
    levels.push_back(finest(graph));
    while (levels.back().nodes() > kCoarsest) {
        Level next = coarser(levels.back());
        if (next.nodes() > levels.back().nodes() * 9ull / 10) break;
        levels.push_back(std::move(next));
    }
    out.levels = static_cast<int>(levels.size());
    std::vector<float> p(std::size_t{levels.back().nodes()} * D);
    const float spread = std::sqrt(static_cast<float>(graph.nodes()));
    for (std::uint32_t v = 0; v < levels.back().nodes(); ++v) {
        Rng r(o.seed, streamId("graph.layout"), v, 0);
        for (std::size_t d = 0; d < D; ++d) p[v * D + d] = static_cast<float>(r.uniform() - 0.5) * spread;
    }
    Engine<D> engine(o);
    for (std::size_t l = levels.size(); l-- > 0;) {
        const Level& level = levels[l];
        const bool first = l + 1 == static_cast<std::size_t>(out.levels);
        // Coarse nodes are far apart: a step is measured by the space that one of them takes.
        const float room = std::sqrt(static_cast<float>(graph.nodes()) / static_cast<float>(level.nodes()));
        float limit = (first ? 4.0f : 1.0f) * room;
        out.converged = false;
        while (out.iterations < o.iterations) {
            ++out.iterations;
            out.movement = engine.step(level, p, limit);
            limit *= first ? 0.95f : 0.91f;
            if (out.movement < o.tolerance * static_cast<double>(room)) {
                out.converged = true;
                break;
            }
        }
        if (l == 0) break;
        const Level& fine = levels[l - 1];
        std::vector<float> q(std::size_t{fine.nodes()} * D);
        for (std::uint32_t v = 0; v < fine.nodes(); ++v) {
            Rng r(o.seed, streamId("graph.layout"), v, l);
            for (std::size_t d = 0; d < D; ++d) q[v * D + d] = p[fine.parent[v] * D + d] + static_cast<float>(r.uniform() - 0.5) * 0.5f * room;
        }
        p.swap(q);
        levels.pop_back();
    }
    out.positions = std::move(p);
    return out;
}

} // namespace

Layout layoutGraph(const Csr& graph, const LayoutOptions& o) {
    if (o.dimensions != 2 && o.dimensions != 3) throw Error("graph.layout", "a layout has 2 or 3 dimensions");
    if (o.iterations < 1 || !(o.tolerance > 0.0) || !(o.theta >= 0.0 && o.theta <= 2.0) || !(o.theta > 0.0) || !(o.repulsion > 0.0 && o.repulsion <= 1e3) || !(o.gravity > 0.0 && o.gravity <= 1e3))
        throw Error("graph.layout", "iterations, tolerance, theta (at most 2), repulsion and gravity must be positive");
    return o.dimensions == 2 ? run<2>(graph, o) : run<3>(graph, o);
}

} // namespace chora::graph
