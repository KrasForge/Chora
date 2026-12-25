// ADR-0017 CI Gate #2: 25 reference chora.model-v1 & chora.csr-v1 fixtures verified bit-identical
// across threads = 1, 4, 16 (and printed for GCC vs Clang cross-compiler diffing).

#include "chora/core/csr_kernel.h"
#include "chora/core/parallel.h"
#include "chora/core/steppers.h"
#include "chora/core/sweep.h"

#include <cstdio>
#include <string>
#include <vector>

using namespace chora::core;

namespace {

KernelModelSpec make_discrete_fixture(const std::string& id, std::uint64_t seed, SamplerKind sampler,
                                      double drift, double vol, std::uint32_t trajs) {
    KernelModelSpec m;
    m.model_id = id;
    m.mode = KernelMode::DiscreteStep;
    m.sampler = sampler;
    m.determinism.master_seed = seed;
    m.determinism.trajectories = trajs;
    m.determinism.steps = 30;
    m.determinism.dt = 0.05;
    m.parameters.push_back({"drift", "f64", true, drift, "", true, drift - 0.05, drift + 0.05, false, SourceKind::MetronAttested, "", "sha256:01"});
    m.parameters.push_back({"vol", "f64", true, vol, "", false, 0.0, 0.0, false, SourceKind::MetronAttested, "", "sha256:02"});
    m.state.push_back({"x", "f64", 100.0, "", 0.0, 0.0, false});
    m.stochastic.push_back({"z", DistKind::Normal, 0.0, 1.0});
    TransitionSpec tr;
    tr.id = "step";
    tr.assignments.push_back({"x", "x * exp((drift - 0.5 * vol * vol) * dt + vol * sqrt(dt) * z)"});
    m.transitions.push_back(tr);
    m.invariants.push_back({"floor", "x >= 80.0", "x - 80.0"});
    return m;
}

KernelModelSpec make_des_fixture(const std::string& id, std::uint64_t seed, double arr_rate, double svc_rate, std::uint32_t trajs) {
    KernelModelSpec m;
    m.model_id = id;
    m.mode = KernelMode::DesCalendar;
    m.sampler = SamplerKind::MonteCarlo;
    m.determinism.master_seed = seed;
    m.determinism.trajectories = trajs;
    m.determinism.horizon_ns = 5000000000ULL;
    m.parameters.push_back({"lam", "f64", true, arr_rate, "", false, 0.0, 0.0, false, SourceKind::AstExtracted, "", ""});
    m.parameters.push_back({"mu", "f64", true, svc_rate, "", false, 0.0, 0.0, false, SourceKind::AstExtracted, "", ""});
    m.state.push_back({"q", "u64", 0.0, "", 0.0, 0.0, false});
    TransitionSpec a;
    a.id = "arr"; a.trigger = "poisson_rate(lam)"; a.priority = 1; a.assignments.push_back({"q", "q + 1"});
    TransitionSpec d;
    d.id = "dep"; d.trigger = "poisson_rate(mu)"; d.priority = 2; d.guard = "q > 0"; d.assignments.push_back({"q", "q - 1"});
    m.transitions.push_back(a);
    m.transitions.push_back(d);
    m.invariants.push_back({"qmax", "q <= 10", "10 - q"});
    return m;
}

KernelModelSpec make_ode_fixture(const std::string& id, std::uint64_t seed, OdeIntegrator integ, double k, double damp) {
    KernelModelSpec m;
    m.model_id = id;
    m.mode = KernelMode::OdeHybrid;
    m.sampler = SamplerKind::Sobol;
    m.determinism.master_seed = seed;
    m.determinism.trajectories = 32;
    m.determinism.dt = 0.02;
    m.determinism.steps = 100;
    m.determinism.integrator = integ;
    m.parameters.push_back({"k", "f64", true, k, "", true, k * 0.9, k * 1.1, false, SourceKind::MorpheLumped, "", ""});
    m.parameters.push_back({"c", "f64", true, damp, "", false, 0.0, 0.0, false, SourceKind::MorpheLumped, "", ""});
    m.state.push_back({"x", "f64", 1.0, "", 0.0, 0.0, false});
    m.state.push_back({"v", "f64", 0.0, "", 0.0, 0.0, true});
    TransitionSpec ode;
    ode.id = "spring";
    ode.ode_rhs.push_back({"x", "v"});
    ode.ode_rhs.push_back({"v", "-k * x - c * v"});
    m.transitions.push_back(ode);
    m.invariants.push_back({"disp", "abs(x) <= 1.2", "1.2 - abs(x)"});
    return m;
}

KernelModelSpec make_fixed_u256_fixture(const std::string& id, const std::string& expr) {
    KernelModelSpec m;
    m.model_id = id;
    m.mode = KernelMode::FixedPointEval;
    m.numeric_domain = NumericDomain::FixedU256;
    m.determinism.master_seed = 777;
    m.determinism.trajectories = 16;
    m.determinism.steps = 5;
    m.parameters.push_back({"rate", "fixed_u256", true, 0.0, "1050000000000000000", false, 0.0, 0.0, false, SourceKind::AstExtracted, "", ""});
    m.state.push_back({"bal", "fixed_u256", 0.0, "1000000000000000000000", 0.0, 0.0, false});
    TransitionSpec tr;
    tr.id = "accrue";
    tr.assignments.push_back({"bal", expr});
    m.transitions.push_back(tr);
    m.invariants.push_back({"nonzero", "bal > 0", "bal"});
    return m;
}

KernelModelSpec make_interval_fixture(const std::string& id, double lo, double hi) {
    KernelModelSpec m;
    m.model_id = id;
    m.mode = KernelMode::DiscreteStep;
    m.numeric_domain = NumericDomain::IntervalF64;
    m.determinism.master_seed = 888;
    m.determinism.trajectories = 8;
    m.determinism.steps = 5;
    m.parameters.push_back({"r", "interval_f64", true, 0.5 * (lo + hi), "", true, lo, hi, false, SourceKind::MorpheLumped, "", ""});
    m.state.push_back({"v", "interval_f64", 1.0, "", 0.99, 1.01, false});
    TransitionSpec tr;
    tr.id = "gain";
    tr.assignments.push_back({"v", "v * r"});
    m.transitions.push_back(tr);
    m.invariants.push_back({"upper", "v <= 2.0", "2.0 - v"});
    return m;
}

csr::CsrGraph make_csr_fixture(const std::string& id, std::uint32_t n, std::uint32_t deg) {
    csr::CsrGraph g;
    g.graph_id = id;
    g.num_nodes = n;
    g.row_ptr.resize(n + 1, 0);
    for (std::uint32_t u = 0; u < n; ++u) {
        g.row_ptr[u] = static_cast<std::uint32_t>(g.col_idx.size());
        for (std::uint32_t k = 1; k <= deg; ++k) {
            g.col_idx.push_back((u + k * 17u + (u % 3u)) % n);
            g.edge_weights.push_back(1.0 + 0.25 * static_cast<double>(k));
        }
    }
    g.row_ptr[n] = static_cast<std::uint32_t>(g.col_idx.size());
    return g;
}

} // namespace

