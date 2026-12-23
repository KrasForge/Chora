#pragma once

#include "chora/core/rewind.h"
#include "chora/dynamics/model.h"

#include <string>
#include <utility>
#include <vector>

namespace chora::dynamics {

enum class Status {
    Ok,
    Breach,               // an invariant does not hold; the numbers are sound
    NumericalInstability, // the numbers cannot be trusted; `reason` says why
    ModelError            // a policy asks for the impossible
};
const char* name(Status status);

// Reasons: CONSERVATION_RESIDUAL_EXCEEDED, STEP_TOO_LARGE, NOT_FINITE; for ModelError OVERDRAFT and
// NEGATIVE_TRANSFER.
struct Outcome {
    Status status = Status::Ok;
    std::string reason, where; // where: the invariant, ledger, quantity or policy
    double measured = 0.0, limit = 0.0;
    std::uint64_t tick = 0;
};

struct Warning {
    std::string code, detail;
    double value = 0.0;
};

// A shock held still, or a parameter set to another value, from tick `from` to `to` (both included).
struct Clamp {
    std::string name;
    std::uint64_t from = 0, to = ~std::uint64_t{0};
};

struct Options {
    std::uint64_t seed = 1;
    std::vector<std::pair<std::string, double>> parameters; // other values than in the model
    std::vector<Clamp> clamps; // of a shock: it rests; of a parameter: its "safe" value holds
};

class Simulator {
public:
    Simulator(std::shared_ptr<const Model> model, const Options& options);

    // One tick. After anything but Ok, or at the model's last tick, further calls change nothing.
    const Outcome& step();
    // Goes on from a stored state. Options may differ from those that led there.
    void resume(const Cells& state, std::uint64_t tick);

    const Outcome& outcome() const { return outcome_; }
    std::uint64_t tick() const { return tick_; }
    bool finished() const { return outcome_.status != Status::Ok || tick_ >= model_->ticks; }
    const Cells& state() const { return state_; }
    const Model& model() const { return *model_; }
    const std::shared_ptr<const Model>& shared() const { return model_; }

    // Any quantity, shock or named formula at the current tick; for a pool, of one entity.
    double value(const std::string& name, std::uint32_t entity = 0);
    // Distance to the limit; negative when broken.
    double margin(std::size_t invariant);
    // The smallest margin of each invariant so far.
    const std::vector<double>& worstMargins() const { return worst_; }
    // Change per time unit that the flows and rates cause now, by quantity.
    double rate(const std::string& name, std::uint32_t entity = 0);

    // What to know before a run: a step too large for the fastest mode, stocks outside every ledger.
    std::vector<Warning> warnings();

private:
    void parametersAt(std::uint64_t tick);
    Context context(const double* state) const;
    void compute(const std::vector<Compute>& list, const double* state);
    void derivative(const double* state, double* out);
    void shocks();
    bool policies();
    bool move(const Policy& policy, const Flow& flow, std::uint32_t entity, double amount, double yield);
    void integrate();
    bool check();
    bool startsTooFast() const;
    bool resting(const Shock& shock) const;
    void fail(Status status, const char* reason, const std::string& where, double measured, double limit);
    double stored(const Ledger& ledger) const;

    std::shared_ptr<const Model> model_;
    std::uint64_t seed_;
    std::vector<double> base_, params_;
    std::vector<Clamp> clamps_;
    Cells state_;
    std::uint64_t tick_ = 0;
    double time_ = 0.0;
    Outcome outcome_;
    std::vector<double> aux_, amounts_, worst_;
    Cells k_[7], stage_;
    double stepError_ = 0.0;
};

} // namespace chora::dynamics
