#pragma once

#include "chora/core/state.h"
#include "chora/dynamics/expr.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

// AgentDynamics. A model (schemas/chora.model-v2.json) has stocks that only flows and transfers can change,
// variables that follow a rate or are set by policies, shocks, policies of agents, ledgers and invariants.
//
// One tick: shocks are drawn; policies run in their listed order, each for its entities in ascending order;
// the rates are integrated over dt; then numbers, ledgers and invariants are checked.
namespace chora::dynamics {

enum class Integrator { RungeKutta4, SymplecticEuler, DormandPrince5 };
enum class ShockKind { Gbm, OrnsteinUhlenbeck, Poisson, Hawkes, Impulse };

struct Quantity { // a stock, variable, shock or named formula, with one value for each entity of its pool
    std::string name;
    int pool = -1;
    std::uint32_t at = 0, count = 1;
    Unit unit;
};
struct Stock : Quantity {
    Program initial;
    bool debt = false;     // may go below zero
    bool stock = true;     // false for a variable
    bool momentum = false; // Symplectic Euler moves it first
    bool moves = false;    // has a rate
    Program rate;          // of a variable
};
struct Compute { // fills one slot of the auxiliary memory
    enum class Kind { Value, Sum, Mean, Least, Most } kind = Kind::Value;
    Program program;
    std::uint32_t at = 0, count = 1; // count: of the target for Value, of the entities read otherwise
};
struct Flow {
    std::string name;
    int from = -1, to = -1; // index into Model::quantities; -1 is the outside
    Program rate, yield;    // `to` receives rate * yield. Unless yield is 1, a ledger sees the difference as a leak
    bool whole = true;      // yield is 1
    std::uint32_t count = 1;
};
struct Policy {
    std::string name;
    int pool = -1;
    std::uint32_t count = 1;
    std::uint64_t every = 1, offset = 0;
    std::vector<Compute> before;
    Program when;
    bool always = true;
    std::vector<Flow> transfers; // rate is the amount
    std::vector<std::pair<int, Program>> set;
};
struct Shock : Quantity {
    ShockKind kind = ShockKind::Gbm;
    std::map<std::string, Program> p;
    std::uint64_t stream = 0;
    std::uint32_t memory = 0; // Hawkes: excess intensity
};
struct Ledger {
    std::string name;
    std::vector<int> stocks;
    double tolerance = 1e-9;
    std::uint32_t start = 0, in = 0, out = 0; // cells
};
struct Invariant {
    std::string name;
    Program value, limit;
    bool atLeast = true; // value >= limit; otherwise value <= limit
    std::uint64_t from = 0;
};
struct Parameter {
    std::string name;
    double value = 0.0;
    bool hasSafe = false;
    double safe = 0.0; // the value that a counterfactual clamps to
};

struct Model {
    std::string name;
    double dt = 0.0;
    std::uint64_t ticks = 0;
    Integrator integrator = Integrator::RungeKutta4;
    int substeps = 1;
    double errorTolerance = 0.0; // Dormand-Prince: largest relative error of a step; 0 is no limit
    std::vector<std::string> unitNames;
    std::vector<std::pair<std::string, std::uint32_t>> pools;
    std::vector<Parameter> parameters;
    std::vector<Stock> quantities; // stocks, then variables
    std::vector<Shock> shocks;
    std::vector<Quantity> formulas;
    std::vector<Compute> computes;       // named formulas and what rates need, in order
    std::vector<Compute> afterwards;     // what only invariants need
    std::vector<Flow> flows;
    std::vector<Policy> policies;
    std::vector<Ledger> ledgers;
    std::vector<Invariant> invariants;
    Layout layout;
    std::uint32_t auxiliary = 0;
    std::vector<std::string> notes; // for example a stock without a ledger

    int parameter(const std::string& name) const; // -1 when unknown
    int shock(const std::string& name) const;
    std::string unitOf(const Unit& unit) const { return Units(unitNames).print(unit); }
};

// Throws model.* with the place and the reason.
std::shared_ptr<const Model> parseModel(const std::string& json);

} // namespace chora::dynamics
