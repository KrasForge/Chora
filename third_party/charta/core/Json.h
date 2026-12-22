#pragma once

#include "core/detail/MiniJson.h"

#include <string>

namespace IKore::json {

using Value = IKore::charta_internal::JsonValue;

inline bool parse(const std::string& src, Value& out, bool strictEof = true) {
    return IKore::charta_internal::parseJson(src, out, strictEof);
}

inline Value parseOrNull(const std::string& src, bool strictEof = false) {
    Value out;
    IKore::charta_internal::parseJson(src, out, strictEof);
    return out;
}

} // namespace IKore::json
