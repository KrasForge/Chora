#include "chora/core/vm.h"
#include "chora/core/math.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <limits>

namespace chora::core {

std::uint32_t SymbolTable::intern(std::string_view name) {
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (names[i] == name) return static_cast<std::uint32_t>(i);
    }
    names.emplace_back(name);
    return static_cast<std::uint32_t>(names.size() - 1);
}

int SymbolTable::find(std::string_view name) const {
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (names[i] == name) return static_cast<int>(i);
    }
    return -1;
}

namespace {

enum class TokKind {
    Eof, Number, Ident, LParen, RParen, Comma, Question, Colon,
    Plus, Minus, Star, Slash, Percent, Caret,
    Eq, Ne, Lt, Le, Gt, Ge, And, Or, Bang,
};

struct Token {
    TokKind kind = TokKind::Eof;
    std::string_view text;
};

class Lexer {
public:
    explicit Lexer(std::string_view src) : src_(src) {}

    Token next() {
        skip_ws();
        if (pos_ >= src_.size()) return {TokKind::Eof, {}};
        const std::size_t start = pos_;
        const char c = src_[pos_];

        if ((c >= '0' && c <= '9') || (c == '.' && pos_ + 1 < src_.size() && src_[pos_ + 1] >= '0' && src_[pos_ + 1] <= '9')) {
            bool saw_dot = (c == '.');
            ++pos_;
            while (pos_ < src_.size()) {
                char ch = src_[pos_];
                if ((ch >= '0' && ch <= '9') || ch == '_') {
                    ++pos_;
                } else if (ch == '.' && !saw_dot) {
                    saw_dot = true;
                    ++pos_;
                } else if (ch == 'e' || ch == 'E') {
                    ++pos_;
                    if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) ++pos_;
                } else {
                    break;
                }
            }
            return {TokKind::Number, src_.substr(start, pos_ - start)};
        }

        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
            ++pos_;
            while (pos_ < src_.size()) {
                char ch = src_[pos_];
                if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                    (ch >= '0' && ch <= '9') || ch == '_' || ch == '.') {
                    ++pos_;
                } else {
                    break;
                }
            }
            std::string_view word = src_.substr(start, pos_ - start);
            if (word == "and") return {TokKind::And, word};
            if (word == "or") return {TokKind::Or, word};
            if (word == "not") return {TokKind::Bang, word};
            return {TokKind::Ident, word};
        }

        auto two = [&](char next_ch, TokKind k2, TokKind k1) -> Token {
            ++pos_;
            if (pos_ < src_.size() && src_[pos_] == next_ch) {
                ++pos_;
                return {k2, src_.substr(start, 2)};
            }
            return {k1, src_.substr(start, 1)};
        };

        switch (c) {
        case '(': ++pos_; return {TokKind::LParen, src_.substr(start, 1)};
        case ')': ++pos_; return {TokKind::RParen, src_.substr(start, 1)};
        case ',': ++pos_; return {TokKind::Comma, src_.substr(start, 1)};
        case '?': ++pos_; return {TokKind::Question, src_.substr(start, 1)};
        case ':': ++pos_; return {TokKind::Colon, src_.substr(start, 1)};
        case '+': ++pos_; return {TokKind::Plus, src_.substr(start, 1)};
        case '-': ++pos_; return {TokKind::Minus, src_.substr(start, 1)};
        case '*': ++pos_; return {TokKind::Star, src_.substr(start, 1)};
        case '/': ++pos_; return {TokKind::Slash, src_.substr(start, 1)};
        case '%': ++pos_; return {TokKind::Percent, src_.substr(start, 1)};
        case '^': ++pos_; return {TokKind::Caret, src_.substr(start, 1)};
        case '=': return two('=', TokKind::Eq, TokKind::Eq);
        case '!': return two('=', TokKind::Ne, TokKind::Bang);
        case '<': return two('=', TokKind::Le, TokKind::Lt);
        case '>': return two('=', TokKind::Ge, TokKind::Gt);
        case '&':
            ++pos_;
            if (pos_ < src_.size() && src_[pos_] == '&') { ++pos_; return {TokKind::And, src_.substr(start, 2)}; }
            throw Error("vm.lex", "unexpected '&' (use '&&')");
        case '|':
            ++pos_;
            if (pos_ < src_.size() && src_[pos_] == '|') { ++pos_; return {TokKind::Or, src_.substr(start, 2)}; }
            throw Error("vm.lex", "unexpected '|' (use '||')");
        default:
            throw Error("vm.lex", std::string("unexpected character: ") + c);
        }
    }

private:
    void skip_ws() {
        while (pos_ < src_.size()) {
            char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++pos_;
            else break;
        }
    }

    std::string_view src_;
    std::size_t pos_ = 0;
};

class Compiler {
public:
    Compiler(std::string_view expr, const SymbolTable& symbols, NumericDomain domain)
        : lexer_(expr), symbols_(symbols) {
        prog_.domain = domain;
        advance();
    }

