#include "chora/dynamics/model.h"

#include "MiniJson.h"

#include <cmath>
#include <functional>
#include <set>

namespace chora::dynamics {
namespace {

using Json = IKore::charta_internal::JsonValue;

constexpr double kMostTicks = 10'000'000;
constexpr std::size_t kMostCells = 4'000'000;

[[noreturn]] void refuse(const std::string& where, const std::string& why, const char* code = "model.invalid") { throw Error(code, where + ": " + why); }

void onlyKeys(const Json& o, const std::string& where, std::initializer_list<const char*> keys) {
    if (!o.isObj()) refuse(where, "must be an object");
    for (const auto& [k, v] : o.obj) {
        bool known = false;
        for (const char* key : keys) known = known || k == key;
        if (!known) refuse(where, "unknown field '" + k.substr(0, 60) + "'");
    }
}
double number(const Json& o, const char* key, const std::string& where, double lo, double hi) {
    const Json& v = o.at(key);
    if (!v.isNum() || !(v.num >= lo && v.num <= hi)) refuse(where, std::string("'") + key + "' must be a number in the allowed range");
    return v.num;
}
std::uint64_t whole(const Json& o, const char* key, const std::string& where, double lo, double hi, double otherwise) {
    if (!o.has(key)) return static_cast<std::uint64_t>(otherwise);
    const double v = number(o, key, where, lo, hi);
    if (v != std::floor(v)) refuse(where, std::string("'") + key + "' must be a whole number");
    return static_cast<std::uint64_t>(v);
}
const std::string& text(const Json& o, const char* key, const std::string& where) {
    if (!o.at(key).isStr()) refuse(where, std::string("'") + key + "' must be text");
    return o.at(key).asStr();
}
bool flag(const Json& o, const char* key, const std::string& where) {
    if (!o.has(key)) return false;
    if (o.at(key).type != Json::Type::Bool) refuse(where, std::string("'") + key + "' must be true or false");
    return o.at(key).boolean;
}

class Builder {
public:
    explicit Builder(const Json& doc) : d_(doc) {}

    std::shared_ptr<const Model> build() {
        onlyKeys(d_, "model", {"schema", "name", "description", "time_unit", "units", "dt", "ticks", "integrator", "substeps", "error_tolerance", "pools", "parameters", "stocks", "variables", "shocks", "formulas", "flows",
                               "policies", "ledgers", "invariants"});
        if (d_.at("schema").asStr() != "chora.model-v2") refuse("model", "the schema is not chora.model-v2");
        m_.name = text(d_, "name", "model");
        m_.dt = number(d_, "dt", "model", 1e-12, 1e12);
        m_.ticks = whole(d_, "ticks", "model", 1, kMostTicks, 0);
        if (!m_.ticks) refuse("model", "'ticks' is missing");
        const std::string kind = d_.has("integrator") ? text(d_, "integrator", "model") : "rk4";
        if (kind == "rk4") m_.integrator = Integrator::RungeKutta4;
        else if (kind == "symplectic_euler") m_.integrator = Integrator::SymplecticEuler;
        else if (kind == "dopri5") m_.integrator = Integrator::DormandPrince5;
        else refuse("model", "'integrator' must be rk4, symplectic_euler or dopri5");
        m_.substeps = static_cast<int>(whole(d_, "substeps", "model", 1, 1000, 1));
        if (d_.has("error_tolerance")) {
            if (m_.integrator != Integrator::DormandPrince5) refuse("model", "'error_tolerance' needs the integrator dopri5");
            m_.errorTolerance = number(d_, "error_tolerance", "model", 1e-15, 1);
        }
        units();
        pools();
        parameters();
        declareStates();
        shocks();
        formulas();
        rates();
        policies();
        ledgers();
        invariants();
        return std::make_shared<const Model>(std::move(m_));
    }

private:
    const std::map<std::string, Json>& section(const char* key) const {
        static const std::map<std::string, Json> none;
        if (!d_.has(key)) return none;
        if (!d_.at(key).isObj()) refuse("model", std::string("'") + key + "' must be an object");
        return d_.at(key).obj;
    }
    const std::vector<Json>& list(const char* key) const {
        static const std::vector<Json> none;
        if (!d_.has(key)) return none;
        if (!d_.at(key).isArr()) refuse("model", std::string("'") + key + "' must be a list");
        return d_.at(key).arr;
    }
    void name(const std::string& n, const std::string& where) {
        static const std::set<std::string> taken{"i",   "dt",  "time",  "tick",   "pi",   "and",  "or",    "not",   "if",      "sum",    "mean",        "least",   "most",    "count", "min",
                                                 "max", "abs", "floor", "sqrt",   "exp",  "log",  "sin",   "cos",   "tanh",    "logit",  "clamp",       "amm_out", "health",  "backoff", "dutch_price",
                                                 "uniform", "normal"};
        bool good = !n.empty() && n.size() <= 64 && !(n[0] >= '0' && n[0] <= '9');
        for (char c : n) good = good && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_');
        if (!good) refuse(where, "'" + n.substr(0, 64) + "' is not a name: letters, digits and _, not starting with a digit", "model.name");
        if (taken.count(n)) refuse(where, "'" + n + "' has a meaning in formulas", "model.name");
        if (!names_.insert(n).second) refuse(where, "'" + n + "' is used twice", "model.name");
    }
    int poolIndex(const Json& o, const std::string& where) const {
        if (!o.has("pool")) return -1;
        const std::string& p = text(o, "pool", where);
        for (std::size_t i = 0; i < m_.pools.size(); ++i)
            if (m_.pools[i].first == p) return static_cast<int>(i);
        refuse(where, "unknown pool '" + p + "'", "model.name");
    }
    std::uint32_t sizeOf(int pool) const { return pool < 0 ? 1 : m_.pools[static_cast<std::size_t>(pool)].second; }
    std::uint32_t cells(const std::string& n, std::uint32_t count) {
        const int c = m_.layout.add(n, count);
        if (m_.layout.size() > kMostCells) refuse("model", "the state is too large", "model.size");
        return static_cast<std::uint32_t>(m_.layout[c].offset);
    }
    Unit unitOf(const Json& o, const std::string& where) const {
        if (!o.has("unit")) return {};
        return units_->parse(text(o, "unit", where));
    }

