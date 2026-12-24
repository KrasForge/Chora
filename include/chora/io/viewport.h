#pragma once

#include "chora/core/error.h"

#include <cstdint>
#include <string>
#include <vector>

// chora.viewport-v1: what a canvas draws, as buffers that go to the GPU without conversion.
//
//   bytes 0 to 7     "CHORAVP1"
//   bytes 8 to 11    length H of the header, little-endian
//   bytes 12 to 15   zero
//   16 to 16 + H     header: JSON as in schemas/chora.viewport-v1.json
//   then             sections, each at a multiple of 64 bytes, zero bytes between them, little-endian values
//
// A receiver can use every section in place, for example as a Float32Array over the buffer it got.
namespace chora::viewport {

enum class Type { F32, U32, U8 };
inline std::size_t sizeOf(Type t) { return t == Type::U8 ? 1 : 4; }

struct Section {
    std::string name;
    Type type = Type::F32;
    std::uint32_t components = 1;
    std::uint64_t count = 0;
    const void* data = nullptr; // when reading, a place in the given buffer
    std::uint64_t bytes() const { return count * components * sizeOf(type); }
};
struct Frame {
    std::string kind; // graph, timeline or field
    std::uint64_t tick = 0;
    std::string digest; // state_xxh64 or empty
    std::vector<Section> sections;
    const Section* find(const std::string& name) const;
};

std::string write(const Frame& frame);
// Checks everything before use: sizes, names, types, that sections do not overlap or leave the buffer, that
// numbers are finite, and that edges name nodes that exist.
Frame read(const void* data, std::size_t size);

} // namespace chora::viewport
