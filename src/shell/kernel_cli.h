#pragma once

#include <string>
#include <vector>

namespace chora::shell {

// CLI entrypoints for ADR-0017 chora.model-v1 & chora.csr-v1 subcommands.
int cmd_validate_model(const std::vector<std::string>& args, const char* argv0);
int cmd_run_sweep(const std::vector<std::string>& args, const char* argv0);
int cmd_analyze_csr(const std::vector<std::string>& args, const char* argv0);

// Self-hash executing binary bytes (SHA-256 hex).
std::string binary_sha256(const char* argv0);

} // namespace chora::shell
