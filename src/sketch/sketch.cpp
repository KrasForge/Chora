#include "chora/sketch/sketch.h"

#include "MiniJson.h"
#include "chora/dynamics/model.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <set>

namespace chora::sketch {
namespace {

using Json = IKore::charta_internal::JsonValue;

struct P {
    double x = 0, y = 0;
};
double distance(P a, P b) { return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y)); }
double toSegment(P p, P a, P b) {
    const double dx = b.x - a.x, dy = b.y - a.y, d = dx * dx + dy * dy;
    const double t = d > 0 ? std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / d, 0.0, 1.0) : 0.0;
    return distance(p, {a.x + t * dx, a.y + t * dy});
}

enum class Shape { Box, Ellipse, Arrow, Line, Text, Mark };

struct Element {
    std::string id, text;
    Shape shape = Shape::Text;
    std::vector<P> points;
    P low{HUGE_VAL, HUGE_VAL}, high{-HUGE_VAL, -HUGE_VAL};
    std::string as, name; // what it was read as, and its name in the document
    int from = -1, to = -1;
    bool closed() const { return shape == Shape::Box || shape == Shape::Ellipse; }
    bool open() const { return shape == Shape::Arrow || shape == Shape::Line; }
    P middle() const { return {(low.x + high.x) / 2, (low.y + high.y) / 2}; }
    double size() const { return std::max(high.x - low.x, high.y - low.y); }
    void bound() {
        low = {HUGE_VAL, HUGE_VAL};
        high = {-HUGE_VAL, -HUGE_VAL};
        for (const P p : points) {
            low = {std::min(low.x, p.x), std::min(low.y, p.y)};
            high = {std::max(high.x, p.x), std::max(high.y, p.y)};
        }
    }
    double outside(P p) const { // 0 inside
        const double dx = std::max({low.x - p.x, 0.0, p.x - high.x}), dy = std::max({low.y - p.y, 0.0, p.y - high.y});
        return std::sqrt(dx * dx + dy * dy);
    }
    double away(P p) const { // from the line
        double best = HUGE_VAL;
        for (std::size_t i = 0; i + 1 < points.size(); ++i) best = std::min(best, toSegment(p, points[i], points[i + 1]));
        return best;
    }
};

Json text(const std::string& s) {
    Json j;
    j.type = Json::Type::Str;
    j.str = s;
    return j;
}
Json number(double v) {
    Json j;
    j.type = Json::Type::Num;
    j.num = v;
    return j;
}
Json object() {
    Json j;
    j.type = Json::Type::Obj;
    return j;
}
Json list(std::vector<Json> v = {}) {
    Json j;
    j.type = Json::Type::Arr;
    j.arr = std::move(v);
    return j;
}
std::string shortest(double v) { // reads back to the same number
    char raw[40];
    for (int digits = 6; digits <= 17; ++digits) {
        std::snprintf(raw, sizeof raw, "%.*g", digits, v == 0 ? 0.0 : v);
        if (std::strtod(raw, nullptr) == v) break;
    }
    std::string s = raw;
    std::replace(s.begin(), s.end(), ',', '.');
    return s;
}
void dump(const Json& j, std::string& out) {
    switch (j.type) {
    case Json::Type::Null: out += "null"; break;
    case Json::Type::Bool: out += j.boolean ? "true" : "false"; break;
    case Json::Type::Num: out += shortest(j.num); break;
    case Json::Type::Str:
        out += '"';
        for (const char c : j.str) {
            if (c == '"' || c == '\\') out += '\\', out += c;
            else if (static_cast<unsigned char>(c) < 32) {
                char raw[8];
                std::snprintf(raw, sizeof raw, "\\u%04x", c);
                out += raw;
            } else out += c;
        }
        out += '"';
        break;
    case Json::Type::Arr: {
        const char* comma = "";
        out += '[';
        for (const Json& x : j.arr) out += comma, dump(x, out), comma = ",";
        out += ']';
        break;
    }
    case Json::Type::Obj: {
        const char* comma = "";
        out += '{';
        for (const auto& [k, v] : j.obj) out += comma, dump(text(k), out), out += ':', dump(v, out), comma = ",";
        out += '}';
    }
    }
}

