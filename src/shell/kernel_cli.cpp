#include "shell/kernel_cli.h"

#include "chora/core/csr_kernel.h"
#include "chora/core/parallel.h"
#include "chora/core/provenance.h"
#include "chora/core/sha256.h"
#include "chora/core/steppers.h"
#include "chora/core/sweep.h"

#include "MiniJson.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#if defined(__linux__)
#include <unistd.h>
#endif

namespace chora::shell {

namespace {

using Json = IKore::charta_internal::JsonValue;

std::string read_text_source(const std::string& path) {
    if (path == "-") {
        std::ostringstream oss;
        char buf[8192];
        while (const std::size_t n = std::fread(buf, 1, sizeof(buf), stdin)) {
            oss.write(buf, static_cast<std::streamsize>(n));
        }
        return oss.str();
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) throw chora::Error("io.read", "cannot open file: " + path);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void write_bytes_file(const std::string& path, const void* data, std::size_t size) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) throw chora::Error("io.write", "cannot write file: " + path);
    if (size > 0) ofs.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
}

std::string trim(const std::string& s) {
    std::size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    std::size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::string fmt_double(double v) {
    if (!std::isfinite(v)) return "null";
    if (v == 0.0) return "0";
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.17g", v);
    return std::string(buf);
}

std::string json_str(const std::string& s) {
    return "\"" + IKore::charta_internal::escapeJson(s) + "\"";
}

// Parse "x' = x + 1; y' = y - 1" into AssignmentSpec list.
void parse_expr_assignments(const std::string& raw, std::vector<chora::core::AssignmentSpec>& out) {
    std::size_t start = 0;
    while (start < raw.size()) {
        std::size_t semi = raw.find(';', start);
        if (semi == std::string::npos) semi = raw.size();
        std::string stmt = trim(raw.substr(start, semi - start));
        start = semi + 1;
        if (stmt.empty()) continue;
        // Find single '=' (not '==', '!=', '<=', '>=')
        std::size_t eq = std::string::npos;
        for (std::size_t i = 0; i < stmt.size(); ++i) {
            if (stmt[i] == '=') {
                const bool prev_op = (i > 0 && (stmt[i - 1] == '=' || stmt[i - 1] == '!' || stmt[i - 1] == '<' || stmt[i - 1] == '>'));
                const bool next_eq = (i + 1 < stmt.size() && stmt[i + 1] == '=');
                if (!prev_op && !next_eq) {
                    eq = i;
                    break;
                }
            }
        }
        if (eq == std::string::npos) throw chora::Error("model.transition", "expected assignment 'var' = expr': " + stmt);
        std::string lhs = trim(stmt.substr(0, eq));
        std::string rhs = trim(stmt.substr(eq + 1));
        if (!lhs.empty() && lhs.back() == '\'') lhs.pop_back();
        lhs = trim(lhs);
        if (lhs.empty() || rhs.empty()) throw chora::Error("model.transition", "empty assignment side: " + stmt);
        out.push_back({lhs, rhs});
    }
}

chora::core::KernelMode parse_mode(const std::string& s) {
    if (s == "discrete_step") return chora::core::KernelMode::DiscreteStep;
    if (s == "des_calendar") return chora::core::KernelMode::DesCalendar;
    if (s == "ode_hybrid") return chora::core::KernelMode::OdeHybrid;
    if (s == "hybrid_des_ode") return chora::core::KernelMode::HybridDesOde;
    if (s == "fixed_point_eval") return chora::core::KernelMode::FixedPointEval;
    throw chora::Error("model.mode", "unknown kernel mode: " + s);
}

chora::core::SamplerKind parse_sampler(const std::string& s) {
    if (s.empty() || s == "monte_carlo") return chora::core::SamplerKind::MonteCarlo;
    if (s == "lhs") return chora::core::SamplerKind::Lhs;
    if (s == "sobol") return chora::core::SamplerKind::Sobol;
    if (s == "boundary_hunt") return chora::core::SamplerKind::BoundaryHunt;
    throw chora::Error("model.sampler", "unknown sampler: " + s);
}

chora::core::NumericDomain parse_domain(const std::string& s) {
    if (s.empty() || s == "f64") return chora::core::NumericDomain::F64;
    if (s == "fixed_i128") return chora::core::NumericDomain::FixedI128;
    if (s == "fixed_u256") return chora::core::NumericDomain::FixedU256;
    if (s == "interval_f64") return chora::core::NumericDomain::IntervalF64;
    throw chora::Error("model.domain", "unknown numeric_domain: " + s);
}

chora::core::OdeIntegrator parse_integrator(const std::string& s) {
    if (s.empty() || s == "rk4") return chora::core::OdeIntegrator::Rk4;
    if (s == "symplectic_euler") return chora::core::OdeIntegrator::SymplecticEuler;
    if (s == "rk45") return chora::core::OdeIntegrator::Rk45;
    throw chora::Error("model.integrator", "unknown integrator: " + s);
}

chora::core::DistKind parse_dist(const std::string& s) {
    if (s == "uniform") return chora::core::DistKind::Uniform;
    if (s == "normal") return chora::core::DistKind::Normal;
    if (s == "lognormal") return chora::core::DistKind::Lognormal;
    if (s == "exponential") return chora::core::DistKind::Exponential;
    if (s == "poisson") return chora::core::DistKind::Poisson;
    throw chora::Error("model.stochastic", "unknown distribution: " + s);
}

chora::core::KernelModelSpec parse_model_json(const std::string& text) {
    Json root;
    if (!IKore::charta_internal::parseJson(text, root) || !root.isObj()) {
        throw chora::Error("model.json", "invalid JSON object for chora.model-v1");
    }
    if (root.has("schema") && root.at("schema").asStr() != "chora.model-v1") {
        throw chora::Error("model.schema", "expected schema == chora.model-v1");
    }
    chora::core::KernelModelSpec spec;
    spec.model_id = root.at("model_id").asStr();
    spec.mode = parse_mode(root.has("mode") ? root.at("mode").asStr() : "discrete_step");
    spec.sampler = parse_sampler(root.has("sampler") ? root.at("sampler").asStr() : "monte_carlo");
    spec.numeric_domain = parse_domain(root.has("numeric_domain") ? root.at("numeric_domain").asStr() : "f64");

    if (root.has("determinism") && root.at("determinism").isObj()) {
        const Json& d = root.at("determinism");
        if (d.has("master_seed")) spec.determinism.master_seed = static_cast<std::uint64_t>(d.at("master_seed").asNumber());
        if (d.has("trajectories")) spec.determinism.trajectories = static_cast<std::uint32_t>(d.at("trajectories").asNumber());
        if (d.has("horizon_ns")) spec.determinism.horizon_ns = static_cast<std::uint64_t>(d.at("horizon_ns").asNumber());
        if (d.has("steps")) spec.determinism.steps = static_cast<std::uint32_t>(d.at("steps").asNumber());
        if (d.has("dt")) spec.determinism.dt = d.at("dt").asNumber();
        if (d.has("integrator")) spec.determinism.integrator = parse_integrator(d.at("integrator").asStr());
        if (d.has("rtol")) spec.determinism.rtol = d.at("rtol").asNumber();
        if (d.has("atol")) spec.determinism.atol = d.at("atol").asNumber();
        if (d.has("max_events")) spec.determinism.max_events = static_cast<std::uint32_t>(d.at("max_events").asNumber());
        if (d.has("threads")) spec.determinism.threads = static_cast<std::uint32_t>(d.at("threads").asNumber());
    }

    if (root.has("provenance_policy") && root.at("provenance_policy").isObj()) {
        const Json& pp = root.at("provenance_policy");
        if (pp.has("allow_caller_assumed")) spec.provenance_policy.allow_caller_assumed = pp.at("allow_caller_assumed").boolean;
        if (pp.has("halt_on_unbound")) spec.provenance_policy.halt_on_unbound = pp.at("halt_on_unbound").boolean;
    }

    if (root.has("parameters") && root.at("parameters").isObj()) {
        for (const auto& [k, v] : root.at("parameters").obj) {
            if (!v.isObj()) throw chora::Error("model.parameters", "parameter must be an object: " + k);
            chora::core::ParameterSpec p;
            p.key = k;
            p.type = v.has("type") ? v.at("type").asStr() : "f64";
            p.source_kind = chora::core::parse_source_kind(v.has("source_kind") ? v.at("source_kind").asStr() : "unbound");
            p.source_ref = v.has("source_ref") ? v.at("source_ref").asStr() : "";
            p.source_digest = v.has("source_digest") ? v.at("source_digest").asStr() : "";
            p.status_unbound = (v.has("status") && v.at("status").asStr() == "unbound");

            if (v.has("value") && v.at("value").type != Json::Type::Null) {
                const Json& val = v.at("value");
                p.has_value = true;
                if (val.isStr()) {
                    p.value_exact = val.asStr();
                    p.value_f64 = std::strtod(p.value_exact.c_str(), nullptr);
                } else if (val.isArr() && val.size() == 2) {
                    p.has_range = true;
                    p.range_lo = val[0].asNumber();
                    p.range_hi = val[1].asNumber();
                    p.value_f64 = 0.5 * (p.range_lo + p.range_hi);
                } else {
                    p.value_f64 = val.asNumber();
                }
            }
            if (v.has("range") && v.at("range").isArr() && v.at("range").size() == 2) {
                p.has_range = true;
                p.range_lo = v.at("range")[0].asNumber();
                p.range_hi = v.at("range")[1].asNumber();
                if (!p.has_value) {
                    p.has_value = true;
                    p.value_f64 = 0.5 * (p.range_lo + p.range_hi);
                }
            }
            spec.parameters.push_back(std::move(p));
        }
    }

    if (root.has("state") && root.at("state").isObj()) {
        for (const auto& [k, v] : root.at("state").obj) {
            chora::core::StateVarSpec sv;
            sv.name = k;
            sv.type = v.has("type") ? v.at("type").asStr() : "f64";
            sv.is_momentum = v.has("is_momentum") && v.at("is_momentum").boolean;
            if (v.has("init")) {
                const Json& init = v.at("init");
                if (init.isStr()) {
                    sv.init_exact = init.asStr();
                    sv.init_f64 = std::strtod(sv.init_exact.c_str(), nullptr);
                } else if (init.isArr() && init.size() == 2) {
                    sv.init_lo = init[0].asNumber();
                    sv.init_hi = init[1].asNumber();
                    sv.init_f64 = 0.5 * (sv.init_lo + sv.init_hi);
                } else {
                    sv.init_f64 = init.asNumber();
                }
            }
            spec.state.push_back(std::move(sv));
        }
    }

    if (root.has("stochastic") && root.at("stochastic").isObj()) {
        for (const auto& [k, v] : root.at("stochastic").obj) {
            chora::core::StochasticSpec st;
            st.name = k;
            st.dist = parse_dist(v.at("dist").asStr());
            if (st.dist == chora::core::DistKind::Uniform) {
                st.p1 = v.has("min") ? v.at("min").asNumber() : 0.0;
                st.p2 = v.has("max") ? v.at("max").asNumber() : 1.0;
            } else if (st.dist == chora::core::DistKind::Normal || st.dist == chora::core::DistKind::Lognormal) {
                st.p1 = v.has("mu") ? v.at("mu").asNumber() : 0.0;
                st.p2 = v.has("sigma") ? v.at("sigma").asNumber() : 1.0;
            } else if (st.dist == chora::core::DistKind::Exponential) {
                st.p1 = v.has("rate") ? v.at("rate").asNumber() : 1.0;
            } else if (st.dist == chora::core::DistKind::Poisson) {
                st.p1 = v.has("mean") ? v.at("mean").asNumber() : 1.0;
            }
            spec.stochastic.push_back(std::move(st));
        }
    }

    if (root.has("transitions") && root.at("transitions").isArr()) {
        for (std::size_t i = 0; i < root.at("transitions").size(); ++i) {
            const Json& t = root.at("transitions")[i];
            chora::core::TransitionSpec tr;
            tr.id = t.has("id") ? t.at("id").asStr() : ("t_" + std::to_string(i));
            tr.trigger = t.has("trigger") ? t.at("trigger").asStr() : "";
            tr.guard = t.has("guard") ? t.at("guard").asStr() : "";
            tr.event_expr = t.has("event_expr") ? t.at("event_expr").asStr() : "";
            tr.priority = t.has("priority") ? static_cast<std::uint32_t>(t.at("priority").asNumber()) : 0u;
            if (t.has("expr")) {
                const Json& ex = t.at("expr");
                if (ex.isStr()) {
                    parse_expr_assignments(ex.asStr(), tr.assignments);
                } else if (ex.isArr()) {
                    for (std::size_t j = 0; j < ex.size(); ++j) parse_expr_assignments(ex[j].asStr(), tr.assignments);
                }
            }
            if (t.has("assignments") && t.at("assignments").isArr()) {
                for (std::size_t j = 0; j < t.at("assignments").size(); ++j) {
                    const Json& a = t.at("assignments")[j];
                    tr.assignments.push_back({a.at("target").asStr(), a.at("expr").asStr()});
                }
            }
            if (t.has("ode_rhs") && t.at("ode_rhs").isObj()) {
                for (const auto& [target, rhs_val] : t.at("ode_rhs").obj) {
                    tr.ode_rhs.push_back({target, rhs_val.asStr()});
                }
            }
            spec.transitions.push_back(std::move(tr));
        }
    }

    if (root.has("invariants") && root.at("invariants").isArr()) {
        for (std::size_t i = 0; i < root.at("invariants").size(); ++i) {
            const Json& inv = root.at("invariants")[i];
            chora::core::InvariantSpec is;
            is.id = inv.has("id") ? inv.at("id").asStr() : ("inv_" + std::to_string(i));
            is.expr = inv.has("expr") ? inv.at("expr").asStr() : "";
            is.margin_expr = inv.has("margin_expr") ? inv.at("margin_expr").asStr() : "";
            spec.invariants.push_back(std::move(is));
        }
    }

    return spec;
}

std::string serialize_witness(const chora::core::KernelModelSpec& spec,
                              const chora::core::SweepReceipt& receipt) {
    const auto& w = receipt.min_violating_witness;
    // Compute witness_sha256 deterministically
    chora::Sha256 wh;
    chora::core::sha256_update_str(wh, "chora.witness-v1:kernel_v1");
    chora::core::sha256_update_str(wh, receipt.model_id);
    chora::core::sha256_update_str(wh, receipt.model_sha256);
    chora::core::sha256_update_u64_le(wh, receipt.master_seed);
    chora::core::sha256_update_u64_le(wh, w.trajectory_id);
    chora::core::sha256_update_str(wh, w.violated_invariant_id);
    chora::core::sha256_update_f64_le(wh, w.min_margin);
    for (double p : w.parameter_point) chora::core::sha256_update_f64_le(wh, p);
    const std::string wsha = chora::hex(wh.finish());

    std::ostringstream oss;
    oss << "{";
    oss << "\"schema\":\"chora.witness-v1\",";
    oss << "\"domain\":\"kernel_v1\",";
    oss << "\"model_id\":" << json_str(receipt.model_id) << ",";
    oss << "\"model_sha256\":" << json_str(receipt.model_sha256) << ",";
    oss << "\"master_seed\":" << receipt.master_seed << ",";
    oss << "\"trajectory_id\":" << w.trajectory_id << ",";
    oss << "\"invariant_id\":" << json_str(w.violated_invariant_id) << ",";
    oss << "\"margin\":" << fmt_double(w.min_margin) << ",";
    oss << "\"violation_step_or_time_ns\":" << w.violation_step_or_time_ns << ",";
    oss << "\"parameter_point\":{";
    for (std::size_t i = 0; i < spec.parameters.size() && i < w.parameter_point.size(); ++i) {
        if (i > 0) oss << ",";
        oss << json_str(spec.parameters[i].key) << ":" << fmt_double(w.parameter_point[i]);
    }
    oss << "},\"ordered_events\":[";
    const std::size_t max_ev = std::min<std::size_t>(w.ordered_events.size(), 256);
    for (std::size_t i = 0; i < max_ev; ++i) {
        const auto& ev = w.ordered_events[i];
        if (i > 0) oss << ",";
        oss << "{\"step_or_time_ns\":" << ev.step_or_time_ns
            << ",\"priority\":" << ev.priority
            << ",\"event_id\":" << ev.event_id
            << ",\"transition_id\":" << json_str(ev.transition_id)
            << ",\"state_snapshot\":{";
        for (std::size_t s = 0; s < spec.state.size() && s < ev.state_snapshot.size(); ++s) {
            if (s > 0) oss << ",";
            oss << json_str(spec.state[s].name) << ":" << fmt_double(ev.state_snapshot[s]);
        }
        oss << "}}";
    }
    oss << "],\"witness_sha256\":" << json_str(wsha) << "}";
    return oss.str();
}

std::string serialize_receipt(const chora::core::KernelModelSpec& spec,
                              const chora::core::SweepReceipt& r,
                              const std::string& bin_sha) {
    std::ostringstream oss;
    oss << "{";
    oss << "\"schema\":\"chora.receipt-v1\",";
    oss << "\"status\":" << json_str(r.status) << ",";
    oss << "\"model_id\":" << json_str(r.model_id) << ",";
    oss << "\"chora_binary_sha256\":" << json_str(bin_sha) << ",";
    oss << "\"model_sha256\":" << json_str(r.model_sha256) << ",";
    oss << "\"input_provenance_merkle_root\":" << json_str(r.input_provenance_merkle_root) << ",";
    oss << "\"master_seed\":" << r.master_seed << ",";
    oss << "\"output_sha256\":" << json_str(r.output_sha256) << ",";
    oss << "\"trajectories_executed\":" << r.trajectories_executed << ",";
    oss << "\"violations_count\":" << r.violations_count << ",";
    oss << "\"exploratory_assumptions\":" << (r.exploratory_assumptions ? "true" : "false") << ",";

    oss << "\"missing_parameters\":[";
    for (std::size_t i = 0; i < r.missing_parameters.size(); ++i) {
        if (i > 0) oss << ",";
        oss << json_str(r.missing_parameters[i]);
    }
    oss << "],\"rejected_parameters\":[";
    for (std::size_t i = 0; i < r.rejected_parameters.size(); ++i) {
        if (i > 0) oss << ",";
        oss << json_str(r.rejected_parameters[i]);
    }
    oss << "],\"summary\":{";
    oss << "\"mean_margin\":" << fmt_double(r.summary.mean_margin) << ",";
    oss << "\"min_margin\":" << fmt_double(r.summary.min_margin) << ",";
    oss << "\"max_margin\":" << fmt_double(r.summary.max_margin) << ",";
    oss << "\"quantiles\":{";
    oss << "\"p01\":" << fmt_double(r.summary.p01) << ",";
    oss << "\"p05\":" << fmt_double(r.summary.p05) << ",";
    oss << "\"p10\":" << fmt_double(r.summary.p10) << ",";
    oss << "\"p50\":" << fmt_double(r.summary.p50) << ",";
    oss << "\"p90\":" << fmt_double(r.summary.p90) << ",";
    oss << "\"p95\":" << fmt_double(r.summary.p95) << ",";
    oss << "\"p99\":" << fmt_double(r.summary.p99) << "},";
    oss << "\"var_95\":" << fmt_double(r.summary.var_95) << ",";
    oss << "\"cvar_95\":" << fmt_double(r.summary.cvar_95) << ",";
    oss << "\"var_99\":" << fmt_double(r.summary.var_99) << ",";
    oss << "\"cvar_99\":" << fmt_double(r.summary.cvar_99) << ",";
    oss << "\"state_means\":{";
    for (std::size_t i = 0; i < spec.state.size() && i < r.state_means.size(); ++i) {
        if (i > 0) oss << ",";
        oss << json_str(spec.state[i].name) << ":" << fmt_double(r.state_means[i]);
    }
    oss << "}";
    if (!r.final_state_exact.empty()) {
        oss << ",\"final_state_exact\":{";
        for (std::size_t i = 0; i < spec.state.size() && i < r.final_state_exact.size(); ++i) {
            if (i > 0) oss << ",";
            oss << json_str(spec.state[i].name) << ":" << json_str(r.final_state_exact[i]);
        }
        oss << "}";
    }
    if (!r.final_intervals.empty()) {
        oss << ",\"intervals\":{";
        for (std::size_t i = 0; i < spec.state.size() && i < r.final_intervals.size(); ++i) {
            if (i > 0) oss << ",";
            oss << json_str(spec.state[i].name) << ":[" << fmt_double(r.final_intervals[i].lo) << ","
                << fmt_double(r.final_intervals[i].hi) << "]";
        }
        oss << "}";
    }
    oss << "},\"min_violating_witness\":";
    if (r.has_witness) {
        oss << serialize_witness(spec, r);
    } else {
        oss << "null";
    }
    oss << "}";
    return oss.str();
}

} // namespace

std::string binary_sha256(const char* argv0) {
    std::string path;
#if defined(__linux__)
    char buf[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        path = buf;
    }
#endif
    if (path.empty() && argv0) path = argv0;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return std::string(64, '0');
    chora::Sha256 h;
    char chunk[16384];
    while (ifs.read(chunk, sizeof(chunk)) || ifs.gcount() > 0) {
        h.update(chunk, static_cast<std::size_t>(ifs.gcount()));
    }
    return chora::hex(h.finish());
}

int cmd_validate_model(const std::vector<std::string>& args, const char* argv0) {
    if (args.size() < 2) {
        std::fputs("usage: chora-cli validate-model <path-or-->\n", stderr);
        return 2;
    }
    const std::string raw = read_text_source(args[1]);
    chora::core::KernelModelSpec spec = parse_model_json(raw);
    const auto pf = chora::core::validate_provenance(spec.parameters, spec.provenance_policy);

    chora::core::SweepReceipt r;
    r.model_id = spec.model_id;
    r.master_seed = spec.determinism.master_seed;
    r.input_provenance_merkle_root = pf.input_provenance_merkle_root;
    r.exploratory_assumptions = pf.exploratory_assumptions;
    r.missing_parameters = pf.missing_parameters;
    r.rejected_parameters = pf.rejected_parameters;
    r.trajectories_executed = 0;

    if (pf.status == chora::core::PreflightStatus::NeedsParameters) {
        r.status = "needs_parameters";
        chora::Sha256 mh;
        chora::core::sha256_update_str(mh, spec.model_id);
        chora::core::sha256_update_str(mh, pf.input_provenance_merkle_root);
        r.model_sha256 = chora::hex(mh.finish());
    } else if (pf.status == chora::core::PreflightStatus::ProvenanceRejected) {
        r.status = "provenance_rejected";
        chora::Sha256 mh;
        chora::core::sha256_update_str(mh, spec.model_id);
        chora::core::sha256_update_str(mh, pf.input_provenance_merkle_root);
        r.model_sha256 = chora::hex(mh.finish());
    } else {
        const auto compiled = chora::core::compile_kernel_model(spec);
        r.model_sha256 = compiled.model_sha256;
        r.status = "verified_envelope";
    }
    chora::Sha256 oh;
    chora::core::sha256_update_str(oh, r.status);
    chora::core::sha256_update_str(oh, r.model_sha256);
    chora::core::sha256_update_str(oh, r.input_provenance_merkle_root);
    r.output_sha256 = chora::hex(oh.finish());

    const std::string out = serialize_receipt(spec, r, binary_sha256(argv0));
    std::printf("%s\n", out.c_str());
    return 0;
}

int cmd_run_sweep(const std::vector<std::string>& args, const char* argv0) {
    if (args.size() < 2) {
        std::fputs("usage: chora-cli run-sweep <path-or--> [--threads N] [--witness-out PATH]\n", stderr);
        return 2;
    }
    std::string input_path = args[1];
    int threads = 0;
    std::string witness_out;
    for (std::size_t i = 2; i < args.size(); ++i) {
        if (args[i] == "--threads" && i + 1 < args.size()) {
            threads = std::atoi(args[++i].c_str());
        } else if (args[i] == "--witness-out" && i + 1 < args.size()) {
            witness_out = args[++i];
        }
    }
    const std::string raw = read_text_source(input_path);
    chora::core::KernelModelSpec spec = parse_model_json(raw);
    if (threads <= 0) threads = static_cast<int>(std::max<std::uint32_t>(1u, spec.determinism.threads));

    chora::core::ParallelForFn exec = [threads](std::size_t count, const std::function<void(std::size_t)>& fn) {
        chora::parallel(count, threads, fn);
    };
    const auto receipt = chora::core::run_kernel_sweep(spec, exec);
    if (!witness_out.empty() && receipt.has_witness) {
        const std::string wjson = serialize_witness(spec, receipt);
        write_bytes_file(witness_out, wjson.data(), wjson.size());
    }
    const std::string out = serialize_receipt(spec, receipt, binary_sha256(argv0));
    std::printf("%s\n", out.c_str());
    return 0;
}

int cmd_analyze_csr(const std::vector<std::string>& args, const char* argv0) {
    if (args.size() < 2) {
        std::fputs("usage: chora-cli analyze-csr <path-or--> [--viewport-out PATH]\n", stderr);
        return 2;
    }
    std::string input_path = args[1];
    std::string viewport_out;
    for (std::size_t i = 2; i < args.size(); ++i) {
        if (args[i] == "--viewport-out" && i + 1 < args.size()) {
            viewport_out = args[++i];
        }
    }
    const std::string raw = read_text_source(input_path);
    Json root;
    if (!IKore::charta_internal::parseJson(raw, root) || !root.isObj()) {
        throw chora::Error("csr.json", "invalid JSON object for chora.csr-v1");
    }

    chora::core::csr::CsrGraph g;
    g.graph_id = root.has("graph_id") ? root.at("graph_id").asStr() : "csr_graph";
    g.num_nodes = static_cast<std::uint32_t>(root.at("num_nodes").asNumber());
    g.directed = !root.has("directed") || root.at("directed").boolean;

    const Json& rp = root.at("row_ptr");
    g.row_ptr.reserve(rp.size());
    for (std::size_t i = 0; i < rp.size(); ++i) g.row_ptr.push_back(static_cast<std::uint32_t>(rp[i].asNumber()));

    const Json& ci = root.at("col_idx");
    g.col_idx.reserve(ci.size());
    for (std::size_t i = 0; i < ci.size(); ++i) g.col_idx.push_back(static_cast<std::uint32_t>(ci[i].asNumber()));

    if (root.has("edge_weights") && root.at("edge_weights").isArr()) {
        const Json& ew = root.at("edge_weights");
        g.edge_weights.reserve(ew.size());
        for (std::size_t i = 0; i < ew.size(); ++i) g.edge_weights.push_back(ew[i].asNumber());
    }

    chora::core::csr::CsrAnalyzeOptions opts;
    if (root.has("operators") && root.at("operators").isArr()) {
        const Json& ops = root.at("operators");
        for (std::size_t i = 0; i < ops.size(); ++i) opts.operators.push_back(ops[i].asStr());
    }
    if (opts.operators.empty()) opts.operators = {"pagerank", "wcc", "choravp1"};

    if (root.has("params") && root.at("params").isObj()) {
        const Json& p = root.at("params");
        if (p.has("alpha")) opts.alpha = p.at("alpha").asNumber();
        if (p.has("tol")) opts.tol = p.at("tol").asNumber();
        if (p.has("max_iter")) opts.max_iter = static_cast<std::uint32_t>(p.at("max_iter").asNumber());
        if (p.has("source_node")) opts.source_node = static_cast<std::uint32_t>(p.at("source_node").asNumber());
        if (p.has("layout_iters")) opts.layout_iters = static_cast<std::uint32_t>(p.at("layout_iters").asNumber());
        if (p.has("betweenness_samples")) opts.betweenness_samples = static_cast<std::uint32_t>(p.at("betweenness_samples").asNumber());
        if (p.has("master_seed")) opts.master_seed = static_cast<std::uint64_t>(p.at("master_seed").asNumber());
        if (p.has("arena_cap_bytes")) opts.arena_cap_bytes = static_cast<std::size_t>(p.at("arena_cap_bytes").asNumber());
        if (p.has("personalization") && p.at("personalization").isArr()) {
            const Json& pv = p.at("personalization");
            for (std::size_t i = 0; i < pv.size(); ++i) opts.personalization.push_back(pv[i].asNumber());
        }
        if (p.has("seed_nodes") && p.at("seed_nodes").isArr()) {
            const Json& sn = p.at("seed_nodes");
            for (std::size_t i = 0; i < sn.size(); ++i) opts.seed_nodes.push_back(static_cast<std::uint32_t>(sn[i].asNumber()));
        }
        if (p.has("thresholds") && p.at("thresholds").isArr()) {
            const Json& th = p.at("thresholds");
            for (std::size_t i = 0; i < th.size(); ++i) opts.thresholds.push_back(th[i].asNumber());
        }
    }

    const auto res = chora::core::csr::analyze_csr(g, opts);
    if (!viewport_out.empty() && res.has_choravp1) {
        write_bytes_file(viewport_out, res.choravp1_bytes.data(), res.choravp1_bytes.size());
    }

    std::ostringstream oss;
    oss << "{";
    oss << "\"schema\":\"chora.csr.result-v1\",";
    oss << "\"status\":" << json_str(res.status) << ",";
    oss << "\"graph_id\":" << json_str(res.graph_id) << ",";
    oss << "\"chora_binary_sha256\":" << json_str(binary_sha256(argv0)) << ",";
    oss << "\"graph_sha256\":" << json_str(res.graph_sha256) << ",";
    oss << "\"output_sha256\":" << json_str(res.output_sha256) << ",";
    oss << "\"num_nodes\":" << res.num_nodes << ",";
    oss << "\"num_edges\":" << res.num_edges << ",";
    oss << "\"arena_estimate_bytes\":" << res.arena_estimate_bytes;

    auto emit_vec_f64 = [&](const char* name, const std::vector<double>& vec) {
        oss << ",\"" << name << "\":[";
        for (std::size_t i = 0; i < vec.size(); ++i) {
            if (i > 0) oss << ",";
            oss << fmt_double(vec[i]);
        }
        oss << "]";
    };
    if (res.has_pagerank) {
        oss << ",\"pagerank_iterations\":" << res.pagerank.iterations
            << ",\"pagerank_converged\":" << (res.pagerank.converged ? "true" : "false");
        emit_vec_f64("pagerank", res.pagerank.scores);
    }
    if (res.has_eigenvector) emit_vec_f64("eigenvector_centrality", res.eigenvector);
    if (res.has_betweenness) emit_vec_f64("betweenness_centrality", res.betweenness);
    if (res.has_wcc) {
        oss << ",\"wcc_count\":" << res.wcc.count << ",\"wcc\":[";
        for (std::size_t i = 0; i < res.wcc.component_id.size(); ++i) {
            if (i > 0) oss << ",";
            oss << res.wcc.component_id[i];
        }
        oss << "]";
    }
    if (res.has_scc) {
        oss << ",\"scc_count\":" << res.scc.count << ",\"scc\":[";
        for (std::size_t i = 0; i < res.scc.component_id.size(); ++i) {
            if (i > 0) oss << ",";
            oss << res.scc.component_id[i];
        }
        oss << "]";
    }
    if (res.has_shortest_path) emit_vec_f64("shortest_path", res.shortest_path.values);
    if (res.has_widest_path) emit_vec_f64("widest_path", res.widest_path.values);
    if (res.has_percolation) {
        oss << ",\"percolation_total_activated\":" << res.percolation.total_activated
            << ",\"percolation_rounds\":" << res.percolation.rounds
            << ",\"percolation_rounds_by_node\":[";
        for (std::size_t i = 0; i < res.percolation.activation_round.size(); ++i) {
            if (i > 0) oss << ",";
            oss << res.percolation.activation_round[i];
        }
        oss << "]";
    }
    if (res.has_choravp1) {
        oss << ",\"choravp1_bytes\":" << res.choravp1_bytes.size()
            << ",\"choravp1_sha256\":" << json_str(res.choravp1_sha256);
    }
    oss << "}";
    std::printf("%s\n", oss.str().c_str());
    return 0;
}

} // namespace chora::shell
