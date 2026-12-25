#pragma once

// Pure C++17 samplers (monte_carlo, lhs, sobol, boundary_hunt), canonical fixed_tree_4 parallel
// reduction, and complete sweep engine (zero I/O, zero thread headers inside src/core/).

#include "chora/core/philox.h"
#include "chora/core/provenance.h"
#include "chora/core/steppers.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace chora::core {

// Sobol low-discrepancy point in (0, 1) with deterministic digital shift from master_seed.
double sobol_sample(std::uint64_t master_seed, std::uint64_t index, std::uint32_t dim);

// Generate N parameter points in [range_lo, range_hi] (or fixed value when !has_range).
std::vector<std::vector<double>> generate_sample_points(
    const std::vector<ParameterSpec>& params,
    std::uint32_t count,
    std::uint64_t master_seed,
    SamplerKind kind);

// Canonical fixed 4-ary tree reductions — independent of thread count or completion order.
double fixed_tree_4_sum(const std::vector<double>& values);
double fixed_tree_4_mean(const std::vector<double>& values);
std::uint64_t fixed_tree_4_sum_u64(const std::vector<std::uint64_t>& values);

// Strict total-order comparison for minimal violating witness selection:
// prefers violated=true, then smallest margin, then earliest step/time, then smallest trajectory_id.
bool witness_better(const TrajectoryResult& a, const TrajectoryResult& b);
std::size_t fixed_tree_4_min_witness_idx(const std::vector<TrajectoryResult>& results);

struct QuantileSummary {
    double mean_margin = 0.0;
    double min_margin = 0.0;
    double max_margin = 0.0;
    double p01 = 0.0;
    double p05 = 0.0;
    double p10 = 0.0;
    double p50 = 0.0;
    double p90 = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
    double var_95 = 0.0;  // 5th percentile loss/margin tail
    double cvar_95 = 0.0; // fixed_tree_4 average of worst 5%
    double var_99 = 0.0;  // 1st percentile
    double cvar_99 = 0.0; // fixed_tree_4 average of worst 1%
};

struct SweepReceipt {
    std::string status; // verified_envelope | invariant_violated | needs_parameters | provenance_rejected | budget_exceeded
    std::string model_id;
    std::string model_sha256;
    std::string input_provenance_merkle_root;
    std::uint64_t master_seed = 0;
    std::string output_sha256;
    std::uint64_t trajectories_executed = 0;
    std::uint64_t violations_count = 0;
    bool exploratory_assumptions = false;
    std::vector<std::string> missing_parameters;
    std::vector<std::string> rejected_parameters;
    QuantileSummary summary;
    std::vector<double> state_means;
    std::vector<std::string> final_state_exact; // for fixed_u256 / fixed_i128
    std::vector<IntervalF64> final_intervals;   // for interval_f64
    bool has_witness = false;
    TrajectoryResult min_violating_witness;
};

// Parallel executor callback: runs fn(i) for i in [0, count). Default is sequential.
using ParallelForFn = std::function<void(std::size_t count, const std::function<void(std::size_t)>& fn)>;

SweepReceipt run_kernel_sweep(const KernelModelSpec& spec, const ParallelForFn& executor = nullptr);

} // namespace chora::core
