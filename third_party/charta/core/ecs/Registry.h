#pragma once

#include "core/ecs/Archetype.h"
#include "core/ecs/Component.h"
#include "core/ecs/Entity.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace IKore::ecs {

template <typename... Include>
class View;

class Registry {
public:
    Registry() : root_(ensureArchetype({})) {}

    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;

    Entity create() {
        std::uint32_t slot = 0;
        if (recycled_.empty()) {
            slot = static_cast<std::uint32_t>(slots_.size());
            slots_.emplace_back();
        } else {
            slot = recycled_.back();
            recycled_.pop_back();
        }
        auto& entry = slots_[slot];
        entry.live = true;
        entry.arch = root_;
        entry.row = static_cast<std::uint32_t>(root_->entities.size());
        root_->entities.push_back(slot);
        return {slot, entry.gen};
    }

    bool isValid(Entity e) const noexcept {
        return e.index < slots_.size() && slots_[e.index].live && slots_[e.index].gen == e.generation;
    }

    void destroy(Entity e) {
        if (!isValid(e)) return;
        auto& entry = slots_[e.index];
        const std::uint32_t swapped = entry.arch->removeRow(entry.row);
        if (swapped != Entity::kInvalidIndex) slots_[swapped].row = entry.row;
        entry.live = false;
        entry.arch = nullptr;
        ++entry.gen;
        recycled_.push_back(e.index);
    }

    template <typename T>
    bool has(Entity e) const {
        return isValid(e) && slots_[e.index].arch->has(componentId<T>());
    }

    template <typename T>
    T& add(Entity e, T val = {}) {
        const ComponentId cid = componentId<T>();
        auto& entry = slots_[e.index];
        if (const int col = entry.arch->columnIndex(cid); col >= 0) {
            auto& existing = *static_cast<T*>(entry.arch->columns[col].at(entry.row));
            existing = std::move(val);
            return existing;
        }
        auto nextSig = entry.arch->signature;
        nextSig.insert(std::lower_bound(nextSig.begin(), nextSig.end(), cid), cid);
        relocate(e.index, ensureArchetype(std::move(nextSig)), cid, &val);
        return get<T>(e);
    }

    template <typename T>
    void remove(Entity e) {
        const ComponentId cid = componentId<T>();
        auto* src = slots_[e.index].arch;
        if (!src->has(cid)) return;
        std::vector<ComponentId> nextSig;
        nextSig.reserve(src->signature.size() - 1);
        for (ComponentId id : src->signature) {
            if (id != cid) nextSig.push_back(id);
        }
        relocate(e.index, ensureArchetype(std::move(nextSig)), kInvalidComponent, nullptr);
    }

    template <typename T>
    T& get(Entity e) {
        const auto& entry = slots_[e.index];
        return *static_cast<T*>(entry.arch->columns[entry.arch->columnIndex(componentId<T>())].at(entry.row));
    }

    template <typename T>
    const T& get(Entity e) const {
        const auto& entry = slots_[e.index];
        return *static_cast<const T*>(
            entry.arch->columns[entry.arch->columnIndex(componentId<T>())].at(entry.row));
    }

    std::size_t aliveCount() const noexcept { return slots_.size() - recycled_.size(); }
    std::size_t archetypeCount() const noexcept { return archetypes_.size(); }

    // Handle bookkeeping without component data: enough to rebuild identical Entity handles, and the
    // same future handles, in a registry whose components are restored separately.
    struct EntityTable {
        std::vector<std::uint32_t> generations;
        std::vector<std::uint8_t> live;
        std::vector<std::uint32_t> recycled;
    };

    EntityTable entityTable() const {
        EntityTable t;
        t.generations.reserve(slots_.size());
        t.live.reserve(slots_.size());
        for (const Slot& s : slots_) {
            t.generations.push_back(s.gen);
            t.live.push_back(s.live ? 1 : 0);
        }
        t.recycled = recycled_;
        return t;
    }

    // Drops every entity and component, then recreates the table's live entities without components.
    void resetTo(const EntityTable& table) {
        slots_.clear();
        recycled_ = table.recycled;
        bySig_.clear();
        archetypes_.clear();
        root_ = ensureArchetype({});
        slots_.resize(table.generations.size());
        for (std::uint32_t i = 0; i < slots_.size(); ++i) {
            slots_[i].gen = table.generations[i];
            if (!table.live[i]) continue;
            slots_[i].live = true;
            slots_[i].arch = root_;
            slots_[i].row = static_cast<std::uint32_t>(root_->entities.size());
            root_->entities.push_back(i);
        }
    }

    template <typename... Include>
    View<Include...> view();

private:
    template <typename...>
    friend class View;

    struct Slot {
        std::uint32_t gen = 0;
        std::uint32_t row = 0;
        Archetype* arch = nullptr;
        bool live = false;
    };

    Archetype* ensureArchetype(std::vector<ComponentId> sig) {
        if (auto it = bySig_.find(sig); it != bySig_.end()) return it->second;
        auto node = std::make_unique<Archetype>();
        node->columns.reserve(sig.size());
        for (ComponentId id : sig) node->columns.emplace_back(componentInfoById(id));
        node->signature = sig;
        Archetype* raw = node.get();
        bySig_.emplace(std::move(sig), raw);
        archetypes_.push_back(std::move(node));
        return raw;
    }

    void relocate(std::uint32_t slot, Archetype* dst, ComponentId addedId, void* addedPtr) {
        auto& entry = slots_[slot];
        Archetype* src = entry.arch;
        const std::size_t oldRow = entry.row;
        for (std::size_t i = 0; i < dst->signature.size(); ++i) {
            const ComponentId id = dst->signature[i];
            void* payload = (id == addedId) ? addedPtr : src->columns[src->columnIndex(id)].at(oldRow);
            dst->columns[i].pushMove(payload);
        }
        const auto dstRow = static_cast<std::uint32_t>(dst->entities.size());
        dst->entities.push_back(slot);
        if (const std::uint32_t swapped = src->removeRow(oldRow); swapped != Entity::kInvalidIndex) {
            slots_[swapped].row = static_cast<std::uint32_t>(oldRow);
        }
        entry.arch = dst;
        entry.row = dstRow;
    }

    std::vector<Slot> slots_;
    std::vector<std::uint32_t> recycled_;
    std::vector<std::unique_ptr<Archetype>> archetypes_;
    std::map<std::vector<ComponentId>, Archetype*> bySig_;
    Archetype* root_ = nullptr;
};

} // namespace IKore::ecs
