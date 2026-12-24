#include "chora/field/heat.h"

#include "chora/core/math.h"

#include <algorithm>
#include <limits>

namespace chora::field {

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

// Inside, temperatures count from the coldest one around the body, so that a small rise on a warm background
// keeps its digits. The matrix: `diagonal` and the conductances to the next cell along each axis (W/K). All loops run in the
// order of the cells, so every sum has one order.
class System {
public:
    System(const HeatProblem& p, const HeatOptions& o) : p_(p), o_(o), g_(p.grid), n_(p.grid.cells()) {
        check();
        base_ = coldest();
        stride_ = {1, g_.nx, std::size_t{g_.nx} * g_.ny};
        diagonal_.assign(n_, 0.0);
        constant_.assign(n_, 0.0);
        loss_.assign(n_, 0.0);
        for (auto& c : to_) c.assign(n_, 0.0);
        const std::uint32_t size[3] = {g_.nx, g_.ny, g_.nz};
        const double length[3] = {g_.dx, g_.dy, g_.dz};
        for (std::uint32_t z = 0; z < g_.nz; ++z)
            for (std::uint32_t y = 0; y < g_.ny; ++y)
                for (std::uint32_t x = 0; x < g_.nx; ++x) {
                    const std::size_t i = g_.at(x, y, z);
                    if (!p_.material[i]) continue;
                    const std::uint32_t where[3] = {x, y, z};
                    for (int a = 0; a < 3; ++a) {
                        const double area = g_.volume() / length[a], half = length[a] / 2 / along(i, a);
                        for (int up = 0; up < 2; ++up) {
                            if (where[a] == (up ? size[a] - 1 : 0)) {
                                surface(i, p_.sides[static_cast<std::size_t>(2 * a + up)], area, half);
                                continue;
                            }
                            const std::size_t j = up ? i + stride_[a] : i - stride_[a];
                            if (!p_.material[j]) surface(i, p_.air, area, half);
                            else if (up) join(i, j, a, area / (half + length[a] / 2 / along(j, a)));
                        }
                    }
                }
        count_.assign(p_.parts.size(), 0);
        for (std::size_t i = 0; i < p_.part.size(); ++i)
            if (p_.part[i]) ++count_[p_.part[i] - 1u];
        for (std::size_t k = 0; k < count_.size(); ++k)
            if (!count_[k]) throw Error("field.part", "part " + std::to_string(k + 1) + " has no cells");
    }

    bool held(std::size_t i) const { return !p_.held.empty() && p_.held[i] == p_.held[i]; }
    bool open(std::size_t i) const { return p_.material[i] && !held(i); } // unknown temperature

    // Is there a way out for the heat of every body?
    void requireOutflow() const {
        std::vector<std::uint8_t> seen(n_, 0);
        std::vector<std::size_t> stack;
        for (std::size_t i = 0; i < n_; ++i)
            if (open(i) && loss_[i] > 0) {
                seen[i] = 1;
                stack.push_back(i);
            }
        while (!stack.empty()) {
            const std::size_t i = stack.back();
            stack.pop_back();
            for (int a = 0; a < 3; ++a) {
                const auto visit = [&](std::size_t j, double conductance) {
                    if (conductance > 0 && !seen[j]) {
                        seen[j] = 1;
                        stack.push_back(j);
                    }
                };
                if (to_[a][i] > 0) visit(i + stride_[a], to_[a][i]);
                if (i >= stride_[a]) visit(i - stride_[a], to_[a][i - stride_[a]]);
            }
        }
        for (std::size_t i = 0; i < n_; ++i)
            if (open(i) && !seen[i]) throw Error("field.closed", "a body has no surface that lets heat out, so it has no steady state");
    }

