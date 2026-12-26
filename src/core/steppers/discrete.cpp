#include "chora/core/steppers.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string_view>

namespace chora::core {

namespace {

std::string_view trim_sv(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n'))
        sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n'))
        sv.remove_suffix(1);
    return sv;
}

// Parse trigger syntax: "poisson_rate(<expr>)", "every_ns(<expr>)", "delay_ns(<expr>)", "zero_crossing"
void parse_trigger(const std::string& raw, const SymbolTable& symbols, NumericDomain domain,
                   CompiledKernelModel::CompiledTransition& out) {
    const std::string_view sv = trim_sv(raw);
    if (sv.empty() || sv == "always") {
        out.trigger_kind = CompiledKernelModel::CompiledTransition::TriggerKind::Always;
        return;
    }
    if (sv == "zero_crossing") {
        out.trigger_kind = CompiledKernelModel::CompiledTransition::TriggerKind::ZeroCrossing;
        return;
    }
    auto parse_call = [&](std::string_view prefix, CompiledKernelModel::CompiledTransition::TriggerKind kind) -> bool {
        if (sv.size() > prefix.size() + 2 && sv.substr(0, prefix.size()) == prefix &&
            sv[prefix.size()] == '(' && sv.back() == ')') {
            std::string_view inner = sv.substr(prefix.size() + 1, sv.size() - prefix.size() - 2);
            out.trigger_kind = kind;
            out.has_trigger_expr = true;
            out.trigger_prog = compile_expr(inner, symbols, domain);
            return true;
        }
        return false;
    };
    if (parse_call("poisson_rate", CompiledKernelModel::CompiledTransition::TriggerKind::PoissonRate)) return;
    if (parse_call("every_ns", CompiledKernelModel::CompiledTransition::TriggerKind::EveryNs)) return;
    if (parse_call("delay_ns", CompiledKernelModel::CompiledTransition::TriggerKind::DelayNs)) return;
    throw Error("model.trigger", "unsupported trigger specification: " + raw);
}

std::string compute_model_sha256(const KernelModelSpec& spec) {
    if (!spec.canonical_model_json.empty()) {
        return sha256Hex(spec.canonical_model_json);
    }
    Sha256 h;
    sha256_update_str(h, "chora.model-v1");
    sha256_update_str(h, spec.model_id);
    sha256_update_u64_le(h, static_cast<std::uint64_t>(spec.mode));
    sha256_update_u64_le(h, static_cast<std::uint64_t>(spec.sampler));
    sha256_update_u64_le(h, static_cast<std::uint64_t>(spec.numeric_domain));
    sha256_update_u64_le(h, spec.determinism.master_seed);
    sha256_update_u64_le(h, spec.determinism.trajectories);
    sha256_update_u64_le(h, spec.determinism.horizon_ns);
    sha256_update_u64_le(h, spec.determinism.steps);
    sha256_update_f64_le(h, spec.determinism.dt);
    sha256_update_u64_le(h, static_cast<std::uint64_t>(spec.determinism.integrator));
    for (const auto& p : spec.parameters) {
        sha256_update_str(h, p.key);
        sha256_update_str(h, p.type);
        sha256_update_str(h, source_kind_name(p.source_kind));
        sha256_update_f64_le(h, p.value_f64);
        sha256_update_str(h, p.value_exact);
        sha256_update_f64_le(h, p.range_lo);
        sha256_update_f64_le(h, p.range_hi);
    }
    for (const auto& s : spec.state) {
        sha256_update_str(h, s.name);
        sha256_update_str(h, s.type);
        sha256_update_f64_le(h, s.init_f64);
        sha256_update_str(h, s.init_exact);
        sha256_update_f64_le(h, s.init_lo);
        sha256_update_f64_le(h, s.init_hi);
    }
    for (const auto& st : spec.stochastic) {
        sha256_update_str(h, st.name);
        sha256_update_u64_le(h, static_cast<std::uint64_t>(st.dist));
        sha256_update_f64_le(h, st.p1);
        sha256_update_f64_le(h, st.p2);
    }
    for (const auto& tr : spec.transitions) {
        sha256_update_str(h, tr.id);
        sha256_update_str(h, tr.trigger);
        sha256_update_str(h, tr.guard);
        sha256_update_str(h, tr.event_expr);
        sha256_update_u64_le(h, tr.priority);
        for (const auto& a : tr.assignments) {
            sha256_update_str(h, a.target);
            sha256_update_str(h, a.expr);
        }
        for (const auto& r : tr.ode_rhs) {
            sha256_update_str(h, r.target);
            sha256_update_str(h, r.expr);
        }
    }
    for (const auto& inv : spec.invariants) {
        sha256_update_str(h, inv.id);
        sha256_update_str(h, inv.expr);
        sha256_update_str(h, inv.margin_expr);
    }
    return hex(h.finish());
}

} // namespace

CompiledKernelModel compile_kernel_model(const KernelModelSpec& spec) {
    CompiledKernelModel out;
    out.spec = spec;
    out.model_sha256 = compute_model_sha256(spec);

    out.time_slot = out.symbols.intern("t");
    out.step_slot = out.symbols.intern("step");
    out.dt_slot = out.symbols.intern("dt");

    out.param_slots.reserve(spec.parameters.size());
    for (const auto& p : spec.parameters) {
        out.param_slots.push_back(out.symbols.intern(p.key));
    }
    out.state_slots.reserve(spec.state.size());
    for (const auto& s : spec.state) {
        out.state_slots.push_back(out.symbols.intern(s.name));
    }
    out.stoch_slots.reserve(spec.stochastic.size());
    for (const auto& st : spec.stochastic) {
        out.stoch_slots.push_back(out.symbols.intern(st.name));
    }

    auto find_state_idx = [&](const std::string& name) -> std::uint32_t {
        for (std::size_t i = 0; i < spec.state.size(); ++i) {
            if (spec.state[i].name == name) return static_cast<std::uint32_t>(i);
        }
        throw Error("model.state", "assignment targets unknown state variable: " + name);
    };

    const NumericDomain dom = spec.numeric_domain;
    for (const auto& tr : spec.transitions) {
        CompiledKernelModel::CompiledTransition ct;
        ct.id = tr.id;
        ct.priority = tr.priority;
        parse_trigger(tr.trigger, out.symbols, NumericDomain::F64, ct);
        if (!tr.guard.empty()) {
            ct.has_guard = true;
            ct.guard_prog = compile_expr(tr.guard, out.symbols, dom);
        }
        if (!tr.event_expr.empty()) {
            ct.has_event_expr = true;
            ct.event_prog = compile_expr(tr.event_expr, out.symbols, NumericDomain::F64);
        }
        for (const auto& a : tr.assignments) {
            ct.assignments.push_back({find_state_idx(a.target), compile_expr(a.expr, out.symbols, dom)});
        }
        for (const auto& r : tr.ode_rhs) {
            ct.ode_rhs.push_back({find_state_idx(r.target), compile_expr(r.expr, out.symbols, NumericDomain::F64)});
        }
        out.transitions.push_back(std::move(ct));
    }

    for (const auto& inv : spec.invariants) {
        CompiledKernelModel::CompiledInvariant ci;
        ci.id = inv.id;
        if (!inv.expr.empty()) {
            ci.has_expr = true;
            ci.expr_prog = compile_expr(inv.expr, out.symbols, dom);
        }
        if (!inv.margin_expr.empty()) {
            ci.has_margin = true;
            ci.margin_prog = compile_expr(inv.margin_expr, out.symbols, dom);
        }
        out.invariants.push_back(std::move(ci));
    }

    return out;
}

namespace detail {

double sample_stochastic(const StochasticSpec& st, std::uint64_t seed,
                         std::uint64_t traj, std::uint64_t step, std::uint64_t slot) {
    switch (st.dist) {
    case DistKind::Uniform:
        return st.p1 + (st.p2 - st.p1) * philox_uniform(seed, traj, step, slot);
    case DistKind::Normal:
        return st.p1 + st.p2 * philox_normal(seed, traj, step, slot);
    case DistKind::Lognormal:
        return philox_lognormal(seed, traj, step, slot, st.p1, st.p2);
    case DistKind::Exponential:
        return philox_exponential(seed, traj, step, slot, st.p1);
    case DistKind::Poisson:
        return philox_poisson(seed, traj, step, slot, st.p1);
    }
    return 0.0;
}

void evaluate_invariants_f64(const CompiledKernelModel& compiled,
                             const std::vector<double>& slots,
                             std::uint64_t step_or_time_ns,
                             TrajectoryResult& res,
                             bool& has_margin_sample) {
    for (const auto& inv : compiled.invariants) {
        bool ok = true;
        double margin = 0.0;
        if (inv.has_expr) {
            ok = eval_f64(inv.expr_prog, slots.data(), slots.size()) != 0.0;
        }
        if (inv.has_margin) {
            margin = eval_f64(inv.margin_prog, slots.data(), slots.size());
            if (!std::isfinite(margin)) {
                ok = false;
                margin = -1e300;
            } else if (!inv.has_expr && margin < 0.0) {
                ok = false;
            }
        } else {
            margin = ok ? 1.0 : -1.0;
        }
        if (!has_margin_sample || margin < res.min_margin) {
            res.min_margin = margin;
            has_margin_sample = true;
        }
        if (!ok && !res.violated) {
            res.violated = true;
            res.violated_invariant_id = inv.id;
            res.violation_step_or_time_ns = step_or_time_ns;
        }
    }
}

TrajectoryResult run_discrete_f64(const CompiledKernelModel& compiled,
                                  std::uint64_t trajectory_id,
                                  const std::vector<double>& param_point,
                                  bool record_events) {
    TrajectoryResult res;
    res.trajectory_id = trajectory_id;
    res.parameter_point = param_point;

    const auto& spec = compiled.spec;
    std::vector<double> slots(compiled.symbols.names.size(), 0.0);
    slots[compiled.dt_slot] = spec.determinism.dt;
    for (std::size_t i = 0; i < compiled.param_slots.size(); ++i) {
        slots[compiled.param_slots[i]] = (i < param_point.size()) ? param_point[i] : spec.parameters[i].value_f64;
    }
    for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) {
        slots[compiled.state_slots[i]] = spec.state[i].init_f64;
    }

