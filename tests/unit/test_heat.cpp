#include "chora/field/heat.h"
#include "check.h"

#include <cmath>

using namespace chora;
using namespace chora::field;

namespace {

HeatProblem block(std::uint32_t nx, std::uint32_t ny, std::uint32_t nz, double lx, double ly, double lz, double k) {
    HeatProblem p;
    p.grid = {nx, ny, nz, lx / nx, ly / ny, lz / nz};
    p.material.assign(p.grid.cells(), 1);
    p.solids = {{k, 2e6}};
    return p;
}
// A bar that makes heat all over its volume, held at both ends: t = q x (L - x) / 2k.
double barError(std::uint32_t n) {
    const double L = 0.1, k = 50, watts = 20, q = watts / (L * 0.02 * 0.02);
    HeatProblem p = block(n, 4, 4, L, 0.02, 0.02, k);
    p.sides[kLeft] = p.sides[kRight] = {Surface::Fixed, 0, 0};
    p.part.assign(p.grid.cells(), 1);
    p.parts = {{watts}};
    const HeatResult r = steadyHeat(p);
    CHECK(r.status == HeatStatus::Ok && std::fabs(r.out - watts) < 1e-6);
    double most = 0;
    for (std::uint32_t x = 0; x < n; ++x) {
        const double at = (x + 0.5) * p.grid.dx;
        most = std::max(most, std::fabs(r.temperature[p.grid.at(x, 2, 1)] - q * at * (L - at) / (2 * k)));
    }
    return most / (q * L * L / (8 * k));
}
// A body cooled from 1 to 0 degrees at the ends of `axes` axes: its mean is a product of equal sums.
double coolingError(std::uint32_t n, int axes, std::uint32_t steps) {
    const double L = 0.1, a = 40 / 2e6, pi = 3.14159265358979323846, slowest = a * (pi / L) * (pi / L), t = 1.5 / (axes * slowest);
    const std::uint32_t side = axes == 3 ? n : 3;
    HeatProblem p = block(n, side, side, L, L, L, 40);
    for (std::size_t s = 0; s < 2 * static_cast<std::size_t>(axes); ++s) p.sides[s] = {Surface::Fixed, 0, 0};
    double sum = 0;
    for (int m = 1; m < 60; m += 2) sum += 8 / (pi * pi * m * m) * std::exp(-slowest * m * m * t);
    const HeatResult r = stepHeat(p, 1, t / steps, steps);
    CHECK(r.status == HeatStatus::Ok && r.balance < 1e-9);
    double mean = 0;
    for (double x : r.temperature) mean += x / static_cast<double>(r.temperature.size());
    return std::fabs(mean / std::pow(sum, axes) - 1);
}
// One chip on a plate that cools only by convection.
HeatProblem board(double film, double leakage) {
    HeatProblem p = block(24, 24, 4, 0.048, 0.048, 0.004, 20);
    p.sides[kBottom] = {Surface::Convection, 25, film};
    p.air = {Surface::Convection, 25, film};
    p.part.assign(p.grid.cells(), 0);
    for (std::uint32_t z = 2; z < 4; ++z)
        for (std::uint32_t y = 0; y < 24; ++y)
            for (std::uint32_t x = 0; x < 24; ++x) {
                const bool chip = x >= 9 && x < 15 && y >= 9 && y < 15;
                p.material[p.grid.at(x, y, z)] = chip;
                p.part[p.grid.at(x, y, z)] = chip;
            }
    p.parts = {{2.0, leakage, 25, 10}};
    return p;
}

} // namespace

