#pragma once

#include <stdexcept>
#include <string>

namespace chora {

// Every rejection carries a stable code ("crs.unanchored") so callers can fail closed on the reason.
class Error : public std::runtime_error {
public:
    Error(std::string code, const std::string& detail)
        : std::runtime_error(code + ": " + detail), code_(std::move(code)), detail_(detail) {}
    const std::string& code() const noexcept { return code_; }
    const std::string& detail() const noexcept { return detail_; } // the message without the code

private:
    std::string code_, detail_;
};

} // namespace chora
