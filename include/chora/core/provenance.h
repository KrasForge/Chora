#pragma once

// Pure C++17 pre-flight provenance validator and cryptographic binding (CHORA-INV-03).
// Zero I/O, < 1 ms execution.

#include "chora/core/sha256.h"

#include <cstdint>
#include <string>
#include <vector>

namespace chora::core {

enum class SourceKind : std::uint8_t {
    AstExtracted = 0,
    MetronAttested = 1,
    NoesisCited = 2,
    MorpheLumped = 3,
    CallerAssumed = 4,
    Unbound = 5,
    Unknown = 6,
    LaplaceCalibrated = 7,
};

SourceKind parse_source_kind(const std::string& s);
const char* source_kind_name(SourceKind k);

struct ProvenancePolicy {
    bool allow_caller_assumed = false;
    bool halt_on_unbound = true;
};

struct ParameterSpec {
    std::string key;
    std::string type = "f64"; // f64, u64, i64, fixed_i128, fixed_u256, interval_f64
    bool has_value = false;
    double value_f64 = 0.0;
    std::string value_exact; // exact decimal string for fixed_i128/fixed_u256 or canonical value
    bool has_range = false;
    double range_lo = 0.0;
    double range_hi = 0.0;
    bool status_unbound = false;
    SourceKind source_kind = SourceKind::Unbound;
    std::string source_ref;
    std::string source_digest;
};

enum class PreflightStatus : std::uint8_t {
    Ok = 0,
    NeedsParameters = 1,
    ProvenanceRejected = 2,
};

struct PreflightReport {
    PreflightStatus status = PreflightStatus::Ok;
    std::vector<std::string> missing_parameters;
    std::vector<std::string> rejected_parameters;
    bool exploratory_assumptions = false;
    std::string input_provenance_merkle_root;
};

// Pure pre-flight provenance check + deterministic SHA-256 Merkle root over sorted parameters.
PreflightReport validate_provenance(const std::vector<ParameterSpec>& params,
                                    const ProvenancePolicy& policy);

// Pure canonical SHA-256 helpers (little-endian binary canonicalization, normalizing -0.0 -> +0.0).
std::uint64_t canonical_f64_bits(double v);
void sha256_update_u64_le(Sha256& h, std::uint64_t v);
void sha256_update_f64_le(Sha256& h, double v);
void sha256_update_str(Sha256& h, const std::string& s);

} // namespace chora::core
