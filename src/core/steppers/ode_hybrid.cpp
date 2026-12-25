#include "chora/core/steppers.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace chora::core {

namespace detail {
double sample_stochastic(const StochasticSpec& st, std::uint64_t seed,
                         std::uint64_t traj, std::uint64_t step, std::uint64_t slot);
void evaluate_invariants_f64(const CompiledKernelModel& compiled,
                             const std::vector<double>& slots,
                             std::uint64_t step_or_time_ns,
                             TrajectoryResult& res,
                             bool& has_margin_sample);
TrajectoryResult run_discrete_f64(const CompiledKernelModel& compiled,
                                  std::uint64_t trajectory_id,
                                  const std::vector<double>& param_point,
                                  bool record_events);
TrajectoryResult run_fixed_u256(const CompiledKernelModel& compiled,
                                std::uint64_t trajectory_id,
                                const std::vector<double>& param_point,
                                bool record_events);
TrajectoryResult run_fixed_i128(const CompiledKernelModel& compiled,
                                std::uint64_t trajectory_id,
                                const std::vector<double>& param_point,
                                bool record_events);
TrajectoryResult run_interval(const CompiledKernelModel& compiled,
                              std::uint64_t trajectory_id,
                              const std::vector<double>& param_point);
} // namespace detail

namespace {

// Evaluate ODE RHS vector dx/dt at (t, state).
void eval_ode_rhs(const CompiledKernelModel& compiled,
                  std::vector<double>& scratch_slots,
                  double t,
                  const std::vector<double>& y,
                  std::vector<double>& dydt) {
    dydt.assign(y.size(), 0.0);
    scratch_slots[compiled.time_slot] = t;
    for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) {
        scratch_slots[compiled.state_slots[i]] = y[i];
    }
    for (const auto& tr : compiled.transitions) {
        if (tr.ode_rhs.empty()) continue;
        if (tr.has_guard && eval_f64(tr.guard_prog, scratch_slots.data(), scratch_slots.size()) == 0.0) continue;
        for (const auto& r : tr.ode_rhs) {
            dydt[r.target_state_idx] = eval_f64(r.prog, scratch_slots.data(), scratch_slots.size());
        }
    }
}

void rk4_step(const CompiledKernelModel& compiled,
              std::vector<double>& scratch_slots,
              double t, double h,
              const std::vector<double>& y,
              std::vector<double>& y_out) {
    const std::size_t n = y.size();
    std::vector<double> k1(n), k2(n), k3(n), k4(n), ytmp(n);
    eval_ode_rhs(compiled, scratch_slots, t, y, k1);
    for (std::size_t i = 0; i < n; ++i) ytmp[i] = y[i] + 0.5 * h * k1[i];
    eval_ode_rhs(compiled, scratch_slots, t + 0.5 * h, ytmp, k2);
    for (std::size_t i = 0; i < n; ++i) ytmp[i] = y[i] + 0.5 * h * k2[i];
    eval_ode_rhs(compiled, scratch_slots, t + 0.5 * h, ytmp, k3);
    for (std::size_t i = 0; i < n; ++i) ytmp[i] = y[i] + h * k3[i];
    eval_ode_rhs(compiled, scratch_slots, t + h, ytmp, k4);
    y_out.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        y_out[i] = y[i] + (h / 6.0) * (k1[i] + 2.0 * k2[i] + 2.0 * k3[i] + k4[i]);
    }
}

void symplectic_euler_step(const CompiledKernelModel& compiled,
                           std::vector<double>& scratch_slots,
                           double t, double h,
                           const std::vector<double>& y,
                           std::vector<double>& y_out) {
    const std::size_t n = y.size();
    y_out = y;
    std::vector<double> dydt(n);
    // Stage 1: update momentum/velocity variables using current positions.
    eval_ode_rhs(compiled, scratch_slots, t, y_out, dydt);
    bool any_momentum = false;
    for (std::size_t i = 0; i < n; ++i) {
        if (compiled.spec.state[i].is_momentum) {
            y_out[i] += h * dydt[i];
            any_momentum = true;
        }
    }
    if (!any_momentum && n >= 2) {
        // Default Hamiltonian convention: odd indices (v, p) are momenta, even indices (x, q) are positions.
        for (std::size_t i = 1; i < n; i += 2) y_out[i] += h * dydt[i];
        eval_ode_rhs(compiled, scratch_slots, t + h, y_out, dydt);
        for (std::size_t i = 0; i < n; i += 2) y_out[i] += h * dydt[i];
        return;
    }
    // Stage 2: update position/non-momentum variables using updated momenta.
    eval_ode_rhs(compiled, scratch_slots, t + h, y_out, dydt);
    for (std::size_t i = 0; i < n; ++i) {
        if (!compiled.spec.state[i].is_momentum) {
            y_out[i] += h * dydt[i];
        }
    }
}

