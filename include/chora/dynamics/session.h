#pragma once

#include "chora/dynamics/simulator.h"

namespace chora::dynamics {

// A run that can be scrubbed: it keeps its past, goes back to any kept tick and forks there.
class Session {
public:
    Session(std::shared_ptr<const Model> model, Options options, std::uint64_t history = 1u << 20) : options_(std::move(options)), log_(history), sim_(std::move(model), options_) { log_.push(0, sim_.state()); }

    // Steps forward until the tick, or until the run ends.
    const Outcome& forward(std::uint64_t tick) {
        while (!sim_.finished() && sim_.tick() < tick) {
            sim_.step();
            log_.push(sim_.tick(), sim_.state());
        }
        return sim_.outcome();
    }
    // Goes back and forgets what came after. Stepping on repeats it bit for bit.
    void rewind(std::uint64_t tick) { sim_.resume(log_.truncate(tick), tick); }
    // A run of its own from a kept tick, with other parameters or clamps.
    Session fork(std::uint64_t tick, Options options) const {
        Session out(*this, std::move(options), tick);
        return out;
    }
    Cells at(std::uint64_t tick) const { return log_.at(tick); }
    std::uint64_t oldest() const { return log_.oldest(); }
    const Options& options() const { return options_; }
    Simulator& simulator() { return sim_; }
    const Simulator& simulator() const { return sim_; }

private:
    Session(const Session& from, Options options, std::uint64_t tick) : options_(std::move(options)), log_(from.log_.fork(tick)), sim_(from.shared(), options_) { sim_.resume(from.at(tick), tick); }
    std::shared_ptr<const Model> shared() const { return sim_.shared(); }

    Options options_;
    RingBufferRewind log_;
    Simulator sim_;
};

} // namespace chora::dynamics