    BytecodeProgram compile() {
        parse_ternary();
        if (tok_.kind != TokKind::Eof) {
            throw Error("vm.parse", "unexpected trailing token: " + std::string(tok_.text));
        }
        if (prog_.max_stack > 64) {
            throw Error("vm.stack", "expression exceeds 64-entry VM stack");
        }
        return std::move(prog_);
    }

private:
    void advance() { tok_ = lexer_.next(); }

    void emit(OpCode op, std::uint32_t operand, int stack_delta) {
        prog_.code.push_back({op, operand});
        stack_depth_ += stack_delta;
        if (stack_depth_ < 0) throw Error("vm.compile", "internal stack underflow");
        if (static_cast<std::uint32_t>(stack_depth_) > prog_.max_stack) {
            prog_.max_stack = static_cast<std::uint32_t>(stack_depth_);
        }
    }

    std::uint32_t add_const_token(std::string_view raw) {
        std::string clean;
        clean.reserve(raw.size());
        for (char c : raw) if (c != '_') clean.push_back(c);

        if (prog_.domain == NumericDomain::FixedU256) {
            const std::uint32_t idx = static_cast<std::uint32_t>(prog_.const_u256.size());
            prog_.const_u256.push_back(U256::from_dec(clean));
            return idx;
        }
        if (prog_.domain == NumericDomain::FixedI128) {
            const std::uint32_t idx = static_cast<std::uint32_t>(prog_.const_i128.size());
            prog_.const_i128.push_back(I128::from_dec(clean));
            return idx;
        }
        char* end = nullptr;
        const double val = std::strtod(clean.c_str(), &end);
        if (end == clean.c_str()) throw Error("vm.parse", "invalid number: " + clean);
        if (prog_.domain == NumericDomain::IntervalF64) {
            const std::uint32_t idx = static_cast<std::uint32_t>(prog_.const_iv.size());
            prog_.const_iv.emplace_back(val, val);
            return idx;
        }
        const std::uint32_t idx = static_cast<std::uint32_t>(prog_.const_f64.size());
        prog_.const_f64.push_back(val);
        return idx;
    }

    void parse_ternary() {
        parse_or();
        if (tok_.kind == TokKind::Question) {
            advance();
            parse_ternary();
            if (tok_.kind != TokKind::Colon) throw Error("vm.parse", "expected ':' in ternary expression");
            advance();
            parse_ternary();
            emit(OpCode::Select, 0, -2);
        }
    }

    void parse_or() {
        parse_and();
        while (tok_.kind == TokKind::Or) {
            advance();
            parse_and();
            emit(OpCode::Or, 0, -1);
        }
    }

    void parse_and() {
        parse_equality();
        while (tok_.kind == TokKind::And) {
            advance();
            parse_equality();
            emit(OpCode::And, 0, -1);
        }
    }

    void parse_equality() {
        parse_relational();
        while (tok_.kind == TokKind::Eq || tok_.kind == TokKind::Ne) {
            const OpCode op = tok_.kind == TokKind::Eq ? OpCode::Eq : OpCode::Ne;
            advance();
            parse_relational();
            emit(op, 0, -1);
        }
    }

    void parse_relational() {
        parse_additive();
        while (tok_.kind == TokKind::Lt || tok_.kind == TokKind::Le ||
               tok_.kind == TokKind::Gt || tok_.kind == TokKind::Ge) {
            OpCode op = OpCode::Lt;
            if (tok_.kind == TokKind::Le) op = OpCode::Le;
            else if (tok_.kind == TokKind::Gt) op = OpCode::Gt;
            else if (tok_.kind == TokKind::Ge) op = OpCode::Ge;
            advance();
            parse_additive();
            emit(op, 0, -1);
        }
    }

    void parse_additive() {
        parse_multiplicative();
        while (tok_.kind == TokKind::Plus || tok_.kind == TokKind::Minus) {
            const OpCode op = tok_.kind == TokKind::Plus ? OpCode::Add : OpCode::Sub;
            advance();
            parse_multiplicative();
            emit(op, 0, -1);
        }
    }

    void parse_multiplicative() {
        parse_power();
        while (tok_.kind == TokKind::Star || tok_.kind == TokKind::Slash || tok_.kind == TokKind::Percent) {
            OpCode op = OpCode::Mul;
            if (tok_.kind == TokKind::Slash) op = OpCode::Div;
            else if (tok_.kind == TokKind::Percent) op = OpCode::Mod;
            advance();
            parse_power();
            emit(op, 0, -1);
        }
    }

    void parse_power() {
        parse_unary();
        if (tok_.kind == TokKind::Caret) {
            advance();
            parse_power();
            emit(OpCode::Pow, 0, -1);
        }
    }

    void parse_unary() {
        if (tok_.kind == TokKind::Plus) {
            advance();
            parse_unary();
            return;
        }
        if (tok_.kind == TokKind::Minus) {
            advance();
            parse_unary();
            emit(OpCode::Neg, 0, 0);
            return;
        }
        if (tok_.kind == TokKind::Bang) {
            advance();
            parse_unary();
            emit(OpCode::Not, 0, 0);
            return;
        }
        parse_primary();
    }