    Scope scope(const std::string& where, int pool, std::vector<Compute>* aggregates, bool random = false, bool state = true) {
        Scope s;
        s.units = units_.get();
        s.time = time_;
        s.where = where;
        s.pool = pool;
        s.random = random;
        s.state = state;
        s.find = [this](const std::string& n) -> const Symbol* {
            const auto it = symbols_.find(n);
            return it == symbols_.end() ? nullptr : &it->second;
        };
        s.poolSize = [this](const std::string& n) {
            for (const auto& [p, count] : m_.pools)
                if (p == n) return static_cast<int>(count);
            return -1;
        };
        if (aggregates)
            s.aggregate = [this, aggregates](const std::string& kind, Program inner) {
                Compute c;
                c.kind = kind == "sum" ? Compute::Kind::Sum : kind == "mean" ? Compute::Kind::Mean : kind == "least" ? Compute::Kind::Least : Compute::Kind::Most;
                c.count = sizeOf(inner.pool);
                c.at = m_.auxiliary++;
                const Symbol out{Symbol::Kind::Aux, c.at, -1, inner.unit};
                c.program = std::move(inner);
                aggregates->push_back(std::move(c));
                return out;
            };
        return s;
    }
    // A formula given as text or number, which must have the unit.
    Program formula(const Json& v, const Scope& s, const Unit& unit) const {
        Program p;
        if (v.isNum()) p.code = {{Op::Const, 0, v.num}}; // a bare number has the unit that is expected
        else if (v.isStr()) {
            p = compile(v.asStr(), s);
            if (p.truth) refuse(s.where, "needs a number, not a comparison", "model.formula");
            if (!p.anyUnit && p.unit != unit && !p.constant()) refuse(s.where, "has " + units_->print(p.unit) + " instead of " + units_->print(unit), "model.unit");
            if (p.constant() && !p.unit.none() && p.unit != unit) refuse(s.where, "has " + units_->print(p.unit) + " instead of " + units_->print(unit), "model.unit");
        } else refuse(s.where, "must be a number or a formula", "model.formula");
        if (p.pool >= 0 && p.pool != s.pool) refuse(s.where, "has one value for each entity, but its target has only one", "model.formula");
        return p;
    }