    auto snapshot_state = [&]() {
        std::vector<double> snap(compiled.state_slots.size());
        for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) snap[i] = slots[compiled.state_slots[i]];
        return snap;
    };

    bool has_margin_sample = false;
    evaluate_invariants_f64(compiled, slots, 0, res, has_margin_sample);

    std::vector<double> next_state(compiled.state_slots.size(), 0.0);
    std::uint64_t event_seq = 0;

    for (std::uint32_t step = 0; step < spec.determinism.steps; ++step) {
        slots[compiled.step_slot] = static_cast<double>(step);
        slots[compiled.time_slot] = static_cast<double>(step) * spec.determinism.dt;
        for (std::size_t s = 0; s < compiled.stoch_slots.size(); ++s) {
            slots[compiled.stoch_slots[s]] =
                sample_stochastic(spec.stochastic[s], spec.determinism.master_seed, trajectory_id, step, s);
        }

        for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) {
            next_state[i] = slots[compiled.state_slots[i]];
        }

        for (const auto& tr : compiled.transitions) {
            if (tr.has_guard && eval_f64(tr.guard_prog, slots.data(), slots.size()) == 0.0) continue;
            for (const auto& a : tr.assignments) {
                next_state[a.target_state_idx] = eval_f64(a.prog, slots.data(), slots.size());
            }
            if (record_events) {
                res.ordered_events.push_back({static_cast<std::uint64_t>(step + 1), tr.priority, ++event_seq, tr.id, next_state});
            }
        }
        for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) {
            slots[compiled.state_slots[i]] = next_state[i];
        }
        slots[compiled.step_slot] = static_cast<double>(step + 1);
        slots[compiled.time_slot] = static_cast<double>(step + 1) * spec.determinism.dt;

        evaluate_invariants_f64(compiled, slots, static_cast<std::uint64_t>(step + 1), res, has_margin_sample);
        if (res.violated && record_events) break;
    }

    res.final_state = snapshot_state();
    return res;
}

