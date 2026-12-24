#include "chora/field/wave.h"

#include "chora/core/math.h"
#include "chora/core/parallel.h"

#include <algorithm>
#include <limits>

namespace chora::field {

const char* name(WaveStatus s) {
    switch (s) {
    case WaveStatus::Ok: return "OK";
    case WaveStatus::NotFinite: return "NOT_FINITE";
    case WaveStatus::ResidualExceeded: return "CONSERVATION_RESIDUAL_EXCEEDED";
    }
    return "";
}

double longestStep(const WaveProblem& p) {
    double fastest = 0.0;
    for (const Medium& m : p.media) fastest = std::max(fastest, m.speed);
    const Grid& g = p.grid;
    double sum = 0.0; // an axis with one cell has no waves
    if (g.nx > 1) sum += 1 / (g.dx * g.dx);
    if (g.ny > 1) sum += 1 / (g.dy * g.dy);
    if (g.nz > 1) sum += 1 / (g.dz * g.dz);
    return sum > 0 && fastest > 0 ? 1.0 / (fastest * std::sqrt(sum)) : 0.0;
}

namespace {

void check(const WaveProblem& p) {
    p.grid.check();
    const std::size_t n = p.grid.cells();
    if (n < 2) throw Error("field.size", "waves need at least two cells");
    if (p.material.size() != n || (!p.pressure.empty() && p.pressure.size() != n)) throw Error("field.size", "each field needs one value for each cell");
    for (const Medium& m : p.media)
        if (!(m.density >= 1e-6 && m.density <= 1e6) || !(m.speed >= 1e-3 && m.speed <= 1e6)) throw Error("field.material", "a density must be 1e-6 to 1e6 kg/m3 and a speed 1e-3 to 1e6 m/s");
    if (p.media.empty()) throw Error("field.material", "there is no medium");
    for (std::uint8_t m : p.material)
        if (m > p.media.size()) throw Error("field.material", "a cell names a material that does not exist");
    for (double x : p.pressure)
        if (!(std::fabs(x) <= 1e12)) throw Error("field.pressure", "a pressure is out of range");
    if (p.steps < 1 || p.steps > 100000000) throw Error("field.step", "there are 1 to 100,000,000 steps");
    const std::uint32_t size[3] = {p.grid.nx, p.grid.ny, p.grid.nz};
    for (std::size_t a = 0; a < 3; ++a) {
        const std::uint32_t layers = p.absorbing[2 * a] + p.absorbing[2 * a + 1];
        if (layers && (p.layer < 4 || p.layer > 100 || layers * p.layer + 1 > size[a])) throw Error("field.layer", "an absorbing layer has 4 to 100 cells and must leave room between the sides");
    }
    for (const Source& s : p.sources) {
        if (s.cell >= n || !p.material[s.cell]) throw Error("field.source", "a source must lie in a fluid cell");
        for (double q : s.flow)
            if (!(std::fabs(q) <= 1e9)) throw Error("field.source", "the flow of a source is out of range");
    }
    for (std::size_t r : p.receivers)
        if (r >= n) throw Error("field.receiver", "a receiver lies outside the grid");
}

// How much an absorbing layer damps at a distance from the first side, in cells.
double damping(const WaveProblem& p, std::size_t axis, double at, double speed) {
    const std::uint32_t size[3] = {p.grid.nx, p.grid.ny, p.grid.nz};
    const double cell[3] = {p.grid.dx, p.grid.dy, p.grid.dz};
    const double low = p.layer - at, high = at - (static_cast<double>(size[axis]) - p.layer);
    double deep = 0.0;
    if (p.absorbing[2 * axis]) deep = std::max(deep, low / p.layer);
    if (p.absorbing[2 * axis + 1]) deep = std::max(deep, high / p.layer);
    // Cubic growth; without the error of the grid it would reflect one part in a million.
    return deep <= 0 ? 0.0 : 4 * speed * 13.815510557964274 / (2 * p.layer * cell[axis]) * deep * deep * deep;
}

struct Damped {
    std::vector<double> keep, gain; // x' = keep x + gain * change
};
Damped coefficients(const WaveProblem& p, std::size_t axis, std::uint32_t count, double shift, double dt, double speed) {
    Damped d;
    for (std::uint32_t i = 0; i < count; ++i) {
        const double s = damping(p, axis, i + shift, speed);
        d.keep.push_back(s > 0 ? math::exp(-s * dt) : 1.0);
        d.gain.push_back(s > 0 ? (1.0 - d.keep.back()) / s : dt);
    }
    return d;
}

} // namespace

WaveResult runWave(const WaveProblem& p) {
    check(p);
    const Grid& g = p.grid;
    const std::size_t n = g.cells(), row = g.nx, slab = row * g.ny;
    const double limit = longestStep(p);
    WaveResult out;
    out.dt = p.dt == 0 ? 0.95 * limit : p.dt;
    if (!(out.dt > 0)) throw Error("field.step", "the step must be longer than 0 s");
    if (out.dt > limit) throw Error("field.cfl", "a step of " + std::to_string(out.dt) + " s is longer than the stable limit; at most " + std::to_string(limit / out.dt) + " times that is allowed");
    const double dt = out.dt, volume = g.volume();
    double fastest = 0.0;
    for (const Medium& m : p.media) fastest = std::max(fastest, m.speed);

    const std::uint32_t size[3] = {g.nx, g.ny, g.nz};
    const std::size_t stride[3] = {1, row, slab};
    const double cell[3] = {g.dx, g.dy, g.dz};
    // Velocities on the upper face of each cell, and the part of the pressure that comes from each axis.
    std::array<std::vector<double>, 3> v, part;
    std::array<Damped, 3> onFace, inCell;
    std::array<std::pair<std::uint32_t, std::uint32_t>, 3> inner; // first cell outside the layers, and the end
    for (std::size_t a = 0; a < 3; ++a) {
        const bool used = size[a] > 1;
        v[a].assign(used ? n : 0, 0.0);
        part[a].assign(used ? n : 0, 0.0);
        onFace[a] = coefficients(p, a, size[a], 1.0, dt, fastest);
        inCell[a] = coefficients(p, a, size[a], 0.5, dt, fastest);
        inner[a] = {p.absorbing[2 * a] ? p.layer : 0, size[a] - (p.absorbing[2 * a + 1] ? p.layer : 0)};
    }
    std::vector<double> pressure = p.pressure.empty() ? std::vector<double>(n, 0.0) : p.pressure;
    std::size_t axes = 0;
    for (std::size_t a = 0; a < 3; ++a) axes += size[a] > 1;
    for (std::size_t i = 0; i < n; ++i) {
        if (!p.material[i]) pressure[i] = 0.0;
        for (std::size_t a = 0; a < 3; ++a)
            if (size[a] > 1) part[a][i] = pressure[i] / static_cast<double>(axes);
    }
    std::array<double, 256> density{}, stiffness{};
    for (std::size_t m = 0; m < p.media.size(); ++m) {
        density[m + 1] = p.media[m].density;
        stiffness[m + 1] = p.media[m].density * p.media[m].speed * p.media[m].speed;
    }
    const auto inside = [&](std::size_t a, std::uint32_t at) { return at >= inner[a].first && at < inner[a].second; };

    std::vector<double> energy(g.nz), left(g.nz); // of each layer of cells, summed in order
    // Faces: density * dv/dt = -dp/dx. The energy belongs to the time of the pressure.
    const auto faces = [&](std::size_t zi) {
        const auto z = static_cast<std::uint32_t>(zi);
        double e = 0.0;
        for (std::uint32_t y = 0; y < g.ny; ++y) {
            const bool midst = inside(1, y) && inside(2, z);
            for (std::uint32_t x = 0; x < g.nx; ++x) {
                const std::size_t i = g.at(x, y, z);
                const unsigned m = p.material[i];
                if (!m) continue;
                const bool in = midst && inside(0, x);
                if (in) e += pressure[i] * pressure[i] / (2 * stiffness[m]) * volume;
                const std::uint32_t at[3] = {x, y, z};
                for (std::size_t a = 0; a < 3; ++a) {
                    if (at[a] + 1 >= size[a]) continue;
                    const std::size_t j = i + stride[a];
                    if (!p.material[j]) continue;
                    const double rho = (density[m] + density[p.material[j]]) / 2, old = v[a][i];
                    const double now = onFace[a].keep[at[a]] * old - onFace[a].gain[at[a]] * (pressure[j] - pressure[i]) / (cell[a] * rho);
                    v[a][i] = now;
                    if (in && inside(a, at[a] + 1)) e += rho * old * now / 2 * volume;
                }
            }
        }
        energy[zi] = e;
    };
    // Cells: dp/dt = -stiffness * div v. What crosses into a layer is counted with the mean pressure.
    std::vector<double> flow(n, 0.0); // sources of this step
    const auto cells = [&](std::size_t zi) {
        const auto z = static_cast<std::uint32_t>(zi);
        double gone = 0.0;
        for (std::uint32_t y = 0; y < g.ny; ++y) {
            const bool midst = inside(1, y) && inside(2, z);
            for (std::uint32_t x = 0; x < g.nx; ++x) {
                const std::size_t i = g.at(x, y, z);
                const unsigned m = p.material[i];
                if (!m) continue;
                const std::uint32_t at[3] = {x, y, z};
                const bool in = midst && inside(0, x);
                double sum = 0.0, across = 0.0;
                bool first = true;
                for (std::size_t a = 0; a < 3; ++a) {
                    if (size[a] == 1) continue;
                    const double up = v[a][i], down = at[a] ? v[a][i - stride[a]] : 0.0; // closed faces keep 0
                    double& q = part[a][i];
                    q = inCell[a].keep[at[a]] * q - inCell[a].gain[at[a]] * stiffness[m] * (up - down) / cell[a];
                    if (first) q += dt * stiffness[m] / volume * flow[i];
                    first = false;
                    sum += q;
                    if (in && !inside(a, at[a] + 1)) across += up / cell[a];
                    if (in && (at[a] == 0 || !inside(a, at[a] - 1))) across -= down / cell[a];
                }
                if (across != 0) gone += across * (pressure[i] + sum) / 2 * dt * volume;
                pressure[i] = sum;
            }
        }
        left[zi] = gone;
    };
    const auto total = [](const std::vector<double>& x) {
        double s = 0.0;
        for (double e : x) s += e;
        return s;
    };
    // Starting threads costs more than a small grid takes.
    const int threads = n < 60000 ? 1 : std::max(1, std::min(p.threads, 64));
    out.received.resize(p.receivers.size());
    for (auto& r : out.received) r.reserve(p.steps);
    double moved = 0.0, most = 0.0;
    // One more pass over the faces after the last step gives the energy at its end.
    for (std::uint32_t k = 0;; ++k) {
        parallel(g.nz, threads, faces);
        const double e = total(energy);
        if (k == 0) out.first = e;
        out.last = e;
        most = std::max(most, e);
        const double off = std::fabs(e - out.first - out.in + out.out);
        if (!std::isfinite(e)) {
            out.status = WaveStatus::NotFinite;
            break;
        }
        const double scale = std::max(most, moved);
        out.balance = std::max(out.balance, scale > 0 ? off / scale : 0.0);
        if (out.balance > 1e-9) {
            out.status = WaveStatus::ResidualExceeded;
            break;
        }
        if (k == p.steps) break;
        std::vector<double> before(p.sources.size());
        for (std::size_t s = 0; s < p.sources.size(); ++s) {
            before[s] = pressure[p.sources[s].cell];
            if (k < p.sources[s].flow.size()) flow[p.sources[s].cell] += p.sources[s].flow[k];
        }
        parallel(g.nz, threads, cells);
        for (std::size_t s = 0; s < p.sources.size(); ++s) {
            const std::size_t i = p.sources[s].cell;
            const double q = k < p.sources[s].flow.size() ? p.sources[s].flow[k] : 0.0;
            if (inside(0, static_cast<std::uint32_t>(i % row)) && inside(1, static_cast<std::uint32_t>(i / row % g.ny)) && inside(2, static_cast<std::uint32_t>(i / slab))) {
                const double work = q * (before[s] + pressure[i]) / 2 * dt;
                out.in += work;
                moved += std::fabs(work);
            }
            flow[i] = 0.0;
        }
        out.out += total(left);
        for (std::size_t r = 0; r < p.receivers.size(); ++r) {
            out.received[r].push_back(pressure[p.receivers[r]]);
            out.peak = std::max(out.peak, std::fabs(pressure[p.receivers[r]]));
        }
    }
    out.pressure = std::move(pressure);
    return out;
}

} // namespace chora::field
