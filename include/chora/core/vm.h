#pragma once

// Pure C++17 flat linear bytecode VM supporting f64, fixed_i128, fixed_u256, and interval_f64.
// Allocation-free during execution (fixed stack buffer, linear instruction stream).

#include "chora/core/error.h"
#include "chora/core/fixed.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace chora::core {

enum class NumericDomain : std::uint8_t {
    F64 = 0,
    FixedI128 = 1,
    FixedU256 = 2,
    IntervalF64 = 3,
};

enum class OpCode : std::uint8_t {
    PushConst,
    LoadSlot,
    Add,
    Sub,
    Mul,
    Div,
    Mod,
    Neg,
    Not,
    Pow,
    Eq,
    Ne,
    Lt,
    Le,
    Gt,
    Ge,
    And,
    Or,
    Select, // ternary cond ? a : b -> pops b, a, cond
    Min,
    Max,
    Abs,
    Sqrt,
    Exp,
    Log,
    Sin,
    Cos,
    Tanh,
    Floor,
    Ceil,
    Clamp,
    // Fixed-point rounding & WAD/RAY ops
    WadMulFloor,
    WadMulCeil,
    WadMulHalfUp,
    WadDivFloor,
    WadDivCeil,
    WadDivHalfUp,
    RayMulFloor,
    RayMulCeil,
    RayMulHalfUp,
    RayDivFloor,
    RayDivCeil,
    RayDivHalfUp,
    MulDivFloor,
    MulDivCeil,
    MulDivHalfUp,
    // Exact Q64.96 (2^96 scale) Uniswap v3 fixed-point ops
    Q64_96FromU64,
    Q64_96MulFloor,
    Q64_96MulCeil,
    Q64_96MulHalfUp,
    Q64_96DivFloor,
    Q64_96DivCeil,
    Q64_96DivHalfUp,
    Q64_96SqrtFloor,
    Q64_96SqrtCeil,
    Q64_96SqrtHalfUp,
};

struct Instruction {
    OpCode op = OpCode::PushConst;
    std::uint32_t operand = 0; // slot index or constant pool index
};

struct BytecodeProgram {
    NumericDomain domain = NumericDomain::F64;
    std::vector<Instruction> code;
    std::vector<double> const_f64;
    std::vector<I128> const_i128;
    std::vector<U256> const_u256;
    std::vector<IntervalF64> const_iv;
    std::uint32_t max_stack = 0;
};

struct SymbolTable {
    std::vector<std::string> names;
    std::uint32_t intern(std::string_view name);
    int find(std::string_view name) const;
};

// Compile declarative expression text into flat linear bytecode.
BytecodeProgram compile_expr(std::string_view expr, const SymbolTable& symbols,
                             NumericDomain domain = NumericDomain::F64);

// Allocation-free VM evaluators (fixed 64-entry stack, zero heap allocations).
double eval_f64(const BytecodeProgram& prog, const double* slots, std::size_t num_slots);
I128 eval_i128(const BytecodeProgram& prog, const I128* slots, std::size_t num_slots);
U256 eval_u256(const BytecodeProgram& prog, const U256* slots, std::size_t num_slots);
IntervalF64 eval_interval(const BytecodeProgram& prog, const IntervalF64* slots, std::size_t num_slots);

} // namespace chora::core