std::string trimmed(const std::string& s) {
    std::size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}
std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
// A number at the start of the text; the rest goes to `rest`.
bool leading(const std::string& s, double& v, std::string* rest = nullptr) {
    std::size_t i = 0;
    while (i < s.size() && (std::isdigit(static_cast<unsigned char>(s[i])) || s[i] == '.' || (i == 0 && (s[i] == '-' || s[i] == '+')) ||
                            ((s[i] == 'e' || s[i] == 'E') && i + 1 < s.size() && (std::isdigit(static_cast<unsigned char>(s[i + 1])) || s[i + 1] == '-')) || (i && s[i] == '-' && (s[i - 1] == 'e' || s[i - 1] == 'E')))) ++i;
    if (!i) return false;
    const std::string head = s.substr(0, i);
    char* end = nullptr;
    v = std::strtod(head.c_str(), &end);
    if (end != head.c_str() + i || !std::isfinite(v)) return false;
    if (rest) *rest = trimmed(s.substr(i));
    return true;
}
std::vector<std::string> words(const std::string& s) {
    std::vector<std::string> out;
    std::string w;
    for (const char c : s + " ")
        if (std::isspace(static_cast<unsigned char>(c)) || c == ',' || c == ':' || c == '=') {
            if (!w.empty()) out.push_back(w);
            w.clear();
        } else w += c;
    return out;
}

class Reader {
public:
    explicit Reader(const std::string& raw) {
        Json in;
        if (raw.size() > (4u << 20) || !IKore::charta_internal::parseJson(raw, in) || !in.isObj()) throw Error("sketch.invalid", "a sketch is a JSON object of at most 4 MB");
        if (in.at("schema").asStr() != "chora.sketch-v1") throw Error("sketch.invalid", "the schema is not chora.sketch-v1");
        kind_ = in.has("kind") ? in.at("kind").asStr() : "auto";
        if (kind_ != "auto" && kind_ != "stocks" && kind_ != "states" && kind_ != "field") throw Error("sketch.invalid", "kind is auto, stocks, states or field");
        title_ = trimmed(in.at("name").asStr()).substr(0, 120);
        if (title_.empty()) title_ = "Sketch";
        const Json& all = in.at("elements");
        if (!all.isArr() || !all.size() || all.size() > 2000) throw Error("sketch.invalid", "a sketch has 1 to 2,000 elements");
        std::size_t points = 0;
        std::set<std::string> ids;
        for (const Json& j : all.arr) {
            Element e;
            e.id = j.at("id").asStr();
            if (e.id.empty() || e.id.size() > 100 || !ids.insert(e.id).second) throw Error("sketch.invalid", "every element has an id of its own");
            e.text = trimmed(j.at("text").asStr());
            if (e.text.size() > 500) throw Error("sketch.invalid", "a text has at most 500 bytes");
            for (const Json& p : j.at("points").arr) {
                if (p.size() != 2 || !p[0].isNum() || !p[1].isNum() || !(std::fabs(p[0].num) <= 1e6 && std::fabs(p[1].num) <= 1e6)) throw Error("sketch.invalid", "a point is [x, y], each at most 1,000,000");
                e.points.push_back({p[0].num, p[1].num});
            }
            points += e.points.size();
            if (points > 200000) throw Error("sketch.invalid", "a sketch has at most 200,000 points");
            e.bound();
            const std::string& shape = j.at("shape").asStr();
            const std::size_t least = shape == "text" ? 1 : 2;
            if (e.points.size() < least) throw Error("sketch.invalid", "'" + e.id + "' has too few points");
            if (shape == "box") e.shape = Shape::Box;
            else if (shape == "ellipse") e.shape = Shape::Ellipse;
            else if (shape == "arrow") e.shape = Shape::Arrow;
            else if (shape == "line") e.shape = Shape::Line;
            else if (shape == "text") e.shape = Shape::Text;
            else if (shape == "stroke") stroke(e);
            else throw Error("sketch.invalid", "a shape is box, ellipse, arrow, line, text or stroke");
            e_.push_back(std::move(e));
        }
        std::vector<double> sizes;
        for (const Element& e : e_)
            if (e.closed()) sizes.push_back(e.size());
        std::sort(sizes.begin(), sizes.end());
        reach_ = sizes.empty() ? 40 : std::max(1e-9, 0.4 * sizes[sizes.size() / 2]);
        heads();
        labels();
        join();
    }

