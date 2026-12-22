#pragma once

#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace IKore::charta_internal {

struct JsonValue {
    enum class Type { Null, Bool, Num, Str, Arr, Obj };

    Type type = Type::Null;
    bool boolean = false;
    double num = 0.0;
    std::string str;
    std::vector<JsonValue> arr;
    std::map<std::string, JsonValue> obj;

    bool isNum() const { return type == Type::Num; }
    bool isStr() const { return type == Type::Str; }
    bool isArr() const { return type == Type::Arr; }
    bool isObj() const { return type == Type::Obj; }

    double asNum() const { return type == Type::Num ? num : 0.0; }

    double asNumber() const {
        if (type == Type::Num) return num;
        if (type == Type::Str) return std::strtod(str.c_str(), nullptr);
        return 0.0;
    }

    const std::string& asStr() const {
        static const std::string kEmpty;
        return type == Type::Str ? str : kEmpty;
    }

    std::size_t size() const { return type == Type::Arr ? arr.size() : 0; }

    const JsonValue& operator[](std::size_t idx) const {
        static const JsonValue kNull;
        return (type == Type::Arr && idx < arr.size()) ? arr[idx] : kNull;
    }

    bool has(const std::string& key) const {
        return type == Type::Obj && obj.find(key) != obj.end();
    }

    const JsonValue& at(const std::string& key) const {
        static const JsonValue kNull;
        if (type != Type::Obj) return kNull;
        const auto it = obj.find(key);
        return it != obj.end() ? it->second : kNull;
    }
};

class MiniJsonParser {
public:
    explicit MiniJsonParser(const std::string& text) : text_(text) {}

    bool parse(JsonValue& dst, bool strictEof = true) {
        if (!readValue(dst)) return false;
        skipWs();
        return !strictEof || pos_ == text_.size();
    }

private:
    void skipWs() {
        while (pos_ < text_.size() && std::isspace(static_cast<unsigned char>(text_[pos_]))) ++pos_;
    }

    bool readBool(JsonValue& dst) {
        if (text_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            dst.type = JsonValue::Type::Bool;
            dst.boolean = true;
            return true;
        }
        if (text_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            dst.type = JsonValue::Type::Bool;
            dst.boolean = false;
            return true;
        }
        return false;
    }

    bool readValue(JsonValue& dst) {
        dst = JsonValue{};
        skipWs();
        if (pos_ >= text_.size()) return false;
        const char ch = text_[pos_];
        if (ch == '{' || ch == '[') {
            if (depth_ >= kMaxDepth) return false; // nesting is recursion, so bound the stack
            ++depth_;
            const bool ok = ch == '{' ? readObject(dst) : readArray(dst);
            --depth_;
            return ok;
        }
        if (ch == '"') {
            dst.type = JsonValue::Type::Str;
            return readString(dst.str);
        }
        if (ch == 't' || ch == 'f') return readBool(dst);
        if (ch == 'n') {
            if (text_.compare(pos_, 4, "null") == 0) {
                pos_ += 4;
                dst.type = JsonValue::Type::Null;
                return true;
            }
            return false;
        }
        return readNumber(dst);
    }

    bool readString(std::string& dst) {
        if (pos_ >= text_.size() || text_[pos_] != '"') return false;
        ++pos_;
        dst.clear();
        while (pos_ < text_.size() && text_[pos_] != '"') {
            const char ch = text_[pos_++];
            if (ch == '\\' && pos_ < text_.size()) {
                const char esc = text_[pos_++];
                if (esc == 'n') dst.push_back('\n');
                else if (esc == 't') dst.push_back('\t');
                else if (esc == 'r') dst.push_back('\r');
                else dst.push_back(esc);
            } else {
                dst.push_back(ch);
            }
        }
        if (pos_ < text_.size() && text_[pos_] == '"') {
            ++pos_;
            return true;
        }
        return false;
    }

    bool readNumber(JsonValue& dst) {
        const char* start = text_.c_str() + pos_;
        char* end = nullptr;
        const double val = std::strtod(start, &end);
        if (end == start) return false;
        pos_ = static_cast<std::size_t>(end - text_.c_str());
        dst.type = JsonValue::Type::Num;
        dst.num = val;
        return true;
    }

    bool readArray(JsonValue& dst) {
        dst.type = JsonValue::Type::Arr;
        dst.arr.clear();
        ++pos_;
        skipWs();
        if (pos_ < text_.size() && text_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (pos_ < text_.size()) {
            JsonValue elem;
            if (!readValue(elem)) return false;
            dst.arr.push_back(std::move(elem));
            skipWs();
            if (pos_ >= text_.size()) return false;
            if (text_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (text_[pos_] == ']') {
                ++pos_;
                return true;
            }
            return false;
        }
        return false;
    }

    bool readObject(JsonValue& dst) {
        dst.type = JsonValue::Type::Obj;
        dst.obj.clear();
        ++pos_;
        skipWs();
        if (pos_ < text_.size() && text_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (pos_ < text_.size()) {
            skipWs();
            std::string key;
            if (!readString(key)) return false;
            skipWs();
            if (pos_ >= text_.size() || text_[pos_] != ':') return false;
            ++pos_;
            JsonValue val;
            if (!readValue(val)) return false;
            dst.obj.emplace(std::move(key), std::move(val));
            skipWs();
            if (pos_ >= text_.size()) return false;
            if (text_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (text_[pos_] == '}') {
                ++pos_;
                return true;
            }
            return false;
        }
        return false;
    }

    static constexpr int kMaxDepth = 200;

    const std::string& text_;
    std::size_t pos_ = 0;
    int depth_ = 0;
};

inline bool parseJson(const std::string& src, JsonValue& out, bool strictEof = true) {
    return MiniJsonParser(src).parse(out, strictEof);
}

inline void appendEscapedJson(std::string& dst, const std::string& src) {
    for (char ch : src) {
        if (ch == '"') dst += "\\\"";
        else if (ch == '\\') dst += "\\\\";
        else if (ch == '\n') dst += "\\n";
        else if (ch == '\t') dst += "\\t";
        else if (ch == '\r') dst += "\\r";
        else dst.push_back(ch);
    }
}

inline std::string escapeJson(const std::string& src) {
    std::string out;
    out.reserve(src.size());
    appendEscapedJson(out, src);
    return out;
}

inline void appendCompactNum(std::string& dst, double val, int precision = 6, double intCap = 1e15) {
    char tmp[48];
    if (std::isfinite(val) && val == std::floor(val) && std::fabs(val) < intCap) {
        std::snprintf(tmp, sizeof(tmp), "%lld", static_cast<long long>(val));
    } else {
        std::snprintf(tmp, sizeof(tmp), "%.*g", precision, val);
    }
    dst += tmp;
}

inline std::string compactNum(double val, int precision = 6, double intCap = 1e15) {
    std::string out;
    appendCompactNum(out, val, precision, intCap);
    return out;
}

} // namespace IKore::charta_internal
