#include "bindings.h"

#include "chora/dynamics/sweep.h"

#include <nanobind/stl/shared_ptr.h>
#include <nanobind/stl/tuple.h>

namespace nb = nanobind;
using namespace chora;
using namespace chora::dynamics;

nb::dict outcomeOf(const Outcome& o) {
    nb::dict d;
    d["status"] = name(o.status);
    d["reason"] = o.reason;
    d["where"] = o.where;
    d["measured"] = o.measured;
    d["limit"] = o.limit;
    d["tick"] = o.tick;
    return d;
}
Options optionsOf(std::uint64_t seed, const std::map<std::string, double>& parameters, const std::vector<ClampTuple>& clamps) {
    Options o;
    o.seed = seed;
    o.parameters.assign(parameters.begin(), parameters.end());
    for (const auto& [n, from, to] : clamps) o.clamps.push_back({n, from, to});
    return o;
}

namespace {

// Ticks and watched values of a run, as columns.
struct Trace {
    std::vector<std::string> names;
    std::vector<std::pair<std::string, std::uint32_t>> watch;
    std::shared_ptr<std::vector<std::int64_t>> ticks = std::make_shared<std::vector<std::int64_t>>();
    std::vector<std::shared_ptr<std::vector<double>>> values;
};

Columns traceOf(Session& s, const std::vector<std::string>& watch, std::uint64_t from, std::uint64_t to, std::uint64_t every) {
    Trace t;
    const Model& m = s.simulator().model();
    const auto add = [&](const std::string& n, const Quantity& q) {
        for (std::uint32_t e = 0; e < q.count; ++e) {
            t.names.push_back(q.pool < 0 ? n : n + "[" + std::to_string(e) + "]");
            t.watch.emplace_back(n, e);
        }
    };
    const auto find = [&](const std::string& n) -> const Quantity& {
        for (const auto& q : m.quantities)
            if (q.name == n) return q;
        for (const auto& q : m.shocks)
            if (q.name == n) return q;
        for (const auto& q : m.formulas)
            if (q.name == n) return q;
        throw Error("model.name", "unknown quantity '" + n + "'");
    };
    for (const std::string& n : watch) {
        const std::size_t open = n.find('[');
        if (open == std::string::npos) add(n, find(n));
        else {
            const std::string base = n.substr(0, open);
            const unsigned long e = std::strtoul(n.c_str() + open + 1, nullptr, 10);
            if (e >= find(base).count) throw Error("model.name", "there is no '" + n + "'");
            t.names.push_back(n);
            t.watch.emplace_back(base, static_cast<std::uint32_t>(e));
        }
        if (t.names.size() > 10000) throw Error("trace.size", "a trace has at most 10000 columns");
    }
    for (std::size_t i = 0; i < t.names.size(); ++i) t.values.push_back(std::make_shared<std::vector<double>>());
    Simulator reader(s.simulator().shared(), s.options());
    from = std::max(from, s.oldest());
    to = std::min(to, s.simulator().tick());
    for (std::uint64_t k = from; k <= to; k += std::max<std::uint64_t>(1, every)) {
        reader.resume(s.at(k), k);
        t.ticks->push_back(static_cast<std::int64_t>(k));
        for (std::size_t i = 0; i < t.watch.size(); ++i) t.values[i]->push_back(reader.value(t.watch[i].first, t.watch[i].second));
    }
    Columns out;
    out.list.push_back(arrow::output("tick", std::shared_ptr<const std::vector<std::int64_t>>(t.ticks)));
    for (std::size_t i = 0; i < t.names.size(); ++i) out.list.push_back(arrow::output(t.names[i], std::shared_ptr<const std::vector<double>>(t.values[i])));
    return out;
}

} // namespace

