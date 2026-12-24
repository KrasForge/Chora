#pragma once

#include "chora/field/grid.h"

#include <vector>

// Sound in fluids: pressure in the middle of each cell and velocity on its faces, stepped in turn (FDTD).
// Sides either reflect like a rigid wall or absorb in a layer that is matched to the medium (PML).
namespace chora::field {

struct Medium {
    double density = 1.2;  // kg/m3
    double speed = 343.0;  // m/s
};
struct Source {
    std::size_t cell = 0;
    std::vector<double> flow; // volume that enters the cell in each step, m3/s
};
struct WaveProblem {
    Grid grid;
    std::vector<std::uint8_t> material;  // 0: a rigid body; otherwise media[material - 1]
    std::vector<Medium> media;
    std::array<bool, 6> absorbing{};     // the other sides are rigid
    std::uint32_t layer = 10;            // cells of an absorbing layer, inside the grid
    std::vector<double> pressure;        // at the start, Pa; empty for silence
    std::vector<Source> sources;
    std::vector<std::size_t> receivers;  // cells whose pressure is written down after each step
    double dt = 0.0;                     // s; 0 for 0.95 times the limit
    std::uint32_t steps = 0;
    int threads = 1;
};
// The longest stable step: Courant, Friedrichs and Lewy.
double longestStep(const WaveProblem& problem);

enum class WaveStatus { Ok, NotFinite, ResidualExceeded };
const char* name(WaveStatus status);

struct WaveResult {
    WaveStatus status = WaveStatus::Ok;
    double dt = 0.0;
    std::vector<double> pressure;              // at the end
    std::vector<std::vector<double>> received; // for each receiver
    double peak = 0.0;                         // largest pressure at a receiver, Pa
    // Energy outside the absorbing layers, J. For this scheme the balance holds exactly but for rounding.
    double first = 0.0, last = 0.0, in = 0.0, out = 0.0, balance = 0.0;
};
// A step beyond the limit is refused as field.cfl. The result has the same bits for any number of threads.
WaveResult runWave(const WaveProblem& problem);

} // namespace chora::field
