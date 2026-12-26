#include "chora/core/provenance.h"

#include <algorithm>
#include <cstring>

namespace chora::core {

SourceKind parse_source_kind(const std::string& s) {
    if (s == "ast_extracted") return SourceKind::AstExtracted;
    if (s == "metron_attested") return SourceKind::MetronAttested;
    if (s == "noesis_cited") return SourceKind::NoesisCited;
    if (s == "morphe_lumped") return SourceKind::MorpheLumped;
    if (s == "laplace_calibrated") return SourceKind::LaplaceCalibrated;
    if (s == "caller_assumed") return SourceKind::CallerAssumed;
    if (s == "unbound") return SourceKind::Unbound;
    return SourceKind::Unknown;
}

const char* source_kind_name(SourceKind k) {
    switch (k) {
    case SourceKind::AstExtracted: return "ast_extracted";
    case SourceKind::MetronAttested: return "metron_attested";
    case SourceKind::NoesisCited: return "noesis_cited";
    case SourceKind::MorpheLumped: return "morphe_lumped";
    case SourceKind::LaplaceCalibrated: return "laplace_calibrated";
    case SourceKind::CallerAssumed: return "caller_assumed";
    case SourceKind::Unbound: return "unbound";
    default: return "unknown";
    }
}

std::uint64_t canonical_f64_bits(double v) {
    if (v == 0.0) v = 0.0; // normalize -0.0 to +0.0
    if (v != v) return 0x7FF8000000000000ULL; // canonical quiet NaN
    std::uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

void sha256_update_u64_le(Sha256& h, std::uint64_t v) {
    std::uint8_t buf[8];
    for (int i = 0; i < 8; ++i) buf[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu);
    h.update(buf, sizeof(buf));
}

void sha256_update_f64_le(Sha256& h, double v) {
    sha256_update_u64_le(h, canonical_f64_bits(v));
}

void sha256_update_str(Sha256& h, const std::string& s) {
    sha256_update_u64_le(h, static_cast<std::uint64_t>(s.size()));
    if (!s.empty()) h.update(s.data(), s.size());
}

namespace {

bool is_valid_sha256_digest(const std::string& digest) {
    if (digest.size() != 7 + 64) return false;
    if (digest.compare(0, 7, "sha256:") != 0) return false;
    for (std::size_t i = 7; i < digest.size(); ++i) {
        const char c = digest[i];
        const bool is_hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!is_hex) return false;
    }
    return true;
}

Digest hash_param_leaf(const ParameterSpec& p) {
    Sha256 h;
    const char tag[] = "leaf:";
    h.update(tag, 5);
    sha256_update_str(h, p.key);
    sha256_update_str(h, p.type);
    sha256_update_str(h, source_kind_name(p.source_kind));
    sha256_update_str(h, p.source_ref);
    sha256_update_str(h, p.source_digest);
    sha256_update_u64_le(h, p.status_unbound ? 1ULL : 0ULL);
    sha256_update_u64_le(h, p.has_value ? 1ULL : 0ULL);
    if (p.has_value) {
        if (!p.value_exact.empty()) {
            sha256_update_str(h, p.value_exact);
        } else {
            sha256_update_f64_le(h, p.value_f64);
        }
    }
    sha256_update_u64_le(h, p.has_range ? 1ULL : 0ULL);
    if (p.has_range) {
        sha256_update_f64_le(h, p.range_lo);
        sha256_update_f64_le(h, p.range_hi);
    }
    return h.finish();
}

Digest hash_merkle_root(std::vector<Digest> level) {
    if (level.empty()) {
        const char empty_tag[] = "empty_provenance";
        return Sha256::of(empty_tag, sizeof(empty_tag) - 1);
    }
    while (level.size() > 1) {
        std::vector<Digest> next;
        next.reserve((level.size() + 1) / 2);
        for (std::size_t i = 0; i < level.size(); i += 2) {
            const Digest& left = level[i];
            const Digest& right = (i + 1 < level.size()) ? level[i + 1] : level[i];
            Sha256 h;
            const char tag[] = "node:";
            h.update(tag, 5);
            h.update(left.data(), left.size());
            h.update(right.data(), right.size());
            next.push_back(h.finish());
        }
        level = std::move(next);
    }
    return level.front();
}

} // namespace

PreflightReport validate_provenance(const std::vector<ParameterSpec>& params,
                                    const ProvenancePolicy& policy) {
    PreflightReport report;
    std::vector<const ParameterSpec*> sorted;
    sorted.reserve(params.size());
    for (const auto& p : params) sorted.push_back(&p);
    std::sort(sorted.begin(), sorted.end(), [](const ParameterSpec* a, const ParameterSpec* b) {
        return a->key < b->key;
    });

    std::vector<Digest> leaves;
    leaves.reserve(sorted.size());

    for (const ParameterSpec* p : sorted) {
        leaves.push_back(hash_param_leaf(*p));

        const bool is_unbound = p->status_unbound || p->source_kind == SourceKind::Unbound ||
                                (!p->has_value && !p->has_range);
        if (is_unbound) {
            report.missing_parameters.push_back(p->key);
            continue;
        }
        if (p->source_kind == SourceKind::Unknown) {
            report.rejected_parameters.push_back(p->key);
            continue;
        }
        if (p->source_kind == SourceKind::LaplaceCalibrated && !is_valid_sha256_digest(p->source_digest)) {
            report.rejected_parameters.push_back(p->key);
            continue;
        }
        if (p->source_kind == SourceKind::CallerAssumed) {
            report.exploratory_assumptions = true;
            if (!policy.allow_caller_assumed) {
                report.rejected_parameters.push_back(p->key);
            }
        }
    }

    report.input_provenance_merkle_root = hex(hash_merkle_root(std::move(leaves)));

    if (!report.missing_parameters.empty() && policy.halt_on_unbound) {
        report.status = PreflightStatus::NeedsParameters;
    } else if (!report.rejected_parameters.empty()) {
        report.status = PreflightStatus::ProvenanceRejected;
    } else {
        report.status = PreflightStatus::Ok;
    }
    return report;
}

} // namespace chora::core