    std::string answer() {
        if (kind_ == "auto") kind_ = guess();
        Json document = kind_ == "field" ? field() : kind_ == "states" ? states() : stocks();
        Json out = object();
        out.obj["schema"] = text("chora.sketch-reading-v1");
        out.obj["kind"] = text(kind_);
        if (kind_ != "field") tryModel(document);
        out.obj["document"] = std::move(document);
        Json elements = list();
        for (const Element& e : e_) {
            Json j = object();
            j.obj["id"] = text(e.id);
            j.obj["read_as"] = text(e.as.empty() ? "nothing" : e.as);
            if (!e.name.empty()) j.obj["name"] = text(e.name);
            elements.arr.push_back(j);
            if (e.as.empty()) problem(e.id, "sketch.unused", "this has no meaning in the reading");
        }
        out.obj["elements"] = std::move(elements);
        out.obj["problems"] = problems_;
        std::string s;
        dump(out, s);
        return s;
    }

private:
    void problem(const std::string& id, const std::string& code, const std::string& detail) {
        Json j = object();
        if (!id.empty()) j.obj["element"] = text(id);
        j.obj["code"] = text(code);
        j.obj["detail"] = text(detail);
        problems_.arr.push_back(std::move(j));
    }

    // A freehand line: closed ones become a box or an ellipse by the share of the frame they fill.
    static void stroke(Element& e) {
        double length = 0, area = 0;
        const std::size_t n = e.points.size();
        for (std::size_t i = 0; i < n; ++i) {
            const P a = e.points[i], b = e.points[(i + 1) % n];
            if (i + 1 < n) length += distance(a, b);
            area += a.x * b.y - b.x * a.y;
        }
        const double w = e.high.x - e.low.x, h = e.high.y - e.low.y;
        if (n < 8 || distance(e.points.front(), e.points.back()) > 0.2 * length || !(w * h > 0) || std::min(w, h) < 0.1 * std::max(w, h)) e.shape = Shape::Line;
        else e.shape = std::fabs(area) / 2 / (w * h) > 0.87 ? Shape::Box : Shape::Ellipse;
    }

    // A short stroke at the end of a longer line is its arrow head.
    void heads() {
        const std::size_t n = e_.size();
        for (std::size_t i = 0; i < n; ++i) {
            Element& mark = e_[i];
            if (mark.shape != Shape::Line || !mark.text.empty() || mark.size() > 0.6 * reach_) continue;
            for (Element& e : e_) {
                if (&e == &mark || !e.open() || e.size() < 2 * mark.size()) continue;
                const double start = mark.outside(e.points.front()), end = mark.outside(e.points.back()), near = 0.25 * reach_;
                if (std::min(start, end) > near) continue;
                if (start < end) std::reverse(e.points.begin(), e.points.end());
                e.shape = Shape::Arrow;
                mark.shape = Shape::Mark;
                mark.as = "arrow head";
                break;
            }
        }
        for (Element& e : e_) // without a head, a line leads the way it was drawn
            if (e.shape == Shape::Line && kind_ != "field") lines_ = true;
    }