int main() {
    const double coarse = barError(8), fine = barError(16);
    std::printf("bar: %.2e %.2e\n", coarse, fine);
    CHECK(barError(32) < 0.005 && fine < coarse / 3.5); // second order
    const double few = coolingError(10, 3, 100), many = coolingError(20, 3, 400), rod = coolingError(64, 1, 1500);
    std::printf("cooling: cube %.2e %.2e, rod %.2e\n", few, many, rod);
    CHECK(rod < 0.005 && many < few / 3.5); // second order in space, first in time

    // A wall of two layers with convection: resistances in a row.
    HeatProblem wall = block(20, 3, 1, 0.2, 0.3, 1, 1);
    wall.solids.push_back({0.04, 1e5});
    for (std::uint32_t y = 0; y < 3; ++y)
        for (std::uint32_t x = 10; x < 20; ++x) wall.material[wall.grid.at(x, y, 0)] = 2;
    wall.sides[kLeft] = {Surface::Convection, 20, 8};
    wall.sides[kRight] = {Surface::Convection, -10, 25};
    const HeatResult w = steadyHeat(wall);
    const double flux = 30 / (1.0 / 8 + 0.1 / 1 + 0.1 / 0.04 + 1.0 / 25) * 0.3;
    CHECK(w.status == HeatStatus::Ok && std::fabs(w.temperature[0] - (20 - flux / 0.3 * (1.0 / 8 + 0.005))) < 1e-7 && w.balance < 1e-9);

    // A board that conducts 0.3 through and 30 along: only the first counts from top to bottom.
    HeatProblem plate = block(3, 3, 8, 1, 1, 0.0016, 30);
    plate.solids[0].through = 0.3;
    plate.sides[kBottom] = {Surface::Fixed, 0, 0};
    plate.sides[kTop] = {Surface::Convection, 100, 50};
    const HeatResult t = steadyHeat(plate);
    CHECK(std::fabs(t.out + 0) < 1e-6 && std::fabs(t.temperature[plate.grid.at(1, 1, 7)] - 100 * (0.0015 / 0.3) / (0.0016 / 0.3 + 0.02)) < 1e-6);

    // Held cells act like a fixed surface.
    HeatProblem held = block(11, 1, 1, 0.11, 1, 1, 5);
    held.held.assign(11, NAN);
    held.held[0] = 0;
    held.held[10] = 100;
    const HeatResult h = steadyHeat(held);
    for (int x = 0; x < 11; ++x) CHECK(std::fabs(h.temperature[static_cast<std::size_t>(x)] - 10 * x) < 1e-6);

    // Leakage grows with temperature. With enough cooling there is a stable state, without there is none.
    const HeatResult cooled = steadyHeat(board(60, 0.2)), sealed = steadyHeat(board(15, 0.2)), plain = steadyHeat(board(15, 0));
    std::printf("board: %.1f C and %.2f W cooled, %s after %d rounds sealed, %.1f C without leakage\n", cooled.partPeak[0], cooled.partWatts[0], name(sealed.status), sealed.rounds, plain.partPeak[0]);
    CHECK(cooled.status == HeatStatus::Ok && cooled.partWatts[0] > 2.2 && cooled.balance < 1e-6);
    CHECK(sealed.status == HeatStatus::Runaway && plain.status == HeatStatus::Ok);
    CHECK(std::isnan(cooled.temperature[cooled.temperature.size() - 1]));
    // Time leads to the same state.
    const HeatResult later = stepHeat(board(60, 0.2), 25, 20, 1000);
    CHECK(later.status == HeatStatus::Ok && std::fabs(later.partPeak[0] - cooled.partPeak[0]) < 1e-3 && later.balance < 1e-9);

    // Nothing flows, or next to nothing on a hot background: the balance is still judged fairly.
    HeatProblem still = board(60, 0);
    still.parts[0].watts = 0;
    CHECK(steadyHeat(still).status == HeatStatus::Ok && steadyHeat(still).partPeak[0] == 25);
    still.parts[0].watts = 1e-6;
    still.air.temperature = still.sides[kBottom].temperature = 5000;
    const HeatResult faint = steadyHeat(still), usual = steadyHeat(board(60, 0));
    CHECK(faint.status == HeatStatus::Ok && std::fabs((faint.partPeak[0] - 5000) * 2e6 / (usual.partPeak[0] - 25) - 1) < 1e-5);

    HeatProblem closed = block(4, 4, 4, 1, 1, 1, 1);
    CHECK(rejection([&] { steadyHeat(closed); }) == "field.closed");
    closed.sides[kTop] = {Surface::Fixed, 5, 0};
    CHECK(std::fabs(steadyHeat(closed).temperature[0] - 5) < 1e-9);
    HeatOptions hasty;
    hasty.iterations = 2;
    CHECK(steadyHeat(board(60, 0), hasty).status == HeatStatus::NotConverged);
    closed.solids[0].conductivity = 0;
    CHECK(rejection([&] { steadyHeat(closed); }) == "field.material");
    return finish("heat");
}
