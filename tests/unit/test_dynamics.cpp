#include "chora/dynamics/simulator.h"
#include "check.h"

#include <cmath>

using namespace chora;
using namespace chora::dynamics;

namespace {

std::string model(const std::string& rest, const std::string& run = R"("dt":0.1,"ticks":100)") { return R"({"schema":"chora.model-v2","name":"t","time_unit":"s","units":["usd","eth"],)" + run + "," + rest + "}"; }
Simulator simulator(const std::string& json, std::uint64_t seed = 1, std::vector<Clamp> clamps = {}) {
    Options o;
    o.seed = seed;
    o.clamps = std::move(clamps);
    return Simulator(parseModel(json), o);
}
Outcome run(Simulator& s) {
    while (!s.finished()) s.step();
    return s.outcome();
}
std::string refused(const std::string& json) { return rejection([&] { parseModel(json); }); }

// Error in position and speed at t = 2 of the oscillator x'' = -x, x(0) = 1, with n steps.
double oscillator(const char* integrator, int n) {
    Simulator s = simulator(model(R"("integrator":")" + std::string(integrator) + R"(","variables":{"x":{"initial":1,"rate":"p/1[s]"},"p":{"initial":0,"rate":"-x/1[s]","momentum":true}})",
                                  "\"dt\":" + std::to_string(2.0 / n) + ",\"ticks\":" + std::to_string(n)));
    CHECK(run(s).status == Status::Ok);
    return std::hypot(s.value("x") - std::cos(2.0), s.value("p") + std::sin(2.0));
}

void convergence() {
    for (const auto& [name, order, n] : {std::tuple{"rk4", 4.0, 20}, {"dopri5", 5.0, 10}, {"symplectic_euler", 1.0, 200}}) {
        const double got = std::log2(oscillator(name, n) / oscillator(name, 2 * n));
        std::printf("%s: order %.2f\n", name, got);
        CHECK(std::fabs(got - order) < 0.35);
    }
    // Symplectic Euler keeps the energy of an oscillator bounded over a long time.
    Simulator s = simulator(model(R"("integrator":"symplectic_euler","variables":{"x":{"initial":1,"rate":"p/1[s]"},"p":{"initial":0,"rate":"-x/1[s]","momentum":true}})", R"("dt":0.1,"ticks":100000)"));
    double most = 0;
    while (!s.finished()) {
        s.step();
        most = std::max(most, std::fabs(0.5 * (s.state()[0] * s.state()[0] + s.state()[8] * s.state()[8]) - 0.5));
    }
    CHECK(most < 0.03);
    // Substeps are part of a tick: 10 ticks of 4 substeps are as good as 40 ticks.
    Simulator a = simulator(model(R"("substeps":4,"variables":{"x":{"initial":1,"rate":"-x/1[s]"}})", R"("dt":0.4,"ticks":10)"));
    Simulator b = simulator(model(R"("variables":{"x":{"initial":1,"rate":"-x/1[s]"}})", R"("dt":0.1,"ticks":40)"));
    run(a);
    run(b);
    CHECK(std::fabs(a.value("x") - b.value("x")) < 1e-14);
}

std::string tanks(const std::string& extra) {
    return model(R"("stocks":{"a":{"unit":"usd","initial":1000},"b":{"unit":"usd","initial":0}},
        "flows":{"in":{"from":"outside","to":"a","rate":"3[usd/s]"},"ab":{"from":"a","to":"b","rate":"0.2[1/s]*a")" + extra + R"(},"out":{"from":"b","to":"outside","rate":"b*0.1[1/s]"}},
        "ledgers":{"money":{"stocks":["a","b"],"tolerance":1e-9}})");
}

void conservation() {
    Simulator s = simulator(tanks(""));
    CHECK(run(s).status == Status::Ok && s.tick() == 100);
    // The sabotage: 0.01% of the flow vanishes, and nothing in the model says so.
    Simulator leak = simulator(tanks(R"(,"yield":0.9999)"));
    const Outcome o = run(leak);
    CHECK(o.status == Status::NumericalInstability && o.reason == "CONSERVATION_RESIDUAL_EXCEEDED" && o.where == "money" && o.tick == 1);
    CHECK(o.measured < 0);
    CHECK(leak.step().tick == 1); // it stays where it stopped
    CHECK(simulator(model(R"("stocks":{"a":{"unit":"usd","initial":1}})")).warnings()[0].code == "NO_LEDGER");
}

void stiffness() {
    const std::string stiff = R"("variables":{"x":{"initial":1,"rate":"-1000[1/s]*(x-cos(time/1[s])) "}})";
    Simulator s = simulator(model(stiff, R"("dt":0.01,"ticks":1000)"));
    const auto w = s.warnings();
    CHECK(w.size() == 1 && w[0].code == "STEP_TOO_LARGE" && std::fabs(w[0].value - 10 / 2.785) < 0.01);
    const Outcome o = run(s);
    CHECK(o.status == Status::NumericalInstability && o.reason == "STEP_TOO_LARGE" && o.tick < 1000);
    Simulator fine = simulator(model(stiff, R"("dt":0.002,"ticks":5000)"));
    CHECK(fine.warnings().empty() && run(fine).status == Status::Ok && std::fabs(fine.value("x") - std::cos(10.0)) < 0.002);

    // Growth to infinity is caught at its tick, with a small step too, and a NaN in a comparison is not lost.
    Simulator blow = simulator(model(R"("variables":{"x":{"initial":1,"rate":"x*x/1[s]"}})", R"("dt":0.01,"ticks":1000)"));
    const Outcome b = run(blow);
    CHECK(b.reason == "NOT_FINITE" && b.where == "x" && b.tick > 100 && b.tick < 120);
    Simulator nan = simulator(model(R"("variables":{"x":{"initial":0,"rate":"0"}},"invariants":[{"name":"v","value":"max(0, log(x-1)) ","min":-1}])"));
    CHECK(nan.outcome().reason == "NOT_FINITE" && nan.outcome().tick == 0);
    // Dormand-Prince measures its own error.
    Simulator coarse = simulator(model(R"("integrator":"dopri5","error_tolerance":1e-6,"variables":{"x":{"initial":1,"rate":"-20[1/s]*x"}})"));
    CHECK(coarse.step().reason == "STEP_TOO_LARGE" && coarse.outcome().where == "error of one step");
}

void moments() {
    // Many independent entities, compared with theory within five standard errors.
    constexpr double n = 40000, T = 2.0;
    const std::string shocks = R"("pools":{"p":{"count":40000}},"variables":{"x":{"initial":0},"jumps":{"pool":"p","initial":0},"hits":{"pool":"p","initial":0}},"shocks":{
        "g":{"kind":"gbm","pool":"p","initial":1,"drift":"0.1[1/s]","volatility":"0.3[s^-0.5]"},
        "o":{"kind":"ornstein_uhlenbeck","pool":"p","mean":5,"reversion":"2[1/s]","volatility":"0.6[s^-0.5]"},
        "j":{"kind":"poisson","pool":"p","rate":"3[1/s]","size":2,"spread":0.5},
        "h":{"kind":"hawkes","pool":"p","rate":"1[1/s]","excitation":"1[1/s]","decay":"2[1/s]","size":1}},
        "policies":[{"name":"count","pool":"p","set":{"jumps":"jumps+j","hits":"hits+h"}}])";
    Simulator s = simulator(model(shocks, R"("dt":0.05,"ticks":40)"));
    CHECK(run(s).status == Status::Ok);
    struct Moments {
        double mean = 0, variance = 0;
    };
    const auto of = [&](const char* q) {
        Moments m;
        std::vector<double> v;
        for (std::uint32_t i = 0; i < n; ++i) v.push_back(s.value(q, i));
        for (double a : v) m.mean += a / n;
        for (double a : v) m.variance += (a - m.mean) * (a - m.mean) / n;
        return m;
    };
    const auto near = [&](const char* what, double got, double want, double error) {
        std::printf("%s: %.4f, theory %.4f\n", what, got, want);
        return std::fabs(got - want) < 5 * error;
    };
    const Moments g = of("g"), o = of("o"), j = of("jumps"), h = of("hits");
    const double gv = std::exp(0.2 * T) * (std::exp(0.09 * T) - 1);
    CHECK(near("gbm mean", g.mean, std::exp(0.1 * T), std::sqrt(gv / n)));
    CHECK(near("gbm variance", g.variance, gv, gv * 0.02));
    const double ov = 0.36 / 4 * (1 - std::exp(-4 * T));
    CHECK(near("ou mean", o.mean, 5, std::sqrt(ov / n)) && near("ou variance", o.variance, ov, ov * std::sqrt(2 / n)));
    CHECK(near("poisson mean", j.mean, 2 * 3 * T, std::sqrt(j.variance / n)) && near("poisson variance", j.variance, 3 * T * (4 + 0.25), j.variance * 0.01));
    // Mean number of arrivals, with the intensity held constant within a tick: the recursion of the scheme.
    double excess = 0, expected = 0;
    for (int k = 0; k < 40; ++k) {
        const double arrivals = (1 + excess) * 0.05;
        expected += arrivals;
        excess = excess * std::exp(-0.1) + arrivals;
    }
    CHECK(near("hawkes mean", h.mean, expected, std::sqrt(h.variance / n)));
    CHECK(h.variance > 1.3 * h.mean); // arrivals cluster; for Poisson the two are equal
}

