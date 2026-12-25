#pragma once

// Pure C++17 composable dynamical steppers:
//  1. discrete_step  (x_{t+1} = f(x_t, u_t, xi_t))
//  2. des_calendar   (binary-heap (timestamp_ns, priority, event_id, payload) DES)
//  3. ode_hybrid     (RK4, semi-implicit symplectic Euler, adaptive Dormand-Prince RK45 + zero-crossing)
//  4. hybrid_des_ode (DES calendar coupled with continuous ODE integration)

#include "chora/core/philox.h"
#include "chora/core/provenance.h"
#include "chora/core/vm.h"

#include <cstdint>
#include <string>
#include <vector>

namespace chora::core {

enum class KernelMode : std::uint8_t {
    DiscreteStep = 0,
    DesCalendar = 1,
    OdeHybrid = 2,
    HybridDesOde = 3,
    FixedPointEval = 4,
};

enum class OdeIntegrator : std::uint8_t {
    Rk4 = 0,
    SymplecticEuler = 1,
    Rk45 = 2,
};

enum class SamplerKind : std::uint8_t {
    MonteCarlo = 0,
    Lhs = 1,
    Sobol = 2,
    BoundaryHunt = 3,
};

struct StateVarSpec {
    std::string name;
    std::string type = "f64";
    double init_f64 = 0.0;
    std::string init_exact;
    double init_lo = 0.0;
    double init_hi = 0.0;
    bool is_momentum = false; // for symplectic_euler (momentum updated first, position second)
};

enum class DistKind : std::uint8_t {
    Uniform = 0,
    Normal = 1,
    Lognormal = 2,
    Exponential = 3,
    Poisson = 4,
};

struct StochasticSpec {
    std::string name;
    DistKind dist = DistKind::Normal;
    double p1 = 0.0; // min / mu / rate / mean
    double p2 = 1.0; // max / sigma
};

struct AssignmentSpec {
    std::string target;
    std::string expr;
};

struct TransitionSpec {
    std::string id;
    std::string trigger; // "", "poisson_rate(r)", "every_ns(dt)", "delay_ns(d)", "zero_crossing"
    std::string guard;   // optional boolean expression
    std::vector<AssignmentSpec> assignments;
    std::uint32_t priority = 0;
    // ODE RHS: maps state variable name -> derivative expression (dx/dt)
    std::vector<AssignmentSpec> ode_rhs;
    // Optional zero-crossing event expression g(x) == 0 for ode_hybrid
    std::string event_expr;
};

struct InvariantSpec {
    std::string id;
    std::string expr;        // boolean invariant expression (must hold)
    std::string margin_expr; // scalar margin (>= 0 safe, < 0 violated)
};

struct DeterminismSpec {
    std::uint64_t master_seed = 0;
    std::uint32_t trajectories = 1;
    std::uint64_t horizon_ns = 0;
    std::uint32_t steps = 100;
    double dt = 0.01;
    OdeIntegrator integrator = OdeIntegrator::Rk4;
    double rtol = 1e-6;
    double atol = 1e-9;
    std::uint32_t max_events = 100000;
    std::uint32_t threads = 1;
};

struct KernelModelSpec {
    std::string model_id;
    KernelMode mode = KernelMode::DiscreteStep;
    SamplerKind sampler = SamplerKind::MonteCarlo;
    NumericDomain numeric_domain = NumericDomain::F64;
    DeterminismSpec determinism;
    ProvenancePolicy provenance_policy;
    std::vector<ParameterSpec> parameters;
    std::vector<StateVarSpec> state;
    std::vector<StochasticSpec> stochastic;
    std::vector<TransitionSpec> transitions;
    std::vector<InvariantSpec> invariants;
    std::string canonical_model_json; // optional canonical JSON from shell for exact model_sha256
};

struct WitnessEvent {
    std::uint64_t step_or_time_ns = 0;
    std::uint32_t priority = 0;
    std::uint64_t event_id = 0;
    std::string transition_id;
    std::vector<double> state_snapshot;
};

struct TrajectoryResult {
    std::uint64_t trajectory_id = 0;
    bool violated = false;
    std::string violated_invariant_id;
    double min_margin = 0.0;
    std::uint64_t violation_step_or_time_ns = 0;
    std::vector<double> parameter_point;
    std::vector<double> final_state;
    std::vector<std::string> final_state_exact; // populated for fixed_u256/fixed_i128
    std::vector<IntervalF64> final_intervals;   // populated for interval_f64
    std::vector<WitnessEvent> ordered_events;   // recorded on demand or for witness
};

// Pre-compiled model ready for allocation-free per-trajectory execution.
struct CompiledKernelModel {
    KernelModelSpec spec;
    SymbolTable symbols;
    std::vector<std::uint32_t> param_slots;
    std::vector<std::uint32_t> state_slots;
    std::vector<std::uint32_t> stoch_slots;
    std::uint32_t time_slot = 0;
    std::uint32_t step_slot = 0;
    std::uint32_t dt_slot = 0;

    struct CompiledAssignment {
        std::uint32_t target_state_idx = 0;
        BytecodeProgram prog;
    };
    struct CompiledTransition {
        std::string id;
        std::uint32_t priority = 0;
        enum class TriggerKind : std::uint8_t { Always, PoissonRate, EveryNs, DelayNs, ZeroCrossing };
        TriggerKind trigger_kind = TriggerKind::Always;
        bool has_trigger_expr = false;
        BytecodeProgram trigger_prog;
        bool has_guard = false;
        BytecodeProgram guard_prog;
        bool has_event_expr = false;
        BytecodeProgram event_prog;
        std::vector<CompiledAssignment> assignments;
        std::vector<CompiledAssignment> ode_rhs;
    };
    struct CompiledInvariant {
        std::string id;
        bool has_expr = false;
        BytecodeProgram expr_prog;
        bool has_margin = false;
        BytecodeProgram margin_prog;
    };

    std::vector<CompiledTransition> transitions;
    std::vector<CompiledInvariant> invariants;
    std::string model_sha256;
};

CompiledKernelModel compile_kernel_model(const KernelModelSpec& spec);

// Run a single trajectory under the model's stepper (discrete_step, des_calendar, ode_hybrid, hybrid_des_ode, fixed_point_eval).
TrajectoryResult run_trajectory(const CompiledKernelModel& compiled,
                                std::uint64_t trajectory_id,
                                const std::vector<double>& param_point,
                                bool record_events = false);

// Direct binary-heap DES calendar utility exposed for unit tests and steppers.
struct DesEvent {
    std::uint64_t timestamp_ns = 0;
    std::uint32_t priority = 0;
    std::uint64_t event_id = 0;
    std::uint32_t transition_idx = 0;
    double payload = 0.0;
};

class DesCalendarHeap {
public:
    void push(const DesEvent& ev);
    bool empty() const { return heap_.empty(); }
    std::size_t size() const { return heap_.size(); }
    const DesEvent& top() const { return heap_.front(); }
    DesEvent pop();
    void clear() { heap_.clear(); }

private:
    static bool less(const DesEvent& a, const DesEvent& b);
    std::vector<DesEvent> heap_;
};

} // namespace chora::core