// Dormand-Prince RK45 single trial step returning (y5, error_norm).
double rk45_trial(const CompiledKernelModel& compiled,
                  std::vector<double>& scratch_slots,
                  double t, double h,
                  const std::vector<double>& y,
                  std::vector<double>& y5,
                  double rtol, double atol) {
    const std::size_t n = y.size();
    std::vector<double> k1(n), k2(n), k3(n), k4(n), k5(n), k6(n), k7(n), ytmp(n);

    eval_ode_rhs(compiled, scratch_slots, t, y, k1);

    for (std::size_t i = 0; i < n; ++i) ytmp[i] = y[i] + h * (1.0 / 5.0) * k1[i];
    eval_ode_rhs(compiled, scratch_slots, t + h * (1.0 / 5.0), ytmp, k2);

    for (std::size_t i = 0; i < n; ++i) ytmp[i] = y[i] + h * ((3.0 / 40.0) * k1[i] + (9.0 / 40.0) * k2[i]);
    eval_ode_rhs(compiled, scratch_slots, t + h * (3.0 / 10.0), ytmp, k3);

    for (std::size_t i = 0; i < n; ++i)
        ytmp[i] = y[i] + h * ((44.0 / 45.0) * k1[i] - (56.0 / 15.0) * k2[i] + (32.0 / 9.0) * k3[i]);
    eval_ode_rhs(compiled, scratch_slots, t + h * (4.0 / 5.0), ytmp, k4);

    for (std::size_t i = 0; i < n; ++i)
        ytmp[i] = y[i] + h * ((19372.0 / 6561.0) * k1[i] - (25360.0 / 2187.0) * k2[i] +
                              (64448.0 / 6561.0) * k3[i] - (212.0 / 729.0) * k4[i]);
    eval_ode_rhs(compiled, scratch_slots, t + h * (8.0 / 9.0), ytmp, k5);

    for (std::size_t i = 0; i < n; ++i)
        ytmp[i] = y[i] + h * ((9017.0 / 3168.0) * k1[i] - (355.0 / 33.0) * k2[i] +
                              (46732.0 / 5247.0) * k3[i] + (49.0 / 176.0) * k4[i] - (5103.0 / 18656.0) * k5[i]);
    eval_ode_rhs(compiled, scratch_slots, t + h, ytmp, k6);

    y5.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        y5[i] = y[i] + h * ((35.0 / 384.0) * k1[i] + (500.0 / 1113.0) * k3[i] +
                            (125.0 / 192.0) * k4[i] - (2187.0 / 6784.0) * k5[i] + (11.0 / 84.0) * k6[i]);
    }
    eval_ode_rhs(compiled, scratch_slots, t + h, y5, k7);

    double err_sq = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double e = h * ((71.0 / 57600.0) * k1[i] - (71.0 / 16695.0) * k3[i] +
                              (71.0 / 1920.0) * k4[i] - (17253.0 / 339200.0) * k5[i] +
                              (22.0 / 525.0) * k6[i] - (1.0 / 40.0) * k7[i]);
        const double scale = atol + rtol * std::max(std::fabs(y[i]), std::fabs(y5[i]));
        const double r = e / scale;
        err_sq += r * r;
    }
    return n > 0 ? std::sqrt(err_sq / static_cast<double>(n)) : 0.0;
}

double eval_event_fn(const CompiledKernelModel& compiled,
                     const CompiledKernelModel::CompiledTransition& tr,
                     std::vector<double>& scratch_slots,
                     double t,
                     const std::vector<double>& y) {
    scratch_slots[compiled.time_slot] = t;
    for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) {
        scratch_slots[compiled.state_slots[i]] = y[i];
    }
    return eval_f64(tr.event_prog, scratch_slots.data(), scratch_slots.size());
}