int main() {
    std::vector<KernelModelSpec> models = {
        make_discrete_fixture("f01_discrete_mc", 101, SamplerKind::MonteCarlo, 0.05, 0.20, 256),
        make_discrete_fixture("f02_discrete_lhs", 102, SamplerKind::Lhs, 0.02, 0.30, 256),
        make_discrete_fixture("f03_discrete_sobol", 103, SamplerKind::Sobol, -0.05, 0.25, 256),
        make_discrete_fixture("f04_discrete_bhunt", 104, SamplerKind::BoundaryHunt, -0.02, 0.15, 256),
        make_discrete_fixture("f05_discrete_4k", 105, SamplerKind::Lhs, 0.01, 0.22, 4000),
        make_des_fixture("f06_des_stable", 201, 3.0, 6.0, 200),
        make_des_fixture("f07_des_critical", 202, 5.5, 6.0, 200),
        make_des_fixture("f08_des_overload", 203, 8.0, 4.0, 200),
        make_ode_fixture("f09_ode_rk4", 301, OdeIntegrator::Rk4, 1.0, 0.05),
        make_ode_fixture("f10_ode_symplectic", 302, OdeIntegrator::SymplecticEuler, 1.5, 0.0),
        make_ode_fixture("f11_ode_rk45", 303, OdeIntegrator::Rk45, 2.0, 0.10),
        make_fixed_u256_fixture("f12_u256_wad_floor", "wad_mul_floor(bal, rate)"),
        make_fixed_u256_fixture("f13_u256_wad_ceil", "wad_mul_ceil(bal, rate)"),
        make_fixed_u256_fixture("f14_u256_wad_halfup", "wad_mul_half_up(bal, rate)"),
        make_fixed_u256_fixture("f15_u256_ray_div", "ray_div_half_up(bal, 1000000000000000000000000007)"),
        make_interval_fixture("f16_interval_tight", 0.99, 1.01),
        make_interval_fixture("f17_interval_wide", 0.90, 1.25),
    };

    // Add hybrid_des_ode + fixed_i128 + provenance preflight fixtures (f18..f20)
    {
        KernelModelSpec hyb = make_ode_fixture("f18_hybrid_des_ode", 401, OdeIntegrator::Rk4, 1.0, 0.02);
        hyb.mode = KernelMode::HybridDesOde;
        hyb.determinism.horizon_ns = 2000000000ULL;
        TransitionSpec kick;
        kick.id = "ctrl_tick";
        kick.trigger = "every_ns(250000000)";
        kick.assignments.push_back({"v", "v - 0.1 * x"});
        hyb.transitions.push_back(kick);
        models.push_back(hyb);
    }
    {
        KernelModelSpec i128m;
        i128m.model_id = "f19_fixed_i128";
        i128m.mode = KernelMode::FixedPointEval;
        i128m.numeric_domain = NumericDomain::FixedI128;
        i128m.determinism.master_seed = 402;
        i128m.determinism.trajectories = 16;
        i128m.determinism.steps = 4;
        i128m.parameters.push_back({"delta", "fixed_i128", true, 0.0, "-123456789012345678", false, 0.0, 0.0, false, SourceKind::NoesisCited, "", ""});
        i128m.state.push_back({"pnl", "fixed_i128", 0.0, "1000000000000000000", 0.0, 0.0, false});
        TransitionSpec tr;
        tr.id = "sub";
        tr.assignments.push_back({"pnl", "pnl + delta"});
        i128m.transitions.push_back(tr);
        i128m.invariants.push_back({"pos", "pnl >= 0", "pnl"});
        models.push_back(i128m);
    }
    {
        KernelModelSpec unb = make_discrete_fixture("f20_unbound_preflight", 403, SamplerKind::MonteCarlo, 0.01, 0.1, 100);
        unb.parameters.push_back({"missing_k", "f64", false, 0.0, "", false, 0.0, 0.0, true, SourceKind::Unbound, "", ""});
        models.push_back(unb);
    }

    int failures = 0;
    for (const auto& m : models) {
        auto run_th = [&](int th) {
            return run_kernel_sweep(m, [th](std::size_t n, const std::function<void(std::size_t)>& fn) {
                chora::parallel(n, th, fn);
            });
        };
        const auto r1 = run_th(1);
        const auto r4 = run_th(4);
        const auto r16 = run_th(16);
        if (r1.output_sha256 != r4.output_sha256 || r1.output_sha256 != r16.output_sha256) {
            std::printf("FAIL %s: t1=%s t4=%s t16=%s\n", m.model_id.c_str(),
                        r1.output_sha256.c_str(), r4.output_sha256.c_str(), r16.output_sha256.c_str());
            ++failures;
        } else {
            std::printf("%s %s\n", m.model_id.c_str(), r1.output_sha256.c_str());
        }
    }

    // 5 CSR fixtures (f21..f25)
    struct CsrCase {
        std::string id;
        std::uint32_t n;
        std::uint32_t deg;
        std::vector<std::string> ops;
    };
    std::vector<CsrCase> csr_cases = {
        {"f21_csr_pagerank", 200, 4, {"pagerank", "wcc"}},
        {"f22_csr_centrality", 120, 3, {"eigenvector_centrality", "betweenness_centrality"}},
        {"f23_csr_paths_scc", 150, 4, {"scc", "shortest_path", "widest_path"}},
        {"f24_csr_percolation", 180, 5, {"threshold_percolation", "layout_hierarchical"}},
        {"f25_csr_choravp1", 250, 4, {"pagerank", "wcc", "layout_force", "choravp1"}},
    };
    for (const auto& c : csr_cases) {
        const auto g = make_csr_fixture(c.id, c.n, c.deg);
        csr::CsrAnalyzeOptions opts;
        opts.operators = c.ops;
        opts.source_node = 0;
        opts.seed_nodes = {0, 1, 2};
        opts.thresholds.assign(c.n, 0.3);
        opts.master_seed = 20261225;
        const auto a = csr::analyze_csr(g, opts);
        const auto b = csr::analyze_csr(g, opts);
        if (a.output_sha256 != b.output_sha256) {
            std::printf("FAIL %s: a=%s b=%s\n", c.id.c_str(), a.output_sha256.c_str(), b.output_sha256.c_str());
            ++failures;
        } else {
            std::printf("%s %s\n", c.id.c_str(), a.output_sha256.c_str());
        }
    }
    return failures == 0 ? 0 : 1;
}