    // Text belongs to the shape around it, or else to the closest line.
    void labels() {
        for (Element& t : e_) {
            if (t.shape != Shape::Text || t.text.empty()) continue;
            const P p = t.middle();
            Element* best = nullptr;
            for (Element& e : e_)
                if (e.closed() && e.outside(p) == 0 && (!best || e.size() < best->size())) best = &e;
            if (!best) {
                double closest = 1.5 * reach_;
                for (Element& e : e_)
                    if (e.open() && e.text.empty() && e.away(p) < closest) closest = e.away(p), best = &e;
            }
            if (!best || !best->text.empty()) continue;
            best->text = t.text;
            t.as = "label";
            t.name = best->id;
        }
    }

    void join() {
        for (Element& e : e_) {
            if (!e.open()) continue;
            const auto at = [&](P p) {
                int best = -1;
                double closest = reach_;
                for (std::size_t i = 0; i < e_.size(); ++i)
                    if (e_[i].closed() && (e_[i].outside(p) < closest || (e_[i].outside(p) == 0 && closest == 0 && best >= 0 && e_[i].size() < e_[static_cast<std::size_t>(best)].size()))) closest = e_[i].outside(p), best = static_cast<int>(i);
                return best;
            };
            e.from = at(e.points.front());
            e.to = at(e.points.back());
        }
    }

    std::string guess() const {
        bool boxes = false, ellipses = false;
        int solids = 0;
        for (const Element& e : e_) {
            boxes = boxes || e.shape == Shape::Box;
            ellipses = ellipses || e.shape == Shape::Ellipse;
            if (e.shape == Shape::Box)
                for (const std::string& w : words(lower(e.text))) solids += conductivity(w) > 0 || w == "w";
        }
        if (solids) return "field";
        return ellipses && !boxes ? "states" : "stocks";
    }

    std::string named(const std::string& said, const std::string& fallback) {
        std::string s;
        for (const char c : lower(trimmed(said)))
            if (std::isalnum(static_cast<unsigned char>(c)) && static_cast<unsigned char>(c) < 128) s += c;
            else if (!s.empty() && s.back() != '_') s += '_';
        while (!s.empty() && s.back() == '_') s.pop_back();
        if (s.empty()) s = fallback;
        if (std::isdigit(static_cast<unsigned char>(s[0]))) s = "n" + s;
        s = s.substr(0, 40);
        static const std::set<std::string> taken = {"i", "t", "tick", "dt", "and", "or", "not", "true", "false", "min", "max", "sum", "abs", "exp", "log", "sin", "cos", "pow", "if", "outside"};
        std::string out = taken.count(s) ? s + "_1" : s;
        for (int k = 2; used_.count(out); ++k) out = s + "_" + std::to_string(k);
        used_.insert(out);
        return out;
    }
    // "Bad debt = 20" -> name and value
    static bool assignment(const std::string& s, std::string& name, std::string& value) {
        const std::size_t at = s.find_first_of("=:");
        if (at == std::string::npos) return false;
        name = trimmed(s.substr(0, at));
        value = trimmed(s.substr(at + 1));
        return !name.empty() && !value.empty();
    }
    // Names as people wrote them become the names in the document.
    std::string formula(const std::string& s) const {
        std::string out;
        for (std::size_t i = 0; i < s.size();) {
            const auto letter = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
            const std::pair<std::string, std::string>* best = nullptr;
            if (i == 0 || !letter(s[i - 1]))
                for (const auto& n : said_)
                    if ((!best || n.first.size() > best->first.size()) && lower(s.substr(i, n.first.size())) == n.first && (i + n.first.size() == s.size() || !letter(s[i + n.first.size()]))) best = &n;
            if (best) out += best->second, i += best->first.size();
            else out += s[i++];
        }
        return out;
    }

    Json model() const {
        Json d = object();
        d.obj["schema"] = text("chora.model-v2");
        d.obj["name"] = text(title_);
        d.obj["ticks"] = number(500);
        return d;
    }
    // A step at which the fastest flow moves at most a tenth of a stock.
    static double step(double fastest) {
        double dt = 1;
        while (dt * fastest > 0.1 && dt > 1e-9) dt /= 10;
        return dt;
    }
    void directions() {
        if (!lines_) return;
        for (Element& e : e_)
            if (e.shape == Shape::Line && (e.from >= 0 || e.to >= 0)) problem(e.id, "sketch.direction", "the line has no arrow head; it was read in the direction it was drawn");
    }