    void parse_call(std::string_view fn) {
        advance(); // consume '('
        int argc = 0;
        if (tok_.kind != TokKind::RParen) {
            for (;;) {
                parse_ternary();
                ++argc;
                if (tok_.kind == TokKind::Comma) {
                    advance();
                    continue;
                }
                break;
            }
        }
        if (tok_.kind != TokKind::RParen) throw Error("vm.parse", "expected ')' after function call");
        advance();

        auto expect_args = [&](int n) {
            if (argc != n) throw Error("vm.parse", "wrong argument count for " + std::string(fn));
        };

        if (fn == "abs") { expect_args(1); emit(OpCode::Abs, 0, 0); }
        else if (fn == "sqrt") { expect_args(1); emit(OpCode::Sqrt, 0, 0); }
        else if (fn == "exp") { expect_args(1); emit(OpCode::Exp, 0, 0); }
        else if (fn == "log") { expect_args(1); emit(OpCode::Log, 0, 0); }
        else if (fn == "sin") { expect_args(1); emit(OpCode::Sin, 0, 0); }
        else if (fn == "cos") { expect_args(1); emit(OpCode::Cos, 0, 0); }
        else if (fn == "tanh") { expect_args(1); emit(OpCode::Tanh, 0, 0); }
        else if (fn == "floor") { expect_args(1); emit(OpCode::Floor, 0, 0); }
        else if (fn == "ceil") { expect_args(1); emit(OpCode::Ceil, 0, 0); }
        else if (fn == "min") { expect_args(2); emit(OpCode::Min, 0, -1); }
        else if (fn == "max") { expect_args(2); emit(OpCode::Max, 0, -1); }
        else if (fn == "pow") { expect_args(2); emit(OpCode::Pow, 0, -1); }
        else if (fn == "clamp") { expect_args(3); emit(OpCode::Clamp, 0, -2); }
        else if (fn == "select" || fn == "if") { expect_args(3); emit(OpCode::Select, 0, -2); }
        else if (fn == "wad_mul" || fn == "wad_mul_floor") { expect_args(2); emit(OpCode::WadMulFloor, 0, -1); }
        else if (fn == "wad_mul_ceil") { expect_args(2); emit(OpCode::WadMulCeil, 0, -1); }
        else if (fn == "wad_mul_half_up") { expect_args(2); emit(OpCode::WadMulHalfUp, 0, -1); }
        else if (fn == "wad_div" || fn == "wad_div_floor") { expect_args(2); emit(OpCode::WadDivFloor, 0, -1); }
        else if (fn == "wad_div_ceil") { expect_args(2); emit(OpCode::WadDivCeil, 0, -1); }
        else if (fn == "wad_div_half_up") { expect_args(2); emit(OpCode::WadDivHalfUp, 0, -1); }
        else if (fn == "ray_mul" || fn == "ray_mul_floor") { expect_args(2); emit(OpCode::RayMulFloor, 0, -1); }
        else if (fn == "ray_mul_ceil") { expect_args(2); emit(OpCode::RayMulCeil, 0, -1); }
        else if (fn == "ray_mul_half_up") { expect_args(2); emit(OpCode::RayMulHalfUp, 0, -1); }
        else if (fn == "ray_div" || fn == "ray_div_floor") { expect_args(2); emit(OpCode::RayDivFloor, 0, -1); }
        else if (fn == "ray_div_ceil") { expect_args(2); emit(OpCode::RayDivCeil, 0, -1); }
        else if (fn == "ray_div_half_up") { expect_args(2); emit(OpCode::RayDivHalfUp, 0, -1); }
        else if (fn == "mul_div" || fn == "mul_div_floor") { expect_args(3); emit(OpCode::MulDivFloor, 0, -2); }
        else if (fn == "mul_div_ceil") { expect_args(3); emit(OpCode::MulDivCeil, 0, -2); }
        else if (fn == "mul_div_half_up") { expect_args(3); emit(OpCode::MulDivHalfUp, 0, -2); }
        else if (fn == "q64_96_from_u64") { expect_args(1); emit(OpCode::Q64_96FromU64, 0, 0); }
        else if (fn == "q64_96_mul" || fn == "q64_96_mul_floor") { expect_args(2); emit(OpCode::Q64_96MulFloor, 0, -1); }
        else if (fn == "q64_96_mul_ceil") { expect_args(2); emit(OpCode::Q64_96MulCeil, 0, -1); }
        else if (fn == "q64_96_mul_half_up") { expect_args(2); emit(OpCode::Q64_96MulHalfUp, 0, -1); }
        else if (fn == "q64_96_div" || fn == "q64_96_div_floor") { expect_args(2); emit(OpCode::Q64_96DivFloor, 0, -1); }
        else if (fn == "q64_96_div_ceil") { expect_args(2); emit(OpCode::Q64_96DivCeil, 0, -1); }
        else if (fn == "q64_96_div_half_up") { expect_args(2); emit(OpCode::Q64_96DivHalfUp, 0, -1); }
        else if (fn == "q64_96_sqrt" || fn == "q64_96_sqrt_floor") { expect_args(1); emit(OpCode::Q64_96SqrtFloor, 0, 0); }
        else if (fn == "q64_96_sqrt_ceil") { expect_args(1); emit(OpCode::Q64_96SqrtCeil, 0, 0); }
        else if (fn == "q64_96_sqrt_half_up") { expect_args(1); emit(OpCode::Q64_96SqrtHalfUp, 0, 0); }
        else throw Error("vm.parse", "unknown function: " + std::string(fn));
    }

