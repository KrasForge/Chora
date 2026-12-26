#include "check.h"
#include "chora/core/csr_kernel.h"
#include "chora/core/fixed.h"
#include "chora/core/math.h"
#include "chora/core/parallel.h"
#include "chora/core/philox.h"
#include "chora/core/provenance.h"
#include "chora/core/steppers.h"
#include "chora/core/sweep.h"
#include "chora/core/vm.h"

#include <chrono>
#include <cmath>
#include <vector>

using namespace chora::core;

namespace {

void test_provenance_preflight() {
    std::vector<ParameterSpec> params;
    ParameterSpec p1;
    p1.key = "max_worktrees";
    p1.type = "u64";
    p1.has_value = true;
    p1.value_f64 = 12.0;
    p1.source_kind = SourceKind::AstExtracted;
    p1.source_ref = "repo://Praxis/src/praxis/worktree.py#L42";
    params.push_back(p1);

    ParameterSpec p2;
    p2.key = "flock_timeout_ms";
    p2.type = "u64";
    p2.status_unbound = true;
    p2.source_kind = SourceKind::Unbound;
    params.push_back(p2);

    ProvenancePolicy strict{false, true};
    const auto t0 = std::chrono::steady_clock::now();
    const auto rep = validate_provenance(params, strict);
    const auto t1 = std::chrono::steady_clock::now();
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
    CHECK(us < 1000); // < 1 ms requirement
    CHECK(rep.status == PreflightStatus::NeedsParameters);
    CHECK(rep.missing_parameters.size() == 1);
    CHECK(rep.missing_parameters[0] == "flock_timeout_ms");
    CHECK(rep.input_provenance_merkle_root.size() == 64);

    // Caller assumed rejected when allow_caller_assumed == false
    params[1].status_unbound = false;
    params[1].has_value = true;
    params[1].value_f64 = 30000.0;
    params[1].source_kind = SourceKind::CallerAssumed;
    const auto rep_rej = validate_provenance(params, strict);
    CHECK(rep_rej.status == PreflightStatus::ProvenanceRejected);
    CHECK(rep_rej.rejected_parameters.size() == 1);
    CHECK(rep_rej.rejected_parameters[0] == "flock_timeout_ms");

    // Allowed when allow_caller_assumed == true, marked exploratory
    ProvenancePolicy exploratory{true, true};
    const auto rep_ok = validate_provenance(params, exploratory);
    CHECK(rep_ok.status == PreflightStatus::Ok);
    CHECK(rep_ok.exploratory_assumptions == true);

    // Mutating 1 digest changes input_provenance_merkle_root
    auto mutated = params;
    mutated[0].source_digest = "sha256:deadbeef";
    const auto rep_mut = validate_provenance(mutated, exploratory);
    CHECK(rep_mut.input_provenance_merkle_root != rep_ok.input_provenance_merkle_root);

    // ADR-0022 LAPLACE-308: laplace_calibrated requires a valid sha256:<64-hex> source_digest (CHORA-INV-03)
    CHECK(parse_source_kind("laplace_calibrated") == SourceKind::LaplaceCalibrated);
    CHECK(std::string(source_kind_name(SourceKind::LaplaceCalibrated)) == "laplace_calibrated");

    ParameterSpec lp;
    lp.key = "fsync_stall_ms";
    lp.type = "f64";
    lp.has_value = true;
    lp.value_f64 = 12.5;
    lp.has_range = true;
    lp.range_lo = 2.0;
    lp.range_hi = 65.0;
    lp.source_kind = SourceKind::LaplaceCalibrated;
    lp.source_ref = "laplace://histogram/fsync_stall_ms";
    // Missing digest fails closed with provenance_rejected
    const auto rep_lp_missing = validate_provenance({lp}, strict);
    CHECK(rep_lp_missing.status == PreflightStatus::ProvenanceRejected);
    CHECK(rep_lp_missing.rejected_parameters.size() == 1);
    CHECK(rep_lp_missing.rejected_parameters[0] == "fsync_stall_ms");
    // Malformed digest fails closed with provenance_rejected
    lp.source_digest = "sha256:deadbeef";
    const auto rep_lp_short = validate_provenance({lp}, strict);
    CHECK(rep_lp_short.status == PreflightStatus::ProvenanceRejected);
    // Valid 64-hex sha256: digest passes
    lp.source_digest = "sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const auto rep_lp_ok = validate_provenance({lp}, strict);
    CHECK(rep_lp_ok.status == PreflightStatus::Ok);
    CHECK(rep_lp_ok.exploratory_assumptions == false);
}

void test_fixed_u256_i128_interval_and_vm() {
    // Solidity PRBMath / FullMath / Aave WadRayMath 1-wei rounding exactness
    const U256 wad = U256::wad();
    const U256 ray = U256::ray();

    // 1.5 WAD * 1.5 WAD = 2.25 WAD
    const U256 a = U256::from_dec("1500000000000000000");
    CHECK(U256::wad_mul(a, a, RoundingMode::Floor).to_dec() == "2250000000000000000");

    // 1-wei rounding test: (1e18 + 1) * 3 / 1e18 = 3 + 3/1e18
    // floor -> 3, ceil -> 4, half_up -> 3
    const U256 one_wad_plus_1 = U256::add_checked(wad, U256::one());
    CHECK(U256::wad_mul(one_wad_plus_1, U256(3), RoundingMode::Floor) == U256(3));
    CHECK(U256::wad_mul(one_wad_plus_1, U256(3), RoundingMode::Ceil) == U256(4));
    CHECK(U256::wad_mul(one_wad_plus_1, U256(3), RoundingMode::HalfUp) == U256(3));

    // Exact halfway test: (1 * (WAD/2)) / WAD => floor=0, ceil=1, half_up=1 (Aave WadRayMath!)
    const U256 half_wad = U256::half_wad();
    CHECK(U256::wad_mul(U256::one(), half_wad, RoundingMode::Floor) == U256::zero());
    CHECK(U256::wad_mul(U256::one(), half_wad, RoundingMode::Ceil) == U256::one());
    CHECK(U256::wad_mul(U256::one(), half_wad, RoundingMode::HalfUp) == U256::one());

    // Just below halfway: (WAD/2 - 1) => half_up=0, ceil=1
    const U256 below_half = U256::sub_checked(half_wad, U256::one());
    CHECK(U256::wad_mul(U256::one(), below_half, RoundingMode::HalfUp) == U256::zero());
    CHECK(U256::wad_mul(U256::one(), below_half, RoundingMode::Ceil) == U256::one());

    // rayDiv 1-wei precision (Aave WadRayMath: (a * RAY + b/2) / b)
    // a = 1, b = 3 => (10^27) / 3 = 333333333333333333333333333 rem 1
    CHECK(U256::ray_div(U256::one(), U256(3), RoundingMode::Floor).to_dec() == "333333333333333333333333333");
    CHECK(U256::ray_div(U256::one(), U256(3), RoundingMode::Ceil).to_dec() == "333333333333333333333333334");
    CHECK(U256::ray_div(U256::one(), U256(3), RoundingMode::HalfUp).to_dec() == "333333333333333333333333333");
    // a = 2, b = 3 => (2*10^27) / 3 = 666666666666666666666666666 rem 2 -> half_up rounds up!
    CHECK(U256::ray_div(U256(2), U256(3), RoundingMode::Floor).to_dec() == "666666666666666666666666666");
    CHECK(U256::ray_div(U256(2), U256(3), RoundingMode::HalfUp).to_dec() == "666666666666666666666666667");

    // 512-bit intermediate product (FullMath.mulDiv phantom overflow avoidance):
    // a = 2^200, b = 2^200, denom = 2^180 => exact result = 2^220
    const U256 two_200(0, 0, 0, 1ULL << 8);   // bit 200 = 3*64 + 8
    const U256 two_180(0, 0, 1ULL << 52, 0);  // bit 180 = 2*64 + 52
    const U256 two_220(0, 0, 0, 1ULL << 28);  // bit 220 = 3*64 + 28
    CHECK(U256::mul_div_floor(two_200, two_200, two_180) == two_220);

    // Overflow & div-by-zero traps
    CHECK(rejection([&]() { (void)U256::add_checked(U256::max_value(), U256::one()); }) == "fixed.overflow");
    CHECK(rejection([&]() { (void)U256::sub_checked(U256::zero(), U256::one()); }) == "fixed.underflow");
    CHECK(rejection([&]() { (void)U256::div_checked(U256::one(), U256::zero()); }) == "fixed.div_zero");
    CHECK(rejection([&]() { (void)U256::mul_div_floor(U256::max_value(), U256::max_value(), U256::one()); }) == "fixed.overflow");

    // I128 signed arithmetic & rounding
    CHECK(I128::div_checked(I128(-7), I128(2), RoundingMode::Floor) == I128(-4));
    CHECK(I128::div_checked(I128(-7), I128(2), RoundingMode::Ceil) == I128(-3));
    CHECK(I128::wad_mul(I128::from_dec("-1500000000000000000"), I128::from_dec("2000000000000000000"), RoundingMode::Floor).to_dec() == "-3000000000000000000");
    CHECK(rejection([&]() { (void)I128::neg_checked(I128::min_value()); }) == "fixed.overflow");

    // IntervalF64 outward containment
    const IntervalF64 ix(0.99, 1.01), iy(1.98, 2.02);
    const IntervalF64 iz = IntervalF64::div(IntervalF64::mul(ix, iy), IntervalF64(3.0, 3.0));
    CHECK(iz.contains((1.0 * 2.0) / 3.0));
    CHECK(iz.lo < (0.99 * 1.98) / 3.0);
    CHECK(iz.hi > (1.01 * 2.02) / 3.0);

    // Bytecode VM across f64, fixed_u256, interval_f64
    SymbolTable syms;
    const auto sx = syms.intern("x");
    const auto sy = syms.intern("y");
    const auto pf = compile_expr("sin(x) * sin(x) + cos(x) * cos(x)", syms, NumericDomain::F64);
    double fslots[2] = {1.2345, 0.0};
    CHECK(std::fabs(eval_f64(pf, fslots, 2) - 1.0) < 1e-14);

    const auto pu = compile_expr("wad_mul_half_up(x, y) + ray_div_ceil(1, 3)", syms, NumericDomain::FixedU256);
    U256 uslots[2] = {U256::from_dec("1500000000000000000"), U256::from_dec("2000000000000000000")};
    const U256 ures = eval_u256(pu, uslots, 2);
    CHECK(ures == U256::add_checked(U256::from_dec("3000000000000000000"), U256::from_dec("333333333333333333333333334")));
    (void)sx; (void)sy; (void)ray;
}

void test_q64_96_uniswap_v3_and_vm() {
    // CHORA-232: Exact Q64.96 (2^96 scale) Uniswap v3 FullMath / SqrtPriceMath 1-ULP parity
    const U256 q96 = U256::q96();
    CHECK(q96.to_dec() == "79228162514264337593543950336");
    CHECK(q64_96_from_u64(0) == U256::zero());
    CHECK(q64_96_from_u64(1) == q96);
    CHECK(q64_96_from_u64(4) == U256::mul_checked(U256(4), q96));

    // Exact square roots of perfect squares in Q64.96
    CHECK(q64_96_sqrt(U256::zero(), RoundingMode::Floor) == U256::zero());
    CHECK(q64_96_sqrt(U256::zero(), RoundingMode::Ceil) == U256::zero());
    CHECK(q64_96_sqrt(q96, RoundingMode::Floor) == q96);
    CHECK(q64_96_sqrt(q96, RoundingMode::Ceil) == q96);
    CHECK(q64_96_sqrt(q64_96_from_u64(4), RoundingMode::Floor) == q64_96_from_u64(2));
    CHECK(q64_96_sqrt(q64_96_from_u64(4), RoundingMode::HalfUp) == q64_96_from_u64(2));

    // Exact 1-ULP sqrtPriceX96 reference vectors: sqrt(2), sqrt(3), sqrt(2000)
    const U256 sqrt2_fl = q64_96_sqrt(q64_96_from_u64(2), RoundingMode::Floor);
    const U256 sqrt2_ce = q64_96_sqrt(q64_96_from_u64(2), RoundingMode::Ceil);
    const U256 sqrt2_hu = q64_96_sqrt(q64_96_from_u64(2), RoundingMode::HalfUp);
    CHECK(sqrt2_fl.to_dec() == "112045541949572279837463876454");
    CHECK(sqrt2_ce.to_dec() == "112045541949572279837463876455");
    CHECK(sqrt2_hu == sqrt2_ce); // remainder > s => HalfUp rounds up

    const U256 sqrt3_fl = q64_96_sqrt(q64_96_from_u64(3), RoundingMode::Floor);
    const U256 sqrt3_ce = q64_96_sqrt(q64_96_from_u64(3), RoundingMode::Ceil);
    const U256 sqrt3_hu = q64_96_sqrt(q64_96_from_u64(3), RoundingMode::HalfUp);
    CHECK(sqrt3_fl.to_dec() == "137227202865029797602485611888");
    CHECK(sqrt3_ce.to_dec() == "137227202865029797602485611889");
    CHECK(sqrt3_hu == sqrt3_fl); // remainder <= s => HalfUp rounds down

    const U256 sqrt2000_fl = q64_96_sqrt(q64_96_from_u64(2000), RoundingMode::Floor);
    const U256 sqrt2000_ce = q64_96_sqrt(q64_96_from_u64(2000), RoundingMode::Ceil);
    const U256 sqrt2000_hu = q64_96_sqrt(q64_96_from_u64(2000), RoundingMode::HalfUp);
    CHECK(sqrt2000_fl.to_dec() == "3543191142285914205922034323214");
    CHECK(sqrt2000_ce.to_dec() == "3543191142285914205922034323215");
    CHECK(sqrt2000_hu == sqrt2000_ce);
    // Exact 1-ULP bracket: sqrt2000_fl^2 / Q96 <= 2000*Q96 <= sqrt2000_ce^2 / Q96
    CHECK(q64_96_mul(sqrt2000_fl, sqrt2000_fl, RoundingMode::Floor) <= q64_96_from_u64(2000));
    CHECK(q64_96_mul(sqrt2000_ce, sqrt2000_ce, RoundingMode::Ceil) >= q64_96_from_u64(2000));

    // Uniswap v3 SqrtPriceMath.getAmount1Delta(Q96, sqrt(2000)*Q96, L=1e18): mulDiv(L, delta, Q96)
    const U256 liq = U256::wad();
    const U256 delta = U256::sub_checked(sqrt2000_fl, q96);
    CHECK(q64_96_mul(liq, delta, RoundingMode::Floor).to_dec() == "43721359549995793928");
    CHECK(q64_96_mul(liq, delta, RoundingMode::Ceil).to_dec() == "43721359549995793929");
    CHECK(q64_96_mul(liq, delta, RoundingMode::HalfUp).to_dec() == "43721359549995793928");

    // Uniswap v3 SqrtPriceMath.getNextSqrtPriceFromAmount1RoundingDown: (amount << 96) / L
    const U256 amt = U256::from_dec("1234567890123456789012345");
    const U256 liq2 = U256::from_dec("9876543210987654321");
    CHECK(q64_96_div(amt, liq2, RoundingMode::Floor).to_dec() == "9903520224037213336515874368834062");
    CHECK(q64_96_div(amt, liq2, RoundingMode::Ceil).to_dec() == "9903520224037213336515874368834063");
    CHECK(q64_96_div(amt, liq2, RoundingMode::HalfUp).to_dec() == "9903520224037213336515874368834063");

    // Exact halfway rounding boundary at 2^95
    const U256 half_q96 = U256::half_q96();
    CHECK(q64_96_mul(U256::one(), half_q96, RoundingMode::Floor) == U256::zero());
    CHECK(q64_96_mul(U256::one(), half_q96, RoundingMode::Ceil) == U256::one());
    CHECK(q64_96_mul(U256::one(), half_q96, RoundingMode::HalfUp) == U256::one());
    CHECK(q64_96_mul(U256::one(), U256::sub_checked(half_q96, U256::one()), RoundingMode::HalfUp) == U256::zero());

    // 512-bit intermediate phantom overflow avoidance: (2^180 * 2^160) / 2^96 = 2^244
    const U256 two_180(0, 0, 1ULL << 52, 0);
    const U256 two_160(0, 0, 1ULL << 32, 0);
    const U256 two_244(0, 0, 0, 1ULL << 52);
    CHECK(q64_96_mul(two_180, two_160, RoundingMode::Floor) == two_244);

    // Checked 256-bit overflow & div-by-zero traps
    const U256 two_200(0, 0, 0, 1ULL << 8);
    CHECK(rejection([&]() { (void)q64_96_mul(two_200, two_200, RoundingMode::Floor); }) == "fixed.overflow");
    CHECK(rejection([&]() { (void)q64_96_div(two_200, U256::one(), RoundingMode::Floor); }) == "fixed.overflow");
    CHECK(rejection([&]() { (void)q64_96_div(U256::one(), U256::zero(), RoundingMode::Floor); }) == "fixed.div_zero");

    // Bytecode VM Q64.96 opcodes + Q96 constant
    SymbolTable syms;
    syms.intern("liq");
    syms.intern("amt");
    syms.intern("price_int");
    const auto p_sqrt = compile_expr("q64_96_sqrt_floor(q64_96_from_u64(price_int))", syms, NumericDomain::FixedU256);
    const auto p_amt1 = compile_expr("q64_96_mul_ceil(liq, q64_96_sqrt_floor(q64_96_from_u64(price_int)) - Q96)", syms, NumericDomain::FixedU256);
    const auto p_div = compile_expr("q64_96_div_half_up(amt, liq)", syms, NumericDomain::FixedU256);
    U256 slots[3] = {liq, amt, U256(2000)};
    CHECK(eval_u256(p_sqrt, slots, 3) == sqrt2000_fl);
    CHECK(eval_u256(p_amt1, slots, 3).to_dec() == "43721359549995793929");
    slots[0] = liq2;
    CHECK(eval_u256(p_div, slots, 3).to_dec() == "9903520224037213336515874368834063");

    // q64_96_from_u64 VM overflow trap on operand >= 2^64
    const auto p_ovf = compile_expr("q64_96_from_u64(Q96)", syms, NumericDomain::FixedU256);
    CHECK(rejection([&]() { (void)eval_u256(p_ovf, slots, 3); }) == "fixed.overflow");
}

void test_sab_chora_02_25k_determinism() {
    // SAB-CHORA-02: 25,000-iteration ode_hybrid + fixed_u256 (WAD/RAY/Q64.96) threads=1 vs threads=8 bit-exactness
    auto run_threads = [](const KernelModelSpec& spec, int th) {
        return run_kernel_sweep(spec, [th](std::size_t n, const std::function<void(std::size_t)>& fn) {
            chora::parallel(n, th, fn);
        });
    };

    // 1. 25,000-trajectory ode_hybrid thermal RC sweep
    KernelModelSpec ode;
    ode.model_id = "sab_chora_02_ode_25k";
    ode.mode = KernelMode::OdeHybrid;
    ode.sampler = SamplerKind::Lhs;
    ode.determinism.master_seed = 20261226;
    ode.determinism.trajectories = 25000;
    ode.determinism.steps = 8;
    ode.determinism.dt = 0.05;
    ode.determinism.integrator = OdeIntegrator::Rk4;
    ode.parameters.push_back({"power_w", "f64", true, 5.0, "", true, 2.0, 9.0, false, SourceKind::MorpheLumped, "morphe://rc", "sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"});
    ode.parameters.push_back({"r_th", "f64", true, 10.0, "", false, 0.0, 0.0, false, SourceKind::MorpheLumped, "morphe://rc", ""});
    ode.parameters.push_back({"c_th", "f64", true, 0.5, "", false, 0.0, 0.0, false, SourceKind::MorpheLumped, "morphe://rc", ""});
    ode.state.push_back({"temp_c", "f64", 25.0, "", 0.0, 0.0, false});
    TransitionSpec tr_ode;
    tr_ode.id = "thermal_rc";
    tr_ode.ode_rhs.push_back({"temp_c", "(power_w - (temp_c - 25.0) / r_th) / c_th"});
    ode.transitions.push_back(tr_ode);
    ode.invariants.push_back({"t_limit", "temp_c <= 85.0", "85.0 - temp_c"});

    const auto o1 = run_threads(ode, 1);
    const auto o8 = run_threads(ode, 8);
    CHECK(o1.trajectories_executed == 25000);
    CHECK(o1.output_sha256 == o8.output_sha256);
    CHECK(o1.violations_count == o8.violations_count);

    // 2. 25,000-trajectory fixed_u256 (WAD/RAY/Q64.96) sweep
    KernelModelSpec fx;
    fx.model_id = "sab_chora_02_fixed_u256_25k";
    fx.mode = KernelMode::DiscreteStep;
    fx.sampler = SamplerKind::Sobol;
    fx.numeric_domain = NumericDomain::FixedU256;
    fx.determinism.master_seed = 20261226;
    fx.determinism.trajectories = 25000;
    fx.determinism.steps = 2;
    fx.parameters.push_back({"price_u64", "fixed_u256", true, 2000.0, "", true, 1500.0, 2500.0, false, SourceKind::MetronAttested, "metron://uni3", ""});
    fx.parameters.push_back({"liq", "fixed_u256", true, 1e18, "1000000000000000000", false, 0.0, 0.0, false, SourceKind::AstExtracted, "repo://pool", ""});
    fx.state.push_back({"sqrt_p", "fixed_u256", 0.0, "0", 0.0, 0.0, false});
    fx.state.push_back({"wad_out", "fixed_u256", 0.0, "0", 0.0, 0.0, false});
    fx.state.push_back({"ray_out", "fixed_u256", 0.0, "0", 0.0, 0.0, false});
    TransitionSpec tr_fx;
    tr_fx.id = "amm_step";
    tr_fx.assignments.push_back({"sqrt_p", "q64_96_sqrt_floor(q64_96_from_u64(price_u64))"});
    tr_fx.assignments.push_back({"wad_out", "wad_mul_half_up(liq, q64_96_mul_floor(liq, q64_96_sqrt_floor(q64_96_from_u64(price_u64)) - Q96))"});
    tr_fx.assignments.push_back({"ray_out", "ray_div_ceil(price_u64, 3)"});
    fx.transitions.push_back(tr_fx);
    fx.invariants.push_back({"positive_sqrt", "sqrt_p > Q96", "sqrt_p - Q96"});

    const auto f1 = run_threads(fx, 1);
    const auto f8 = run_threads(fx, 8);
    CHECK(f1.trajectories_executed == 25000);
    CHECK(f1.status == "verified_envelope");
    CHECK(f1.output_sha256 == f8.output_sha256);
    CHECK(f1.final_state_exact == f8.final_state_exact);
}

void test_steppers_and_parallel_determinism() {
    // 1. Analytic harmonic oscillator: dx/dt = v, dv/dt = -x, x(0)=1, v(0)=0
    // Analytic at t = 2*pi: x(2*pi) = 1, v(2*pi) = 0, E = 0.5*(x^2 + v^2) = 0.5
    auto make_oscillator = [](OdeIntegrator integ, double dt, std::uint32_t steps) {
        KernelModelSpec m;
        m.model_id = "harmonic_oscillator";
        m.mode = KernelMode::OdeHybrid;
        m.determinism.master_seed = 42;
        m.determinism.trajectories = 1;
        m.determinism.dt = dt;
        m.determinism.steps = steps;
        m.determinism.integrator = integ;
        m.determinism.rtol = 1e-9;
        m.determinism.atol = 1e-12;
        m.state.push_back({"x", "f64", 1.0, "", 0.0, 0.0, false});
        m.state.push_back({"v", "f64", 0.0, "", 0.0, 0.0, true});
        TransitionSpec ode;
        ode.id = "osc";
        ode.ode_rhs.push_back({"x", "v"});
        ode.ode_rhs.push_back({"v", "-x"});
        m.transitions.push_back(ode);
        m.invariants.push_back({"energy_bound", "abs(0.5 * (x * x + v * v) - 0.5) < 0.02", "0.02 - abs(0.5 * (x * x + v * v) - 0.5)"});
        return m;
    };

    const auto r_rk4 = run_kernel_sweep(make_oscillator(OdeIntegrator::Rk4, 2.0 * chora::math::kPi / 400.0, 400));
    CHECK(r_rk4.status == "verified_envelope");
    CHECK(std::fabs(r_rk4.state_means[0] - 1.0) < 1e-6);
    CHECK(std::fabs(r_rk4.state_means[1]) < 1e-6);

    const auto r_symp = run_kernel_sweep(make_oscillator(OdeIntegrator::SymplecticEuler, 0.01, 2000));
    CHECK(r_symp.status == "verified_envelope");

    // RK45 with zero-crossing detection: x crosses 0 at t = pi/2
    KernelModelSpec zc = make_oscillator(OdeIntegrator::Rk45, 0.05, 60);
    TransitionSpec cross;
    cross.id = "zero_x";
    cross.trigger = "zero_crossing";
    cross.event_expr = "x";
    cross.assignments.push_back({"v", "-v"}); // bounce velocity when x crosses 0
    zc.transitions.push_back(cross);
    const auto compiled_zc = compile_kernel_model(zc);
    const auto tr_zc = run_trajectory(compiled_zc, 0, {}, true);
    CHECK(!tr_zc.ordered_events.empty());
    const double t_cross = static_cast<double>(tr_zc.ordered_events[0].step_or_time_ns) * 1e-9;
    CHECK(std::fabs(t_cross - (chora::math::kPi * 0.5)) < 1e-5);

    // 2. DES calendar tie-breaking (timestamp_ns, priority, event_id)
    DesCalendarHeap heap;
    heap.push({1000, 2, 10, 0, 0.0});
    heap.push({1000, 1, 20, 0, 0.0});
    heap.push({1000, 1, 5, 0, 0.0});
    heap.push({500, 9, 99, 0, 0.0});
    CHECK(heap.pop().event_id == 99);
    CHECK(heap.pop().event_id == 5);
    CHECK(heap.pop().event_id == 20);
    CHECK(heap.pop().event_id == 10);

    // 3. M/M/1 queue DES model & 4,000-trajectory cross-thread bit-identical fixed_tree_4 sweep!
    KernelModelSpec mm1;
    mm1.model_id = "mm1_queue_4000";
    mm1.mode = KernelMode::DesCalendar;
    mm1.sampler = SamplerKind::Lhs;
    mm1.determinism.master_seed = 20261225;
    mm1.determinism.trajectories = 4000;
    mm1.determinism.horizon_ns = 10000000000ULL; // 10 seconds
    mm1.parameters.push_back({"arrival_rate", "f64", true, 6.0, "", true, 5.0, 7.0, false, SourceKind::MetronAttested, "", "sha256:abc"});
    mm1.parameters.push_back({"service_rate", "f64", true, 4.0, "", false, 0.0, 0.0, false, SourceKind::AstExtracted, "repo://svc", ""});
    mm1.parameters.push_back({"max_queue", "u64", true, 8.0, "", false, 0.0, 0.0, false, SourceKind::AstExtracted, "repo://svc", ""});
    mm1.state.push_back({"q", "u64", 0.0, "", 0.0, 0.0, false});
    TransitionSpec arr;
    arr.id = "arrival";
    arr.trigger = "poisson_rate(arrival_rate)";
    arr.priority = 1;
    arr.assignments.push_back({"q", "q + 1"});
    TransitionSpec dep;
    dep.id = "departure";
    dep.trigger = "poisson_rate(service_rate)";
    dep.priority = 2;
    dep.guard = "q > 0";
    dep.assignments.push_back({"q", "q - 1"});
    mm1.transitions.push_back(arr);
    mm1.transitions.push_back(dep);
    mm1.invariants.push_back({"queue_bound", "q <= max_queue", "max_queue - q"});

    auto run_threads = [&](int th) {
        return run_kernel_sweep(mm1, [th](std::size_t n, const std::function<void(std::size_t)>& fn) {
            chora::parallel(n, th, fn);
        });
    };
    const auto r1 = run_threads(1);
    const auto r4 = run_threads(4);
    const auto r16 = run_threads(16);
    CHECK(r1.status == "invariant_violated");
    CHECK(r1.trajectories_executed == 4000);
    CHECK(r1.has_witness);
    CHECK(!r1.min_violating_witness.ordered_events.empty());
    CHECK(r1.output_sha256 == r4.output_sha256);
    CHECK(r1.output_sha256 == r16.output_sha256);
    CHECK(r1.min_violating_witness.trajectory_id == r16.min_violating_witness.trajectory_id);

    // 4. Discrete conservation check
    KernelModelSpec cons;
    cons.model_id = "discrete_conservation";
    cons.mode = KernelMode::DiscreteStep;
    cons.determinism.master_seed = 7;
    cons.determinism.trajectories = 32;
    cons.determinism.steps = 50;
    cons.state.push_back({"a", "f64", 100.0, "", 0.0, 0.0, false});
    cons.state.push_back({"b", "f64", 50.0, "", 0.0, 0.0, false});
    cons.stochastic.push_back({"flow", DistKind::Uniform, 0.0, 1.0});
    TransitionSpec xfer;
    xfer.id = "transfer";
    xfer.assignments.push_back({"a", "a - flow"});
    xfer.assignments.push_back({"b", "b + flow"});
    cons.transitions.push_back(xfer);
    cons.invariants.push_back({"conserved", "abs((a + b) - 150.0) < 1e-9", "1e-9 - abs((a + b) - 150.0)"});
    const auto r_cons = run_kernel_sweep(cons);
    CHECK(r_cons.status == "verified_envelope");
    CHECK(std::fabs((r_cons.state_means[0] + r_cons.state_means[1]) - 150.0) < 1e-11);

    // 5. Boundary hunt finds narrow cliff around x in [0.73, 0.75]
    KernelModelSpec bh;
    bh.model_id = "boundary_cliff";
    bh.mode = KernelMode::DiscreteStep;
    bh.sampler = SamplerKind::BoundaryHunt;
    bh.determinism.master_seed = 99;
    bh.determinism.trajectories = 128;
    bh.determinism.steps = 1;
    bh.parameters.push_back({"x", "f64", true, 0.5, "", true, 0.0, 1.0, false, SourceKind::AstExtracted, "", ""});
    bh.state.push_back({"val", "f64", 0.0, "", 0.0, 0.0, false});
    TransitionSpec bt;
    bt.id = "eval";
    bt.assignments.push_back({"val", "abs(x - 0.74) - 0.015"});
    bh.transitions.push_back(bt);
    bh.invariants.push_back({"stay_outside_cliff", "val >= 0", "val"});
    const auto r_bh = run_kernel_sweep(bh);
    CHECK(r_bh.status == "invariant_violated");
    CHECK(r_bh.has_witness);
    CHECK(r_bh.min_violating_witness.min_margin < 0.0);
}

void test_csr_kernel_and_500k_edges() {
    // Small graph verifying every operator
    csr::CsrGraph g;
    g.graph_id = "small_directed";
    g.num_nodes = 5;
    // 0->1 (w=10), 1->2 (w=5), 2->0 (w=8), 2->3 (w=3), 3->4 (w=6)
    g.row_ptr = {0, 1, 2, 4, 5, 5};
    g.col_idx = {1, 2, 0, 3, 4};
    g.edge_weights = {10.0, 5.0, 8.0, 3.0, 6.0};

    csr::CsrAnalyzeOptions opts;
    opts.operators = {"pagerank", "eigenvector_centrality", "betweenness_centrality",
                      "wcc", "scc", "shortest_path", "widest_path",
                      "threshold_percolation", "layout_force", "choravp1"};
    opts.source_node = 0;
    opts.seed_nodes = {0};
    opts.thresholds = {0.5, 0.5, 0.5, 0.5, 0.5};
    opts.master_seed = 123;
    const auto res = csr::analyze_csr(g, opts);
    CHECK(res.status == "verified_envelope");
    CHECK(res.wcc.count == 1);
    CHECK(res.scc.count == 3); // {0,1,2}, {3}, {4}
    CHECK(std::fabs(res.shortest_path.values[4] - (10.0 + 5.0 + 3.0 + 6.0)) < 1e-12);
    CHECK(std::fabs(res.widest_path.values[4] - 3.0) < 1e-12);
    CHECK(res.percolation.total_activated == 5);
    CHECK(res.has_choravp1);
    CHECK(res.choravp1_bytes.size() == 64ULL + 5ULL * 64ULL);

    csr::ChoraVp1Header hdr;
    const auto decoded = csr::decode_choravp1_records(res.choravp1_bytes.data(), res.choravp1_bytes.size(), &hdr);
    CHECK(hdr.record_count == 5);
    CHECK(decoded.size() == 5);
    CHECK(decoded[0].id == 0);
    CHECK(decoded[2].degree == 2);

    // 500k-edge CSR graph solve within 256 MiB arena cap + bit-identical CHORAVP1 across runs!
    csr::CsrGraph big;
    big.graph_id = "scale_500k";
    big.num_nodes = 100000;
    big.row_ptr.resize(big.num_nodes + 1, 0);
    big.col_idx.reserve(500000);
    big.edge_weights.reserve(500000);
    for (std::uint32_t u = 0; u < big.num_nodes; ++u) {
        big.row_ptr[u] = static_cast<std::uint32_t>(big.col_idx.size());
        for (std::uint32_t k = 1; k <= 5; ++k) {
            big.col_idx.push_back((u + k * 7919u) % big.num_nodes);
            big.edge_weights.push_back(1.0 + 0.1 * static_cast<double>(k));
        }
    }
    big.row_ptr[big.num_nodes] = static_cast<std::uint32_t>(big.col_idx.size());
    CHECK(big.num_edges() == 500000);
    CHECK(big.estimated_arena_bytes() < 256ULL * 1024ULL * 1024ULL);

    csr::CsrAnalyzeOptions big_opts;
    big_opts.operators = {"pagerank", "wcc", "scc", "layout_force", "choravp1"};
    big_opts.max_iter = 20;
    big_opts.layout_iters = 5;
    big_opts.master_seed = 20261225;
    big_opts.arena_cap_bytes = 256ULL * 1024ULL * 1024ULL;
    const auto b1 = csr::analyze_csr(big, big_opts);
    const auto b2 = csr::analyze_csr(big, big_opts);
    CHECK(b1.status == "verified_envelope");
    CHECK(b1.has_choravp1);
    CHECK(b1.choravp1_bytes.size() == 64ULL + 100000ULL * 64ULL);
    CHECK(b1.choravp1_sha256 == b2.choravp1_sha256);
    CHECK(b1.output_sha256 == b2.output_sha256);
}

} // namespace

int main() {
    test_provenance_preflight();
    test_fixed_u256_i128_interval_and_vm();
    test_q64_96_uniswap_v3_and_vm();
    test_steppers_and_parallel_determinism();
    test_sab_chora_02_25k_determinism();
    test_csr_kernel_and_500k_edges();
    return finish("adr0017_core");
}