    // Adds capacity / dt to the diagonal, 0 for the steady state, and prepares the preconditioner.
    void prepare(double dt) {
        mass_.assign(dt > 0 ? n_ : 0, 0.0);
        whole_ = diagonal_;
        if (dt > 0)
            for (std::size_t i = 0; i < n_; ++i)
                if (open(i)) whole_[i] += mass_[i] = solid(i).capacity * g_.volume() / dt;
        // Modified incomplete Cholesky factors without fill.
        inverse_.assign(n_, 0.0);
        constexpr double kModified = 0.97, kSafety = 0.25;
        for (std::size_t i = 0; i < n_; ++i) {
            if (!open(i)) continue;
            double e = whole_[i];
            for (int a = 0; a < 3; ++a) {
                if (i < stride_[a]) continue;
                const std::size_t j = i - stride_[a];
                const double c = to_[a][j];
                if (c == 0) continue;
                const double f = c * inverse_[j];
                e -= f * f;
                for (int b = 0; b < 3; ++b)
                    if (b != a) e -= kModified * c * to_[b][j] * inverse_[j] * inverse_[j];
            }
            if (e < kSafety * whole_[i]) e = whole_[i];
            inverse_[i] = 1.0 / std::sqrt(e);
        }
    }

    // Solves for t, starting from what it holds. The heat put into each cell is `source`.
    bool solve(std::vector<double>& t, const std::vector<double>& source, const std::vector<double>* before, HeatResult& out) const {
        std::vector<double> b(n_, 0.0), r(n_, 0.0), z(n_, 0.0), d(n_, 0.0), q(n_, 0.0);
        double norm = 0.0;
        for (std::size_t i = 0; i < n_; ++i) {
            if (!open(i)) continue;
            b[i] = constant_[i] + source[i] + (before ? mass_[i] * (*before)[i] : 0.0);
            norm += b[i] * b[i];
        }
        multiply(t, q);
        double left = 0.0;
        for (std::size_t i = 0; i < n_; ++i) {
            r[i] = open(i) ? b[i] - q[i] : 0.0;
            left += r[i] * r[i];
        }
        const double enough = o_.tolerance * o_.tolerance * norm;
        double rz = 0.0;
        for (int k = 0; left > enough; ++k) {
            if (k == o_.iterations) {
                out.status = HeatStatus::NotConverged;
                break;
            }
            precondition(r, z);
            double next = 0.0;
            for (std::size_t i = 0; i < n_; ++i) next += r[i] * z[i];
            const double beta = k ? next / rz : 0.0;
            rz = next;
            for (std::size_t i = 0; i < n_; ++i) d[i] = z[i] + beta * d[i];
            multiply(d, q);
            double dq = 0.0;
            for (std::size_t i = 0; i < n_; ++i) dq += d[i] * q[i];
            const double step = rz / dq;
            left = 0.0;
            for (std::size_t i = 0; i < n_; ++i) {
                t[i] += step * d[i];
                r[i] -= step * q[i];
                left += r[i] * r[i];
            }
            ++out.iterations;
            if (!std::isfinite(left)) {
                out.status = HeatStatus::NotFinite;
                break;
            }
        }
        out.residual = norm > 0 ? std::sqrt(left / norm) : 0.0;
        return out.status == HeatStatus::Ok;
    }