    void parse_primary() {
        if (tok_.kind == TokKind::Number) {
            const std::uint32_t idx = add_const_token(tok_.text);
            advance();
            emit(OpCode::PushConst, idx, +1);
            return;
        }
        if (tok_.kind == TokKind::Ident) {
            const std::string_view ident = tok_.text;
            advance();
            if (tok_.kind == TokKind::LParen) {
                parse_call(ident);
                return;
            }
            if (ident == "true") {
                const std::uint32_t idx = add_const_token("1");
                emit(OpCode::PushConst, idx, +1);
                return;
            }
            if (ident == "false") {
                const std::uint32_t idx = add_const_token("0");
                emit(OpCode::PushConst, idx, +1);
                return;
            }
            if (ident == "pi" && (prog_.domain == NumericDomain::F64 || prog_.domain == NumericDomain::IntervalF64)) {
                const std::uint32_t idx = add_const_token("3.14159265358979323846");
                emit(OpCode::PushConst, idx, +1);
                return;
            }
            if (ident == "WAD" && (prog_.domain == NumericDomain::FixedU256 || prog_.domain == NumericDomain::FixedI128)) {
                const std::uint32_t idx = add_const_token("1000000000000000000");
                emit(OpCode::PushConst, idx, +1);
                return;
            }
            if (ident == "RAY" && (prog_.domain == NumericDomain::FixedU256 || prog_.domain == NumericDomain::FixedI128)) {
                const std::uint32_t idx = add_const_token("1000000000000000000000000000");
                emit(OpCode::PushConst, idx, +1);
                return;
            }
            if (ident == "Q96" && (prog_.domain == NumericDomain::FixedU256 || prog_.domain == NumericDomain::FixedI128)) {
                const std::uint32_t idx = add_const_token("79228162514264337593543950336");
                emit(OpCode::PushConst, idx, +1);
                return;
            }
            const int slot = symbols_.find(ident);
            if (slot < 0) throw Error("vm.symbol", "unknown symbol: " + std::string(ident));
            emit(OpCode::LoadSlot, static_cast<std::uint32_t>(slot), +1);
            return;
        }
        if (tok_.kind == TokKind::LParen) {
            advance();
            parse_ternary();
            if (tok_.kind != TokKind::RParen) throw Error("vm.parse", "expected ')'");
            advance();
            return;
        }
        throw Error("vm.parse", "expected operand near: " + std::string(tok_.text));
    }

    Lexer lexer_;
    const SymbolTable& symbols_;
    Token tok_;
    BytecodeProgram prog_;
    int stack_depth_ = 0;
};

} // namespace

BytecodeProgram compile_expr(std::string_view expr, const SymbolTable& symbols, NumericDomain domain) {
    Compiler c(expr, symbols, domain);
    return c.compile();
}

