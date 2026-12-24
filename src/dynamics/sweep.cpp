#include "chora/dynamics/sweep.h"

#include <algorithm>
#include <exception>
#include <mutex>
#include <thread>

namespace chora::dynamics {

void parallel(std::size_t count, int threads, const std::function<void(std::size_t)>& f) {
#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)
    threads = 1; // this build cannot start threads; the results are the same
#endif
    if (threads <= 1 || count <= 1) {
        for (std::size_t i = 0; i < count; ++i) f(i);
        return;
    }
    std::atomic<std::size_t> next{0};
    std::exception_ptr failed;
    std::mutex mutex;
    const auto work = [&] {
        for (std::size_t i; (i = next.fetch_add(1)) < count;) {
            try {
                f(i);
            } catch (...) {
                const std::lock_guard<std::mutex> lock(mutex);
                if (!failed) failed = std::current_exception();
                next = count;
            }
        }
    };
    std::vector<std::thread> pool;
    for (int t = 1; t < threads && static_cast<std::size_t>(t) < count; ++t) pool.emplace_back(work);
    work();
    for (std::thread& t : pool) t.join();
    if (failed) std::rethrow_exception(failed);
}

std::uint64_t gridCells(const SweepSpec& spec) {
    std::uint64_t n = 1;
    for (const auto& [name, values] : spec.grid) {
        if (values.empty()) throw Error("sweep.grid", "'" + name + "' has no values");
        n *= values.size();
        if (n > 1'000'000) throw Error("sweep.size", "the grid has more than a million combinations");
    }
    return n;
}

std::vector<std::pair<std::string, double>> gridCell(const SweepSpec& spec, std::uint32_t cell) {
    std::vector<std::pair<std::string, double>> out(spec.grid.size());
    for (std::size_t i = spec.grid.size(); i-- > 0;) {
        const auto& [name, values] = spec.grid[i];
        out[i] = {name, values[cell % values.size()]};
        cell /= static_cast<std::uint32_t>(values.size());
    }
    return out;
}

std::uint64_t sweepBytes(const Model& m, const SweepSpec& spec) {
    const std::uint64_t cells = m.layout.size() + m.auxiliary;
    const std::uint64_t perThread = 12 * 8 * cells + (1u << 20);
    const std::uint64_t perRun = sizeof(Trajectory) + 8 * m.invariants.size() + 64;
    return perThread * static_cast<std::uint64_t>(std::max(1, spec.threads)) + perRun * gridCells(spec) * spec.seeds;
}

SweepResult sweep(const std::shared_ptr<const Model>& model, const SweepSpec& spec) {
    const std::uint64_t cells = gridCells(spec), total = cells * spec.seeds;
    if (!spec.seeds || total > 10'000'000) throw Error("sweep.size", "a sweep has 1 to 10 million runs");
    if (spec.threads < 1 || spec.threads > 256) throw Error("sweep.threads", "1 to 256 threads");
    SweepResult out;
    out.runs.resize(static_cast<std::size_t>(total));
    constexpr std::size_t kBatch = 16;
    parallel((out.runs.size() + kBatch - 1) / kBatch, spec.threads, [&](std::size_t batch) {
        for (std::size_t i = batch * kBatch; i < std::min(out.runs.size(), (batch + 1) * kBatch); ++i) {
            Trajectory& r = out.runs[i];
            r.cell = static_cast<std::uint32_t>(i / spec.seeds);
            r.seed = spec.firstSeed + i % spec.seeds;
            Options o;
            o.seed = r.seed;
            o.parameters = gridCell(spec, r.cell);
            Simulator s(model, o);
            while (!s.finished()) s.step();
            r.outcome = s.outcome();
            r.digest = stateXxh64(s.state(), s.tick());
            r.margins = s.worstMargins();
        }
    });
    Sha256 sha;
    const auto put = [&](const void* p, std::size_t n) { sha.update(p, n); };
    for (const Trajectory& r : out.runs) {
        const std::uint64_t head[5] = {r.cell, r.seed, static_cast<std::uint64_t>(r.outcome.status), r.outcome.tick, r.digest};
        put(head, sizeof head);
        put(r.outcome.reason.c_str(), r.outcome.reason.size() + 1);
        put(r.outcome.where.c_str(), r.outcome.where.size() + 1);
        if (!r.margins.empty()) put(r.margins.data(), 8 * r.margins.size());
    }
    out.sha256 = hex(sha.finish());
    return out;
}

Finding explain(const std::shared_ptr<const Model>& model, const Options& options, std::uint64_t window) {
    Session run(model, options, std::max<std::uint64_t>(window, 1) + 256);
    Finding f;
    f.breach = run.forward(model->ticks);
    if (f.breach.status == Status::Ok) throw Error("sweep.no_breach", "this run does not break anything");
    f.digest = stateXxh64(run.simulator().state(), f.breach.tick);
    f.sha = stateSha256(run.simulator().state());
    f.windowStart = std::max(run.oldest(), f.breach.tick > window ? f.breach.tick - window : 0);
    // Numbers that cannot be trusted have no cause worth naming.
    if (f.breach.status != Status::Breach) return f;
    const Cells start = run.at(f.windowStart);
    constexpr std::uint64_t kEnd = ~std::uint64_t{0};
    const auto go = [&](const std::vector<Clamp>& clamps) {
        Options o = options;
        o.clamps.insert(o.clamps.end(), clamps.begin(), clamps.end());
        Simulator s(model, o);
        s.resume(start, f.windowStart);
        while (!s.finished()) s.step();
        return s.outcome();
    };
    const auto hold = [&](const std::vector<std::string>& names) {
        std::vector<Clamp> clamps;
        for (const std::string& n : names) clamps.push_back({n, f.windowStart + 1, kEnd});
        const Outcome o = go(clamps);
        return Trial{names, o, o.status == Status::Ok};
    };
    std::vector<std::string> names, shocks;
    for (const Shock& s : model->shocks) shocks.push_back(s.name);
    names = shocks;
    for (const Parameter& p : model->parameters)
        if (p.hasSafe) names.push_back(p.name);
    bool found = false;
    for (const std::string& n : names) {
        f.single.push_back(hold({n}));
        found = found || f.single.back().prevents;
    }
    if (!found && names.size() > 1) {
        for (std::size_t i = 0; i < names.size() && names.size() <= 24; ++i)
            for (std::size_t j = i + 1; j < names.size(); ++j) {
                Trial t = hold({names[i], names[j]});
                found = found || t.prevents;
                if (t.prevents) f.several.push_back(std::move(t));
            }
        if (!found && names.size() > 2) f.several.push_back(hold(names));
    }

    // Still the same failure with only `live` shocks, and those only from tick a to b?
    const auto breaks = [&](const std::vector<std::string>& live, std::uint64_t a, std::uint64_t b, std::uint64_t* when) {
        std::vector<Clamp> clamps;
        for (const std::string& n : shocks) {
            if (std::find(live.begin(), live.end(), n) == live.end()) {
                clamps.push_back({n, f.windowStart + 1, kEnd});
                continue;
            }
            if (a > f.windowStart + 1) clamps.push_back({n, f.windowStart + 1, a - 1});
            clamps.push_back({n, b + 1, kEnd});
        }
        const Outcome o = go(clamps);
        if (o.status != Status::Breach || o.where != f.breach.where) return false;
        *when = o.tick;
        return true;
    };
    std::vector<std::string> live = shocks;
    std::uint64_t a = f.windowStart + 1, b = f.breach.tick, when = f.breach.tick;
    for (const std::string& n : shocks) {
        std::vector<std::string> fewer;
        for (const std::string& l : live)
            if (l != n) fewer.push_back(l);
        if (breaks(fewer, a, b, &when)) live = fewer;
    }
    if (live.empty()) {
        breaks(live, a, b, &when);
        a = b = 0;
    } else {
        // Shrink from the left, then from the right, by halving steps. It ends when no single tick can go.
        for (std::uint64_t step = (b - a + 1) / 2; step > 0;)
            if (a + step <= b && breaks(live, a + step, b, &when)) a += step;
            else step /= 2;
        for (std::uint64_t step = (b - a + 1) / 2; step > 0;)
            if (b >= a + step && breaks(live, a, b - step, &when)) b -= step;
            else step /= 2;
        breaks(live, a, b, &when);
    }
    f.neededShocks = live;
    f.firstNeeded = a;
    f.lastNeeded = b;
    f.minimalTick = when;
    return f;
}

} // namespace chora::dynamics