    // Heat that leaves through surfaces and into held cells (W), and all that flows in or out of them.
    std::pair<double, double> leaving(const std::vector<double>& t) const {
        double net = 0.0, all = 0.0;
        for (std::size_t i = 0; i < n_; ++i) {
            if (!open(i)) continue;
            const double w = loss_[i] * t[i] - constant_[i];
            net += w;
            all += std::fabs(w) + 1e-6 * std::fabs(constant_[i]); // the second part is a floor for rounding
        }
        return {net, all};
    }
    // Heat of each part at temperatures t, spread over its cells. Returns the sum.
    double heat(const std::vector<double>& t, std::vector<double>& source, HeatResult& out) const {
        measure(t, out);
        out.partWatts.assign(p_.parts.size(), 0.0);
        double sum = 0.0;
        for (std::size_t k = 0; k < p_.parts.size(); ++k) {
            const Part& part = p_.parts[k];
            const double grown = part.doubling > 0 ? math::exp((out.partMean[k] - part.reference) / part.doubling * 0.69314718055994530942) : 1.0;
            sum += out.partWatts[k] = part.watts + (part.leakage > 0 ? part.leakage * grown : 0.0);
        }
        for (std::size_t i = 0; i < p_.part.size(); ++i)
            if (const unsigned k = p_.part[i]) source[i] = out.partWatts[k - 1] / static_cast<double>(count_[k - 1]);
        return sum;
    }
    void measure(const std::vector<double>& t, HeatResult& out) const {
        out.partPeak.assign(p_.parts.size(), -std::numeric_limits<double>::infinity());
        out.partMean.assign(p_.parts.size(), 0.0);
        for (std::size_t i = 0; i < p_.part.size(); ++i)
            if (const unsigned k = p_.part[i]) {
                out.partPeak[k - 1] = std::max(out.partPeak[k - 1], t[i] + base_);
                out.partMean[k - 1] += (t[i] + base_) / static_cast<double>(count_[k - 1]);
            }
    }
    bool leaks() const {
        return std::any_of(p_.parts.begin(), p_.parts.end(), [](const Part& x) { return x.leakage > 0 && x.doubling > 0; });
    }
    std::vector<double> start(double t) const {
        std::vector<double> out(n_, 0.0);
        for (std::size_t i = 0; i < n_; ++i)
            if (p_.material[i]) out[i] = (held(i) ? p_.held[i] : t) - base_;
        return out;
    }
    double coldest() const { // no cell of a body without sources is colder than this
        double least = std::numeric_limits<double>::infinity();
        const auto look = [&](const Surface& s) {
            if (s.kind != Surface::Insulated) least = std::min(least, s.temperature);
        };
        for (const Surface& s : p_.sides) look(s);
        look(p_.air);
        for (double t : p_.held)
            if (t < least) least = t;
        return std::isfinite(least) ? least : 0.0;
    }
    double stored(const std::vector<double>& now, const std::vector<double>& before) const { // W during the step
        double sum = 0.0;
        for (std::size_t i = 0; i < n_; ++i)
            if (open(i)) sum += mass_[i] * (now[i] - before[i]);
        return sum;
    }
    void finish(std::vector<double>& t) const { // degrees again, and NaN for open air
        for (std::size_t i = 0; i < n_; ++i)
            t[i] = p_.material[i] ? t[i] + base_ : kNaN;
    }

private:
    const Solid& solid(std::size_t i) const { return p_.solids[p_.material[i] - 1u]; }

    double along(std::size_t i, int axis) const {
        const Solid& s = solid(i);
        return axis == 2 && s.through > 0 ? s.through : s.conductivity;
    }

