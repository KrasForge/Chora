#include "chora/dynamics/sweep.h"
#include "check.h"

using namespace chora;
using namespace chora::dynamics;

namespace {
std::shared_ptr<const Model> of(const std::string& shocks, const std::string& take, const std::string& parameters = "") {
    return parseModel(R"({"schema":"chora.model-v2","name":"t","dt":1,"ticks":100,"variables":{"x":{"initial":0}},"parameters":{)" + parameters + R"(},"shocks":{)" + shocks +
                      R"(},"policies":[{"name":"add","set":{"x":")" + take + R"("}}],"invariants":[{"name":"cap","value":"x","max":9.5}]})");
}
bool prevents(const Finding& f, const std::string& n) {
    for (const Trial& t : f.single)
        if (t.held[0] == n) return t.prevents;
    return false;
}
} // namespace

int main() {
    const std::string noise = R"("noise":{"kind":"ornstein_uhlenbeck","mean":0,"reversion":1,"volatility":0.01})";
    // One cause among three.
    const auto one = of(noise + R"(,"hit":{"kind":"impulse","at":60,"length":5,"size":2.5},"idle":{"kind":"impulse","at":61,"size":0.1})", "x + hit + idle + 0*noise");
    const Finding f = explain(one, {}, 40);
    CHECK(f.breach.where == "cap" && f.breach.tick == 63 && f.windowStart == 23);
    CHECK(prevents(f, "hit") && !prevents(f, "idle") && !prevents(f, "noise") && f.several.empty());
    CHECK(f.neededShocks == std::vector<std::string>{"hit"} && f.firstNeeded == 60 && f.lastNeeded == 63 && f.minimalTick == 63);
    // Only both together matter: neither alone is a cause, and that is said.
    const auto pair = of(noise + R"(,"a":{"kind":"impulse","at":50,"size":10},"b":{"kind":"impulse","at":52,"size":10})", "x + a + b + 0*noise");
    const Finding g = explain(pair, {}, 20);
    CHECK(!prevents(g, "a") && !prevents(g, "b") && g.several.size() == 1 && g.several[0].held == (std::vector<std::string>{"a", "b"}));
    CHECK(g.neededShocks.size() == 1 && g.firstNeeded == g.lastNeeded);
    // No shock is to blame, but a parameter is.
    const auto steady = of(noise, "x + k + 0*noise", R"("k":{"value":0.5,"safe":0.01})");
    const Finding h = explain(steady, {}, 200);
    CHECK(!prevents(h, "noise") && prevents(h, "k") && h.neededShocks.empty() && h.minimalTick == 20);
    // Nothing prevents it.
    const Finding n = explain(of(noise, "x + 0.5 + 0*noise"), {}, 10);
    CHECK(!prevents(n, "noise") && n.several.empty());
    CHECK(rejection([&] { explain(of(noise, "0*noise"), {}, 10); }) == "sweep.no_breach");

    // Threads change nothing.
    SweepSpec spec{100, 50, {{"k", {0.05, 0.09, 0.2}}}, 1};
    const auto units = of(R"("j":{"kind":"poisson","rate":"0.02[1/s]","size":1})", "x + k + j", R"("k":{"value":0,"safe":0})");
    const SweepResult a = sweep(units, spec);
    spec.threads = 3;
    const SweepResult b = sweep(units, spec);
    CHECK(a.sha256 == b.sha256 && a.runs.size() == 150 && a.runs[149].seed == 149 && a.runs[149].cell == 2);
    int broken = 0;
    for (const Trajectory& t : a.runs) broken += t.outcome.status == Status::Breach;
    CHECK(broken > 50 && broken < 150 && a.runs[149].margins[0] < 0);
    spec.grid = {{"k", {}}};
    CHECK(rejection([&] { sweep(units, spec); }) == "sweep.grid");
    CHECK(rejection([&] { parallel(100, 3, [](std::size_t i) { if (i == 50) throw Error("x", "y"); }); }) == "x");
    return finish("sweep");
}