TrajectoryResult run_fixed_u256(const CompiledKernelModel& compiled,
                                std::uint64_t trajectory_id,
                                const std::vector<double>& param_point,
                                bool record_events) {
    TrajectoryResult res;
    res.trajectory_id = trajectory_id;
    res.parameter_point = param_point;

    const auto& spec = compiled.spec;
    std::vector<U256> slots(compiled.symbols.names.size(), U256::zero());
    for (std::size_t i = 0; i < compiled.param_slots.size(); ++i) {
        const auto& p = spec.parameters[i];
        if (p.has_range && i < param_point.size()) {
            slots[compiled.param_slots[i]] = U256(static_cast<std::uint64_t>(std::max(0.0, std::floor(param_point[i]))));
        } else {
            slots[compiled.param_slots[i]] = !p.value_exact.empty()
                                                 ? U256::from_dec(p.value_exact)
                                                 : U256(static_cast<std::uint64_t>(std::max(0.0, p.value_f64)));
        }
    }
    for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) {
        const auto& s = spec.state[i];
        slots[compiled.state_slots[i]] = !s.init_exact.empty()
                                             ? U256::from_dec(s.init_exact)
                                             : U256(static_cast<std::uint64_t>(std::max(0.0, s.init_f64)));
    }

    std::vector<U256> next_state(compiled.state_slots.size(), U256::zero());
    std::uint64_t event_seq = 0;
    const std::uint32_t steps = spec.determinism.steps == 0 ? 1 : spec.determinism.steps;
    bool has_margin_sample = false;

    for (std::uint32_t step = 0; step < steps; ++step) {
        slots[compiled.step_slot] = U256(step);
        for (std::size_t s = 0; s < compiled.stoch_slots.size(); ++s) {
            const double sample = sample_stochastic(spec.stochastic[s], spec.determinism.master_seed, trajectory_id, step, s);
            slots[compiled.stoch_slots[s]] = U256(static_cast<std::uint64_t>(std::max(0.0, std::floor(sample))));
        }
        for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) next_state[i] = slots[compiled.state_slots[i]];
        for (const auto& tr : compiled.transitions) {
            if (tr.has_guard && eval_u256(tr.guard_prog, slots.data(), slots.size()).is_zero()) continue;
            for (const auto& a : tr.assignments) {
                next_state[a.target_state_idx] = eval_u256(a.prog, slots.data(), slots.size());
            }
            if (record_events) {
                std::vector<double> snap(compiled.state_slots.size());
                for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) snap[i] = next_state[i].to_double();
                res.ordered_events.push_back({static_cast<std::uint64_t>(step + 1), tr.priority, ++event_seq, tr.id, std::move(snap)});
            }
        }
        for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) slots[compiled.state_slots[i]] = next_state[i];
        for (const auto& inv : compiled.invariants) {
            const bool ok = !inv.has_expr || !eval_u256(inv.expr_prog, slots.data(), slots.size()).is_zero();
            const double margin = inv.has_margin ? eval_u256(inv.margin_prog, slots.data(), slots.size()).to_double()
                                                 : (ok ? 1.0 : -1.0);
            if (!has_margin_sample || margin < res.min_margin) {
                res.min_margin = margin;
                has_margin_sample = true;
            }
            if (!ok && !res.violated) {
                res.violated = true;
                res.violated_invariant_id = inv.id;
                res.violation_step_or_time_ns = static_cast<std::uint64_t>(step + 1);
            }
        }
    }

    res.final_state.resize(compiled.state_slots.size());
    res.final_state_exact.resize(compiled.state_slots.size());
    for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) {
        res.final_state[i] = slots[compiled.state_slots[i]].to_double();
        res.final_state_exact[i] = slots[compiled.state_slots[i]].to_dec();
    }
    return res;
}

