#pragma once

#include "chora/field/grid.h"

#include <vector>

// Heat in solids: conduction inside, convection or a fixed temperature at the surface. Finite volumes with
// one temperature for each cell, so what leaves one cell enters the next, and the balance of the whole body
// is a check of the solution. Temperatures in degrees Celsius.
namespace chora::field {

struct Solid {
    double conductivity = 0.0; // W/(m K)
    double capacity = 0.0;     // J/(m3 K); needed only for steps in time
    double through = 0.0;      // W/(m K) along z, for layered plates such as circuit boards; 0: the same
};
struct Surface {
    enum Kind { Insulated, Fixed, Convection } kind = Insulated;
    double temperature = 0.0; // of the surface, or of the air
    double film = 0.0;        // W/(m2 K), for convection
};
// A part that turns power into heat, spread evenly over its cells. The leakage doubles every `doubling` K.
struct Part {
    double watts = 0.0;
    double leakage = 0.0;    // W at `reference`
    double reference = 25.0;
    double doubling = 0.0;   // 0: the leakage does not depend on the temperature
};
struct HeatProblem {
    Grid grid;
    std::vector<std::uint8_t> material; // 0: open air, which is not simulated; otherwise solids[material - 1]
    std::vector<Solid> solids;
    std::array<Surface, 6> sides;       // where a solid touches the box
    Surface air;                        // where a solid touches open air
    std::vector<std::uint16_t> part;    // empty, or for each cell 0 or the number of its part, from 1
    std::vector<Part> parts;
    std::vector<double> held;           // empty, or for each cell a temperature that it keeps, or NaN
};

enum class HeatStatus { Ok, NotConverged, NotFinite, ResidualExceeded, Runaway };
const char* name(HeatStatus status);

struct HeatOptions {
    double tolerance = 1e-10;  // of the residual, relative to the right-hand side
    int iterations = 20000;    // of the conjugate gradients, for each solution
    double balance = 1e-6;     // largest error of the heat balance, relative to the heat that flows
    double ceiling = 1000.0;   // a part hotter than this has run away
};
struct HeatResult {
    HeatStatus status = HeatStatus::Ok;
    std::vector<double> temperature; // open air has NaN
    std::vector<double> partPeak, partMean, partWatts;
    int iterations = 0;              // over all solutions
    int rounds = 0;                  // of leakage against temperature
    double residual = 0.0;           // of the last solution
    double in = 0.0, out = 0.0, stored = 0.0; // W when steady, J after steps
    double balance = 0.0;            // |in - out - stored| relative to what flows
};

// The state that no longer changes. A body without any way for heat to leave has none and is refused. With
// leakage, the solution starts cold and only gets warmer, so it reaches the lowest stable state if there is
// one; if there is none it passes the ceiling, which is a thermal runaway.
HeatResult steadyHeat(const HeatProblem& problem, const HeatOptions& options = {});
// Steps of `dt` seconds from `start` degrees in all cells (backward Euler: stable for any step, first order).
HeatResult stepHeat(const HeatProblem& problem, double start, double dt, std::uint32_t steps, const HeatOptions& options = {});

} // namespace chora::field