double eval_f64(const BytecodeProgram& prog, const double* slots, std::size_t num_slots) {
    std::array<double, 64> st{};
    std::size_t sp = 0;
    for (const Instruction& ins : prog.code) {
        switch (ins.op) {
        case OpCode::PushConst:
            st[sp++] = prog.const_f64[ins.operand];
            break;
        case OpCode::LoadSlot:
            if (ins.operand >= num_slots) throw Error("vm.slot", "slot index out of range");
            st[sp++] = slots[ins.operand];
            break;
        case OpCode::Add: st[sp - 2] = st[sp - 2] + st[sp - 1]; --sp; break;
        case OpCode::Sub: st[sp - 2] = st[sp - 2] - st[sp - 1]; --sp; break;
        case OpCode::Mul: st[sp - 2] = st[sp - 2] * st[sp - 1]; --sp; break;
        case OpCode::Div: st[sp - 2] = st[sp - 2] / st[sp - 1]; --sp; break;
        case OpCode::Mod: st[sp - 2] = std::fmod(st[sp - 2], st[sp - 1]); --sp; break;
        case OpCode::Neg: st[sp - 1] = -st[sp - 1]; break;
        case OpCode::Not: st[sp - 1] = (st[sp - 1] == 0.0) ? 1.0 : 0.0; break;
        case OpCode::Pow: st[sp - 2] = chora::math::pow(st[sp - 2], st[sp - 1]); --sp; break;
        case OpCode::Eq: st[sp - 2] = (st[sp - 2] == st[sp - 1]) ? 1.0 : 0.0; --sp; break;
        case OpCode::Ne: st[sp - 2] = (st[sp - 2] != st[sp - 1]) ? 1.0 : 0.0; --sp; break;
        case OpCode::Lt: st[sp - 2] = (st[sp - 2] < st[sp - 1]) ? 1.0 : 0.0; --sp; break;
        case OpCode::Le: st[sp - 2] = (st[sp - 2] <= st[sp - 1]) ? 1.0 : 0.0; --sp; break;
        case OpCode::Gt: st[sp - 2] = (st[sp - 2] > st[sp - 1]) ? 1.0 : 0.0; --sp; break;
        case OpCode::Ge: st[sp - 2] = (st[sp - 2] >= st[sp - 1]) ? 1.0 : 0.0; --sp; break;
        case OpCode::And: st[sp - 2] = (st[sp - 2] != 0.0 && st[sp - 1] != 0.0) ? 1.0 : 0.0; --sp; break;
        case OpCode::Or: st[sp - 2] = (st[sp - 2] != 0.0 || st[sp - 1] != 0.0) ? 1.0 : 0.0; --sp; break;
        case OpCode::Select:
            st[sp - 3] = (st[sp - 3] != 0.0) ? st[sp - 2] : st[sp - 1];
            sp -= 2;
            break;
        case OpCode::Min: st[sp - 2] = st[sp - 2] < st[sp - 1] ? st[sp - 2] : st[sp - 1]; --sp; break;
        case OpCode::Max: st[sp - 2] = st[sp - 2] > st[sp - 1] ? st[sp - 2] : st[sp - 1]; --sp; break;
        case OpCode::Abs: st[sp - 1] = std::fabs(st[sp - 1]); break;
        case OpCode::Sqrt: st[sp - 1] = std::sqrt(st[sp - 1]); break;
        case OpCode::Exp: st[sp - 1] = chora::math::exp(st[sp - 1]); break;
        case OpCode::Log: st[sp - 1] = chora::math::log(st[sp - 1]); break;
        case OpCode::Sin: st[sp - 1] = chora::math::sin(st[sp - 1]); break;
        case OpCode::Cos: st[sp - 1] = chora::math::cos(st[sp - 1]); break;
        case OpCode::Tanh: st[sp - 1] = chora::math::tanh(st[sp - 1]); break;
        case OpCode::Floor: st[sp - 1] = std::floor(st[sp - 1]); break;
        case OpCode::Ceil: st[sp - 1] = std::ceil(st[sp - 1]); break;
        case OpCode::Clamp: {
            double v = st[sp - 3], lo = st[sp - 2], hi = st[sp - 1];
            st[sp - 3] = v < lo ? lo : (v > hi ? hi : v);
            sp -= 2;
            break;
        }
        default:
            throw Error("vm.domain", "fixed-point opcode not supported in f64 domain");
        }
    }
    return sp > 0 ? st[sp - 1] : 0.0;
}