void bindDynamics(nb::module_& m) {
    nb::class_<Model>(m, "Model")
        .def_static("parse", [](const std::string& json) { return std::const_pointer_cast<Model>(parseModel(json)); })
        .def_prop_ro("name", [](const Model& x) { return x.name; })
        .def_prop_ro("dt", [](const Model& x) { return x.dt; })
        .def_prop_ro("ticks", [](const Model& x) { return x.ticks; })
        .def_prop_ro("cells", [](const Model& x) { return x.layout.size(); })
        .def_prop_ro("time_unit", [](const Model& x) { return x.unitNames[0]; })
        .def("quantities", [](const Model& x) { // name -> (what, entities, unit)
            std::map<std::string, std::tuple<std::string, std::uint32_t, std::string>> out;
            for (const auto& q : x.quantities) out[q.name] = {q.stock ? "stock" : "variable", q.count, x.unitOf(q.unit)};
            for (const auto& q : x.shocks) out[q.name] = {"shock", q.count, x.unitOf(q.unit)};
            for (const auto& q : x.formulas) out[q.name] = {"formula", q.count, x.unitOf(q.unit)};
            return out;
        })
        .def("parameters", [](const Model& x) {
            std::map<std::string, double> out;
            for (const auto& p : x.parameters) out[p.name] = p.value;
            return out;
        })
        .def("clampable", [](const Model& x) { // what a counterfactual may hold still
            std::vector<std::string> out;
            for (const auto& s : x.shocks) out.push_back(s.name);
            for (const auto& p : x.parameters)
                if (p.hasSafe) out.push_back(p.name);
            return out;
        })
        .def("invariants", [](const Model& x) {
            std::vector<std::string> out;
            for (const auto& v : x.invariants) out.push_back(v.name);
            return out;
        });

    nb::class_<Session>(m, "Session")
        .def("__init__", [](Session* self, const std::shared_ptr<Model>& model, std::uint64_t seed, const std::map<std::string, double>& parameters, const std::vector<ClampTuple>& clamps, std::uint64_t history) {
            new (self) Session(model, optionsOf(seed, parameters, clamps), history);
        }, nb::arg("model"), nb::arg("seed") = 1, nb::arg("parameters") = std::map<std::string, double>{}, nb::arg("clamps") = std::vector<ClampTuple>{}, nb::arg("history") = std::uint64_t{1} << 20)
        .def("forward", [](Session& s, std::uint64_t tick) {
            Outcome o;
            {
                nb::gil_scoped_release free;
                o = s.forward(tick);
            }
            return outcomeOf(o);
        })
        .def("rewind", &Session::rewind)
        .def("fork", [](const Session& s, std::uint64_t tick, std::uint64_t seed, const std::map<std::string, double>& parameters, const std::vector<ClampTuple>& clamps) { return s.fork(tick, optionsOf(seed, parameters, clamps)); },
             nb::arg("tick"), nb::arg("seed") = 1, nb::arg("parameters") = std::map<std::string, double>{}, nb::arg("clamps") = std::vector<ClampTuple>{})
        .def("value", [](Session& s, const std::string& n, std::uint32_t e) { return s.simulator().value(n, e); }, nb::arg("name"), nb::arg("entity") = 0)
        .def("rate", [](Session& s, const std::string& n, std::uint32_t e) { return s.simulator().rate(n, e); }, nb::arg("name"), nb::arg("entity") = 0)
        .def("margins", [](Session& s) {
            std::map<std::string, double> out;
            const auto& list = s.simulator().model().invariants;
            for (std::size_t i = 0; i < list.size(); ++i) out[list[i].name] = s.simulator().margin(i);
            return out;
        })
        .def("warnings", [](Session& s) {
            std::vector<std::tuple<std::string, std::string, double>> out;
            for (const Warning& w : s.simulator().warnings()) out.emplace_back(w.code, w.detail, w.value);
            return out;
        })
        .def("trace", &traceOf, nb::arg("watch"), nb::arg("first") = 0, nb::arg("last") = ~std::uint64_t{0}, nb::arg("every") = 1)
        .def_prop_ro("outcome", [](const Session& s) { return outcomeOf(s.simulator().outcome()); })
        .def_prop_ro("finished", [](const Session& s) { return s.simulator().finished(); })
        .def_prop_ro("tick", [](const Session& s) { return s.simulator().tick(); })
        .def_prop_ro("oldest_tick", &Session::oldest)
        .def_prop_ro("state_xxh64", [](const Session& s) { return hex64(stateXxh64(s.simulator().state(), s.simulator().tick())); })
        .def_prop_ro("state_sha256", [](const Session& s) { return hex(stateSha256(s.simulator().state())); });

    using Grid = std::vector<std::pair<std::string, std::vector<double>>>;
    const auto specOf = [](std::uint64_t first, std::uint32_t seeds, Grid grid, int threads) { return SweepSpec{first, seeds, std::move(grid), threads}; };
    m.def("sweep_bytes", [specOf](const Model& model, std::uint32_t seeds, Grid grid, int threads) { return sweepBytes(model, specOf(0, seeds, std::move(grid), threads)); });
    m.def("sweep", [specOf](const std::shared_ptr<Model>& model, std::uint64_t first, std::uint32_t seeds, Grid grid, int threads) {
        const SweepSpec spec = specOf(first, seeds, std::move(grid), threads);
        const auto names = model->invariants.size();
        struct Out {
            std::vector<std::uint32_t> cell;
            std::vector<std::int64_t> seed, tick;
            std::vector<std::uint8_t> status;
            std::vector<std::uint64_t> digest;
            std::vector<std::vector<double>> margin;
        };
        auto out = std::make_shared<Out>();
        std::string sha;
        nb::list stopped; // everything that is not OK, in order
        SweepResult r;
        {
            nb::gil_scoped_release free;
            r = sweep(model, spec);
            out->margin.resize(names);
            for (const Trajectory& t : r.runs) {
                out->cell.push_back(t.cell);
                out->seed.push_back(static_cast<std::int64_t>(t.seed));
                out->tick.push_back(static_cast<std::int64_t>(t.outcome.tick));
                out->status.push_back(static_cast<std::uint8_t>(t.outcome.status));
                out->digest.push_back(t.digest);
                for (std::size_t i = 0; i < names; ++i) out->margin[i].push_back(t.margins[i]);
            }
        }
        for (std::size_t i = 0; i < r.runs.size() && nb::len(stopped) < 1000; ++i)
            if (r.runs[i].outcome.status != Status::Ok) {
                nb::dict d = outcomeOf(r.runs[i].outcome);
                d["index"] = i;
                stopped.append(d);
            }
        Columns c;
        const auto add = [&](const std::string& n, const auto& v) { c.list.push_back(arrow::output(n, std::shared_ptr<const std::decay_t<decltype(v)>>(out, &v))); };
        add("cell", out->cell);
        add("seed", out->seed);
        add("tick", out->tick);
        add("status", out->status);
        add("state_xxh64", out->digest);
        for (std::size_t i = 0; i < names; ++i) add("margin." + model->invariants[i].name, out->margin[i]);
        return nb::make_tuple(c, r.sha256, stopped);
    }, nb::arg("model"), nb::arg("first_seed"), nb::arg("seeds"), nb::arg("grid"), nb::arg("threads"));
    m.def("explain", [](const std::shared_ptr<Model>& model, std::uint64_t seed, const std::map<std::string, double>& parameters, std::uint64_t window) {
        Finding f;
        {
            nb::gil_scoped_release free;
            f = explain(model, optionsOf(seed, parameters, {}), window);
        }
        const auto trials = [](const std::vector<Trial>& list) {
            nb::list out;
            for (const Trial& t : list) {
                nb::dict d;
                d["held"] = t.held;
                d["prevents"] = t.prevents;
                d["status"] = name(t.outcome.status);
                d["tick"] = t.outcome.tick;
                out.append(d);
            }
            return out;
        };
        nb::dict d = outcomeOf(f.breach);
        d["state_xxh64"] = hex64(f.digest);
        d["state_sha256"] = hex(f.sha);
        d["window_start"] = f.windowStart;
        d["single"] = trials(f.single);
        d["several"] = trials(f.several);
        nb::dict small;
        small["shocks"] = f.neededShocks;
        small["first_tick"] = f.firstNeeded;
        small["last_tick"] = f.lastNeeded;
        small["breach_tick"] = f.minimalTick;
        d["minimal"] = small;
        return d;
    }, nb::arg("model"), nb::arg("seed"), nb::arg("parameters"), nb::arg("window"));
}