void policies() {
    const std::string market = R"("pools":{"trader":{"count":3}},"parameters":{"fee":{"value":0.003,"safe":0}},
        "stocks":{"eth":{"unit":"eth","initial":100},"usd":{"unit":"usd","initial":200000},"wallet":{"pool":"trader","unit":"usd","initial":"1000[usd]*(i+1) "},"bag":{"pool":"trader","unit":"eth","initial":0}},
        "policies":[{"name":"buy","pool":"trader","every":5,"offset":5,"when":"wallet > 1500[usd]","transfers":[
            {"from":"wallet","to":"usd","amount":"0.5*wallet"},{"from":"eth","to":"bag","amount":"amm_out(0.5*wallet, usd, eth, fee) "}]}],
        "ledgers":{"dollars":{"stocks":["usd","wallet"]},"ether":{"stocks":["eth","bag"]}})";
    Simulator s = simulator(model(market, R"("dt":1,"ticks":5)"));
    for (int i = 0; i < 4; ++i) s.step();
    CHECK(s.value("wallet", 2) == 3000);
    CHECK(run(s).status == Status::Ok && s.value("wallet", 0) == 1000 && s.value("wallet", 1) == 1000 && s.value("wallet", 2) == 1500);
    const double first = 100 * 997.0 / 200997.0;
    CHECK(std::fabs(s.value("bag", 1) - first) < 1e-12);
    CHECK(std::fabs(s.value("bag", 2) - (100 - first) * 1495.5 / 202495.5) < 1e-12); // the second trader sees the first one's trade
    CHECK(simulator(model(market), 1, {{"fee"}}).state().size() > 0);

    const auto one = [](const std::string& amount) {
        Simulator x = simulator(model(R"("stocks":{"a":{"unit":"usd","initial":5}},"policies":[{"name":"pay","transfers":[{"from":"a","to":"outside","amount":")" + amount + R"("}]}])"));
        return x.step().reason;
    };
    CHECK(one("6[usd]") == "OVERDRAFT" && one("-1[usd]") == "NEGATIVE_TRANSFER" && one("5[usd]").empty());

    CHECK(std::fabs(dutchPrice(100, 60, 5, 20) - 90) < 1e-12 && dutchPrice(100, 60, 50, 20) == 60 && dutchPrice(100, 60, -1, 20) == 100);
    Simulator f = simulator(model(R"("variables":{"x":{"initial":3}},"formulas":{"h":{"is":"health(10[eth], 100[usd/eth], 0.8, 400[usd]) "},"b":{"unit":"s","is":"backoff(x, 2[s], 10[s]) "},"c":{"is":"if(x > 2 and not x > 5, clamp(x, 0, 2.5), 0) "}})"));
    CHECK(f.value("h") == 2 && f.value("b") == 10 && f.value("c") == 2.5);
}

