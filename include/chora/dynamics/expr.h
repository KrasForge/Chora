#pragma once

#include "chora/core/rng.h"

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// The formulas of a model: numbers, names, + - * / ^, comparisons, and / or / not, and a fixed list of
// functions. They are parsed once into a list of instructions, with units checked. Nothing else can run.
namespace chora::dynamics {

// Exponents of up to eight base units, in quarters, so that square roots of rates have a unit.
struct Unit {
    std::array<int, 8> power{};
    bool operator==(const Unit& o) const { return power == o.power; }
    bool operator!=(const Unit& o) const { return !(*this == o); }
    bool none() const { return *this == Unit{}; }
    Unit times(const Unit& o, int sign = 1) const;
    Unit raised(double exponent) const; // throws model.unit when the result is no quarter
};
class Units {
public:
    explicit Units(std::vector<std::string> base);
    Unit parse(const std::string& text) const; // "usd/eth", "1/s", "s^-0.5", ""
    std::string print(const Unit& unit) const;

private:
    std::vector<std::string> base_;
};

enum class Op : std::uint8_t {
    Const, State, StateAt, Aux, AuxAt, Param, Time, Tick, Step, Index, Uniform, Normal,
    Add, Sub, Mul, Div, Neg, Pow, Min, Max, Lt, Le, Gt, Ge, Eq, Ne, And, Or, Not, If,
    Abs, Floor, Sqrt, Exp, Log, Sin, Cos, Tanh, Logit, Clamp, AmmOut, Health, DutchPrice, Backoff
};
struct Instruction {
    Op op;
    std::uint32_t at = 0;
    double value = 0.0;
    std::uint64_t stream = 0;
};
struct Program {
    std::vector<Instruction> code;
    int pool = -1;        // which pool's entity it is evaluated for; -1 for none
    Unit unit;
    bool anyUnit = false; // a literal 0 fits every unit
    bool truth = false;   // yes or no
    bool constant() const { return code.size() == 1 && code[0].op == Op::Const; }
};

struct Symbol {
    enum class Kind { State, Aux, Param } kind;
    std::uint32_t at;
    int pool;
    Unit unit;
};
struct Scope {
    const Units* units;
    Unit time;
    std::string where;                                             // for messages and random streams
    std::function<const Symbol*(const std::string&)> find;
    std::function<Symbol(const std::string& kind, Program inner)> aggregate; // empty: sum() and the like are refused
    std::function<int(const std::string&)> poolSize;               // for count(pool); -1 when unknown
    int pool = -1;                                                 // names of this pool may be used
    bool random = false;                                           // uniform() and normal() are allowed
    bool state = true;                                             // time and state are allowed
};
Program compile(const std::string& text, const Scope& scope);

struct Context {
    const double* state;
    const double* aux;
    const double* param;
    double time, dt;
    std::uint64_t seed, tick;
};
double evaluate(const Program& program, const Context& c, std::uint32_t entity);

// Primitives, also for C++ callers.
double ammOut(double in, double reserveIn, double reserveOut, double fee);
double dutchPrice(double start, double floor, double elapsed, double duration);

} // namespace chora::dynamics
