#include "chora/core/sweep.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>

namespace chora::core {

double fixed_tree_4_sum(const std::vector<double>& values) {
    if (values.empty()) return 0.0;
    std::vector<double> cur = values;
    std::vector<double> next;
    while (cur.size() > 1) {
        next.clear();
        next.reserve((cur.size() + 3) / 4);
        for (std::size_t i = 0; i < cur.size(); i += 4) {
            const std::size_t rem = cur.size() - i;
            if (rem >= 4) {
                const double left = cur[i] + cur[i + 1];
                const double right = cur[i + 2] + cur[i + 3];
                next.push_back(left + right);
            } else if (rem == 3) {
                next.push_back((cur[i] + cur[i + 1]) + cur[i + 2]);
            } else if (rem == 2) {
                next.push_back(cur[i] + cur[i + 1]);
            } else {
                next.push_back(cur[i]);
            }
        }
        cur.swap(next);
    }
    return cur[0];
}

double fixed_tree_4_mean(const std::vector<double>& values) {
    if (values.empty()) return 0.0;
    return fixed_tree_4_sum(values) / static_cast<double>(values.size());
}

std::uint64_t fixed_tree_4_sum_u64(const std::vector<std::uint64_t>& values) {
    if (values.empty()) return 0;
    std::vector<std::uint64_t> cur = values;
    std::vector<std::uint64_t> next;
    while (cur.size() > 1) {
        next.clear();
        next.reserve((cur.size() + 3) / 4);
        for (std::size_t i = 0; i < cur.size(); i += 4) {
            std::uint64_t acc = 0;
            for (std::size_t k = 0; k < 4 && i + k < cur.size(); ++k) acc += cur[i + k];
            next.push_back(acc);
        }
        cur.swap(next);
    }
    return cur[0];
}

bool witness_better(const TrajectoryResult& a, const TrajectoryResult& b) {
    if (a.violated != b.violated) return a.violated;
    if (a.min_margin != b.min_margin) return a.min_margin < b.min_margin;
    if (a.violation_step_or_time_ns != b.violation_step_or_time_ns)
        return a.violation_step_or_time_ns < b.violation_step_or_time_ns;
    return a.trajectory_id < b.trajectory_id;
}

std::size_t fixed_tree_4_min_witness_idx(const std::vector<TrajectoryResult>& results) {
    if (results.empty()) return 0;
    std::vector<std::size_t> cur(results.size());
    std::iota(cur.begin(), cur.end(), 0);
    std::vector<std::size_t> next;
    while (cur.size() > 1) {
        next.clear();
        next.reserve((cur.size() + 3) / 4);
        for (std::size_t i = 0; i < cur.size(); i += 4) {
            std::size_t best = cur[i];
            for (std::size_t k = 1; k < 4 && i + k < cur.size(); ++k) {
                if (witness_better(results[cur[i + k]], results[best])) best = cur[i + k];
            }
            next.push_back(best);
        }
        cur.swap(next);
    }
    return cur[0];
}

namespace {

double sorted_quantile(const std::vector<double>& sorted, double q) {
    if (sorted.empty()) return 0.0;
    if (sorted.size() == 1) return sorted[0];
    const double pos = q * static_cast<double>(sorted.size() - 1);
    const std::size_t lo = static_cast<std::size_t>(std::floor(pos));
    const std::size_t hi = std::min(sorted.size() - 1, lo + 1);
    const double frac = pos - static_cast<double>(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

double tail_cvar_fixed_tree(const std::vector<double>& sorted, double alpha) {
    if (sorted.empty()) return 0.0;
    const std::size_t k = std::max<std::size_t>(1, static_cast<std::size_t>(std::ceil(alpha * static_cast<double>(sorted.size()))));
    std::vector<double> tail(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(std::min(k, sorted.size())));
    return fixed_tree_4_mean(tail);
}

std::string compute_receipt_output_sha256(const SweepReceipt& r) {
    Sha256 h;
    sha256_update_str(h, "chora.receipt-v1");
    sha256_update_str(h, r.status);
    sha256_update_str(h, r.model_id);
    sha256_update_str(h, r.model_sha256);
    sha256_update_str(h, r.input_provenance_merkle_root);
    sha256_update_u64_le(h, r.master_seed);
    sha256_update_u64_le(h, r.trajectories_executed);
    sha256_update_u64_le(h, r.violations_count);
    sha256_update_u64_le(h, r.exploratory_assumptions ? 1ULL : 0ULL);

    for (const auto& s : r.missing_parameters) sha256_update_str(h, s);
    for (const auto& s : r.rejected_parameters) sha256_update_str(h, s);

    sha256_update_f64_le(h, r.summary.mean_margin);
    sha256_update_f64_le(h, r.summary.min_margin);
    sha256_update_f64_le(h, r.summary.max_margin);
    sha256_update_f64_le(h, r.summary.p01);
    sha256_update_f64_le(h, r.summary.p05);
    sha256_update_f64_le(h, r.summary.p10);
    sha256_update_f64_le(h, r.summary.p50);
    sha256_update_f64_le(h, r.summary.p90);
    sha256_update_f64_le(h, r.summary.p95);
    sha256_update_f64_le(h, r.summary.p99);
    sha256_update_f64_le(h, r.summary.var_95);
    sha256_update_f64_le(h, r.summary.cvar_95);
    sha256_update_f64_le(h, r.summary.var_99);
    sha256_update_f64_le(h, r.summary.cvar_99);

    sha256_update_u64_le(h, static_cast<std::uint64_t>(r.state_means.size()));
    for (double m : r.state_means) sha256_update_f64_le(h, m);
    sha256_update_u64_le(h, static_cast<std::uint64_t>(r.final_state_exact.size()));
    for (const auto& e : r.final_state_exact) sha256_update_str(h, e);
    sha256_update_u64_le(h, static_cast<std::uint64_t>(r.final_intervals.size()));
    for (const auto& iv : r.final_intervals) {
        sha256_update_f64_le(h, iv.lo);
        sha256_update_f64_le(h, iv.hi);
    }

    sha256_update_u64_le(h, r.has_witness ? 1ULL : 0ULL);
    if (r.has_witness) {
        const auto& w = r.min_violating_witness;
        sha256_update_u64_le(h, w.trajectory_id);
        sha256_update_str(h, w.violated_invariant_id);
        sha256_update_f64_le(h, w.min_margin);
        sha256_update_u64_le(h, w.violation_step_or_time_ns);
        for (double p : w.parameter_point) sha256_update_f64_le(h, p);
        sha256_update_u64_le(h, static_cast<std::uint64_t>(w.ordered_events.size()));
        for (const auto& ev : w.ordered_events) {
            sha256_update_u64_le(h, ev.step_or_time_ns);
            sha256_update_u64_le(h, ev.priority);
            sha256_update_u64_le(h, ev.event_id);
            sha256_update_str(h, ev.transition_id);
            for (double sv : ev.state_snapshot) sha256_update_f64_le(h, sv);
        }
    }
    return hex(h.finish());
}

} // namespace

SweepReceipt run_kernel_sweep(const KernelModelSpec& spec, const ParallelForFn& executor) {
    SweepReceipt receipt;
    receipt.model_id = spec.model_id;
    receipt.master_seed = spec.determinism.master_seed;

    // Step 1: < 1 ms provenance pre-flight gate before trajectory 0 (CHORA-INV-03).
    const PreflightReport pf = validate_provenance(spec.parameters, spec.provenance_policy);
    receipt.input_provenance_merkle_root = pf.input_provenance_merkle_root;
    receipt.exploratory_assumptions = pf.exploratory_assumptions;
    receipt.missing_parameters = pf.missing_parameters;
    receipt.rejected_parameters = pf.rejected_parameters;

    // Compute model_sha256 even when halted at preflight.
    if (!spec.canonical_model_json.empty()) {
        receipt.model_sha256 = sha256Hex(spec.canonical_model_json);
    } else {
        Sha256 mh;
        sha256_update_str(mh, spec.model_id);
        sha256_update_str(mh, pf.input_provenance_merkle_root);
        sha256_update_u64_le(mh, spec.determinism.master_seed);
        receipt.model_sha256 = hex(mh.finish());
    }

    if (pf.status == PreflightStatus::NeedsParameters) {
        receipt.status = "needs_parameters";
        receipt.trajectories_executed = 0;
        receipt.output_sha256 = compute_receipt_output_sha256(receipt);
        return receipt;
    }
    if (pf.status == PreflightStatus::ProvenanceRejected) {
        receipt.status = "provenance_rejected";
        receipt.trajectories_executed = 0;
        receipt.output_sha256 = compute_receipt_output_sha256(receipt);
        return receipt;
    }

    const CompiledKernelModel compiled = compile_kernel_model(spec);
    receipt.model_sha256 = compiled.model_sha256;

    const std::uint32_t total = std::max<std::uint32_t>(1u, spec.determinism.trajectories);
    auto run_for = [&](std::size_t count, const std::function<void(std::size_t)>& fn) {
        if (executor) {
            executor(count, fn);
        } else {
            for (std::size_t i = 0; i < count; ++i) fn(i);
        }
    };

    std::vector<std::vector<double>> points;
    std::vector<TrajectoryResult> results(total);

    if (spec.sampler == SamplerKind::BoundaryHunt && total >= 4) {
        // Two-phase deterministic adaptive boundary seeker concentrating near invariant_margin -> 0.
        const std::uint32_t phase1 = total / 2;
        const std::uint32_t phase2 = total - phase1;
        points = generate_sample_points(spec.parameters, phase1, spec.determinism.master_seed, SamplerKind::Sobol);
        points.resize(total, std::vector<double>(spec.parameters.size(), 0.0));

        run_for(phase1, [&](std::size_t i) {
            results[i] = run_trajectory(compiled, static_cast<std::uint64_t>(i), points[i], false);
        });

        // Deterministic top-K anchors closest to margin == 0 (preferring negative or smallest |margin|).
        std::vector<std::size_t> order(phase1);
        std::iota(order.begin(), order.end(), 0);
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            const double ma = std::fabs(results[a].min_margin);
            const double mb = std::fabs(results[b].min_margin);
            if (ma != mb) return ma < mb;
            return results[a].trajectory_id < results[b].trajectory_id;
        });
        const std::size_t k_anchors = std::min<std::size_t>(std::max<std::size_t>(1, phase1 / 8), 16);

        for (std::uint32_t j = 0; j < phase2; ++j) {
            const std::uint32_t tid = phase1 + j;
            const std::size_t anchor_idx = order[j % k_anchors];
            const double shrink = 0.15 / (1.0 + 0.05 * static_cast<double>(j / k_anchors));
            for (std::size_t d = 0; d < spec.parameters.size(); ++d) {
                const auto& p = spec.parameters[d];
                if (!p.has_range || p.range_hi <= p.range_lo) {
                    points[tid][d] = p.value_f64;
                    continue;
                }
                const double span = p.range_hi - p.range_lo;
                const double z = philox_normal(spec.determinism.master_seed, tid, 0x42484E54ULL, d);
                double cand = points[anchor_idx][d] + z * shrink * span;
                if (cand < p.range_lo) cand = p.range_lo;
                if (cand > p.range_hi) cand = p.range_hi;
                points[tid][d] = cand;
            }
        }

        run_for(phase2, [&](std::size_t j) {
            const std::size_t tid = phase1 + j;
            results[tid] = run_trajectory(compiled, static_cast<std::uint64_t>(tid), points[tid], false);
        });
    } else {
        points = generate_sample_points(spec.parameters, total, spec.determinism.master_seed, spec.sampler);
        run_for(total, [&](std::size_t i) {
            results[i] = run_trajectory(compiled, static_cast<std::uint64_t>(i), points[i], false);
        });
    }