    void check() const {
        g_.check();
        if (p_.material.size() != n_ || (!p_.part.empty() && p_.part.size() != n_) || (!p_.held.empty() && p_.held.size() != n_)) throw Error("field.size", "each field needs one value for each cell");
        for (const Solid& s : p_.solids)
            if (!(s.conductivity >= 1e-6 && s.conductivity <= 1e6) || !(s.capacity >= 0 && s.capacity <= 1e12) || (s.through != 0 && !(s.through >= 1e-6 && s.through <= 1e6))) throw Error("field.material", "conductivity must be 1e-6 to 1e6 W/(m K) and capacity 0 to 1e12 J/(m3 K)");
        const auto surface = [](const Surface& s) {
            if (s.kind != Surface::Insulated && !(s.temperature >= -273.15 && s.temperature <= 1e5)) throw Error("field.temperature", "a temperature is out of range");
            if (s.kind == Surface::Convection && !(s.film > 0 && s.film <= 1e7)) throw Error("field.film", "a film coefficient must be above 0 and at most 1e7 W/(m2 K)");
        };
        for (const Surface& s : p_.sides) surface(s);
        surface(p_.air);
        for (const Part& x : p_.parts)
            if (!(x.watts >= 0 && x.watts <= 1e9) || !(x.leakage >= 0 && x.leakage <= 1e9) || !(x.doubling >= 0 && x.doubling <= 1e6) || !(std::fabs(x.reference) <= 1e5)) throw Error("field.power", "the power of a part is out of range");
        bool any = false;
        for (std::size_t i = 0; i < n_; ++i) {
            any = any || p_.material[i];
            if (p_.material[i] > p_.solids.size()) throw Error("field.material", "a cell names a material that does not exist");
            if (!p_.part.empty() && (p_.part[i] > p_.parts.size() || (p_.part[i] && !p_.material[i]))) throw Error("field.part", "a cell of a part must be solid, and the part must exist");
            if (!p_.held.empty() && p_.held[i] == p_.held[i]) {
                if (!(p_.held[i] >= -273.15 && p_.held[i] <= 1e5) || !p_.material[i]) throw Error("field.temperature", "a held cell must be solid and its temperature in range");
                if (!p_.part.empty() && p_.part[i]) throw Error("field.part", "a held cell cannot belong to a part: its heat would vanish");
            }
        }
        if (!any) throw Error("field.empty", "there is no solid cell");
        if (!(o_.tolerance >= 1e-15 && o_.tolerance <= 1e-2) || o_.iterations < 1 || !(o_.balance > 0)) throw Error("field.options", "tolerance must be 1e-15 to 0.01, and the limits above 0");
    }
    void sink(std::size_t i, double conductance, double temperature) {
        diagonal_[i] += conductance;
        loss_[i] += conductance;
        constant_[i] += conductance * (temperature - base_);
    }
    void surface(std::size_t i, const Surface& s, double area, double half) {
        if (s.kind == Surface::Insulated || held(i)) return;
        sink(i, area / (half + (s.kind == Surface::Convection ? 1.0 / s.film : 0.0)), s.temperature);
    }
    void join(std::size_t i, std::size_t j, int axis, double conductance) {
        if (held(i) && held(j)) return;
        if (held(i)) return sink(j, conductance, p_.held[i]);
        if (held(j)) return sink(i, conductance, p_.held[j]);
        to_[static_cast<std::size_t>(axis)][i] = conductance;
        diagonal_[i] += conductance;
        diagonal_[j] += conductance;
    }
    void multiply(const std::vector<double>& v, std::vector<double>& out) const {
        for (std::size_t i = 0; i < n_; ++i) {
            double s = whole_[i] * v[i];
            for (int a = 0; a < 3; ++a) {
                if (to_[a][i] != 0) s -= to_[a][i] * v[i + stride_[a]];
                if (i >= stride_[a] && to_[a][i - stride_[a]] != 0) s -= to_[a][i - stride_[a]] * v[i - stride_[a]];
            }
            out[i] = s;
        }
    }
    void precondition(const std::vector<double>& r, std::vector<double>& z) const {
        for (std::size_t i = 0; i < n_; ++i) {
            double s = r[i];
            for (int a = 0; a < 3; ++a)
                if (i >= stride_[a] && to_[a][i - stride_[a]] != 0) s += to_[a][i - stride_[a]] * inverse_[i - stride_[a]] * z[i - stride_[a]];
            z[i] = s * inverse_[i];
        }
        for (std::size_t i = n_; i-- > 0;) {
            double s = z[i];
            for (int a = 0; a < 3; ++a)
                if (to_[a][i] != 0) s += to_[a][i] * inverse_[i] * z[i + stride_[a]];
            z[i] = s * inverse_[i];
        }
    }