void shocksAtRest() {
    const std::string j = model(R"("variables":{"x":{"initial":0}},"shocks":{"calm":{"kind":"ornstein_uhlenbeck","mean":1,"reversion":"1[1/s]","volatility":"1[s^-0.5]"},"hit":{"kind":"impulse","at":10,"length":3,"size":-5}},
        "policies":[{"name":"take","set":{"x":"x+hit"}}],"invariants":[{"name":"floor","value":"x","min":-12}])");
    Simulator s = simulator(j);
    const Outcome o = run(s);
    CHECK(o.status == Status::Breach && o.where == "floor" && o.tick == 12 && o.measured == -15 && o.limit == -12 && s.margin(0) == -3);
    Simulator rest = simulator(j, 1, {{"hit"}, {"calm"}});
    CHECK(run(rest).status == Status::Ok && rest.value("calm") == 1 && rest.value("x") == 0);
    Simulator some = simulator(j, 1, {{"hit", 12, 12}});
    CHECK(run(some).status == Status::Ok && some.value("x") == -10);
    // A different seed gives other noise, the same one the same bits; resuming midway changes nothing.
    Simulator a = simulator(j, 7), b = simulator(j, 7), c = simulator(j, 8);
    for (int i = 0; i < 5; ++i) a.step(), b.step(), c.step();
    CHECK(stateSha256(a.state()) == stateSha256(b.state()) && stateSha256(a.state()) != stateSha256(c.state()));
    c = simulator(j, 7);
    c.resume(a.state(), 5);
    a.step(), c.step();
    CHECK(stateSha256(a.state()) == stateSha256(c.state()));
}

