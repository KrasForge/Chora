#pragma once

#include "chora/dynamics/session.h"

#include <atomic>
#include <functional>

namespace chora::dynamics {

struct SweepSpec {
    std::uint64_t firstSeed = 0;
    std::uint32_t seeds = 1;
    std::vector<std::pair<std::string, std::vector<double>>> grid; // every combination is run with every seed
    int threads = 1;
};
struct Trajectory {
    std::uint32_t cell = 0; // number of the combination; the last parameter changes fastest
    std::uint64_t seed = 0;
    Outcome outcome;
    std::uint64_t digest = 0; // state_xxh64 at outcome.tick
    std::vector<double> margins; // smallest distance to each limit
};
struct SweepResult {
    std::vector<Trajectory> runs; // by cell, then seed
    std::string sha256;           // over all of them, so equal digests mean equal sweeps
};

std::vector<std::pair<std::string, double>> gridCell(const SweepSpec& spec, std::uint32_t cell);
std::uint64_t gridCells(const SweepSpec& spec);
// Bytes that the sweep will need, before it starts.
std::uint64_t sweepBytes(const Model& model, const SweepSpec& spec);
// Each run stops at its first breach. The result does not depend on the number of threads.
SweepResult sweep(const std::shared_ptr<const Model>& model, const SweepSpec& spec);

// Why did it break? Goes back `window` ticks from the breach and runs on from there with one cause held
// still at a time.
struct Trial {
    std::vector<std::string> held;
    Outcome outcome;        // of the run with these held, up to the model's last tick
    bool prevents = false;  // it reached the last tick without any breach
};
struct Finding {
    Outcome breach;
    std::uint64_t digest = 0;
    Digest sha{};
    std::uint64_t windowStart = 0;
    std::vector<Trial> single;  // each shock, and each parameter with a safe value
    std::vector<Trial> several; // pairs, then all together; tried only when no single one prevents it
    // The smallest case that still breaks the same invariant: these shocks, only within these ticks.
    std::vector<std::string> neededShocks;
    std::uint64_t firstNeeded = 0, lastNeeded = 0, minimalTick = 0;
};
Finding explain(const std::shared_ptr<const Model>& model, const Options& options, std::uint64_t window);

// Runs f(0) to f(count - 1) on so many threads. The first exception is thrown again here.
void parallel(std::size_t count, int threads, const std::function<void(std::size_t index)>& f);

} // namespace chora::dynamics