    const HeatProblem& p_;
    const HeatOptions& o_;
    const Grid& g_;
    std::size_t n_;
    double base_ = 0.0;
    std::array<std::size_t, 3> stride_{};
    std::array<std::vector<double>, 3> to_;
    std::vector<double> diagonal_, whole_, mass_, inverse_;
    std::vector<double> constant_, loss_; // to the outside: loss * t - constant is what leaves
    std::vector<std::size_t> count_;      // cells of each part
};

void settle(HeatResult& r, double flowing, const HeatOptions& o) {
    const double off = std::fabs(r.in - r.out - r.stored);
    r.balance = flowing > 0 ? off / flowing : off;
    if (r.status == HeatStatus::Ok && !(r.balance <= o.balance)) r.status = HeatStatus::ResidualExceeded;
}

} // namespace

const char* name(HeatStatus s) {
    switch (s) {
    case HeatStatus::Ok: return "OK";
    case HeatStatus::NotConverged: return "NOT_CONVERGED";
    case HeatStatus::NotFinite: return "NOT_FINITE";
    case HeatStatus::ResidualExceeded: return "CONSERVATION_RESIDUAL_EXCEEDED";
    case HeatStatus::Runaway: return "THERMAL_RUNAWAY";
    }
    return "";
}

HeatResult steadyHeat(const HeatProblem& problem, const HeatOptions& options) {
    System system(problem, options);
    system.requireOutflow();
    system.prepare(0.0);
    HeatResult out;
    std::vector<double> t = system.start(system.coldest()), source(problem.grid.cells(), 0.0);
    constexpr int kRounds = 500;
    for (out.rounds = 1;; ++out.rounds) {
        out.in = system.heat(t, source, out);
        if (!system.solve(t, source, nullptr, out)) break;
        const auto old = out.partMean;
        system.measure(t, out);
        if (system.leaks() && std::any_of(out.partMean.begin(), out.partMean.end(), [&](double x) { return !(x <= options.ceiling); })) {
            out.status = HeatStatus::Runaway;
            break;
        }
        double moved = 0.0;
        for (std::size_t k = 0; k < old.size(); ++k) moved = std::max(moved, std::fabs(out.partMean[k] - old[k]));
        if (!system.leaks() || moved < 1e-6) break;
        if (out.rounds == kRounds) {
            out.status = HeatStatus::NotConverged;
            break;
        }
    }
    const auto [net, all] = system.leaving(t);
    out.out = net;
    settle(out, std::max(out.in, all), options);
    system.finish(t);
    out.temperature = std::move(t);
    return out;
}

HeatResult stepHeat(const HeatProblem& problem, double start, double dt, std::uint32_t steps, const HeatOptions& options) {
    if (!(dt > 0 && dt <= 1e9) || steps < 1) throw Error("field.step", "a step takes more than 0 and at most 1e9 s, and there is at least one");
    if (!(start >= -273.15 && start <= 1e5)) throw Error("field.temperature", "the first temperature is out of range");
    for (std::size_t i = 0; i < problem.material.size(); ++i)
        if (const unsigned m = problem.material[i]; m && m <= problem.solids.size() && !(problem.solids[m - 1].capacity > 0)) throw Error("field.material", "steps in time need the heat capacity of every material");
    System system(problem, options);
    system.prepare(dt);
    HeatResult out;
    std::vector<double> t = system.start(start), source(problem.grid.cells(), 0.0), before;
    double flowed = 0.0;
    for (std::uint32_t k = 0; k < steps; ++k) {
        before = t;
        const double in = system.heat(t, source, out); // leakage as of the start of the step
        ++out.rounds;
        const bool solved = system.solve(t, source, &before, out);
        const auto [net, all] = system.leaving(t);
        const double kept = system.stored(t, before);
        out.in += in * dt;
        out.out += net * dt;
        out.stored += kept * dt;
        flowed += std::max({in, all, std::fabs(kept)}) * dt;
        if (!solved) break;
        system.measure(t, out);
        if (system.leaks() && std::any_of(out.partMean.begin(), out.partMean.end(), [&](double x) { return !(x <= options.ceiling); })) {
            out.status = HeatStatus::Runaway;
            break;
        }
    }
    settle(out, flowed, options);
    system.finish(t);
    out.temperature = std::move(t);
    return out;
}

} // namespace chora::field
