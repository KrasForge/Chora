#pragma once

#include <cstdint>
#include <cstring>

// XXH64 (Yann Collet, BSD licence), written from its specification. It tells states apart quickly. It does
// not resist tampering, so receipts use SHA-256.
namespace chora {

inline std::uint64_t xxh64(const void* data, std::size_t len, std::uint64_t seed = 0) {
    constexpr std::uint64_t p1 = 0x9E3779B185EBCA87ull, p2 = 0xC2B2AE3D27D4EB4Full, p3 = 0x165667B19E3779F9ull,
                            p4 = 0x85EBCA77C2B2AE63ull, p5 = 0x27D4EB2F165667C5ull;
    const auto rotl = [](std::uint64_t x, int r) { return (x << r) | (x >> (64 - r)); };
    const auto round = [&](std::uint64_t acc, std::uint64_t v) { return rotl(acc + v * p2, 31) * p1; };
    const auto* p = static_cast<const std::uint8_t*>(data);
    const std::uint8_t* const end = p + len;
    const auto r64 = [](const std::uint8_t* q) {
        std::uint64_t v;
        std::memcpy(&v, q, 8);
        return v;
    };
    std::uint64_t h;
    if (len >= 32) {
        std::uint64_t v[4] = {seed + p1 + p2, seed + p2, seed, seed - p1};
        for (; end - p >= 32; p += 32)
            for (int i = 0; i < 4; ++i) v[i] = round(v[i], r64(p + 8 * i));
        h = rotl(v[0], 1) + rotl(v[1], 7) + rotl(v[2], 12) + rotl(v[3], 18);
        for (std::uint64_t x : v) h = (h ^ round(0, x)) * p1 + p4;
    } else {
        h = seed + p5;
    }
    h += len;
    for (; end - p >= 8; p += 8) h = rotl(h ^ round(0, r64(p)), 27) * p1 + p4;
    if (end - p >= 4) {
        std::uint32_t v;
        std::memcpy(&v, p, 4);
        h = rotl(h ^ (v * p1), 23) * p2 + p3;
        p += 4;
    }
    for (; p < end; ++p) h = rotl(h ^ (*p * p5), 11) * p1;
    h = (h ^ (h >> 33)) * p2;
    h = (h ^ (h >> 29)) * p3;
    return h ^ (h >> 32);
}

} // namespace chora