    Json stocks() {
        Json d = model(), stocks = object(), parameters = object(), formulas = object(), flows = object(), members = list();
        directions();
        std::vector<std::pair<Element*, std::string>> later;
        for (Element& e : e_) {
            if (!e.closed()) continue;
            std::string name, value;
            const bool given = assignment(e.text, name, value);
            if (!given) name = e.text;
            const bool stock = e.shape == Shape::Box;
            e.name = named(name, stock ? "stock" : "parameter");
            if (!name.empty()) said_.emplace_back(lower(name), e.name);
            if (stock) {
                e.as = "stock";
                double v = 0;
                std::string unit;
                if (!given) problem(e.id, "sketch.guess", "no start value; '" + e.name + "' starts at 0");
                else if (!leading(value, v, &unit)) problem(e.id, "sketch.guess", "'" + value + "' is not a number; '" + e.name + "' starts at 0");
                else if (!unit.empty()) problem(e.id, "sketch.unit", "the unit '" + unit + "' was left out; all stocks count alike");
                Json s = object();
                s.obj["initial"] = number(v);
                stocks.obj[e.name] = s;
                members.arr.push_back(text(e.name));
            } else later.emplace_back(&e, given ? value : "");
        }
        for (auto& [e, value] : later) {
            double v = 0;
            std::string rest;
            if (value.empty() || (leading(value, v, &rest) && rest.empty())) {
                if (value.empty()) problem(e->id, "sketch.guess", "no value; '" + e->name + "' is 0");
                e->as = "parameter";
                Json p = object();
                p.obj["value"] = number(v);
                parameters.obj[e->name] = p;
            } else {
                e->as = "formula";
                Json f = object();
                f.obj["is"] = text(formula(value));
                formulas.obj[e->name] = f;
            }
        }
        double fastest = 0;
        for (Element& e : e_) {
            if (!e.open()) continue;
            const auto stock = [&](int i) { return i >= 0 && e_[static_cast<std::size_t>(i)].as == "stock"; };
            if (e.from < 0 && e.to < 0) continue;
            if ((e.from >= 0 && !stock(e.from)) || (e.to >= 0 && !stock(e.to))) {
                e.as = "influence"; // of a parameter on a flow, a stock or a formula; the formula there says how
                continue;
            }
            if (e.from == e.to) {
                problem(e.id, "sketch.loop", "a flow from a stock to itself changes nothing");
                e.as = "nothing: a loop";
                continue;
            }
            const std::string from = e.from < 0 ? "outside" : e_[static_cast<std::size_t>(e.from)].name, to = e.to < 0 ? "outside" : e_[static_cast<std::size_t>(e.to)].name;
            flow(e, from, to, flows, parameters, fastest);
        }
        d.obj["dt"] = number(step(fastest));
        d.obj["stocks"] = stocks;
        if (stocks.obj.empty()) problem("", "sketch.empty", "there is no box, so there is no stock");
        if (!parameters.obj.empty()) d.obj["parameters"] = parameters;
        if (!formulas.obj.empty()) d.obj["formulas"] = formulas;
        if (!flows.obj.empty()) d.obj["flows"] = flows;
        ledger(d, members);
        return d;
    }
    void ledger(Json& d, const Json& members) const {
        if (!members.size()) return;
        Json all = object(), l = object();
        l.obj["stocks"] = members;
        all.obj["everything"] = l;
        d.obj["ledgers"] = all;
    }
    void flow(Element& e, const std::string& from, const std::string& to, Json& flows, Json& parameters, double& fastest) {
        std::string name, value;
        if (!assignment(e.text, name, value)) {
            double ignored = 0;
            const bool formulaOnly = leading(e.text, ignored) || e.text.find_first_of("*/+") != std::string::npos;
            name = formulaOnly ? "" : e.text;
            value = formulaOnly ? e.text : "";
        }
        e.as = "flow";
        e.name = named(name, from + "_to_" + to);
        if (value.empty()) {
            value = "0.1";
            problem(e.id, "sketch.guess", "no rate; '" + e.name + "' moves 0.1 a second");
        }
        double v = 0;
        std::string rest, rate;
        if (leading(value, v, &rest) && (rest.empty() || rest == "%")) {
            if (rest == "%") v /= 100;
            const std::string p = named(e.name + "_rate", "rate");
            Json j = object();
            j.obj["value"] = number(v);
            j.obj["unit"] = text("1/s");
            parameters.obj[p] = j;
            // Out of a stock the number is the share that leaves; from outside it is an amount.
            rate = from == "outside" ? p : p + "*" + from;
            if (from != "outside") fastest = std::max(fastest, std::fabs(v));
        } else rate = "1[1/s]*(" + formula(value) + ")";
        Json f = object();
        f.obj["from"] = text(from);
        f.obj["to"] = text(to);
        f.obj["rate"] = text(rate);
        flows.obj[e.name] = f;
    }

