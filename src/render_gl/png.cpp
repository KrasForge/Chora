#include "chora/core/sha256.h"
#include "render_gl/frame.h"

#include <array>
#include <cstring>

namespace chora::render {
namespace {

struct Bits {
    std::string& out;
    std::uint32_t acc = 0;
    int n = 0;
    void put(std::uint32_t v, int count) { // least significant bit first
        acc |= v << n;
        n += count;
        while (n >= 8) {
            out += static_cast<char>(acc & 0xff);
            acc >>= 8;
            n -= 8;
        }
    }
    void code(std::uint32_t v, int count) { // Huffman codes go most significant bit first
        std::uint32_t r = 0;
        for (int i = 0; i < count; ++i) r |= (v >> i & 1u) << (count - 1 - i);
        put(r, count);
    }
    void symbol(int s) { // fixed Huffman table of RFC 1951
        if (s < 144) code(static_cast<std::uint32_t>(0x30 + s), 8);
        else if (s < 256) code(static_cast<std::uint32_t>(0x190 + s - 144), 9);
        else if (s < 280) code(static_cast<std::uint32_t>(s - 256), 7);
        else code(static_cast<std::uint32_t>(0xc0 + s - 280), 8);
    }
    void flush() {
        if (n) put(0, 8 - n);
    }
};

std::string deflate(const std::string& in) {
    static constexpr int kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static constexpr int kLenBits[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static constexpr int kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    std::string out;
    Bits b{out};
    b.put(1, 1); // last block
    b.put(1, 2); // fixed codes
    std::vector<std::int32_t> head(1u << 15, -1);
    const auto n = in.size();
    const auto byte = [&](std::size_t i) { return static_cast<std::uint32_t>(static_cast<unsigned char>(in[i])); };
    for (std::size_t i = 0; i < n;) {
        std::size_t len = 0, dist = 0;
        if (i + 4 <= n) {
            const std::uint32_t key = byte(i) | byte(i + 1) << 8 | byte(i + 2) << 16 | byte(i + 3) << 24;
            std::int32_t& slot = head[key * 2654435761u >> 17];
            if (slot >= 0 && i - static_cast<std::size_t>(slot) <= 32768) {
                const auto from = static_cast<std::size_t>(slot);
                while (len < 258 && i + len < n && in[from + len] == in[i + len]) ++len;
                dist = i - from;
            }
            slot = static_cast<std::int32_t>(i);
        }
        if (len < 4) {
            b.symbol(static_cast<int>(byte(i++)));
            continue;
        }
        int l = 28;
        while (kLenBase[l] > static_cast<int>(len)) --l;
        b.symbol(257 + l);
        b.put(static_cast<std::uint32_t>(static_cast<int>(len) - kLenBase[l]), kLenBits[l]);
        int d = 29;
        while (kDistBase[d] > static_cast<int>(dist)) --d;
        b.code(static_cast<std::uint32_t>(d), 5);
        b.put(static_cast<std::uint32_t>(static_cast<int>(dist) - kDistBase[d]), d < 4 ? 0 : d / 2 - 1);
        i += len;
    }
    b.symbol(256);
    b.flush();
    return out;
}

void be32(std::string& s, std::uint32_t v) {
    for (int i = 3; i >= 0; --i) s += static_cast<char>(v >> (8 * i) & 0xff);
}
void chunk(std::string& out, const char* type, const std::string& body) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    be32(out, static_cast<std::uint32_t>(body.size()));
    const std::string data = std::string(type, 4) + body;
    std::uint32_t crc = 0xffffffffu;
    for (char c : data) crc = table[(crc ^ static_cast<unsigned char>(c)) & 0xff] ^ (crc >> 8);
    out += data;
    be32(out, ~crc);
}

} // namespace

std::string encodePng(int width, int height, const std::vector<std::uint8_t>& rgb) {
    const std::size_t row = static_cast<std::size_t>(width) * 3;
    if (width < 1 || height < 1 || rgb.size() != row * static_cast<std::size_t>(height)) throw Error("render.png", "image size does not match its data");
    std::string rawBytes;
    rawBytes.reserve((row + 1) * static_cast<std::size_t>(height));
    std::uint32_t a = 1, b = 0;
    for (std::size_t y = 0; y < static_cast<std::size_t>(height); ++y) {
        rawBytes += '\0'; // no filter
        rawBytes.append(reinterpret_cast<const char*>(rgb.data() + y * row), row);
    }
    for (char c : rawBytes) {
        a = (a + static_cast<unsigned char>(c)) % 65521;
        b = (b + a) % 65521;
    }
    std::string out("\x89PNG\r\n\x1a\n", 8), head;
    be32(head, static_cast<std::uint32_t>(width));
    be32(head, static_cast<std::uint32_t>(height));
    head += std::string("\x08\x02\x00\x00\x00", 5); // 8 bit RGB
    chunk(out, "IHDR", head);
    std::string z("\x78\x01", 2);
    z += deflate(rawBytes);
    be32(z, b << 16 | a);
    chunk(out, "IDAT", z);
    chunk(out, "IEND", "");
    return out;
}

std::string pixelHash(const Image& im) {
    Sha256 h;
    h.update(std::to_string(im.width) + "x" + std::to_string(im.height) + ":rgb8:");
    h.update(im.rgb.data(), im.rgb.size());
    return hex(h.finish());
}

} // namespace chora::render
