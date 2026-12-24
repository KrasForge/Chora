#include "chora/dynamics/expr.h"

#include "chora/core/error.h"
#include "chora/core/math.h"

#include <cctype>
#include <cmath>
#include <cstdlib>

namespace chora::dynamics {

// --- Units ----------------------------------------------------------------------------------------
Unit Unit::times(const Unit& o, int sign) const {
    Unit out = *this;
    for (std::size_t i = 0; i < 8; ++i) out.power[i] += sign * o.power[i];
    return out;
}
Unit Unit::raised(double exponent) const {
    Unit out;
    for (std::size_t i = 0; i < 8; ++i) {
        const double p = power[i] * exponent;
        if (p != std::floor(p) || std::fabs(p) > 400) throw Error("model.unit", "a unit cannot be raised to that power");
        out.power[i] = static_cast<int>(p);
    }
    return out;
}

Units::Units(std::vector<std::string> base) : base_(std::move(base)) {
    if (base_.size() > 8) throw Error("model.unit", "a model has at most eight base units, time included");
}

Unit Units::parse(const std::string& text) const {
    Unit out;
    std::size_t i = 0;
    int sign = 1;
    const auto bad = [&](const std::string& why) { return Error("model.unit", "'" + text + "': " + why); };
    const auto skip = [&] {
        while (i < text.size() && text[i] == ' ') ++i;
    };
    skip();
    if (i == text.size()) return out;
    for (;;) {
        skip();
        const std::size_t start = i;
        while (i < text.size() && (std::isalnum(static_cast<unsigned char>(text[i])) || text[i] == '_')) ++i;
        const std::string name = text.substr(start, i - start);
        if (name.empty()) throw bad("a unit is a product such as usd/eth or 1/s");
        double power = 1;
        if (i < text.size() && text[i] == '^') {
            const char* from = text.c_str() + i + 1;
            char* end = nullptr;
            power = std::strtod(from, &end);
            if (end == from || !std::isfinite(power)) throw bad("a power must be a number");
            i = static_cast<std::size_t>(end - text.c_str());
        }
        if (name != "1") {
            std::size_t k = 0;
            while (k < base_.size() && base_[k] != name) ++k;
            if (k == base_.size()) throw bad("'" + name + "' is not one of the model's units");
            Unit u;
            u.power[k] = 4;
            out = out.times(u.raised(power), sign);
        }
        skip();
        if (i == text.size()) return out;
        if (text[i] != '*' && text[i] != '/') throw bad("expected * or /");
        sign = text[i++] == '/' ? -1 : 1;
    }
}

std::string Units::print(const Unit& unit) const {
    std::string out;
    for (std::size_t i = 0; i < base_.size(); ++i) {
        const int p = unit.power[i];
        if (!p) continue;
        out += (out.empty() ? "" : "*") + base_[i];
        if (p == 4) continue;
        out += "^" + std::to_string(p / 4);
        if (p % 4) out = out.substr(0, out.size() - std::to_string(p / 4).size()) + std::to_string(p) + "/4";
    }
    return out.empty() ? "no unit" : out;
}

// --- Primitives -----------------------------------------------------------------------------------
double ammOut(double in, double reserveIn, double reserveOut, double fee) {
    const double kept = in * (1.0 - fee);
    return reserveOut * kept / (reserveIn + kept);
}
double dutchPrice(double start, double floor, double elapsed, double duration) {
    const double share = elapsed <= 0.0 ? 0.0 : elapsed >= duration ? 1.0 : elapsed / duration;
    return start - (start - floor) * share;
}

// --- Parser ---------------------------------------------------------------------------------------
namespace {

struct Function {
    const char* name;
    Op op;
    int arguments;
};
constexpr Function kFunctions[] = {{"abs", Op::Abs, 1}, {"floor", Op::Floor, 1}, {"sqrt", Op::Sqrt, 1}, {"exp", Op::Exp, 1}, {"log", Op::Log, 1}, {"sin", Op::Sin, 1}, {"cos", Op::Cos, 1},
                                   {"tanh", Op::Tanh, 1}, {"logit", Op::Logit, 1}, {"min", Op::Min, 2}, {"max", Op::Max, 2}, {"clamp", Op::Clamp, 3}, {"if", Op::If, 3},
                                   {"amm_out", Op::AmmOut, 4}, {"health", Op::Health, 4}, {"dutch_price", Op::DutchPrice, 4}, {"backoff", Op::Backoff, 3}, {"uniform", Op::Uniform, 0}, {"normal", Op::Normal, 0}};

class Parser {
public:
    Parser(const std::string& text, const Scope& scope) : s_(text), scope_(scope) {}
    Program parse() {
        if (s_.size() > 4096) throw bad("the formula is longer than 4096 characters");
        Program p = any();
        skip();
        if (i_ != s_.size()) throw bad("unexpected '" + s_.substr(i_, 12) + "'");
        return p;
    }

private:
    Error bad(const std::string& why, const char* code = "model.formula") const { return Error(code, scope_.where + ": " + why + " in '" + s_.substr(0, 120) + "'"); }
    void skip() {
        while (i_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[i_]))) ++i_;
    }
    bool take(const char* token) {
        skip();
        const std::size_t n = std::char_traits<char>::length(token);
        if (s_.compare(i_, n, token) != 0) return false;
        if (std::isalpha(static_cast<unsigned char>(token[0])) && i_ + n < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[i_ + n])) || s_[i_ + n] == '_')) return false;
        i_ += n;
        return true;
    }
    void expect(const char* token) {
        if (!take(token)) throw bad(std::string("expected '") + token + "'");
    }

    // Joins two operands into one program and settles pool and unit.
    int poolOf(const Program& a, const Program& b) const {
        if (a.pool >= 0 && b.pool >= 0 && a.pool != b.pool) throw bad("two different pools are mixed");
        return a.pool >= 0 ? a.pool : b.pool;
    }
    Unit same(const Program& a, const Program& b) const {
        if (a.truth || b.truth) throw bad("a yes or no is used as a number");
        if (!a.anyUnit && !b.anyUnit && a.unit != b.unit) throw bad("units differ, " + scope_.units->print(a.unit) + " and " + scope_.units->print(b.unit), "model.unit");
        return a.anyUnit ? b.unit : a.unit;
    }
    void plain(const Program& a) const {
        if (a.truth) throw bad("a yes or no is used as a number");
        if (!a.anyUnit && !a.unit.none()) throw bad("needs a number without a unit, got " + scope_.units->print(a.unit), "model.unit");
    }
    static Program join(std::vector<Program> parts, Op op, int pool, Unit unit) {
        Program out;
        out.pool = pool;
        out.unit = unit;
        bool constant = op != Op::Uniform && op != Op::Normal;
        for (Program& p : parts) {
            constant = constant && p.constant();
            out.code.insert(out.code.end(), p.code.begin(), p.code.end());
        }
        out.code.push_back({op});
        if (constant && !parts.empty()) out.code = {{Op::Const, 0, evaluate(out, {}, 0)}};
        return out;
    }
    Program two(Program a, Program b, Op op, Unit unit, bool truth = false) {
        const int pool = poolOf(a, b);
        const bool any = a.anyUnit && b.anyUnit && !truth;
        Program out = join({std::move(a), std::move(b)}, op, pool, unit);
        out.truth = truth;
        out.anyUnit = any;
        return out;
    }
    void truths(const Program& a, const Program& b) const {
        if (!a.truth || !b.truth) throw bad("and, or and not need a comparison on each side");
    }

    struct Deeper {
        Parser& p;
        explicit Deeper(Parser& parser) : p(parser) {
            if (++p.depth_ > 60) throw p.bad("nested too deeply");
        }
        ~Deeper() { --p.depth_; }
    };
    Program any() {
        const Deeper d(*this);
        Program a = both();
        while (take("or")) {
            Program b = both();
            truths(a, b);
            a = two(std::move(a), std::move(b), Op::Or, {}, true);
        }
        return a;
    }
    Program both() {
        Program a = negated();
        while (take("and")) {
            Program b = negated();
            truths(a, b);
            a = two(std::move(a), std::move(b), Op::And, {}, true);
        }
        return a;
    }
    Program negated() {
        const Deeper d(*this);
        if (!take("not")) return compared();
        Program a = negated();
        truths(a, a);
        const int pool = a.pool;
        a = join({std::move(a)}, Op::Not, pool, {});
        a.truth = true;
        return a;
    }
    Program compared() {
        Program a = sum();
        for (const auto& [token, op] : {std::pair{"<=", Op::Le}, {">=", Op::Ge}, {"==", Op::Eq}, {"!=", Op::Ne}, {"<", Op::Lt}, {">", Op::Gt}})
            if (take(token)) {
                Program b = sum();
                same(a, b);
                return two(std::move(a), std::move(b), op, {}, true);
            }
        return a;
    }
    Program sum() {
        Program a = product();
        for (;;) {
            const Op op = take("+") ? Op::Add : take("-") ? Op::Sub : Op::Const;
            if (op == Op::Const) return a;
            Program b = product();
            const Unit u = same(a, b);
            a = two(std::move(a), std::move(b), op, u);
        }
    }
    Program product() {
        Program a = sign();
        for (;;) {
            const Op op = take("*") ? Op::Mul : take("/") ? Op::Div : Op::Const;
            if (op == Op::Const) return a;
            Program b = sign();
            if (a.truth || b.truth) throw bad("a yes or no is used as a number");
            const Unit u = a.unit.times(b.unit, op == Op::Mul ? 1 : -1);
            a = two(std::move(a), std::move(b), op, u);
        }
    }
    Program sign() {
        const Deeper d(*this);
        if (!take("-")) return power();
        Program a = sign();
        if (a.truth) throw bad("a yes or no is used as a number");
        const bool zero = a.anyUnit;
        const int pool = a.pool;
        const Unit u = a.unit;
        a = join({std::move(a)}, Op::Neg, pool, u);
        a.anyUnit = zero;
        return a;
    }
    Program power() {
        Program a = atom();
        if (!take("^")) return a;
        Program b = sign();
        plain(b);
        if (a.truth) throw bad("a yes or no is used as a number");
        Unit u;
        if (!a.unit.none()) {
            if (!b.constant()) throw bad("a quantity with a unit needs a fixed power", "model.unit");
            u = a.unit.raised(b.code[0].value);
        }
        return two(std::move(a), std::move(b), Op::Pow, u);
    }
    Program number() {
        const char* from = s_.c_str() + i_;
        char* end = nullptr;
        const double v = std::strtod(from, &end);
        // strtod also takes hexadecimal numbers and "inf"; a formula has neither.
        for (const char* p = from; p < end; ++p)
            if (!std::isdigit(static_cast<unsigned char>(*p)) && *p != '.' && *p != 'e' && *p != 'E' && *p != '+' && *p != '-') throw bad("not a decimal number");
        if (!std::isfinite(v)) throw bad("a number is too large");
        i_ = static_cast<std::size_t>(end - s_.c_str());
        Program out;
        out.code = {{Op::Const, 0, v}};
        out.anyUnit = v == 0.0;
        if (take("[")) { // a number with a unit: 5[usd]
            const std::size_t close = s_.find(']', i_);
            if (close == std::string::npos) throw bad("expected ']'");
            out.unit = scope_.units->parse(s_.substr(i_, close - i_));
            i_ = close + 1;
        }
        return out;
    }
    static Program load(Op op, std::uint32_t at, int pool, Unit unit) {
        Program out;
        out.code = {{op, at}};
        out.pool = pool;
        out.unit = unit;
        return out;
    }
    Program atom() {
        skip();
        if (i_ >= s_.size()) throw bad("the formula ends early");
        if (take("(")) {
            Program a = any();
            expect(")");
            return a;
        }
        if (std::isdigit(static_cast<unsigned char>(s_[i_])) || s_[i_] == '.') {
            if (s_[i_] == '.' && (i_ + 1 >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[i_ + 1])))) throw bad("not a number");
            return number();
        }
        const std::size_t start = i_;
        while (i_ < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[i_])) || s_[i_] == '_')) ++i_;
        const std::string name = s_.substr(start, i_ - start);
        if (name.empty()) throw bad("unexpected '" + s_.substr(i_, 1) + "'");
        if (take("(")) return call(name);
        if (name == "pi") {
            Program out;
            out.code = {{Op::Const, 0, math::kPi}};
            return out;
        }
        if (name == "i") {
            if (scope_.pool < 0) throw bad("i exists only inside a pool");
            return load(Op::Index, 0, scope_.pool, {});
        }
        if (name == "dt") return load(Op::Step, 0, -1, scope_.time);
        if (name == "time" || name == "tick") {
            if (!scope_.state) throw bad("'" + name + "' cannot be used here");
            return name == "time" ? load(Op::Time, 0, -1, scope_.time) : load(Op::Tick, 0, -1, {});
        }
        const Symbol* v = scope_.find(name);
        if (!v) throw bad("unknown name '" + name + "'", "model.name");
        if (v->kind == Symbol::Kind::Param) return load(Op::Param, v->at, -1, v->unit);
        if (!scope_.state) throw bad("only parameters can be used here, not '" + name + "'");
        if (v->pool >= 0 && scope_.pool != v->pool && !inside_) throw bad("'" + name + "' has one value for each entity; use sum(), mean(), least() or most()");
        const bool state = v->kind == Symbol::Kind::State;
        return load(v->pool < 0 ? (state ? Op::State : Op::Aux) : (state ? Op::StateAt : Op::AuxAt), v->at, v->pool, v->unit);
    }
    Program aggregate(const std::string& name) {
        if (!scope_.aggregate) throw bad(name + "() cannot be used here");
        if (inside_) throw bad(name + "() inside another one");
        inside_ = true;
        Program inner = any();
        inside_ = false;
        expect(")");
        if (inner.pool < 0) throw bad(name + "() needs something that differs by entity");
        if (inner.truth) { // sum(a > b) counts
            inner.truth = false;
            inner.unit = {};
        }
        const Symbol out = scope_.aggregate(name, std::move(inner));
        return load(Op::Aux, out.at, -1, out.unit);
    }
    Program call(const std::string& name) {
        if (name == "sum" || name == "mean" || name == "least" || name == "most") return aggregate(name);
        if (name == "count") {
            skip();
            const std::size_t start = i_;
            while (i_ < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[i_])) || s_[i_] == '_')) ++i_;
            const std::string pool = s_.substr(start, i_ - start);
            expect(")");
            const int n = scope_.poolSize ? scope_.poolSize(pool) : -1;
            if (n < 0) throw bad("unknown pool '" + pool + "'", "model.name");
            Program out;
            out.code = {{Op::Const, 0, static_cast<double>(n)}};
            return out;
        }
        const Function* f = nullptr;
        for (const Function& k : kFunctions)
            if (name == k.name) f = &k;
        if (!f) throw bad("unknown function '" + name + "'", "model.name");
        std::vector<Program> a;
        for (int k = 0; k < f->arguments; ++k) {
            if (k) expect(",");
            a.push_back(any());
        }
        expect(")");
        int pool = -1;
        for (const Program& p : a) {
            Program q;
            q.pool = pool;
            pool = poolOf(q, p);
        }
        Unit unit;
        bool anyUnit = false;
        switch (f->op) {
        case Op::Uniform:
        case Op::Normal: {
            if (!scope_.random) throw bad(name + "() is allowed only in policies and starting values; use a shock for noise");
            Program out = load(f->op, 0, scope_.pool, {});
            out.code[0].stream = streamId(scope_.where + "#" + std::to_string(draws_++));
            return out;
        }
        case Op::Abs:
        case Op::Floor:
            if (a[0].truth) throw bad("a yes or no is used as a number");
            unit = a[0].unit;
            break;
        case Op::Sqrt:
            if (a[0].truth) throw bad("a yes or no is used as a number");
            unit = a[0].unit.raised(0.5);
            break;
        case Op::Min:
        case Op::Max:
            unit = same(a[0], a[1]);
            anyUnit = a[0].anyUnit && a[1].anyUnit;
            break;
        case Op::Clamp: {
            Program v;
            v.unit = same(a[0], a[1]);
            v.anyUnit = a[0].anyUnit && a[1].anyUnit;
            unit = same(v, a[2]);
            break;
        }
        case Op::If:
            if (!a[0].truth) throw bad("the first argument of if() must be a comparison");
            unit = same(a[1], a[2]);
            anyUnit = a[1].anyUnit && a[2].anyUnit;
            break;
        case Op::AmmOut: // (amount in, reserve in, reserve out, fee)
            same(a[0], a[1]);
            plain(a[3]);
            unit = a[2].unit;
            break;
        case Op::Health: // (collateral, price, liquidation threshold, debt)
            plain(a[2]);
            if (!a[0].anyUnit && !a[1].anyUnit && !a[3].anyUnit && a[0].unit.times(a[1].unit) != a[3].unit) throw bad("collateral times price and debt differ in unit", "model.unit");
            break;
        case Op::DutchPrice: // (start, floor, elapsed, duration)
            unit = same(a[0], a[1]);
            same(a[2], a[3]);
            break;
        case Op::Backoff: // (attempt, base delay, longest delay)
            plain(a[0]);
            unit = same(a[1], a[2]);
            break;
        default: plain(a[0]);
        }
        Program out = join(std::move(a), f->op, pool, unit);
        out.anyUnit = anyUnit;
        return out;
    }

    const std::string& s_;
    const Scope& scope_;
    std::size_t i_ = 0;
    int depth_ = 0, draws_ = 0;
    bool inside_ = false;
};

