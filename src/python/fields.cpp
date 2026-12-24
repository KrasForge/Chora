#include "bindings.h"

#include "chora/core/math.h"
#include "chora/field/heat.h"
#include "chora/field/voxel.h"
#include "chora/field/wave.h"

#include <nanobind/stl/array.h>
#include <nanobind/stl/string.h>

namespace nb = nanobind;
using namespace chora;

namespace {

using Three = std::array<double, 3>;
using Size = std::array<std::uint32_t, 3>;
using SurfaceTuple = std::tuple<std::string, double, double>; // kind, temperature, film
template <typename T>
using Values = nb::ndarray<nb::ro, const T, nb::ndim<1>, nb::c_contig, nb::device::cpu>;

template <typename T>
std::vector<T> copied(const Values<T>& a) { return {a.data(), a.data() + a.shape(0)}; }
field::Grid gridOf(const Size& n, const Three& d) {
    const field::Grid g{n[0], n[1], n[2], d[0], d[1], d[2]};
    g.check();
    return g;
}
field::Surface surfaceOf(const SurfaceTuple& t) {
    const auto& [kind, temperature, film] = t;
    if (kind == "insulated") return {};
    if (kind == "fixed") return {field::Surface::Fixed, temperature, 0};
    if (kind == "convection") return {field::Surface::Convection, temperature, film};
    throw Error("field.surface", "a surface is insulated, fixed or convection");
}

} // namespace

void bindFields(nb::module_& m) {
    m.def("voxelize", [](const Size& size, const Three& cell, const Three& origin, const Values<double>& corners, const Values<std::uint32_t>& triangles) {
        const field::Grid g = gridOf(size, cell);
        const auto c = copied(corners);
        const auto t = copied(triangles);
        return array(freely([&] { return field::voxelize(g, origin, c, t); }));
    }, nb::arg("size"), nb::arg("cell"), nb::arg("origin"), nb::arg("corners"), nb::arg("triangles"), "1 for each cell whose middle lies inside the closed mesh; x fastest.");

    m.def("solve_heat", [](const Size& size, const Three& cell, const Values<std::uint8_t>& material, const std::vector<Three>& solids, const std::vector<SurfaceTuple>& sides, const SurfaceTuple& air,
                           const Values<std::uint16_t>& part, const std::vector<std::tuple<double, double, double, double>>& parts, std::uint32_t steps, double dt, double start, double ceiling) {
        field::HeatProblem p;
        p.grid = gridOf(size, cell);
        p.material = copied(material);
        for (const Three& s : solids) p.solids.push_back({s[0], s[1], s[2]});
        if (sides.size() != 6) throw Error("field.surface", "a box has six sides");
        for (std::size_t i = 0; i < 6; ++i) p.sides[i] = surfaceOf(sides[i]);
        p.air = surfaceOf(air);
        p.part = copied(part);
        for (const auto& [watts, leakage, reference, doubling] : parts) p.parts.push_back({watts, leakage, reference, doubling});
        field::HeatOptions o;
        o.ceiling = ceiling;
        field::HeatResult r = freely([&] { return steps ? field::stepHeat(p, start, dt, steps, o) : field::steadyHeat(p, o); });
        nb::dict out;
        out["status"] = field::name(r.status);
        out["temperature"] = array(std::move(r.temperature));
        out["part_peak"] = r.partPeak;
        out["part_mean"] = r.partMean;
        out["part_watts"] = r.partWatts;
        out["iterations"] = r.iterations;
        out["residual"] = r.residual;
        out["in"] = r.in;
        out["out"] = r.out;
        out["stored"] = r.stored;
        out["balance"] = r.balance;
        return out;
    }, nb::arg("size"), nb::arg("cell"), nb::arg("material"), nb::arg("solids"), nb::arg("sides"), nb::arg("air"), nb::arg("part"), nb::arg("parts"), nb::arg("steps") = 0, nb::arg("dt") = 0.0, nb::arg("start") = 25.0,
       nb::arg("ceiling") = 1000.0);

    m.def("run_wave", [](const Size& size, const Three& cell, const Values<std::uint8_t>& material, const std::vector<std::pair<double, double>>& media, const std::array<bool, 6>& absorbing, std::uint32_t layer,
                         const std::vector<std::pair<std::uint64_t, std::vector<double>>>& sources, const std::vector<std::uint64_t>& receivers, std::uint32_t steps, double dt, int threads) {
        field::WaveProblem p;
        p.grid = gridOf(size, cell);
        p.material = copied(material);
        for (const auto& [density, speed] : media) p.media.push_back({density, speed});
        p.absorbing = absorbing;
        p.layer = layer;
        for (const auto& [at, flow] : sources) p.sources.push_back({static_cast<std::size_t>(at), flow});
        p.receivers.assign(receivers.begin(), receivers.end());
        p.steps = steps;
        p.dt = dt;
        p.threads = threads;
        field::WaveResult r = freely([&] { return field::runWave(p); });
        nb::dict out;
        out["status"] = field::name(r.status);
        out["dt"] = r.dt;
        out["pressure"] = array(std::move(r.pressure));
        nb::list received;
        for (auto& x : r.received) received.append(array(std::move(x)));
        out["received"] = received;
        out["in"] = r.in;
        out["out"] = r.out;
        out["stored"] = r.last - r.first;
        out["balance"] = r.balance;
        return out;
    }, nb::arg("size"), nb::arg("cell"), nb::arg("material"), nb::arg("media"), nb::arg("absorbing"), nb::arg("layer"), nb::arg("sources"), nb::arg("receivers"), nb::arg("steps"), nb::arg("dt") = 0.0, nb::arg("threads") = 1);
    m.def("burst", [](double frequency, double cycles, double dt) {
        const double length = cycles / (frequency * dt);
        if (!(frequency > 0 && cycles > 0 && cycles <= 10000 && dt > 0 && length >= 1 && length <= 1e8)) throw Error("field.source", "a burst has up to 10,000 cycles and lasts at least one step");
        std::vector<double> out;
        for (std::uint64_t k = 0; static_cast<double>(k) < length; ++k) {
            const double part = static_cast<double>(k) / length, rise = math::sin(math::kPi * part);
            out.push_back(math::sin(2 * math::kPi * cycles * part) * rise * rise);
        }
        return out;
    }, nb::arg("frequency"), nb::arg("cycles"), nb::arg("dt"), "A tone that swells and fades, one value for each step.");
    m.def("longest_wave_step", [](const Size& size, const Three& cell, double speed) {
        field::WaveProblem p;
        p.grid = gridOf(size, cell);
        p.media = {{1.0, speed}};
        return field::longestStep(p);
    }, nb::arg("size"), nb::arg("cell"), nb::arg("speed"));
}
