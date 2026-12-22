#pragma once

#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>
#include <vector>

namespace IKore::ecs {

using ComponentId = std::uint32_t;
inline constexpr ComponentId kInvalidComponent = 0xFFFFFFFFu;

struct ComponentInfo {
    std::size_t size = 0;
    std::size_t align = 0;
    void (*moveConstruct)(void*, void*) = nullptr;
    void (*destroy)(void*) = nullptr;
};

template <typename T>
const ComponentInfo& componentInfo() {
    static const ComponentInfo meta{
        sizeof(T),
        alignof(T),
        +[](void* to, void* from) { ::new (to) T(std::move(*static_cast<T*>(from))); },
        +[](void* addr) { static_cast<T*>(addr)->~T(); },
    };
    return meta;
}

inline std::vector<const ComponentInfo*>& componentRegistry() {
    static std::vector<const ComponentInfo*> table;
    return table;
}

template <typename T>
ComponentId componentId() {
    static const ComponentId assigned = []() -> ComponentId {
        auto& table = componentRegistry();
        const auto next = static_cast<ComponentId>(table.size());
        table.push_back(&componentInfo<T>());
        return next;
    }();
    return assigned;
}

inline const ComponentInfo* componentInfoById(ComponentId id) {
    return componentRegistry()[id];
}

} // namespace IKore::ecs