int stackOf(const Program& p) {
    int depth = 0, most = 0;
    for (const Instruction& x : p.code) {
        int takes = 0;
        if (x.op >= Op::Add) takes = 1;
        if (x.op == Op::Add || x.op == Op::Sub || x.op == Op::Mul || x.op == Op::Div || (x.op >= Op::Pow && x.op <= Op::Or)) takes = 2;
        if (x.op == Op::If || x.op == Op::Clamp || x.op == Op::Backoff) takes = 3;
        if (x.op == Op::AmmOut || x.op == Op::Health || x.op == Op::DutchPrice) takes = 4;
        depth += 1 - takes;
        most = depth > most ? depth : most;
    }
    return most;
}

constexpr int kStack = 64;

} // namespace

Program compile(const std::string& text, const Scope& scope) {
    Program p = Parser(text, scope).parse();
    if (stackOf(p) > kStack) throw Error("model.formula", scope.where + ": the formula needs too many intermediate values");
    return p;
}

double evaluate(const Program& program, const Context& c, std::uint32_t entity) {
    double stack[kStack + 1];
    double* top = stack; // points at the last value; the first cell stays unused
    for (const Instruction& x : program.code) {
        switch (x.op) {
        case Op::Const: *++top = x.value; break;
        case Op::State: *++top = c.state[x.at]; break;
        case Op::StateAt: *++top = c.state[x.at + entity]; break;
        case Op::Aux: *++top = c.aux[x.at]; break;
        case Op::AuxAt: *++top = c.aux[x.at + entity]; break;
        case Op::Param: *++top = c.param[x.at]; break;
        case Op::Time: *++top = c.time; break;
        case Op::Tick: *++top = static_cast<double>(c.tick); break;
        case Op::Step: *++top = c.dt; break;
        case Op::Index: *++top = entity; break;
        case Op::Uniform: *++top = Rng(c.seed, x.stream, entity, c.tick).uniform(); break;
        case Op::Normal: *++top = Rng(c.seed, x.stream, entity, c.tick).normal(); break;
        case Op::Add: --top; top[0] += top[1]; break;
        case Op::Sub: --top; top[0] -= top[1]; break;
        case Op::Mul: --top; top[0] *= top[1]; break;
        case Op::Div: --top; top[0] /= top[1]; break;
        case Op::Neg: top[0] = -top[0]; break;
        case Op::Pow: --top; top[0] = math::pow(top[0], top[1]); break;
        // A NaN on either side must come through, so that it is trapped and not hidden.
        case Op::Min: --top; top[0] = top[1] < top[0] || top[1] != top[1] ? top[1] : top[0]; break;
        case Op::Max: --top; top[0] = top[1] > top[0] || top[1] != top[1] ? top[1] : top[0]; break;
        case Op::Lt: --top; top[0] = top[0] < top[1]; break;
        case Op::Le: --top; top[0] = top[0] <= top[1]; break;
        case Op::Gt: --top; top[0] = top[0] > top[1]; break;
        case Op::Ge: --top; top[0] = top[0] >= top[1]; break;
        case Op::Eq: --top; top[0] = top[0] == top[1]; break;
        case Op::Ne: --top; top[0] = top[0] != top[1]; break;
        case Op::And: --top; top[0] = top[0] != 0.0 && top[1] != 0.0; break;
        case Op::Or: --top; top[0] = top[0] != 0.0 || top[1] != 0.0; break;
        case Op::Not: top[0] = top[0] == 0.0; break;
        case Op::If: top -= 2; top[0] = top[0] != 0.0 ? top[1] : top[2]; break;
        case Op::Abs: top[0] = std::fabs(top[0]); break;
        case Op::Floor: top[0] = std::floor(top[0]); break;
        case Op::Sqrt: top[0] = std::sqrt(top[0]); break;
        case Op::Exp: top[0] = math::exp(top[0]); break;
        case Op::Log: top[0] = math::log(top[0]); break;
        case Op::Sin: top[0] = math::sin(top[0]); break;
        case Op::Cos: top[0] = math::cos(top[0]); break;
        case Op::Tanh: top[0] = math::tanh(top[0]); break;
        case Op::Logit: top[0] = 1.0 / (1.0 + math::exp(-top[0])); break;
        case Op::Clamp: top -= 2; top[0] = top[0] < top[1] ? top[1] : top[0] > top[2] ? top[2] : top[0]; break;
        case Op::AmmOut: top -= 3; top[0] = ammOut(top[0], top[1], top[2], top[3]); break;
        case Op::Health: top -= 3; top[0] = top[3] > 0.0 ? top[0] * top[1] * top[2] / top[3] : 1e9; break;
        case Op::DutchPrice: top -= 3; top[0] = dutchPrice(top[0], top[1], top[2], top[3]); break;
        case Op::Backoff: {
            top -= 2;
            const double wait = top[1] * math::pow(2.0, top[0] > 60.0 ? 60.0 : top[0]);
            top[0] = wait < top[2] ? wait : top[2];
            break;
        }
        }
    }
    return top[0];
}

} // namespace chora::dynamics