void refusals() {
    const auto formula = [](const std::string& f, const std::string& unit = "") { return refused(model(R"("variables":{"x":{"unit":"usd","initial":1},"y":{"unit":"eth","initial":1}},"formulas":{"f":{"unit":")" + unit + R"(","is":")" + f + R"("}})")); };
    CHECK(formula("x + y") == "model.unit" && formula("x * y") == "model.unit" && formula("x / y", "usd/eth").empty() && formula("exp(x)") == "model.unit");
    CHECK(formula("sqrt(x*x)", "usd").empty() && formula("x^2 / x", "usd").empty() && formula("max(0, x)", "usd").empty() && formula("max(1, x)", "usd") == "model.unit");
    CHECK(formula("z") == "model.name" && formula("system(1)") == "model.name" && formula("f") == "model.cycle");
    CHECK(formula("1 +") == "model.formula" && formula("1 2") == "model.formula" && formula("0x10") == "model.formula" && formula("x > y") == "model.unit" && formula("1e999") == "model.formula");
    CHECK(formula(std::string(200, '(') + "1") == "model.formula" && formula("normal()") == "model.formula");
    CHECK(refused("{") == "model.invalid" && refused(model(R"("stokcs":{})")) == "model.invalid" && refused(model(R"("stocks":{"dt":{"initial":1}})")) == "model.name");
    CHECK(refused(model(R"("pools":{"p":{"count":2}},"variables":{"v":{"pool":"p","initial":1},"w":{"initial":1,"rate":"v/1[s]"}})")) == "model.formula");
    CHECK(refused(model(R"("stocks":{"a":{"unit":"usd","initial":1},"b":{"unit":"eth","initial":1}},"flows":{"f":{"from":"a","to":"b","rate":"1[usd/s]"}})")) == "model.unit");
}

} // namespace

int main() {
    convergence();
    conservation();
    stiffness();
    moments();
    policies();
    shocksAtRest();
    refusals();
    return finish("dynamics");
}