    Json states() {
        Json d = model(), stocks = object(), parameters = object(), flows = object(), members = list();
        directions();
        std::vector<Element*> all;
        bool given = false;
        std::vector<double> start;
        for (Element& e : e_) {
            if (!e.closed()) continue;
            std::string name, value;
            double v = 0;
            if (!assignment(e.text, name, value)) name = e.text;
            else if (leading(value, v)) given = true;
            else problem(e.id, "sketch.guess", "'" + value + "' is not a number");
            e.as = "state";
            e.name = named(name, "state");
            all.push_back(&e);
            start.push_back(v);
        }
        if (!given && !all.empty()) {
            std::size_t first = 0;
            for (std::size_t i = all.size(); i-- > 0;) {
                bool reached = false;
                for (const Element& e : e_) reached = reached || (e.open() && e.from != e.to && e.to >= 0 && &e_[static_cast<std::size_t>(e.to)] == all[i]);
                if (!reached) first = i;
            }
            start[first] = 1;
            problem(all[first]->id, "sketch.guess", "no start values; everything starts in '" + all[first]->name + "'");
        }
        for (std::size_t i = 0; i < all.size(); ++i) {
            Json s = object();
            s.obj["initial"] = number(start[i]);
            stocks.obj[all[i]->name] = s;
            members.arr.push_back(text(all[i]->name));
        }
        double fastest = 0;
        for (Element& e : e_) {
            if (!e.open()) continue;
            if (e.from < 0 || e.to < 0) {
                problem(e.id, "sketch.dangling", "the arrow does not join two states");
                e.as = "nothing: a loose end";
            } else if (e.from == e.to) e.as = "staying"; // what does not leave stays anyway
            else flow(e, e_[static_cast<std::size_t>(e.from)].name, e_[static_cast<std::size_t>(e.to)].name, flows, parameters, fastest);
        }
        if (all.empty()) problem("", "sketch.empty", "there is no state");
        d.obj["dt"] = number(step(fastest));
        d.obj["stocks"] = stocks;
        if (!parameters.obj.empty()) d.obj["parameters"] = parameters;
        if (!flows.obj.empty()) d.obj["flows"] = flows;
        ledger(d, members);
        return d;
    }