U256 eval_u256(const BytecodeProgram& prog, const U256* slots, std::size_t num_slots) {
    std::array<U256, 64> st{};
    std::size_t sp = 0;
    for (const Instruction& ins : prog.code) {
        switch (ins.op) {
        case OpCode::PushConst: st[sp++] = prog.const_u256[ins.operand]; break;
        case OpCode::LoadSlot:
            if (ins.operand >= num_slots) throw Error("vm.slot", "slot index out of range");
            st[sp++] = slots[ins.operand];
            break;
        case OpCode::Add: st[sp - 2] = U256::add_checked(st[sp - 2], st[sp - 1]); --sp; break;
        case OpCode::Sub: st[sp - 2] = U256::sub_checked(st[sp - 2], st[sp - 1]); --sp; break;
        case OpCode::Mul: st[sp - 2] = U256::mul_checked(st[sp - 2], st[sp - 1]); --sp; break;
        case OpCode::Div: st[sp - 2] = U256::div_checked(st[sp - 2], st[sp - 1], RoundingMode::Floor); --sp; break;
        case OpCode::Mod: st[sp - 2] = U256::mod_checked(st[sp - 2], st[sp - 1]); --sp; break;
        case OpCode::Not: st[sp - 1] = st[sp - 1].is_zero() ? U256::one() : U256::zero(); break;
        case OpCode::Eq: st[sp - 2] = (st[sp - 2] == st[sp - 1]) ? U256::one() : U256::zero(); --sp; break;
        case OpCode::Ne: st[sp - 2] = (st[sp - 2] != st[sp - 1]) ? U256::one() : U256::zero(); --sp; break;
        case OpCode::Lt: st[sp - 2] = (st[sp - 2] < st[sp - 1]) ? U256::one() : U256::zero(); --sp; break;
        case OpCode::Le: st[sp - 2] = (st[sp - 2] <= st[sp - 1]) ? U256::one() : U256::zero(); --sp; break;
        case OpCode::Gt: st[sp - 2] = (st[sp - 2] > st[sp - 1]) ? U256::one() : U256::zero(); --sp; break;
        case OpCode::Ge: st[sp - 2] = (st[sp - 2] >= st[sp - 1]) ? U256::one() : U256::zero(); --sp; break;
        case OpCode::And: st[sp - 2] = (!st[sp - 2].is_zero() && !st[sp - 1].is_zero()) ? U256::one() : U256::zero(); --sp; break;
        case OpCode::Or: st[sp - 2] = (!st[sp - 2].is_zero() || !st[sp - 1].is_zero()) ? U256::one() : U256::zero(); --sp; break;
        case OpCode::Select:
            st[sp - 3] = !st[sp - 3].is_zero() ? st[sp - 2] : st[sp - 1];
            sp -= 2;
            break;
        case OpCode::Min: st[sp - 2] = st[sp - 2] < st[sp - 1] ? st[sp - 2] : st[sp - 1]; --sp; break;
        case OpCode::Max: st[sp - 2] = st[sp - 2] > st[sp - 1] ? st[sp - 2] : st[sp - 1]; --sp; break;
        case OpCode::Clamp: {
            U256 v = st[sp - 3], lo = st[sp - 2], hi = st[sp - 1];
            st[sp - 3] = v < lo ? lo : (v > hi ? hi : v);
            sp -= 2;
            break;
        }
        case OpCode::WadMulFloor: st[sp - 2] = U256::wad_mul(st[sp - 2], st[sp - 1], RoundingMode::Floor); --sp; break;
        case OpCode::WadMulCeil: st[sp - 2] = U256::wad_mul(st[sp - 2], st[sp - 1], RoundingMode::Ceil); --sp; break;
        case OpCode::WadMulHalfUp: st[sp - 2] = U256::wad_mul(st[sp - 2], st[sp - 1], RoundingMode::HalfUp); --sp; break;
        case OpCode::WadDivFloor: st[sp - 2] = U256::wad_div(st[sp - 2], st[sp - 1], RoundingMode::Floor); --sp; break;
        case OpCode::WadDivCeil: st[sp - 2] = U256::wad_div(st[sp - 2], st[sp - 1], RoundingMode::Ceil); --sp; break;
        case OpCode::WadDivHalfUp: st[sp - 2] = U256::wad_div(st[sp - 2], st[sp - 1], RoundingMode::HalfUp); --sp; break;
        case OpCode::RayMulFloor: st[sp - 2] = U256::ray_mul(st[sp - 2], st[sp - 1], RoundingMode::Floor); --sp; break;
        case OpCode::RayMulCeil: st[sp - 2] = U256::ray_mul(st[sp - 2], st[sp - 1], RoundingMode::Ceil); --sp; break;
        case OpCode::RayMulHalfUp: st[sp - 2] = U256::ray_mul(st[sp - 2], st[sp - 1], RoundingMode::HalfUp); --sp; break;
        case OpCode::RayDivFloor: st[sp - 2] = U256::ray_div(st[sp - 2], st[sp - 1], RoundingMode::Floor); --sp; break;
        case OpCode::RayDivCeil: st[sp - 2] = U256::ray_div(st[sp - 2], st[sp - 1], RoundingMode::Ceil); --sp; break;
        case OpCode::RayDivHalfUp: st[sp - 2] = U256::ray_div(st[sp - 2], st[sp - 1], RoundingMode::HalfUp); --sp; break;
        case OpCode::MulDivFloor: st[sp - 3] = U256::mul_div_floor(st[sp - 3], st[sp - 2], st[sp - 1]); sp -= 2; break;
        case OpCode::MulDivCeil: st[sp - 3] = U256::mul_div_ceil(st[sp - 3], st[sp - 2], st[sp - 1]); sp -= 2; break;
        case OpCode::MulDivHalfUp: st[sp - 3] = U256::mul_div_half_up(st[sp - 3], st[sp - 2], st[sp - 1]); sp -= 2; break;
        case OpCode::Q64_96FromU64: {
            const U256& v = st[sp - 1];
            if ((v.w[1] | v.w[2] | v.w[3]) != 0) {
                throw Error("fixed.overflow", "q64_96_from_u64 operand exceeds u64");
            }
            st[sp - 1] = U256::q64_96_from_u64(v.w[0]);
            break;
        }
        case OpCode::Q64_96MulFloor: st[sp - 2] = U256::q64_96_mul(st[sp - 2], st[sp - 1], RoundingMode::Floor); --sp; break;
        case OpCode::Q64_96MulCeil: st[sp - 2] = U256::q64_96_mul(st[sp - 2], st[sp - 1], RoundingMode::Ceil); --sp; break;
        case OpCode::Q64_96MulHalfUp: st[sp - 2] = U256::q64_96_mul(st[sp - 2], st[sp - 1], RoundingMode::HalfUp); --sp; break;
        case OpCode::Q64_96DivFloor: st[sp - 2] = U256::q64_96_div(st[sp - 2], st[sp - 1], RoundingMode::Floor); --sp; break;
        case OpCode::Q64_96DivCeil: st[sp - 2] = U256::q64_96_div(st[sp - 2], st[sp - 1], RoundingMode::Ceil); --sp; break;
        case OpCode::Q64_96DivHalfUp: st[sp - 2] = U256::q64_96_div(st[sp - 2], st[sp - 1], RoundingMode::HalfUp); --sp; break;
        case OpCode::Q64_96SqrtFloor: st[sp - 1] = U256::q64_96_sqrt(st[sp - 1], RoundingMode::Floor); break;
        case OpCode::Q64_96SqrtCeil: st[sp - 1] = U256::q64_96_sqrt(st[sp - 1], RoundingMode::Ceil); break;
        case OpCode::Q64_96SqrtHalfUp: st[sp - 1] = U256::q64_96_sqrt(st[sp - 1], RoundingMode::HalfUp); break;
        default:
            throw Error("vm.domain", "opcode not supported in fixed_u256 domain");
        }
    }
    return sp > 0 ? st[sp - 1] : U256::zero();
}

