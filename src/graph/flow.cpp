#include "chora/graph/flow.h"

#include "chora/core/rng.h"

#include <cmath>

namespace chora::graph {
namespace {

void check(const Csr& g, const std::vector<std::uint32_t>& nodes) {
    for (double w : g.weights)
        if (!(w >= 0.0) || !std::isfinite(w)) throw Error("graph.weight", "flows need weights of zero or more");
    for (std::uint32_t v : nodes)
        if (v >= g.nodes()) throw Error("graph.node", "there is no node " + std::to_string(v));
}
void share(double x, const char* name) {
    if (!(x >= 0.0 && x <= 1.0)) throw Error("graph.share", std::string(name) + " must lie between 0 and 1");
}

} // namespace

Spread spread(const Csr& g, std::vector<double> amount, double rate, std::uint32_t steps) {
    check(g, {});
    share(rate, "rate");
    if (amount.size() != g.nodes()) throw Error("graph.size", "there must be one amount for each node");
    std::vector<double> out(g.nodes()), next;
    double before = 0.0, size = 0.0;
    for (std::uint32_t v = 0; v < g.nodes(); ++v) {
        if (!std::isfinite(amount[v])) throw Error("graph.amount", "an amount is not finite");
        before += amount[v];
        size += std::abs(amount[v]);
        for (std::uint32_t e = g.offsets[v]; e < g.offsets[v + 1]; ++e) out[v] += g.weights[e];
    }
    for (std::uint32_t s = 0; s < steps; ++s) {
        next = amount;
        for (std::uint32_t v = 0; v < g.nodes(); ++v) {
            if (!(out[v] > 0.0)) continue;
            for (std::uint32_t e = g.offsets[v]; e < g.offsets[v + 1]; ++e) {
                const double part = amount[v] * rate * (g.weights[e] / out[v]);
                next[v] -= part;
                next[g.targets[e]] += part;
            }
        }
        amount.swap(next);
    }
    double after = 0.0;
    for (double x : amount) after += x;
    Spread r;
    r.residual = size > 0.0 ? std::abs(after - before) / size : 0.0;
    if (!(r.residual <= 1e-9)) throw Error("graph.conservation", "the total changed by a share of " + std::to_string(r.residual));
    r.amount = std::move(amount);
    return r;
}

Contagion contagion(const Csr& g, const std::vector<double>& capital, const std::vector<std::uint32_t>& first, double recovery) {
    check(g, first);
    share(recovery, "recovery");
    if (capital.size() != g.nodes()) throw Error("graph.size", "there must be one capital for each node");
    Contagion out;
    out.round.assign(g.nodes(), Contagion::kStands);
    out.loss.assign(g.nodes(), 0.0);
    std::vector<std::uint32_t> now, next;
    for (std::uint32_t v : first)
        if (out.round[v] == Contagion::kStands) {
            out.round[v] = 0;
            now.push_back(v);
        }
    for (std::uint32_t round = 1; !now.empty(); ++round) {
        out.defaults += static_cast<std::uint32_t>(now.size());
        std::vector<std::uint32_t> hit;
        for (std::uint32_t v : now) {
            double unpaid = 0.0;
            for (std::uint32_t e = g.offsets[v]; e < g.offsets[v + 1]; ++e) {
                const double lost = g.weights[e] * (1.0 - recovery);
                unpaid += lost;
                out.loss[g.targets[e]] += lost;
                hit.push_back(g.targets[e]);
            }
            out.passedOn += unpaid;
        }
        next.clear();
        for (std::uint32_t t : hit)
            if (out.round[t] == Contagion::kStands && out.loss[t] > 0.0 && out.loss[t] >= capital[t]) {
                out.round[t] = round;
                next.push_back(t);
            }
        now.swap(next);
    }
    for (double x : out.loss) out.taken += x;
    return out;
}

Epidemic epidemic(const Csr& g, const std::vector<std::uint32_t>& first, double chance, double recovery, std::uint32_t steps, std::uint64_t seed) {
    check(g, first);
    share(chance, "chance");
    share(recovery, "recovery");
    Epidemic out;
    out.infected.assign(g.nodes(), Epidemic::kNever);
    std::vector<std::uint32_t> ill, next;
    for (std::uint32_t v : first)
        if (out.infected[v] == Epidemic::kNever) {
            out.infected[v] = 0;
            ill.push_back(v);
        }
    const std::uint64_t reach = streamId("graph.epidemic.edge"), heal = streamId("graph.epidemic.recover");
    for (std::uint32_t s = 1; s <= steps; ++s) {
        next.clear();
        for (std::uint32_t v : ill) {
            for (std::uint32_t e = g.offsets[v]; e < g.offsets[v + 1]; ++e) {
                const std::uint32_t t = g.targets[e];
                if (out.infected[t] == Epidemic::kNever && Rng(seed, reach, g.rows[e], s).uniform() < 1.0 - math::pow(1.0 - chance, g.weights[e])) {
                    out.infected[t] = s;
                    next.push_back(t);
                }
            }
            if (!(Rng(seed, heal, v, s).uniform() < recovery)) next.push_back(v);
        }
        ill.swap(next);
        out.active.push_back(static_cast<std::uint32_t>(ill.size()));
    }
    return out;
}

} // namespace chora::graph