    static double conductivity(const std::string& material) { // W/(m K) near room temperature, rounded
        static const std::vector<std::pair<const char*, double>> known = {{"copper", 390}, {"aluminium", 200}, {"aluminum", 200}, {"steel", 45}, {"silicon", 150}, {"glass", 1}, {"wood", 0.15}, {"board", 0.35}, {"plastic", 0.2}, {"ceramic", 25}, {"concrete", 1.5}};
        for (const auto& [n, k] : known)
            if (material == n) return k;
        return 0;
    }
    Json field() {
        Json d = object(), materials = object(), shapes = list(), parts = object(), sides = object();
        d.obj["schema"] = text("chora.field-v1");
        d.obj["name"] = text(title_);
        d.obj["solver"] = text("pcg_heat");
        P low{HUGE_VAL, HUGE_VAL}, high{-HUGE_VAL, -HUGE_VAL};
        for (const Element& e : e_)
            if (e.closed()) {
                low = {std::min(low.x, e.low.x), std::min(low.y, e.low.y)};
                high = {std::max(high.x, e.high.x), std::max(high.y, e.high.y)};
            }
        const double w = high.x - low.x, h = high.y - low.y;
        if (!(w > 0 && h > 0)) {
            problem("", "sketch.empty", "there is no solid with an area");
            for (const char* k : {"size", "cell"}) d.obj[k] = list({number(1), number(1), number(1)});
            d.obj["materials"] = materials;
            d.obj["shapes"] = shapes;
            return d;
        }
        double width = 0.1, depth = 0.01; // metres
        bool scaled = false, air = false, deep = false, heated = false;
        double airTemperature = 25, film = 10;
        for (Element& e : e_) {
            if (e.shape != Shape::Text || e.as == "label") continue;
            const auto ws = words(lower(e.text));
            for (std::size_t i = 0; i + 1 < ws.size(); ++i) {
                double v = 0;
                std::string unit;
                if (!leading(ws[i + 1], v, &unit)) continue;
                if ((ws[i] == "width" || ws[i] == "depth") && v > 0) {
                    if (unit.empty() && i + 2 < ws.size()) unit = ws[i + 2];
                    v *= unit == "mm" ? 1e-3 : unit == "cm" ? 1e-2 : 1;
                    (ws[i] == "width" ? width : depth) = v;
                    (ws[i] == "width" ? scaled : deep) = true;
                    e.as = "scale";
                } else if (ws[i] == "air") airTemperature = v, air = true, e.as = "surroundings";
                else if (ws[i] == "film" && v > 0) film = v, e.as = "surroundings";
            }
        }
        if (!scaled) problem("", "sketch.scale", "no text such as 'width 100 mm'; the drawing was taken as 100 mm wide");
        if (!air) problem("", "sketch.guess", "no text such as 'air 25'; the air has 25 degrees");
        const double cell = std::max(w, h) / 64, metre = width / w;
        const double nx = std::max(1.0, std::floor(w / cell + 0.5)) + 2, ny = std::max(1.0, std::floor(h / cell + 0.5)) + 2; // a cell of air around
        d.obj["size"] = list({number(nx), number(ny), number(1)});
        d.obj["cell"] = list({number(cell * metre), number(cell * metre), number(depth)});
        std::vector<Element*> solids;
        for (Element& e : e_)
            if (e.closed()) solids.push_back(&e);
        std::stable_sort(solids.begin(), solids.end(), [](const Element* a, const Element* b) { return a->size() > b->size(); }); // small ones lie on top
        for (Element* e : solids) {
            const auto ws = words(lower(e->text));
            double k = 0, watts = -1, limit = NAN;
            std::string material, called;
            for (std::size_t i = 0; i < ws.size(); ++i) {
                double v = 0;
                std::string unit;
                if (conductivity(ws[i]) > 0) material = ws[i], k = conductivity(ws[i]);
                else if (ws[i] == "limit" && i + 1 < ws.size() && leading(ws[i + 1], v)) limit = v, ++i;
                else if (leading(ws[i], v, &unit)) {
                    if (unit == "w" || (unit.empty() && i + 1 < ws.size() && ws[i + 1] == "w")) watts = v;
                    else if (unit == "w/mk" || (unit.empty() && i + 1 < ws.size() && ws[i + 1] == "w/mk")) k = v;
                } else if (called.empty() && ws[i] != "w" && ws[i] != "w/mk") called = ws[i];
            }
            e->name = named(called.empty() ? material : called, "solid");
            e->as = watts >= 0 ? "heat source" : "solid";
            if (material.empty()) material = e->name;
            if (!(k > 0)) k = 1, problem(e->id, "sketch.guess", "no known material; '" + material + "' conducts 1 W/(m K)");
            Json m = object();
            m.obj["conductivity"] = number(k);
            materials.obj[material] = m;
            const auto side = [&](double at, double from) { return (std::floor((at - from) / cell + 0.5) + 1) * cell * metre; };
            double x0 = side(e->low.x, low.x), x1 = side(e->high.x, low.x), y0 = side(-e->high.y, -high.y), y1 = side(-e->low.y, -high.y); // y points up in a field
            x1 = std::max(x1, x0 + cell * metre);
            y1 = std::max(y1, y0 + cell * metre);
            Json s = object();
            s.obj["from"] = list({number(x0), number(y0), number(0)});
            s.obj["to"] = list({number(x1), number(y1), number(depth)});
            s.obj["material"] = text(material);
            heated = heated || watts > 0;
            if (watts >= 0 || !std::isnan(limit)) {
                Json p = object();
                p.obj["watts"] = number(std::max(0.0, watts));
                if (!std::isnan(limit)) p.obj["limit"] = number(limit);
                parts.obj[e->name] = p;
                s.obj["part"] = text(e->name);
            }
            shapes.arr.push_back(s);
        }
        if (heated && !deep) problem("", "sketch.scale", "no text such as 'depth 20 mm'; all heat enters a slice 10 mm deep");
        for (Element& e : e_) {
            if (!e.open()) continue;
            double v = 0;
            bool found = false;
            for (const std::string& t : words(e.text)) found = found || leading(t, v);
            if (!found) {
                problem(e.id, "sketch.boundary", "a line along the border needs a temperature, as in 'fixed 20'");
                e.as = "nothing: no temperature";
                continue;
            }
            const P m = e.middle();
            const bool upright = e.high.y - e.low.y > e.high.x - e.low.x;
            // `front` and `back` are the lower and the upper side of the drawing, seen in a field's own axes.
            const std::string side = upright ? (m.x < low.x + w / 2 ? "left" : "right") : (m.y > low.y + h / 2 ? "front" : "back");
            Json s = object();
            s.obj["kind"] = text("fixed");
            s.obj["temperature"] = number(v);
            sides.obj[side] = s;
            e.as = "boundary";
            e.name = side;
        }
        // A fixed side touches the solids only without the cell of air between them.
        for (const auto& [name, unused] : sides.obj) {
            (void)unused;
            const std::size_t axis = name == "left" || name == "right" ? 0 : 1;
            const double full = d.obj["size"].arr[axis].num, c = cell * metre, edge = c;
            const bool start = name == "left" || name == "front";
            if (start)
                for (Json& s : shapes.arr) {
                    s.obj["from"].arr[axis].num = std::max(0.0, s.obj["from"].arr[axis].num - edge);
                    s.obj["to"].arr[axis].num -= edge;
                }
            d.obj["size"].arr[axis].num = full - 1;
        }
        Json a = object();
        a.obj["temperature"] = number(airTemperature);
        a.obj["film"] = number(film);
        d.obj["air"] = a;
        d.obj["materials"] = materials;
        d.obj["shapes"] = shapes;
        if (!parts.obj.empty()) d.obj["parts"] = parts;
        if (!sides.obj.empty()) d.obj["sides"] = sides;
        return d;
    }

    void tryModel(const Json& document) {
        std::string s;
        dump(document, s);
        try {
            dynamics::parseModel(s);
        } catch (const Error& e) {
            problem("", e.code(), e.detail());
        }
    }

    std::string kind_, title_;
    std::vector<Element> e_;
    double reach_ = 40; // how far a line may end from its shape
    bool lines_ = false;
    std::set<std::string> used_;
    std::vector<std::pair<std::string, std::string>> said_;
    Json problems_ = list();
};

} // namespace

std::string read(const std::string& json) { return Reader(json).answer(); }

} // namespace chora::sketch