    void units() {
        std::vector<std::string> base{d_.has("time_unit") ? text(d_, "time_unit", "model") : "s"};
        for (const Json& u : list("units")) {
            if (!u.isStr()) refuse("units", "must be a list of texts");
            base.push_back(u.asStr());
        }
        for (const std::string& u : base) {
            bool good = !u.empty() && u.size() <= 24 && !(u[0] >= '0' && u[0] <= '9');
            for (char c : u) good = good && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_');
            if (!good) refuse("units", "'" + u.substr(0, 24) + "' is not a base unit", "model.unit");
        }
        if (std::set<std::string>(base.begin(), base.end()).size() != base.size()) refuse("units", "a unit is listed twice (the time unit counts too)", "model.unit");
        m_.unitNames = base;
        units_ = std::make_unique<Units>(base);
        time_ = units_->parse(base[0]);
    }
    void pools() {
        for (const auto& [n, o] : section("pools")) {
            onlyKeys(o, "pools." + n, {"count", "description"});
            name(n, "pools." + n);
            const std::uint64_t count = whole(o, "count", "pools." + n, 1, 1'000'000, 0);
            if (!count) refuse("pools." + n, "'count' is missing");
            m_.pools.emplace_back(n, static_cast<std::uint32_t>(count));
        }
    }
    void parameters() {
        for (const auto& [n, o] : section("parameters")) {
            const std::string where = "parameters." + n;
            onlyKeys(o, where, {"value", "unit", "safe", "description"});
            name(n, where);
            Parameter p{n, number(o, "value", where, -1e300, 1e300), o.has("safe"), 0.0};
            if (p.hasSafe) p.safe = number(o, "safe", where, -1e300, 1e300);
            symbols_[n] = {Symbol::Kind::Param, static_cast<std::uint32_t>(m_.parameters.size()), -1, unitOf(o, where)};
            m_.parameters.push_back(p);
        }
    }
    void declareStates() {
        for (const bool stock : {true, false})
            for (const auto& [n, o] : section(stock ? "stocks" : "variables")) {
                const std::string where = (stock ? "stocks." : "variables.") + n;
                if (stock) onlyKeys(o, where, {"pool", "unit", "initial", "debt", "description"});
                else onlyKeys(o, where, {"pool", "unit", "initial", "rate", "momentum", "description"});
                name(n, where);
                Stock q;
                q.name = n;
                q.pool = poolIndex(o, where);
                q.count = sizeOf(q.pool);
                q.unit = unitOf(o, where);
                q.stock = stock;
                q.debt = flag(o, "debt", where);
                q.momentum = flag(o, "momentum", where);
                if (!o.has("initial")) refuse(where, "'initial' is missing");
                q.initial = formula(o.at("initial"), scope(where + ".initial", q.pool, nullptr, true, false), q.unit);
                q.at = cells(n, q.count);
                symbols_[n] = {Symbol::Kind::State, q.at, q.pool, q.unit};
                index_[n] = static_cast<int>(m_.quantities.size());
                m_.quantities.push_back(std::move(q));
            }
        if (m_.quantities.empty()) refuse("model", "there is neither a stock nor a variable");
    }
    void shocks() {
        struct Field {
            const char* name;
            double power; // of the time unit
            bool value;   // carries the shock's own unit
            const char* otherwise;
        };
        struct Kind {
            const char* name;
            ShockKind kind;
            std::vector<Field> fields;
        };
        static const std::vector<Kind> kinds{
            {"gbm", ShockKind::Gbm, {{"initial", 0, true, nullptr}, {"drift", -1, false, "0"}, {"volatility", -0.5, false, nullptr}}},
            {"ornstein_uhlenbeck", ShockKind::OrnsteinUhlenbeck, {{"mean", 0, true, nullptr}, {"reversion", -1, false, nullptr}, {"volatility", -0.5, true, nullptr}}},
            {"poisson", ShockKind::Poisson, {{"rate", -1, false, nullptr}, {"size", 0, true, nullptr}, {"spread", 0, true, "0"}}},
            {"hawkes", ShockKind::Hawkes, {{"rate", -1, false, nullptr}, {"excitation", -1, false, nullptr}, {"decay", -1, false, nullptr}, {"size", 0, true, nullptr}, {"spread", 0, true, "0"}}},
            {"impulse", ShockKind::Impulse, {{"at", 0, false, nullptr}, {"length", 0, false, "1"}, {"size", 0, true, nullptr}, {"rest", 0, true, "0"}}}};
        for (const auto& [n, o] : section("shocks")) {
            const std::string where = "shocks." + n;
            if (!o.isObj()) refuse(where, "must be an object");
            const Kind* k = nullptr;
            for (const Kind& candidate : kinds)
                if (text(o, "kind", where) == candidate.name) k = &candidate;
            if (!k) refuse(where, "'kind' must be gbm, ornstein_uhlenbeck, poisson, hawkes or impulse");
            name(n, where);
            Shock s;
            s.name = n;
            s.kind = k->kind;
            s.pool = poolIndex(o, where);
            s.count = sizeOf(s.pool);
            s.unit = unitOf(o, where);
            s.stream = streamId("shock/" + n);
            std::set<std::string> known{"kind", "pool", "unit", "description"};
            for (const Field& f : k->fields) {
                known.insert(f.name);
                if (!o.has(f.name) && !f.otherwise) refuse(where, std::string("'") + f.name + "' is missing");
                Unit unit = time_.raised(f.power);
                if (f.value) unit = unit.times(s.unit);
                Json fallback;
                fallback.type = Json::Type::Str;
                fallback.str = f.otherwise ? f.otherwise : "";
                s.p[f.name] = formula(o.has(f.name) ? o.at(f.name) : fallback, scope(where + "." + f.name, s.pool, nullptr, false, false), unit);
            }
            for (const auto& [key, v] : o.obj)
                if (!known.count(key)) refuse(where, "unknown field '" + key.substr(0, 60) + "'");
            s.at = cells(n, s.count);
            if (s.kind == ShockKind::Hawkes) s.memory = cells(n + ".excess", s.count);
            symbols_[n] = {Symbol::Kind::State, s.at, s.pool, s.unit};
            m_.shocks.push_back(std::move(s));
        }
    }
    void formulas() {
        // Formulas may use one another. Each is compiled when it is first needed, so its needs come before it.
        const auto& all = section("formulas");
        std::map<std::string, int> state; // 1 while in progress, 2 when done
        for (const auto& [n, o] : all) {
            onlyKeys(o, "formulas." + n, {"pool", "unit", "is", "description"});
            name(n, "formulas." + n);
        }
        std::function<void(const std::string&)> visit = [&](const std::string& n) {
            const std::string where = "formulas." + n;
            if (state[n] == 2) return;
            if (state[n] == 1) refuse(where, "depends on itself", "model.cycle");
            if (++depth_ > 200) refuse(where, "the chain of formulas is too long", "model.cycle");
            state[n] = 1;
            const Json& o = all.at(n);
            Quantity q{n, poolIndex(o, where), 0, 1, unitOf(o, where)};
            q.count = sizeOf(q.pool);
            Scope s = scope(where, q.pool, &m_.computes);
            const auto plain = s.find;
            s.find = [&, plain](const std::string& other) {
                if (all.count(other)) visit(other);
                return plain(other);
            };
            if (!o.has("is")) refuse(where, "'is' is missing");
            Compute c;
            c.program = formula(o.at("is"), s, q.unit);
            q.at = c.at = m_.auxiliary;
            c.count = q.count;
            m_.auxiliary += q.count;
            if (m_.auxiliary > kMostCells) refuse("model", "the formulas need too much memory", "model.size");
            m_.computes.push_back(std::move(c));
            symbols_[n] = {Symbol::Kind::Aux, q.at, q.pool, q.unit};
            m_.formulas.push_back(q);
            state[n] = 2;
            --depth_;
        };
        for (const auto& [n, o] : all) visit(n);
    }
    // A flow or transfer: ends, pool, amount and yield.
    Flow flow(const Json& o, const std::string& where, const char* amount, int pool, std::vector<Compute>* aggregates, const Unit& perTime, bool random) {
        Flow f;
        f.name = where;
        Unit unit;
        bool known = false;
        for (const auto& [key, end] : {std::pair{"from", &f.from}, std::pair{"to", &f.to}}) {
            if (!o.has(key)) refuse(where, std::string("'") + key + "' is missing; use \"outside\" for a source or sink");
            const std::string& n = text(o, key, where);
            if (n == "outside") continue;
            const auto it = index_.find(n);
            if (it == index_.end() || !m_.quantities[static_cast<std::size_t>(it->second)].stock) refuse(where, "'" + n + "' is not a stock", "model.name");
            *end = it->second;
            const Stock& q = m_.quantities[static_cast<std::size_t>(it->second)];
            if (known && q.unit != unit) refuse(where, "its two stocks differ in unit", "model.unit");
            unit = q.unit;
            known = true;
            if (q.pool >= 0) {
                if (pool >= 0 && pool != q.pool) refuse(where, "its two ends belong to different pools");
                pool = q.pool;
            }
        }
        if (!known) refuse(where, "at least one end must be a stock");
        if (f.from == f.to) refuse(where, "goes from a stock to itself");
        f.count = sizeOf(pool);
        if (!o.has(amount)) refuse(where, std::string("'") + amount + "' is missing");
        f.rate = formula(o.at(amount), scope(where + "." + amount, pool, aggregates, random), unit.times(perTime, -1));
        f.whole = !o.has("yield");
        if (!f.whole) f.yield = formula(o.at("yield"), scope(where + ".yield", pool, aggregates, random), {});
        return f;
    }
    void rates() {
        for (const auto& [n, o] : section("flows")) {
            const std::string where = "flows." + n;
            onlyKeys(o, where, {"from", "to", "rate", "yield", "description"});
            m_.flows.push_back(flow(o, where, "rate", -1, &m_.computes, time_, false));
            for (int end : {m_.flows.back().from, m_.flows.back().to})
                if (end >= 0) m_.quantities[static_cast<std::size_t>(end)].moves = true;
        }
        for (Stock& q : m_.quantities) {
            if (q.stock) continue;
            const Json& o = section("variables").at(q.name);
            if (!o.has("rate")) continue;
            const std::string where = "variables." + q.name + ".rate";
            q.rate = formula(o.at("rate"), scope(where, q.pool, &m_.computes), q.unit.times(time_, -1));
            q.moves = true;
        }
    }
    void policies() {
        std::set<std::string> seen;
        for (const Json& o : list("policies")) {
            onlyKeys(o, "policies", {"name", "pool", "every", "offset", "when", "transfers", "set", "description"});
            Policy p;
            p.name = text(o, "name", "policies");
            const std::string where = "policies." + p.name.substr(0, 64);
            if (!seen.insert(p.name).second) refuse(where, "the name is used twice", "model.name");
            p.pool = poolIndex(o, where);
            p.count = sizeOf(p.pool);
            p.every = whole(o, "every", where, 1, kMostTicks, 1);
            p.offset = whole(o, "offset", where, 0, kMostTicks, 0);
            if (o.has("when")) {
                p.when = compile(text(o, "when", where), scope(where + ".when", p.pool, &p.before, true));
                if (!p.when.truth) refuse(where, "'when' must be a comparison", "model.formula");
                p.always = false;
            }
            const Json& moves = o.at("transfers");
            if (o.has("transfers") && !moves.isArr()) refuse(where, "'transfers' must be a list");
            for (std::size_t i = 0; i < moves.size(); ++i) {
                const std::string place = where + ".transfers[" + std::to_string(i) + "]";
                onlyKeys(moves[i], place, {"from", "to", "amount", "yield", "description"});
                p.transfers.push_back(flow(moves[i], place, "amount", p.pool, &p.before, {}, true));
                if (p.transfers.back().count != p.count) refuse(place, "a stock of a pool needs a policy of that pool");
            }
            if (o.has("set") && !o.at("set").isObj()) refuse(where, "'set' must be an object");
            for (const auto& [n, v] : o.at("set").obj) {
                const auto it = index_.find(n);
                if (it == index_.end() || m_.quantities[static_cast<std::size_t>(it->second)].stock) refuse(where, "'" + n + "' is not a variable; a stock changes only by transfers", "model.name");
                const Stock& q = m_.quantities[static_cast<std::size_t>(it->second)];
                if (q.pool >= 0 && q.pool != p.pool) refuse(where, "'" + n + "' belongs to another pool");
                p.set.emplace_back(it->second, formula(v, [&] {
                                       Scope s = scope(where + ".set." + n, p.pool, &p.before, true);
                                       return s;
                                   }(), q.unit));
            }
            if (p.transfers.empty() && p.set.empty()) refuse(where, "does nothing");
            m_.policies.push_back(std::move(p));
        }
    }
    void ledgers() {
        std::set<int> covered;
        for (const auto& [n, o] : section("ledgers")) {
            const std::string where = "ledgers." + n;
            onlyKeys(o, where, {"stocks", "tolerance", "description"});
            name(n, where);
            Ledger l;
            l.name = n;
            if (!o.at("stocks").isArr() || !o.at("stocks").size()) refuse(where, "'stocks' must be a list of stocks");
            for (const Json& s : o.at("stocks").arr) {
                const auto it = index_.find(s.asStr());
                if (it == index_.end() || !m_.quantities[static_cast<std::size_t>(it->second)].stock) refuse(where, "'" + s.asStr() + "' is not a stock", "model.name");
                if (m_.quantities[static_cast<std::size_t>(it->second)].unit != m_.quantities[static_cast<std::size_t>(l.stocks.empty() ? it->second : l.stocks[0])].unit) refuse(where, "its stocks differ in unit", "model.unit");
                for (int other : l.stocks)
                    if (other == it->second) refuse(where, "'" + s.asStr() + "' is listed twice");
                l.stocks.push_back(it->second);
                covered.insert(it->second);
            }
            if (o.has("tolerance")) l.tolerance = number(o, "tolerance", where, 1e-15, 1);
            l.start = cells(n + ".start", 1);
            l.in = cells(n + ".in", 1);
            l.out = cells(n + ".out", 1);
            m_.ledgers.push_back(std::move(l));
        }
        for (std::size_t i = 0; i < m_.quantities.size(); ++i)
            if (m_.quantities[i].stock && !covered.count(static_cast<int>(i))) m_.notes.push_back("the stock '" + m_.quantities[i].name + "' is in no ledger, so nobody checks that it is conserved");
    }
    void invariants() {
        std::set<std::string> seen;
        for (const Json& o : list("invariants")) {
            onlyKeys(o, "invariants", {"name", "value", "min", "max", "unit", "from", "description"});
            Invariant v;
            v.name = text(o, "name", "invariants");
            const std::string where = "invariants." + v.name.substr(0, 64);
            if (!seen.insert(v.name).second) refuse(where, "the name is used twice", "model.name");
            v.value = compile(text(o, "value", where), scope(where, -1, &m_.afterwards));
            if (v.value.truth) refuse(where, "'value' must be a number; give the limit as min or max", "model.formula");
            if (o.has("min") == o.has("max")) refuse(where, "needs either 'min' or 'max'");
            v.atLeast = o.has("min");
            v.limit = formula(o.at(v.atLeast ? "min" : "max"), scope(where + (v.atLeast ? ".min" : ".max"), -1, nullptr, false, false), v.value.unit);
            v.from = whole(o, "from", where, 0, kMostTicks, 0);
            m_.invariants.push_back(std::move(v));
        }
    }

    const Json& d_;
    Model m_;
    std::unique_ptr<Units> units_;
    Unit time_;
    std::set<std::string> names_;
    std::map<std::string, Symbol> symbols_;
    std::map<std::string, int> index_;
    int depth_ = 0;
};

} // namespace

int Model::parameter(const std::string& n) const {
    for (std::size_t i = 0; i < parameters.size(); ++i)
        if (parameters[i].name == n) return static_cast<int>(i);
    return -1;
}
int Model::shock(const std::string& n) const {
    for (std::size_t i = 0; i < shocks.size(); ++i)
        if (shocks[i].name == n) return static_cast<int>(i);
    return -1;
}

std::shared_ptr<const Model> parseModel(const std::string& json) {
    if (json.size() > (4u << 20)) throw Error("model.size", "a model has at most 4 MiB");
    Json doc;
    if (!IKore::charta_internal::parseJson(json, doc)) throw Error("model.invalid", "not JSON");
    return Builder(doc).build();
}

} // namespace chora::dynamics
