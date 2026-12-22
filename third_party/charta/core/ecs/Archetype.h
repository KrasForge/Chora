#pragma once

#include "core/ecs/Component.h"
#include "core/ecs/Entity.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>
#include <vector>

namespace IKore::ecs {

class Column {
public:
    Column() = default;
    explicit Column(const ComponentInfo* meta) : meta_(meta) {}

    Column(const Column&) = delete;
    Column& operator=(const Column&) = delete;

    Column(Column&& rhs) noexcept
        : meta_(std::exchange(rhs.meta_, nullptr)),
          buf_(std::exchange(rhs.buf_, nullptr)),
          len_(std::exchange(rhs.len_, 0)),
          cap_(std::exchange(rhs.cap_, 0)) {}

    Column& operator=(Column&& rhs) noexcept {
        if (this != &rhs) {
            clearBuffer();
            meta_ = std::exchange(rhs.meta_, nullptr);
            buf_ = std::exchange(rhs.buf_, nullptr);
            len_ = std::exchange(rhs.len_, 0);
            cap_ = std::exchange(rhs.cap_, 0);
        }
        return *this;
    }

    ~Column() { clearBuffer(); }

    std::size_t size() const noexcept { return len_; }
    const ComponentInfo* info() const noexcept { return meta_; }
    void* at(std::size_t idx) const noexcept { return buf_ + idx * meta_->size; }

    std::size_t pushMove(void* src) {
        if (len_ == cap_) grow(cap_ ? cap_ * 2 : 4);
        meta_->moveConstruct(at(len_), src);
        return len_++;
    }

    void removeSwap(std::size_t idx) {
        const std::size_t tail = len_ - 1;
        meta_->destroy(at(idx));
        if (idx != tail) {
            meta_->moveConstruct(at(idx), at(tail));
            meta_->destroy(at(tail));
        }
        --len_;
    }

private:
    void grow(std::size_t nextCap) {
        auto* nextBuf = static_cast<std::byte*>(
            ::operator new(nextCap * meta_->size, std::align_val_t{meta_->align}));
        for (std::size_t i = 0; i < len_; ++i) {
            void* oldSlot = at(i);
            meta_->moveConstruct(nextBuf + i * meta_->size, oldSlot);
            meta_->destroy(oldSlot);
        }
        if (buf_) ::operator delete(buf_, std::align_val_t{meta_->align});
        buf_ = nextBuf;
        cap_ = nextCap;
    }

    void clearBuffer() noexcept {
        if (!buf_) return;
        for (std::size_t i = 0; i < len_; ++i) meta_->destroy(at(i));
        ::operator delete(buf_, std::align_val_t{meta_->align});
        buf_ = nullptr;
        len_ = 0;
        cap_ = 0;
    }

    const ComponentInfo* meta_ = nullptr;
    std::byte* buf_ = nullptr;
    std::size_t len_ = 0;
    std::size_t cap_ = 0;
};

struct Archetype {
    std::vector<ComponentId> signature; // sorted ascending
    std::vector<Column> columns;
    std::vector<std::uint32_t> entities;

    int columnIndex(ComponentId id) const noexcept {
        auto it = std::lower_bound(signature.begin(), signature.end(), id);
        if (it == signature.end() || *it != id) return -1;
        return static_cast<int>(it - signature.begin());
    }

    bool has(ComponentId id) const noexcept { return columnIndex(id) >= 0; }
    std::size_t rows() const noexcept { return entities.size(); }

    std::uint32_t removeRow(std::size_t row) {
        for (auto& col : columns) col.removeSwap(row);
        std::uint32_t movedEntity = Entity::kInvalidIndex;
        if (row + 1 < entities.size()) {
            movedEntity = entities.back();
            entities[row] = movedEntity;
        }
        entities.pop_back();
        return movedEntity;
    }
};

} // namespace IKore::ecs