I128 eval_i128(const BytecodeProgram& prog, const I128* slots, std::size_t num_slots) {
    std::array<I128, 64> st{};
    std::size_t sp = 0;
    for (const Instruction& ins : prog.code) {
        switch (ins.op) {
        case OpCode::PushConst: st[sp++] = prog.const_i128[ins.operand]; break;
        case OpCode::LoadSlot:
            if (ins.operand >= num_slots) throw Error("vm.slot", "slot index out of range");
            st[sp++] = slots[ins.operand];
            break;
        case OpCode::Add: st[sp - 2] = I128::add_checked(st[sp - 2], st[sp - 1]); --sp; break;
        case OpCode::Sub: st[sp - 2] = I128::sub_checked(st[sp - 2], st[sp - 1]); --sp; break;
        case OpCode::Mul: st[sp - 2] = I128::mul_checked(st[sp - 2], st[sp - 1]); --sp; break;
        case OpCode::Div: st[sp - 2] = I128::div_checked(st[sp - 2], st[sp - 1], RoundingMode::Floor); --sp; break;
        case OpCode::Neg: st[sp - 1] = I128::neg_checked(st[sp - 1]); break;
        case OpCode::Not: st[sp - 1] = st[sp - 1].is_zero() ? I128(1) : I128::zero(); break;
        case OpCode::Abs: st[sp - 1] = st[sp - 1].is_neg() ? I128::neg_checked(st[sp - 1]) : st[sp - 1]; break;
        case OpCode::Eq: st[sp - 2] = (st[sp - 2] == st[sp - 1]) ? I128(1) : I128::zero(); --sp; break;
        case OpCode::Ne: st[sp - 2] = (st[sp - 2] != st[sp - 1]) ? I128(1) : I128::zero(); --sp; break;
        case OpCode::Lt: st[sp - 2] = (st[sp - 2] < st[sp - 1]) ? I128(1) : I128::zero(); --sp; break;
        case OpCode::Le: st[sp - 2] = (st[sp - 2] <= st[sp - 1]) ? I128(1) : I128::zero(); --sp; break;
        case OpCode::Gt: st[sp - 2] = (st[sp - 2] > st[sp - 1]) ? I128(1) : I128::zero(); --sp; break;
        case OpCode::Ge: st[sp - 2] = (st[sp - 2] >= st[sp - 1]) ? I128(1) : I128::zero(); --sp; break;
        case OpCode::And: st[sp - 2] = (!st[sp - 2].is_zero() && !st[sp - 1].is_zero()) ? I128(1) : I128::zero(); --sp; break;
        case OpCode::Or: st[sp - 2] = (!st[sp - 2].is_zero() || !st[sp - 1].is_zero()) ? I128(1) : I128::zero(); --sp; break;
        case OpCode::Select:
            st[sp - 3] = !st[sp - 3].is_zero() ? st[sp - 2] : st[sp - 1];
            sp -= 2;
            break;
        case OpCode::Min: st[sp - 2] = st[sp - 2] < st[sp - 1] ? st[sp - 2] : st[sp - 1]; --sp; break;
        case OpCode::Max: st[sp - 2] = st[sp - 2] > st[sp - 1] ? st[sp - 2] : st[sp - 1]; --sp; break;
        case OpCode::WadMulFloor: st[sp - 2] = I128::wad_mul(st[sp - 2], st[sp - 1], RoundingMode::Floor); --sp; break;
        case OpCode::WadMulCeil: st[sp - 2] = I128::wad_mul(st[sp - 2], st[sp - 1], RoundingMode::Ceil); --sp; break;
        case OpCode::WadMulHalfUp: st[sp - 2] = I128::wad_mul(st[sp - 2], st[sp - 1], RoundingMode::HalfUp); --sp; break;
        case OpCode::WadDivFloor: st[sp - 2] = I128::wad_div(st[sp - 2], st[sp - 1], RoundingMode::Floor); --sp; break;
        case OpCode::WadDivCeil: st[sp - 2] = I128::wad_div(st[sp - 2], st[sp - 1], RoundingMode::Ceil); --sp; break;
        case OpCode::WadDivHalfUp: st[sp - 2] = I128::wad_div(st[sp - 2], st[sp - 1], RoundingMode::HalfUp); --sp; break;
        case OpCode::RayMulFloor: st[sp - 2] = I128::ray_mul(st[sp - 2], st[sp - 1], RoundingMode::Floor); --sp; break;
        case OpCode::RayMulCeil: st[sp - 2] = I128::ray_mul(st[sp - 2], st[sp - 1], RoundingMode::Ceil); --sp; break;
        case OpCode::RayMulHalfUp: st[sp - 2] = I128::ray_mul(st[sp - 2], st[sp - 1], RoundingMode::HalfUp); --sp; break;
        case OpCode::RayDivFloor: st[sp - 2] = I128::ray_div(st[sp - 2], st[sp - 1], RoundingMode::Floor); --sp; break;
        case OpCode::RayDivCeil: st[sp - 2] = I128::ray_div(st[sp - 2], st[sp - 1], RoundingMode::Ceil); --sp; break;
        case OpCode::RayDivHalfUp: st[sp - 2] = I128::ray_div(st[sp - 2], st[sp - 1], RoundingMode::HalfUp); --sp; break;
        default:
            throw Error("vm.domain", "opcode not supported in fixed_i128 domain");
        }
    }
    return sp > 0 ? st[sp - 1] : I128::zero();
}

