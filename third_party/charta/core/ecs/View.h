#pragma once

#include "core/ecs/Archetype.h"
#include "core/ecs/Component.h"
#include "core/ecs/Entity.h"
#include "core/ecs/Registry.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace IKore::ecs {

template <typename... Include>
class View {
    static_assert(sizeof...(Include) > 0, "View requires at least one component type");

public:
    explicit View(Registry& reg) : reg_(reg) {}

    template <typename... Exclude>
    View& exclude() {
        (excluded_.push_back(componentId<Exclude>()), ...);
        return *this;
    }

    template <typename Fn>
    void each(Fn&& fn) {
        const std::array<ComponentId, sizeof...(Include)> wanted{componentId<Include>()...};
        for (const auto& archPtr : reg_.archetypes_) {
            Archetype& arch = *archPtr;
            std::array<Column*, sizeof...(Include)> cols{};
            bool ok = true;
            for (std::size_t i = 0; i < wanted.size(); ++i) {
                const int idx = arch.columnIndex(wanted[i]);
                if (idx < 0) {
                    ok = false;
                    break;
                }
                cols[i] = &arch.columns[idx];
            }
            if (!ok) continue;
            for (ComponentId ex : excluded_) {
                if (arch.has(ex)) {
                    ok = false;
                    break;
                }
            }
            if (!ok) continue;

            for (std::size_t r = 0; r < arch.entities.size(); ++r) {
                const std::uint32_t slot = arch.entities[r];
                dispatch(fn, Entity{slot, reg_.slots_[slot].gen}, cols, r,
                         std::index_sequence_for<Include...>{});
            }
        }
    }

    std::size_t count() {
        std::size_t n = 0;
        each([&](Entity, Include&...) { ++n; });
        return n;
    }

private:
    template <typename Fn, std::size_t... Is>
    static void dispatch(Fn& fn, Entity e, const std::array<Column*, sizeof...(Include)>& cols,
                         std::size_t row, std::index_sequence<Is...>) {
        fn(e, *static_cast<Include*>(cols[Is]->at(row))...);
    }

    Registry& reg_;
    std::vector<ComponentId> excluded_;
};

template <typename... Include>
View<Include...> Registry::view() {
    return View<Include...>(*this);
}

} // namespace IKore::ecs