// Integrate ODE across [t_start, t_end] with optional zero-crossing event detection & reset assignments.
void integrate_ode_segment(const CompiledKernelModel& compiled,
                           std::vector<double>& slots,
                           double t_start,
                           double t_end,
                           TrajectoryResult& res,
                           bool& has_margin_sample,
                           bool record_events,
                           std::uint64_t& event_seq) {
    const auto& det = compiled.spec.determinism;
    const std::size_t n = compiled.state_slots.size();
    std::vector<double> y(n);
    for (std::size_t i = 0; i < n; ++i) y[i] = slots[compiled.state_slots[i]];

    double t = t_start;
    double h = det.dt > 0.0 ? det.dt : 0.01;
    std::uint32_t safety_iters = 0;
    const std::uint32_t max_iters = std::max<std::uint32_t>(det.max_events, 200000u);

    std::vector<double> y_next(n);
    std::vector<double> scratch = slots;

    while (t < t_end - 1e-15 && safety_iters++ < max_iters) {
        double step_h = std::min(h, t_end - t);
        if (det.integrator == OdeIntegrator::Rk4) {
            rk4_step(compiled, scratch, t, step_h, y, y_next);
        } else if (det.integrator == OdeIntegrator::SymplecticEuler) {
            symplectic_euler_step(compiled, scratch, t, step_h, y, y_next);
        } else {
            // Adaptive Dormand-Prince RK45
            double err = rk45_trial(compiled, scratch, t, step_h, y, y_next, det.rtol, det.atol);
            int retries = 0;
            while (err > 1.0 && step_h > 1e-12 && retries++ < 25) {
                const double factor = std::max(0.1, std::min(0.5, 0.9 * chora::math::pow(err, -0.2)));
                step_h *= factor;
                err = rk45_trial(compiled, scratch, t, step_h, y, y_next, det.rtol, det.atol);
            }
            if (err < 1e-12) {
                h = std::min(h * 2.0, det.dt * 16.0);
            } else {
                const double factor = std::max(0.2, std::min(2.5, 0.9 * chora::math::pow(err, -0.2)));
                h = std::max(1e-10, std::min(step_h * factor, det.dt * 16.0));
            }
        }

        // Check zero-crossing events across [t, t + step_h] via deterministic bisection.
        int crossed_tr = -1;
        double cross_frac = 1.0;
        std::vector<double> y_cross = y_next;

        for (std::size_t ti = 0; ti < compiled.transitions.size(); ++ti) {
            const auto& tr = compiled.transitions[ti];
            if (!tr.has_event_expr) continue;
            const double g0 = eval_event_fn(compiled, tr, scratch, t, y);
            const double g1 = eval_event_fn(compiled, tr, scratch, t + step_h, y_next);
            if ((g0 > 0.0 && g1 <= 0.0) || (g0 < 0.0 && g1 >= 0.0)) {
                // Deterministic bisection on [0, step_h]
                double lo = 0.0, hi = step_h;
                double glo = g0;
                std::vector<double> y_mid(n);
                for (int iter = 0; iter < 48; ++iter) {
                    const double mid = 0.5 * (lo + hi);
                    rk4_step(compiled, scratch, t, mid, y, y_mid);
                    const double gmid = eval_event_fn(compiled, tr, scratch, t + mid, y_mid);
                    if ((glo > 0.0 && gmid <= 0.0) || (glo < 0.0 && gmid >= 0.0)) {
                        hi = mid;
                    } else {
                        lo = mid;
                        glo = gmid;
                    }
                    if (hi - lo <= 1e-12) break;
                }
                const double frac = hi / step_h;
                if (crossed_tr < 0 || frac < cross_frac) {
                    crossed_tr = static_cast<int>(ti);
                    cross_frac = frac;
                    rk4_step(compiled, scratch, t, hi, y, y_cross);
                }
            }
        }

        if (crossed_tr >= 0) {
            t += step_h * cross_frac;
            y = y_cross;
            slots[compiled.time_slot] = t;
            for (std::size_t i = 0; i < n; ++i) slots[compiled.state_slots[i]] = y[i];
            const auto& tr = compiled.transitions[static_cast<std::size_t>(crossed_tr)];
            if (!tr.has_guard || eval_f64(tr.guard_prog, slots.data(), slots.size()) != 0.0) {
                std::vector<double> after = y;
                for (const auto& a : tr.assignments) {
                    after[a.target_state_idx] = eval_f64(a.prog, slots.data(), slots.size());
                }
                y = after;
                for (std::size_t i = 0; i < n; ++i) slots[compiled.state_slots[i]] = y[i];
                if (record_events) {
                    res.ordered_events.push_back({static_cast<std::uint64_t>(t * 1e9), tr.priority, ++event_seq, tr.id, y});
                }
            }
            // Nudge past the crossing point so we do not re-trigger immediately at exact zero.
            t += 1e-12;
        } else {
            t += step_h;
            y = y_next;
            slots[compiled.time_slot] = t;
            for (std::size_t i = 0; i < n; ++i) slots[compiled.state_slots[i]] = y[i];
        }

        const auto t_ns = static_cast<std::uint64_t>(std::max(0.0, t) * 1e9);
        detail::evaluate_invariants_f64(compiled, slots, t_ns, res, has_margin_sample);
        if (res.violated && record_events) break;
    }
}