TrajectoryResult run_fixed_i128(const CompiledKernelModel& compiled,
                                std::uint64_t trajectory_id,
                                const std::vector<double>& param_point,
                                bool record_events) {
    TrajectoryResult res;
    res.trajectory_id = trajectory_id;
    res.parameter_point = param_point;

    const auto& spec = compiled.spec;
    std::vector<I128> slots(compiled.symbols.names.size(), I128::zero());
    for (std::size_t i = 0; i < compiled.param_slots.size(); ++i) {
        const auto& p = spec.parameters[i];
        slots[compiled.param_slots[i]] = !p.value_exact.empty()
                                             ? I128::from_dec(p.value_exact)
                                             : I128(static_cast<std::int64_t>(p.value_f64));
    }
    for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) {
        const auto& s = spec.state[i];
        slots[compiled.state_slots[i]] = !s.init_exact.empty()
                                             ? I128::from_dec(s.init_exact)
                                             : I128(static_cast<std::int64_t>(s.init_f64));
    }

    std::vector<I128> next_state(compiled.state_slots.size(), I128::zero());
    std::uint64_t event_seq = 0;
    const std::uint32_t steps = spec.determinism.steps == 0 ? 1 : spec.determinism.steps;
    bool has_margin_sample = false;

    for (std::uint32_t step = 0; step < steps; ++step) {
        slots[compiled.step_slot] = I128(static_cast<std::int64_t>(step));
        for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) next_state[i] = slots[compiled.state_slots[i]];
        for (const auto& tr : compiled.transitions) {
            if (tr.has_guard && eval_i128(tr.guard_prog, slots.data(), slots.size()).is_zero()) continue;
            for (const auto& a : tr.assignments) {
                next_state[a.target_state_idx] = eval_i128(a.prog, slots.data(), slots.size());
            }
            if (record_events) {
                std::vector<double> snap(compiled.state_slots.size());
                for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) snap[i] = next_state[i].to_double();
                res.ordered_events.push_back({static_cast<std::uint64_t>(step + 1), tr.priority, ++event_seq, tr.id, std::move(snap)});
            }
        }
        for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) slots[compiled.state_slots[i]] = next_state[i];
        for (const auto& inv : compiled.invariants) {
            const bool ok = !inv.has_expr || !eval_i128(inv.expr_prog, slots.data(), slots.size()).is_zero();
            const double margin = inv.has_margin ? eval_i128(inv.margin_prog, slots.data(), slots.size()).to_double()
                                                 : (ok ? 1.0 : -1.0);
            if (!has_margin_sample || margin < res.min_margin) {
                res.min_margin = margin;
                has_margin_sample = true;
            }
            if (!ok && !res.violated) {
                res.violated = true;
                res.violated_invariant_id = inv.id;
                res.violation_step_or_time_ns = static_cast<std::uint64_t>(step + 1);
            }
        }
    }

    res.final_state.resize(compiled.state_slots.size());
    res.final_state_exact.resize(compiled.state_slots.size());
    for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) {
        res.final_state[i] = slots[compiled.state_slots[i]].to_double();
        res.final_state_exact[i] = slots[compiled.state_slots[i]].to_dec();
    }
    return res;
}

