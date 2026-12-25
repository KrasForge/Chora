#include "chora/core/csr_kernel.h"

#include <cmath>
#include <cstring>

namespace chora::core::csr {

namespace {

inline void write_u32_le(std::uint8_t* dst, std::uint32_t v) {
    dst[0] = static_cast<std::uint8_t>(v & 0xFFu);
    dst[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
}

inline void write_u64_le(std::uint8_t* dst, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) dst[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu);
}

inline void write_f32_le(std::uint8_t* dst, float f) {
    if (f == 0.0f) f = 0.0f; // normalize -0.0f -> +0.0f
    std::uint32_t bits = 0;
    std::memcpy(&bits, &f, 4);
    write_u32_le(dst, bits);
}

inline std::uint32_t read_u32_le(const std::uint8_t* src) {
    return static_cast<std::uint32_t>(src[0]) |
           (static_cast<std::uint32_t>(src[1]) << 8) |
           (static_cast<std::uint32_t>(src[2]) << 16) |
           (static_cast<std::uint32_t>(src[3]) << 24);
}

inline std::uint64_t read_u64_le(const std::uint8_t* src) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(src[i]) << (8 * i);
    return v;
}

inline float read_f32_le(const std::uint8_t* src) {
    const std::uint32_t bits = read_u32_le(src);
    float f = 0.0f;
    std::memcpy(&f, &bits, 4);
    return f;
}

} // namespace

std::vector<std::uint8_t> encode_choravp1_records(const std::vector<ChoraVp1Record>& records,
                                                  const std::array<std::uint8_t, 32>& graph_sha256,
                                                  std::uint32_t flags) {
    const std::size_t total_bytes = 64ULL + 64ULL * records.size();
    std::vector<std::uint8_t> out(total_bytes, 0);

    // 64-byte header
    static constexpr char kMagic[8] = {'C', 'H', 'O', 'R', 'A', 'V', 'P', '1'};
    std::memcpy(out.data(), kMagic, 8);
    write_u32_le(out.data() + 8, 1u); // version
    write_u32_le(out.data() + 12, flags);
    write_u64_le(out.data() + 16, static_cast<std::uint64_t>(records.size()));
    std::memcpy(out.data() + 24, graph_sha256.data(), 32);
    write_u64_le(out.data() + 56, 0ULL);

    // 64-byte aligned records
    for (std::size_t i = 0; i < records.size(); ++i) {
        const auto& r = records[i];
        if (!std::isfinite(r.x) || !std::isfinite(r.y) || !std::isfinite(r.z) ||
            !std::isfinite(r.radius) || !std::isfinite(r.score) ||
            !std::isfinite(r.secondary) || !std::isfinite(r.weight) || !std::isfinite(r.margin)) {
            throw Error("choravp1.nonfinite", "non-finite float in ChoraVp1Record");
        }
        std::uint8_t* p = out.data() + 64ULL * (i + 1);
        write_u32_le(p + 0, r.record_type);
        write_u32_le(p + 4, r.id);
        write_u32_le(p + 8, r.aux_id);
        write_u32_le(p + 12, r.flags);
        write_f32_le(p + 16, r.x);
        write_f32_le(p + 20, r.y);
        write_f32_le(p + 24, r.z);
        write_f32_le(p + 28, r.radius);
        write_f32_le(p + 32, r.score);
        write_f32_le(p + 36, r.secondary);
        write_f32_le(p + 40, r.weight);
        write_f32_le(p + 44, r.margin);
        write_u32_le(p + 48, r.cluster_id);
        write_u32_le(p + 52, r.color_rgba);
        write_u32_le(p + 56, r.degree);
        write_u32_le(p + 60, r.reserved0);
    }
    return out;
}

std::vector<ChoraVp1Record> decode_choravp1_records(const void* data, std::size_t size,
                                                    ChoraVp1Header* out_header) {
    if (!data || size < 64 || (size % 64) != 0) {
        throw Error("choravp1.size", "CHORAVP1 frame must be a non-empty multiple of 64 bytes");
    }
    const auto* buf = static_cast<const std::uint8_t*>(data);
    if (std::memcmp(buf, "CHORAVP1", 8) != 0) {
        throw Error("choravp1.magic", "invalid CHORAVP1 magic header");
    }
    ChoraVp1Header hdr;
    hdr.version = read_u32_le(buf + 8);
    if (hdr.version != 1u) {
        throw Error("choravp1.version", "unsupported CHORAVP1 version");
    }
    hdr.flags = read_u32_le(buf + 12);
    hdr.record_count = read_u64_le(buf + 16);
    std::memcpy(hdr.graph_sha256.data(), buf + 24, 32);
    hdr.reserved = read_u64_le(buf + 56);

    if (64ULL + hdr.record_count * 64ULL != size) {
        throw Error("choravp1.count", "CHORAVP1 record count does not match frame size");
    }
    if (out_header) *out_header = hdr;

    std::vector<ChoraVp1Record> records(static_cast<std::size_t>(hdr.record_count));
    for (std::size_t i = 0; i < records.size(); ++i) {
        const std::uint8_t* p = buf + 64ULL * (i + 1);
        auto& r = records[i];
        r.record_type = read_u32_le(p + 0);
        r.id = read_u32_le(p + 4);
        r.aux_id = read_u32_le(p + 8);
        r.flags = read_u32_le(p + 12);
        r.x = read_f32_le(p + 16);
        r.y = read_f32_le(p + 20);
        r.z = read_f32_le(p + 24);
        r.radius = read_f32_le(p + 28);
        r.score = read_f32_le(p + 32);
        r.secondary = read_f32_le(p + 36);
        r.weight = read_f32_le(p + 40);
        r.margin = read_f32_le(p + 44);
        r.cluster_id = read_u32_le(p + 48);
        r.color_rgba = read_u32_le(p + 52);
        r.degree = read_u32_le(p + 56);
        r.reserved0 = read_u32_le(p + 60);
        if (!std::isfinite(r.x) || !std::isfinite(r.y) || !std::isfinite(r.z) ||
            !std::isfinite(r.radius) || !std::isfinite(r.score) ||
            !std::isfinite(r.secondary) || !std::isfinite(r.weight) || !std::isfinite(r.margin)) {
            throw Error("choravp1.nonfinite", "decoded non-finite float in CHORAVP1 record");
        }
    }
    return records;
}

} // namespace chora::core::csr
