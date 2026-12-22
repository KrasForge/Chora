#pragma once

#include <cstdint>
#include <functional>

namespace IKore::ecs {

struct Entity {
    static constexpr std::uint32_t kInvalidIndex = 0xFFFFFFFFu;

    std::uint32_t index = 0;
    std::uint32_t generation = 0;

    static constexpr Entity invalid() noexcept { return {kInvalidIndex, 0}; }
    constexpr bool isValid() const noexcept { return index != kInvalidIndex; }

    constexpr bool operator==(Entity rhs) const noexcept {
        return index == rhs.index && generation == rhs.generation;
    }
    constexpr bool operator!=(Entity rhs) const noexcept { return !(*this == rhs); }
};

} // namespace IKore::ecs

namespace std {
template <>
struct hash<IKore::ecs::Entity> {
    std::size_t operator()(IKore::ecs::Entity entity) const noexcept {
        return (static_cast<std::size_t>(entity.generation) << 32) | entity.index;
    }
};
} // namespace std