TrajectoryResult run_interval(const CompiledKernelModel& compiled,
                              std::uint64_t trajectory_id,
                              const std::vector<double>& param_point) {
    TrajectoryResult res;
    res.trajectory_id = trajectory_id;
    res.parameter_point = param_point;

    const auto& spec = compiled.spec;
    std::vector<IntervalF64> slots(compiled.symbols.names.size(), IntervalF64(0.0, 0.0));
    slots[compiled.dt_slot] = IntervalF64(spec.determinism.dt, spec.determinism.dt);
    for (std::size_t i = 0; i < compiled.param_slots.size(); ++i) {
        const auto& p = spec.parameters[i];
        if (p.has_range) slots[compiled.param_slots[i]] = IntervalF64(p.range_lo, p.range_hi);
        else slots[compiled.param_slots[i]] = IntervalF64(p.value_f64, p.value_f64);
    }
    for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) {
        const auto& s = spec.state[i];
        if (s.init_hi > s.init_lo) slots[compiled.state_slots[i]] = IntervalF64(s.init_lo, s.init_hi);
        else slots[compiled.state_slots[i]] = IntervalF64(s.init_f64, s.init_f64);
    }

    std::vector<IntervalF64> next_state(compiled.state_slots.size());
    const std::uint32_t steps = spec.determinism.steps == 0 ? 1 : spec.determinism.steps;
    bool has_margin_sample = false;

    for (std::uint32_t step = 0; step < steps; ++step) {
        slots[compiled.step_slot] = IntervalF64(static_cast<double>(step));
        for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) next_state[i] = slots[compiled.state_slots[i]];
        for (const auto& tr : compiled.transitions) {
            for (const auto& a : tr.assignments) {
                next_state[a.target_state_idx] = eval_interval(a.prog, slots.data(), slots.size());
            }
        }
        for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) slots[compiled.state_slots[i]] = next_state[i];
        for (const auto& inv : compiled.invariants) {
            if (inv.has_margin) {
                const IntervalF64 m = eval_interval(inv.margin_prog, slots.data(), slots.size());
                if (!has_margin_sample || m.lo < res.min_margin) {
                    res.min_margin = m.lo;
                    has_margin_sample = true;
                }
                if (m.lo < 0.0 && !res.violated) {
                    res.violated = true;
                    res.violated_invariant_id = inv.id;
                    res.violation_step_or_time_ns = static_cast<std::uint64_t>(step + 1);
                }
            }
        }
    }

    res.final_state.resize(compiled.state_slots.size());
    res.final_intervals.resize(compiled.state_slots.size());
    for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) {
        res.final_intervals[i] = slots[compiled.state_slots[i]];
        res.final_state[i] = slots[compiled.state_slots[i]].midpoint();
    }
    return res;
}

} // namespace detail

} // namespace chora::core