TrajectoryResult run_des_or_hybrid(const CompiledKernelModel& compiled,
                                   std::uint64_t trajectory_id,
                                   const std::vector<double>& param_point,
                                   bool with_ode,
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

    const std::uint64_t horizon_ns =
        spec.determinism.horizon_ns > 0
            ? spec.determinism.horizon_ns
            : static_cast<std::uint64_t>(static_cast<double>(spec.determinism.steps) * spec.determinism.dt * 1e9);

    DesCalendarHeap heap;
    std::uint64_t next_event_id = 1;
    std::vector<std::uint64_t> tr_fire_count(compiled.transitions.size(), 0);

    auto schedule_next = [&](std::uint32_t ti, std::uint64_t now_ns) {
        const auto& tr = compiled.transitions[ti];
        if (!tr.has_trigger_expr) return;
        const double val = eval_f64(tr.trigger_prog, slots.data(), slots.size());
        if (!(val > 0.0) || !std::isfinite(val)) return;

        std::uint64_t delta_ns = 0;
        if (tr.trigger_kind == CompiledKernelModel::CompiledTransition::TriggerKind::PoissonRate) {
            // rate is in events per second -> exponential inter-arrival in seconds -> ns
            const double dt_s = philox_exponential(spec.determinism.master_seed, trajectory_id,
                                                   tr_fire_count[ti]++, 10000ULL + ti, val);
            delta_ns = static_cast<std::uint64_t>(std::max(1.0, dt_s * 1e9));
        } else if (tr.trigger_kind == CompiledKernelModel::CompiledTransition::TriggerKind::EveryNs ||
                   tr.trigger_kind == CompiledKernelModel::CompiledTransition::TriggerKind::DelayNs) {
            delta_ns = static_cast<std::uint64_t>(std::max(1.0, val));
        } else {
            return;
        }
        const std::uint64_t fire_ns = now_ns + delta_ns;
        if (fire_ns <= horizon_ns) {
            heap.push({fire_ns, tr.priority, next_event_id++, ti, val});
        }
    };

    // Initial schedule for all discrete event transitions.
    for (std::uint32_t ti = 0; ti < compiled.transitions.size(); ++ti) {
        const auto k = compiled.transitions[ti].trigger_kind;
        if (k == CompiledKernelModel::CompiledTransition::TriggerKind::PoissonRate ||
            k == CompiledKernelModel::CompiledTransition::TriggerKind::EveryNs ||
            k == CompiledKernelModel::CompiledTransition::TriggerKind::DelayNs) {
            schedule_next(ti, 0);
        }
    }

    bool has_margin_sample = false;
    detail::evaluate_invariants_f64(compiled, slots, 0, res, has_margin_sample);

    std::uint64_t now_ns = 0;
    std::uint32_t processed = 0;
    std::uint64_t witness_seq = 0;
    std::vector<double> next_state(compiled.state_slots.size(), 0.0);

    while (!heap.empty() && processed < spec.determinism.max_events) {
        const DesEvent ev = heap.pop();
        if (ev.timestamp_ns > horizon_ns) break;

        if (with_ode && ev.timestamp_ns > now_ns) {
            integrate_ode_segment(compiled, slots, static_cast<double>(now_ns) * 1e-9,
                                  static_cast<double>(ev.timestamp_ns) * 1e-9,
                                  res, has_margin_sample, record_events, witness_seq);
            if (res.violated && record_events) break;
        }

        now_ns = ev.timestamp_ns;
        slots[compiled.time_slot] = static_cast<double>(now_ns) * 1e-9;
        slots[compiled.step_slot] = static_cast<double>(++processed);

        for (std::size_t s = 0; s < compiled.stoch_slots.size(); ++s) {
            slots[compiled.stoch_slots[s]] =
                detail::sample_stochastic(spec.stochastic[s], spec.determinism.master_seed, trajectory_id, processed, s);
        }

        const auto& tr = compiled.transitions[ev.transition_idx];
        const bool guard_ok = !tr.has_guard || eval_f64(tr.guard_prog, slots.data(), slots.size()) != 0.0;
        if (guard_ok) {
            for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) {
                next_state[i] = slots[compiled.state_slots[i]];
            }
            for (const auto& a : tr.assignments) {
                next_state[a.target_state_idx] = eval_f64(a.prog, slots.data(), slots.size());
            }
            for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) {
                slots[compiled.state_slots[i]] = next_state[i];
            }
            if (record_events) {
                res.ordered_events.push_back({now_ns, ev.priority, ev.event_id, tr.id, next_state});
            }
            detail::evaluate_invariants_f64(compiled, slots, now_ns, res, has_margin_sample);
            if (res.violated && record_events) break;
        }

        // Re-schedule recurring triggers (poisson_rate, every_ns, delay_ns).
        schedule_next(ev.transition_idx, now_ns);
    }

    if (with_ode && now_ns < horizon_ns && !(res.violated && record_events)) {
        integrate_ode_segment(compiled, slots, static_cast<double>(now_ns) * 1e-9,
                              static_cast<double>(horizon_ns) * 1e-9,
                              res, has_margin_sample, record_events, witness_seq);
    }

    res.final_state.resize(compiled.state_slots.size());
    for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) {
        res.final_state[i] = slots[compiled.state_slots[i]];
    }
    return res;
}