IntervalF64 eval_interval(const BytecodeProgram& prog, const IntervalF64* slots, std::size_t num_slots) {
    std::array<IntervalF64, 64> st{};
    std::size_t sp = 0;
    for (const Instruction& ins : prog.code) {
        switch (ins.op) {
        case OpCode::PushConst: st[sp++] = prog.const_iv[ins.operand]; break;
        case OpCode::LoadSlot:
            if (ins.operand >= num_slots) throw Error("vm.slot", "slot index out of range");
            st[sp++] = slots[ins.operand];
            break;
        case OpCode::Add: st[sp - 2] = IntervalF64::add(st[sp - 2], st[sp - 1]); --sp; break;
        case OpCode::Sub: st[sp - 2] = IntervalF64::sub(st[sp - 2], st[sp - 1]); --sp; break;
        case OpCode::Mul: st[sp - 2] = IntervalF64::mul(st[sp - 2], st[sp - 1]); --sp; break;
        case OpCode::Div: st[sp - 2] = IntervalF64::div(st[sp - 2], st[sp - 1]); --sp; break;
        case OpCode::Neg: st[sp - 1] = IntervalF64::neg(st[sp - 1]); break;
        case OpCode::Abs: st[sp - 1] = IntervalF64::abs_iv(st[sp - 1]); break;
        case OpCode::Sqrt: st[sp - 1] = IntervalF64::sqrt_iv(st[sp - 1]); break;
        case OpCode::Exp: st[sp - 1] = IntervalF64::exp_iv(st[sp - 1]); break;
        case OpCode::Log: st[sp - 1] = IntervalF64::log_iv(st[sp - 1]); break;
        case OpCode::Min: st[sp - 2] = IntervalF64::min_iv(st[sp - 2], st[sp - 1]); --sp; break;
        case OpCode::Max: st[sp - 2] = IntervalF64::max_iv(st[sp - 2], st[sp - 1]); --sp; break;
        case OpCode::Pow: {
            const int n = static_cast<int>(st[sp - 1].midpoint());
            st[sp - 2] = IntervalF64::pow_int(st[sp - 2], n);
            --sp;
            break;
        }
        case OpCode::Ge:
            // Conservative boolean interval: [1,1] if definitely true, [0,0] if definitely false, [0,1] otherwise
            if (st[sp - 2].lo >= st[sp - 1].hi) st[sp - 2] = IntervalF64(1.0, 1.0);
            else if (st[sp - 2].hi < st[sp - 1].lo) st[sp - 2] = IntervalF64(0.0, 0.0);
            else st[sp - 2] = IntervalF64(0.0, 1.0);
            --sp;
            break;
        case OpCode::Le:
            if (st[sp - 2].hi <= st[sp - 1].lo) st[sp - 2] = IntervalF64(1.0, 1.0);
            else if (st[sp - 2].lo > st[sp - 1].hi) st[sp - 2] = IntervalF64(0.0, 0.0);
            else st[sp - 2] = IntervalF64(0.0, 1.0);
            --sp;
            break;
        default:
            throw Error("vm.domain", "opcode not supported in interval_f64 domain");
        }
    }
    return sp > 0 ? st[sp - 1] : IntervalF64(0.0, 0.0);
}

} // namespace chora::core
