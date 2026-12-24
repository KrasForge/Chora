#include "chora/field/wave.h"
#include "check.h"

#include <cmath>

using namespace chora;
using namespace chora::field;

namespace {

constexpr double kPi = 3.14159265358979323846;

// The frequency of mode (a, b, c) of a closed box, from the zero crossings of the pressure in a corner.
double modeError(std::uint32_t n, int a, int b, int c) {
    const double L[3] = {1.0, 0.8, 0.6}, speed = 343;
    WaveProblem p;
    p.grid = {n, n * 4 / 5, n * 3 / 5, L[0] / n, L[1] / (n * 4 / 5), L[2] / (n * 3 / 5)};
    p.material.assign(p.grid.cells(), 1);
    p.media = {{1.2, speed}};
    for (std::uint32_t z = 0; z < p.grid.nz; ++z)
        for (std::uint32_t y = 0; y < p.grid.ny; ++y)
            for (std::uint32_t x = 0; x < p.grid.nx; ++x)
                p.pressure.push_back(std::cos(a * kPi * (x + 0.5) / p.grid.nx) * std::cos(b * kPi * (y + 0.5) / p.grid.ny) * std::cos(c * kPi * (z + 0.5) / p.grid.nz));
    p.receivers = {0};
    const double f = speed / 2 * std::sqrt(a * a / (L[0] * L[0]) + b * b / (L[1] * L[1]) + c * c / (L[2] * L[2]));
    p.dt = 0.5 * longestStep(p); // at the limit the errors of space and time cancel along the diagonal
    p.steps = static_cast<std::uint32_t>(12 / f / p.dt);
    const WaveResult r = runWave(p);
    CHECK(r.status == WaveStatus::Ok && r.balance < 1e-11 && r.out == 0);
    double first = 0, last = 0;
    int crossings = 0;
    for (std::size_t k = 1; k < r.received[0].size(); ++k) {
        const double u = r.received[0][k - 1], w = r.received[0][k];
        if ((u > 0) == (w > 0)) continue;
        last = static_cast<double>(k) + u / (u - w);
        if (!crossings++) first = last;
    }
    return std::fabs((crossings - 1) / (2 * (last - first) * p.dt) / f - 1);
}

// A click in the middle of a box.
WaveResult click(std::uint32_t n, bool absorbing, int threads = 1) {
    WaveProblem p;
    p.grid = {n, n, n, 0.01, 0.01, 0.01};
    p.material.assign(p.grid.cells(), 1);
    p.media = {{1.2, 343}};
    p.absorbing.fill(absorbing);
    p.layer = 10;
    p.threads = threads;
    const std::uint32_t m = n / 2;
    Source s{p.grid.at(m, m, m), {}};
    for (int k = 0; k < 40; ++k) s.flow.push_back(1e-3 * std::sin(2 * kPi * k / 40) * std::pow(std::sin(kPi * k / 40), 2));
    p.sources = {s};
    p.receivers = {p.grid.at(m + 6, m + 2, m)};
    p.steps = 130;
    return runWave(p);
}

} // namespace

int main() {
    const double coarse = modeError(20, 2, 1, 1), fine = modeError(40, 2, 1, 1);
    std::printf("cavity: %.2e %.2e\n", coarse, fine);
    CHECK(fine < 0.005 && fine < coarse / 3.5); // second order
    CHECK(modeError(40, 1, 0, 0) < 0.005 && modeError(40, 1, 1, 1) < 0.005);

    // The same sound in a small box with absorbing sides and in one whose walls are too far to answer in time.
    const WaveResult small = click(40, true), large = click(80, false); // 74 cells to a wall and back, sound comes 71 far
    double off = 0;
    for (std::size_t k = 0; k < 130; ++k) off = std::max(off, std::fabs(small.received[0][k] - large.received[0][k]));
    std::printf("echo of the absorbing sides: %.1e of the sound; %.3g of %.3g J left the box\n", off / large.peak, small.out, small.in);
    CHECK(small.status == WaveStatus::Ok && large.status == WaveStatus::Ok && off < 1e-3 * large.peak);
    CHECK(small.balance < 1e-11 && small.last < 1e-3 * small.in && small.out > 0.99 * small.in);
    const WaveResult again = click(40, true, 5), one = click(64, true), many = click(64, true, 5);
    CHECK(again.pressure == small.pressure && one.pressure == many.pressure && one.out == many.out && one.last == many.last);

    // From air into water nearly everything comes back: (1.48e6 - 412) / (1.48e6 + 412) = 0.99944.
    WaveProblem pipe;
    pipe.grid = {2000, 1, 1, 0.01, 1, 1};
    pipe.material.assign(2000, 1);
    for (std::size_t i = 1000; i < 2000; ++i) pipe.material[i] = 2;
    pipe.media = {{1.2, 343}, {1000, 1480}};
    pipe.pressure.assign(2000, 0);
    for (std::size_t i = 0; i < 1000; ++i) pipe.pressure[i] = std::exp(-std::pow((static_cast<double>(i) - 500) / 40, 2));
    pipe.receivers = {700};
    pipe.dt = longestStep(pipe) / 2;
    pipe.steps = static_cast<std::uint32_t>(9.0 / 343 / pipe.dt);
    const WaveResult back = runWave(pipe);
    double echo = 0;
    for (std::size_t k = back.received[0].size() / 2; k < back.received[0].size(); ++k) echo = std::max(echo, back.received[0][k]);
    std::printf("echo from water: %.4f of 0.4997\n", echo);
    CHECK(back.status == WaveStatus::Ok && std::fabs(echo - 0.5 * 0.99944) < 0.0025);

    pipe.dt = 1.01 * longestStep(pipe);
    CHECK(rejection([&] { runWave(pipe); }) == "field.cfl");
    pipe.dt = 0;
    pipe.absorbing[kTop] = true;
    CHECK(rejection([&] { runWave(pipe); }) == "field.layer");
    pipe.absorbing.fill(false);
    pipe.material[700] = 0;
    pipe.sources = {{700, {1.0}}};
    CHECK(rejection([&] { runWave(pipe); }) == "field.source");
    return finish("wave");
}
