#pragma once

#include <cmath>
#include <memory>

namespace IKore::ecs {

struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;

    Vec3 operator+(const Vec3& rhs) const noexcept { return {x + rhs.x, y + rhs.y, z + rhs.z}; }
    Vec3 operator-(const Vec3& rhs) const noexcept { return {x - rhs.x, y - rhs.y, z - rhs.z}; }
    Vec3 operator*(float k) const noexcept { return {x * k, y * k, z * k}; }

    Vec3& operator+=(const Vec3& rhs) noexcept {
        x += rhs.x;
        y += rhs.y;
        z += rhs.z;
        return *this;
    }
    Vec3& operator*=(float k) noexcept {
        x *= k;
        y *= k;
        z *= k;
        return *this;
    }

    float lengthSquared() const noexcept { return x * x + y * y + z * z; }
    float length() const noexcept { return std::sqrt(lengthSquared()); }

    Vec3 normalized() const noexcept {
        const float mag = length();
        return mag > 0.0f ? Vec3{x / mag, y / mag, z / mag} : Vec3{};
    }
};

struct Transform {
    Vec3 position{};
    Vec3 rotation{};
    Vec3 scale{1.0f, 1.0f, 1.0f};
};

struct Velocity {
    Vec3 linear{};
    Vec3 angular{};
};

struct RigidBody {
    Vec3 acceleration{};
    float mass = 1.0f;
    float damping = 0.0f;
    bool kinematic = false;
};

struct AIAgent {
    Vec3 target{};
    float speed = 1.0f;
    float arriveRadius = 0.05f;
    bool active = true;
};

struct Legacy {
    std::shared_ptr<void> handle;
};

} // namespace IKore::ecs
