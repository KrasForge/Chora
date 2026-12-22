#pragma once

#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <string>

namespace IKore::world::detail {

inline std::string xmlAttr(const std::string& attrs, const std::string& key) {
    std::size_t scan = 0;
    const auto isWs = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
    while ((scan = attrs.find(key, scan)) != std::string::npos) {
        const bool leftOk = scan == 0 || isWs(attrs[scan - 1]);
        std::size_t cur = scan + key.size();
        while (cur < attrs.size() && isWs(attrs[cur])) ++cur;
        if (leftOk && cur < attrs.size() && attrs[cur] == '=') {
            ++cur;
            while (cur < attrs.size() && isWs(attrs[cur])) ++cur;
            if (cur < attrs.size() && (attrs[cur] == '"' || attrs[cur] == '\'')) {
                const char quote = attrs[cur++];
                const std::size_t close = attrs.find(quote, cur);
                if (close != std::string::npos) return attrs.substr(cur, close - cur);
            }
        }
        scan += key.size();
    }
    return {};
}

inline double xmlDouble(const std::string& text, double fallback = 0.0) {
    if (text.empty()) return fallback;
    char* end = nullptr;
    const double val = std::strtod(text.c_str(), &end);
    return end == text.c_str() ? fallback : val;
}

inline int xmlInt(const std::string& text, int fallback = 0) {
    if (text.empty()) return fallback;
    char* end = nullptr;
    const long val = std::strtol(text.c_str(), &end, 10);
    return end == text.c_str() ? fallback : static_cast<int>(val);
}

inline std::string xmlTagAttrs(const std::string& xml, std::size_t openLt, std::size_t& afterGt) {
    const std::size_t closeGt = xml.find('>', openLt);
    if (closeGt == std::string::npos) {
        afterGt = xml.size();
        return {};
    }
    afterGt = closeGt + 1;
    std::size_t cur = openLt + 1;
    while (cur < closeGt && !std::isspace(static_cast<unsigned char>(xml[cur]))) ++cur;
    std::size_t end = closeGt;
    if (end > cur && xml[end - 1] == '/') --end;
    return xml.substr(cur, end - cur);
}

} // namespace IKore::world::detail
