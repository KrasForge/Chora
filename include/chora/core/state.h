#pragma once

#include "chora/core/error.h"
#include "chora/core/sha256.h"

#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <vector>

// Entities and components as structure of arrays. A pool is a set of entities; each of its columns is one
// component, stored contiguously and aligned to a cache line. All columns of a world lie in one buffer, so
// a snapshot, a hash or a fork works on plain memory.
namespace chora {

inline constexpr std::size_t kCacheLine = 64;

template <typename T>
struct AlignedAllocator {
    using value_type = T;
    AlignedAllocator() = default;
    template <typename U>
    AlignedAllocator(const AlignedAllocator<U>&) {}
    T* allocate(std::size_t n) { return static_cast<T*>(::operator new(n * sizeof(T), std::align_val_t{kCacheLine})); }
    void deallocate(T* p, std::size_t) { ::operator delete(p, std::align_val_t{kCacheLine}); }
    template <typename U>
    bool operator==(const AlignedAllocator<U>&) const { return true; }
    template <typename U>
    bool operator!=(const AlignedAllocator<U>&) const { return false; }
};
using Cells = std::vector<double, AlignedAllocator<double>>;

struct Column {
    std::string name;
    std::size_t offset = 0, count = 0; // in cells
};

class Layout {
public:
    // Columns lie in the order in which they were added, so the caller fixes the canonical order.
    int add(std::string name, std::size_t count) {
        if (count == 0 || count > kMost) throw Error("state.size", "a pool has 1 to " + std::to_string(kMost) + " entities");
        if (find(name) >= 0) throw Error("state.duplicate", "'" + name + "' exists twice");
        constexpr std::size_t line = kCacheLine / sizeof(double);
        const std::size_t offset = (size_ + line - 1) / line * line;
        size_ = offset + count;
        if (size_ > kMost) throw Error("state.size", "the state is too large");
        columns_.push_back({std::move(name), offset, count});
        return static_cast<int>(columns_.size()) - 1;
    }
    int find(const std::string& name) const {
        for (std::size_t i = 0; i < columns_.size(); ++i)
            if (columns_[i].name == name) return static_cast<int>(i);
        return -1;
    }
    const std::vector<Column>& columns() const { return columns_; }
    const Column& operator[](int i) const { return columns_[static_cast<std::size_t>(i)]; }
    std::size_t size() const { return size_; } // cells, padding included

private:
    static constexpr std::size_t kMost = std::size_t{1} << 24;
    std::vector<Column> columns_;
    std::size_t size_ = 0;
};

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#error "state digests are defined over little-endian memory"
#endif
// Padding between columns is always zero, so the whole buffer is canonical.
inline Digest stateSha256(const Cells& cells) { return Sha256::of(cells.data(), cells.size() * sizeof(double)); }

} // namespace chora