    // Step 2: Canonical fixed_tree_4 reductions (thread-count & schedule invariant!).
    std::vector<double> margins(total);
    std::vector<std::uint64_t> viol_flags(total);
    for (std::size_t i = 0; i < total; ++i) {
        margins[i] = results[i].min_margin;
        viol_flags[i] = results[i].violated ? 1ULL : 0ULL;
    }

    receipt.trajectories_executed = total;
    receipt.violations_count = fixed_tree_4_sum_u64(viol_flags);
    receipt.status = receipt.violations_count > 0 ? "invariant_violated" : "verified_envelope";

    std::vector<double> sorted_margins = margins;
    std::stable_sort(sorted_margins.begin(), sorted_margins.end());

    receipt.summary.mean_margin = fixed_tree_4_mean(margins);
    receipt.summary.min_margin = sorted_margins.front();
    receipt.summary.max_margin = sorted_margins.back();
    receipt.summary.p01 = sorted_quantile(sorted_margins, 0.01);
    receipt.summary.p05 = sorted_quantile(sorted_margins, 0.05);
    receipt.summary.p10 = sorted_quantile(sorted_margins, 0.10);
    receipt.summary.p50 = sorted_quantile(sorted_margins, 0.50);
    receipt.summary.p90 = sorted_quantile(sorted_margins, 0.90);
    receipt.summary.p95 = sorted_quantile(sorted_margins, 0.95);
    receipt.summary.p99 = sorted_quantile(sorted_margins, 0.99);
    receipt.summary.var_95 = receipt.summary.p05;
    receipt.summary.cvar_95 = tail_cvar_fixed_tree(sorted_margins, 0.05);
    receipt.summary.var_99 = receipt.summary.p01;
    receipt.summary.cvar_99 = tail_cvar_fixed_tree(sorted_margins, 0.01);

    const std::size_t n_state = spec.state.size();
    receipt.state_means.resize(n_state, 0.0);
    std::vector<double> col(total);
    for (std::size_t s = 0; s < n_state; ++s) {
        for (std::size_t i = 0; i < total; ++i) col[i] = results[i].final_state[s];
        receipt.state_means[s] = fixed_tree_4_mean(col);
    }

    if (spec.numeric_domain == NumericDomain::FixedU256 || spec.numeric_domain == NumericDomain::FixedI128) {
        receipt.final_state_exact = results[0].final_state_exact;
    }
    if (spec.numeric_domain == NumericDomain::IntervalF64) {
        receipt.final_intervals = results[0].final_intervals;
    }

    // Extract minimal violating witness deterministically via fixed_tree_4 and replay with full event log.
    if (receipt.violations_count > 0) {
        const std::size_t widx = fixed_tree_4_min_witness_idx(results);
        receipt.has_witness = true;
        receipt.min_violating_witness = run_trajectory(compiled, results[widx].trajectory_id,
                                                       points[widx], true);
    }

    receipt.output_sha256 = compute_receipt_output_sha256(receipt);
    return receipt;
}

} // namespace chora::core
