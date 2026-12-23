#include "chora/dynamics/simulator.h"

#include "chora/core/math.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

namespace chora::dynamics {
namespace {

std::string brief(double v) {
    char text[40];
    std::snprintf(text, sizeof text, "%.6g", v);
    return text;
}

// The step times the fastest rate up to which each method stays bounded (real axis; Symplectic Euler: oscillation).
double stable(Integrator i) { return i == Integrator::RungeKutta4 ? 2.785 : i == Integrator::DormandPrince5 ? 3.306 : 2.0; }

} // namespace

const char* name(Status status) {
    switch (status) {
    case Status::Ok: return "OK";
    case Status::Breach: return "BREACH";
    case Status::NumericalInstability: return "NUMERICAL_INSTABILITY";
    default: return "MODEL_ERROR";
    }
}

Simulator::Simulator(std::shared_ptr<const Model> model, const Options& options)
    : model_(std::move(model)), seed_(options.seed), clamps_(options.clamps), state_(model_->layout.size()), aux_(model_->auxiliary), worst_(model_->invariants.size(), std::numeric_limits<double>::infinity()) {
    const Model& m = *model_;
    for (const Parameter& p : m.parameters) base_.push_back(p.value);
    for (const auto& [n, v] : options.parameters) {
        const int i = m.parameter(n);
        if (i < 0) throw Error("model.name", "unknown parameter '" + n + "'");
        if (!std::isfinite(v)) throw Error("model.invalid", "the value for '" + n + "' is not finite");
        base_[static_cast<std::size_t>(i)] = v;
    }
    for (const Clamp& c : clamps_) {
        const int i = m.parameter(c.name);
        if (m.shock(c.name) < 0 && i < 0) throw Error("model.name", "'" + c.name + "' is neither a shock nor a parameter");
        if (i >= 0 && !m.parameters[static_cast<std::size_t>(i)].hasSafe) throw Error("model.name", "the parameter '" + c.name + "' has no \"safe\" value");
    }
    params_ = base_;
    parametersAt(0);
    for (Cells& k : k_) k.assign(state_.size(), 0.0);
    stage_ = state_;

    const Context c = context(state_.data());
    for (const Stock& q : m.quantities)
        for (std::uint32_t e = 0; e < q.count; ++e) state_[q.at + e] = evaluate(q.initial, c, e);
    for (const Shock& s : m.shocks)
        for (std::uint32_t e = 0; e < s.count; ++e) {
            const char* start = s.kind == ShockKind::Gbm ? "initial" : s.kind == ShockKind::OrnsteinUhlenbeck ? "mean" : s.kind == ShockKind::Impulse ? "rest" : nullptr;
            state_[s.at + e] = start ? evaluate(s.p.at(start), c, e) : 0.0;
        }
    for (const Ledger& l : m.ledgers) state_[l.start] = stored(l);
    check();
}

void Simulator::resume(const Cells& state, std::uint64_t tick) {
    if (state.size() != state_.size()) throw Error("model.state", "the state belongs to another model");
    state_ = state;
    tick_ = tick;
    time_ = static_cast<double>(tick) * model_->dt;
    outcome_ = {};
    outcome_.tick = tick;
    parametersAt(tick);
}

void Simulator::parametersAt(std::uint64_t tick) {
    params_ = base_;
    for (const Clamp& c : clamps_) {
        const int i = model_->parameter(c.name);
        if (i >= 0 && tick >= c.from && tick <= c.to) params_[static_cast<std::size_t>(i)] = model_->parameters[static_cast<std::size_t>(i)].safe;
    }
}

Context Simulator::context(const double* state) const { return {state, aux_.data(), params_.data(), time_, model_->dt, seed_, tick_}; }

void Simulator::compute(const std::vector<Compute>& list, const double* state) {
    const Context c = context(state);
    for (const Compute& x : list) {
        if (x.kind == Compute::Kind::Value) {
            for (std::uint32_t e = 0; e < x.count; ++e) aux_[x.at + e] = evaluate(x.program, c, e);
            continue;
        }
        double v = evaluate(x.program, c, 0);
        for (std::uint32_t e = 1; e < x.count; ++e) { // ascending, so the sum is always rounded the same way
            const double next = evaluate(x.program, c, e);
            if (x.kind == Compute::Kind::Least) v = next < v || next != next ? next : v;
            else if (x.kind == Compute::Kind::Most) v = next > v || next != next ? next : v;
            else v += next;
        }
        aux_[x.at] = x.kind == Compute::Kind::Mean ? v / x.count : v;
    }
}

void Simulator::derivative(const double* state, double* out) {
    const Model& m = *model_;
    std::fill(out, out + state_.size(), 0.0);
    compute(m.computes, state);
    const Context c = context(state);
    for (const Flow& f : m.flows) {
        const Stock* from = f.from >= 0 ? &m.quantities[static_cast<std::size_t>(f.from)] : nullptr;
        const Stock* to = f.to >= 0 ? &m.quantities[static_cast<std::size_t>(f.to)] : nullptr;
        double total = 0.0;
        for (std::uint32_t e = 0; e < f.count; ++e) {
            const double r = evaluate(f.rate, c, e);
            total += r;
            if (from) out[from->at + (from->pool < 0 ? 0 : e)] -= r;
            if (to) out[to->at + (to->pool < 0 ? 0 : e)] += f.whole ? r : r * evaluate(f.yield, c, e);
        }
        for (const Ledger& l : m.ledgers) {
            const bool leaves = std::find(l.stocks.begin(), l.stocks.end(), f.from) != l.stocks.end();
            const bool enters = std::find(l.stocks.begin(), l.stocks.end(), f.to) != l.stocks.end();
            if (enters && !leaves) out[l.in] += total;
            if (leaves && !enters) out[l.out] += total;
        }
    }
    for (const Stock& q : m.quantities)
        if (!q.stock && q.moves)
            for (std::uint32_t e = 0; e < q.count; ++e) out[q.at + e] = evaluate(q.rate, c, e);
}

bool Simulator::resting(const Shock& s) const {
    for (const Clamp& c : clamps_)
        if (c.name == s.name && tick_ >= c.from && tick_ <= c.to) return true;
    return false;
}

void Simulator::shocks() {
    const Context c = context(state_.data());
    const double dt = model_->dt;
    for (const Shock& s : model_->shocks) {
        const bool rest = resting(s);
        const auto p = [&](const char* key, std::uint32_t e) { return evaluate(s.p.find(key)->second, c, e); };
        for (std::uint32_t e = 0; e < s.count; ++e) {
            double& v = state_[s.at + e];
            Rng rng(seed_, s.stream, e, tick_);
            switch (s.kind) {
            case ShockKind::Gbm: { // exact over a tick; at rest the value stays where it is
                if (rest) break;
                const double sd = p("volatility", e);
                v *= math::exp((p("drift", e) - 0.5 * sd * sd) * dt + sd * std::sqrt(dt) * rng.normal());
                break;
            }
            case ShockKind::OrnsteinUhlenbeck: { // exact over a tick; at rest the value is its mean
                const double mean = p("mean", e), back = p("reversion", e), keep = math::exp(-back * dt);
                v = rest ? mean : mean + (v - mean) * keep + p("volatility", e) * std::sqrt((1.0 - keep * keep) / (2.0 * back)) * rng.normal();
                break;
            }
            case ShockKind::Poisson:
            case ShockKind::Hawkes: { // the value is what arrives within the tick
                double rate = p("rate", e);
                double* excess = s.kind == ShockKind::Hawkes ? &state_[s.memory + e] : nullptr;
                if (excess) rate += *excess;
                const double arrivals = rest ? 0.0 : rng.poisson(rate * dt);
                v = arrivals * p("size", e);
                const double spread = p("spread", e);
                if (arrivals > 0.0 && spread != 0.0) v += spread * std::sqrt(arrivals) * rng.normal();
                if (excess) *excess = *excess * math::exp(-p("decay", e) * dt) + arrivals * p("excitation", e);
                break;
            }
            case ShockKind::Impulse: {
                const double at = p("at", e), now = static_cast<double>(tick_);
                v = !rest && now >= at && now < at + p("length", e) ? p("size", e) : p("rest", e);
                break;
            }
            }
        }
    }
}

void Simulator::fail(Status status, const char* reason, const std::string& where, double measured, double limit) { outcome_ = {status, reason, where, measured, limit, tick_}; }

bool Simulator::move(const Policy& policy, const Flow& f, std::uint32_t e, double amount, double yield) {
    if (amount != amount || yield != yield) {
        fail(Status::NumericalInstability, "NOT_FINITE", "policies." + policy.name, amount, 0.0);
        return false;
    }
    if (amount < 0.0) {
        fail(Status::ModelError, "NEGATIVE_TRANSFER", "policies." + policy.name, amount, 0.0);
        return false;
    }
    const Model& m = *model_;
    if (f.from >= 0) {
        const Stock& q = m.quantities[static_cast<std::size_t>(f.from)];
        double& have = state_[q.at + (q.pool < 0 ? 0 : e)];
        if (!q.debt && amount > have) {
            if (amount > have + 1e-12 * std::fabs(have)) { // more than rounding
                fail(Status::ModelError, "OVERDRAFT", "policies." + policy.name, amount, have);
                return false;
            }
            amount = have;
        }
        have -= amount;
    }
    if (f.to >= 0) {
        const Stock& q = m.quantities[static_cast<std::size_t>(f.to)];
        state_[q.at + (q.pool < 0 ? 0 : e)] += amount * yield;
    }
    for (const Ledger& l : m.ledgers) {
        const bool leaves = std::find(l.stocks.begin(), l.stocks.end(), f.from) != l.stocks.end();
        const bool enters = std::find(l.stocks.begin(), l.stocks.end(), f.to) != l.stocks.end();
        if (enters && !leaves) state_[l.in] += amount;
        if (leaves && !enters) state_[l.out] += amount;
    }
    return true;
}

bool Simulator::policies() {
    for (const Policy& p : model_->policies) {
        if (tick_ < p.offset || (tick_ - p.offset) % p.every) continue;
        // Formulas and sums are as they were before the policy; stocks and variables are as they are now.
        compute(model_->computes, state_.data());
        compute(p.before, state_.data());
        const Context c = context(state_.data());
        for (std::uint32_t e = 0; e < p.count; ++e) {
            if (!p.always && evaluate(p.when, c, e) == 0.0) continue;
            // All amounts are fixed before the first one moves, as in a transaction.
            amounts_.clear();
            for (const Flow& f : p.transfers) {
                amounts_.push_back(evaluate(f.rate, c, e));
                amounts_.push_back(f.whole ? 1.0 : evaluate(f.yield, c, e));
            }
            for (const auto& [index, program] : p.set) amounts_.push_back(evaluate(program, c, e));
            std::size_t at = 0;
            for (const Flow& f : p.transfers) {
                if (!move(p, f, e, amounts_[at], amounts_[at + 1])) return false;
                at += 2;
            }
            for (const auto& [index, program] : p.set) {
                const Stock& q = model_->quantities[static_cast<std::size_t>(index)];
                state_[q.at + (q.pool < 0 ? 0 : e)] = amounts_[at++];
            }
        }
    }
    return true;
}

void Simulator::integrate() {
    const Model& m = *model_;
    bool moves = false;
    for (const Stock& q : m.quantities) moves = moves || q.moves;
    if (!moves) return;
    const double h = m.dt / m.substeps;
    const std::size_t n = state_.size();
    const double start = time_;
    double* x = state_.data();
    double* y = stage_.data();
    stepError_ = 0.0;
    for (int sub = 0; sub < m.substeps; ++sub) {
        const double t = start + sub * h;
        const auto at = [&](int k, double share) {
            time_ = t + share * h;
            derivative(y, k_[k].data());
        };
        time_ = t;
        if (m.integrator == Integrator::SymplecticEuler) {
            // Momenta first, then everything else with the new momenta.
            derivative(x, k_[0].data());
            for (const Stock& q : m.quantities)
                if (q.momentum && q.moves)
                    for (std::uint32_t e = 0; e < q.count; ++e) x[q.at + e] += h * k_[0][q.at + e];
            derivative(x, k_[0].data());
            for (const Stock& q : m.quantities)
                if (!q.momentum && q.moves)
                    for (std::uint32_t e = 0; e < q.count; ++e) x[q.at + e] += h * k_[0][q.at + e];
            for (const Ledger& l : m.ledgers)
                for (std::uint32_t cell : {l.in, l.out}) x[cell] += h * k_[0][cell];
            continue;
        }
        derivative(x, k_[0].data());
        const double *k1 = k_[0].data(), *k2 = k_[1].data(), *k3 = k_[2].data(), *k4 = k_[3].data(), *k5 = k_[4].data(), *k6 = k_[5].data(), *k7 = k_[6].data();
        if (m.integrator == Integrator::RungeKutta4) {
            for (std::size_t i = 0; i < n; ++i) y[i] = x[i] + 0.5 * h * k1[i];
            at(1, 0.5);
            for (std::size_t i = 0; i < n; ++i) y[i] = x[i] + 0.5 * h * k2[i];
            at(2, 0.5);
            for (std::size_t i = 0; i < n; ++i) y[i] = x[i] + h * k3[i];
            at(3, 1.0);
            for (std::size_t i = 0; i < n; ++i) x[i] += h / 6.0 * (k1[i] + 2.0 * k2[i] + 2.0 * k3[i] + k4[i]);
            continue;
        }
        for (std::size_t i = 0; i < n; ++i) y[i] = x[i] + h * (0.2 * k1[i]);
        at(1, 0.2);
        for (std::size_t i = 0; i < n; ++i) y[i] = x[i] + h * (3.0 / 40 * k1[i] + 9.0 / 40 * k2[i]);
        at(2, 0.3);
        for (std::size_t i = 0; i < n; ++i) y[i] = x[i] + h * (44.0 / 45 * k1[i] - 56.0 / 15 * k2[i] + 32.0 / 9 * k3[i]);
        at(3, 0.8);
        for (std::size_t i = 0; i < n; ++i) y[i] = x[i] + h * (19372.0 / 6561 * k1[i] - 25360.0 / 2187 * k2[i] + 64448.0 / 6561 * k3[i] - 212.0 / 729 * k4[i]);
        at(4, 8.0 / 9);
        for (std::size_t i = 0; i < n; ++i) y[i] = x[i] + h * (9017.0 / 3168 * k1[i] - 355.0 / 33 * k2[i] + 46732.0 / 5247 * k3[i] + 49.0 / 176 * k4[i] - 5103.0 / 18656 * k5[i]);
        at(5, 1.0);
        for (std::size_t i = 0; i < n; ++i) y[i] = x[i] + h * (35.0 / 384 * k1[i] + 500.0 / 1113 * k3[i] + 125.0 / 192 * k4[i] - 2187.0 / 6784 * k5[i] + 11.0 / 84 * k6[i]);
        at(6, 1.0);
        for (std::size_t i = 0; i < n; ++i) { // the difference to the fourth-order solution estimates the error
            const double e = h * (71.0 / 57600 * k1[i] - 71.0 / 16695 * k3[i] + 71.0 / 1920 * k4[i] - 17253.0 / 339200 * k5[i] + 22.0 / 525 * k6[i] - 1.0 / 40 * k7[i]);
            const double size = std::max({std::fabs(x[i]), std::fabs(y[i]), 1e-12});
            stepError_ = std::max(stepError_, std::fabs(e) / size);
            x[i] = y[i];
        }
    }
    time_ = start;
}

double Simulator::stored(const Ledger& l) const {
    double sum = 0.0, lost = 0.0; // Neumaier's summation, so that many small stocks do not look like a leak
    for (int s : l.stocks) {
        const Stock& q = model_->quantities[static_cast<std::size_t>(s)];
        for (std::uint32_t e = 0; e < q.count; ++e) {
            const double v = state_[q.at + e], t = sum + v;
            lost += std::fabs(sum) >= std::fabs(v) ? (sum - t) + v : (v - t) + sum;
            sum = t;
        }
    }
    return sum + lost;
}

// Whether this run had a step that is too large from the start. Asked only after a run blew up.
bool Simulator::startsTooFast() const {
    Options o;
    o.seed = seed_;
    o.clamps = clamps_;
    for (std::size_t i = 0; i < base_.size(); ++i) o.parameters.emplace_back(model_->parameters[i].name, base_[i]);
    if (tick_ == 0) return false;
    for (const Warning& w : Simulator(model_, o).warnings())
        if (w.code == "STEP_TOO_LARGE") return true;
    return false;
}

bool Simulator::check() {
    const Model& m = *model_;
    for (const Stock& q : m.quantities)
        for (std::uint32_t e = 0; e < q.count; ++e)
            if (!std::isfinite(state_[q.at + e])) {
                fail(Status::NumericalInstability, startsTooFast() ? "STEP_TOO_LARGE" : "NOT_FINITE", q.name + (q.pool < 0 ? "" : "[" + std::to_string(e) + "]"), state_[q.at + e], 0.0);
                return false;
            }
    for (const Shock& s : m.shocks)
        for (std::uint32_t e = 0; e < s.count; ++e)
            if (!std::isfinite(state_[s.at + e])) {
                fail(Status::NumericalInstability, "NOT_FINITE", s.name, state_[s.at + e], 0.0);
                return false;
            }
    if (m.errorTolerance > 0.0 && stepError_ > m.errorTolerance) {
        fail(Status::NumericalInstability, "STEP_TOO_LARGE", "error of one step", stepError_, m.errorTolerance);
        return false;
    }
    for (const Ledger& l : m.ledgers) {
        const double now = stored(l), in = state_[l.in], out = state_[l.out];
        const double residual = now - state_[l.start] - in + out;
        const double size = std::max({std::fabs(now), std::fabs(state_[l.start]), std::fabs(in), std::fabs(out), 1e-300});
        if (!(std::fabs(residual) <= l.tolerance * size)) {
            fail(Status::NumericalInstability, "CONSERVATION_RESIDUAL_EXCEEDED", l.name, residual / size, l.tolerance);
            return false;
        }
    }
    if (!m.invariants.empty()) {
        compute(m.computes, state_.data());
        compute(m.afterwards, state_.data());
        const Context c = context(state_.data());
        bool holds = true;
        for (std::size_t i = 0; i < m.invariants.size(); ++i) {
            const Invariant& v = m.invariants[i];
            if (tick_ < v.from) continue;
            const double value = evaluate(v.value, c, 0), limit = evaluate(v.limit, c, 0);
            if (value != value || limit != limit) {
                fail(Status::NumericalInstability, "NOT_FINITE", v.name, value, limit);
                return false;
            }
            worst_[i] = std::min(worst_[i], v.atLeast ? value - limit : limit - value);
            if (holds && (v.atLeast ? value < limit : value > limit)) { // the first in the model's order is named
                fail(Status::Breach, "INVARIANT", v.name, value, limit);
                holds = false;
            }
        }
        return holds;
    }
    return true;
}

const Outcome& Simulator::step() {
    if (finished()) return outcome_;
    ++tick_;
    outcome_.tick = tick_;
    parametersAt(tick_);
    time_ = static_cast<double>(tick_ - 1) * model_->dt;
    shocks();
    if (!policies()) return outcome_;
    integrate();
    time_ = static_cast<double>(tick_) * model_->dt;
    check();
    return outcome_;
}

double Simulator::value(const std::string& n, std::uint32_t e) {
    const auto pick = [&](const Quantity& q, const double* from) {
        if (e >= q.count) throw Error("model.name", "'" + n + "' has " + std::to_string(q.count) + " entities");
        return from[q.at + e];
    };
    for (const Stock& q : model_->quantities)
        if (q.name == n) return pick(q, state_.data());
    for (const Shock& s : model_->shocks)
        if (s.name == n) return pick(s, state_.data());
    for (const Quantity& q : model_->formulas)
        if (q.name == n) {
            compute(model_->computes, state_.data());
            return pick(q, aux_.data());
        }
    throw Error("model.name", "unknown quantity '" + n + "'");
}

double Simulator::margin(std::size_t i) {
    const Invariant& v = model_->invariants.at(i);
    compute(model_->computes, state_.data());
    compute(model_->afterwards, state_.data());
    const Context c = context(state_.data());
    const double value = evaluate(v.value, c, 0), limit = evaluate(v.limit, c, 0);
    return v.atLeast ? value - limit : limit - value;
}

double Simulator::rate(const std::string& n, std::uint32_t e) {
    for (const Stock& q : model_->quantities)
        if (q.name == n) {
            if (e >= q.count) throw Error("model.name", "'" + n + "' has " + std::to_string(q.count) + " entities");
            derivative(state_.data(), k_[0].data());
            return k_[0][q.at + e];
        }
    throw Error("model.name", "'" + n + "' is neither a stock nor a variable");
}

std::vector<Warning> Simulator::warnings() {
    const Model& m = *model_;
    std::vector<Warning> out;
    for (const std::string& n : m.notes) out.push_back({"NO_LEDGER", n, 0.0});
    // The fastest rate: power iteration with finite differences on the state, each cell in its own scale.
    std::vector<std::size_t> cells;
    for (const Stock& q : m.quantities)
        if (q.moves)
            for (std::uint32_t e = 0; e < q.count; ++e) cells.push_back(q.at + e);
    if (cells.empty()) return out;
    const Cells x = state_;
    Cells y = x, f0(x.size()), f1(x.size());
    std::vector<double> size, v;
    for (std::size_t c : cells) {
        size.push_back(std::max(std::fabs(x[c]), 1e-3));
        v.push_back(Rng(1, streamId("stiffness"), c, 0).normal());
    }
    derivative(x.data(), f0.data());
    constexpr int kRounds = 40, kCounted = 20;
    double growth = 0.0;
    for (int round = 0; round < kRounds; ++round) {
        double norm = 0.0;
        for (double a : v) norm += a * a;
        norm = std::sqrt(norm);
        if (!(norm > 0.0) || !std::isfinite(norm)) return out;
        if (round >= kRounds - kCounted) growth += round ? math::log(norm) : 0.0;
        for (double& a : v) a /= norm;
        constexpr double small = 1e-6;
        for (std::size_t i = 0; i < cells.size(); ++i) y[cells[i]] = x[cells[i]] + small * size[i] * v[i];
        derivative(y.data(), f1.data());
        for (std::size_t i = 0; i < cells.size(); ++i) v[i] = (f1[cells[i]] - f0[cells[i]]) / (small * size[i]);
    }
    const double fastest = math::exp(growth / kCounted), h = m.dt / m.substeps, limit = stable(m.integrator);
    if (fastest * h > limit) {
        const std::string detail = "the fastest rate at the start is about " + brief(fastest) + " per " + m.unitNames[0] + "; a step may be at most " + brief(limit / fastest) + ", and it is " + brief(h);
        out.push_back({"STEP_TOO_LARGE", detail, fastest * h / limit});
    }
    return out;
}

} // namespace chora::dynamics