TrajectoryResult run_ode_only(const CompiledKernelModel& compiled,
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
    for (std::size_t s = 0; s < compiled.stoch_slots.size(); ++s) {
        slots[compiled.stoch_slots[s]] =
            detail::sample_stochastic(spec.stochastic[s], spec.determinism.master_seed, trajectory_id, 0, s);
    }

    const double t_end =
        spec.determinism.horizon_ns > 0
            ? static_cast<double>(spec.determinism.horizon_ns) * 1e-9
            : static_cast<double>(spec.determinism.steps) * spec.determinism.dt;

    bool has_margin_sample = false;
    detail::evaluate_invariants_f64(compiled, slots, 0, res, has_margin_sample);
    std::uint64_t event_seq = 0;
    integrate_ode_segment(compiled, slots, 0.0, t_end, res, has_margin_sample, record_events, event_seq);

    res.final_state.resize(compiled.state_slots.size());
    for (std::size_t i = 0; i < compiled.state_slots.size(); ++i) {
        res.final_state[i] = slots[compiled.state_slots[i]];
    }
    return res;
}

} // namespace

TrajectoryResult run_trajectory(const CompiledKernelModel& compiled,
                                std::uint64_t trajectory_id,
                                const std::vector<double>& param_point,
                                bool record_events) {
    const NumericDomain dom = compiled.spec.numeric_domain;
    if (dom == NumericDomain::FixedU256) {
        return detail::run_fixed_u256(compiled, trajectory_id, param_point, record_events);
    }
    if (dom == NumericDomain::FixedI128) {
        return detail::run_fixed_i128(compiled, trajectory_id, param_point, record_events);
    }
    if (dom == NumericDomain::IntervalF64) {
        return detail::run_interval(compiled, trajectory_id, param_point);
    }
    switch (compiled.spec.mode) {
    case KernelMode::DiscreteStep:
    case KernelMode::FixedPointEval:
        return detail::run_discrete_f64(compiled, trajectory_id, param_point, record_events);
    case KernelMode::DesCalendar:
        return run_des_or_hybrid(compiled, trajectory_id, param_point, false, record_events);
    case KernelMode::OdeHybrid:
        return run_ode_only(compiled, trajectory_id, param_point, record_events);
    case KernelMode::HybridDesOde:
        return run_des_or_hybrid(compiled, trajectory_id, param_point, true, record_events);
    }
    return detail::run_discrete_f64(compiled, trajectory_id, param_point, record_events);
}

} // namespace chora::core
