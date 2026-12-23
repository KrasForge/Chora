#pragma once

#include "scene/Scene.h"

#include <array>
#include <cstdint>
#include <vector>

namespace chora {

using V3 = std::array<double, 3>;

struct RayHit {
    double t = 0;
    std::int32_t triangle = -1; // index into the input soup
};

// Bounding volume hierarchy split at the median centroid of the longest axis, ties by triangle index.
// Edge tests use one antisymmetric expression, so a ray through a shared edge hits at least one side.
class Bvh {
public:
    explicit Bvh(const std::vector<Triangle>& triangles);
    // Nearest hit with tMin < t < tMax; equal distances go to the lowest triangle index.
    RayHit nearest(const V3& origin, const V3& dir, double tMin, double tMax) const;
    bool occluded(const V3& from, const V3& to) const; // anything strictly between the two points
    // The same answer, faster for rays that resemble the previous one: the leaf that blocked it is tried
    // first. Start with -1. Its box lies in those of its ancestors, so the full search would reach it too.
    bool occluded(const V3& from, const V3& to, std::int32_t& lastLeaf) const;

    static bool intersect(const Triangle& tri, const V3& o, const V3& d, double& t);

private:
    struct Node {
        std::array<float, 3> lo, hi; // rounded outward
        std::int32_t first;          // child index, or first triangle of a leaf
        std::int32_t count;          // 0 for inner nodes
    };
    void build(std::int32_t node, std::int32_t first, std::int32_t count);
    template <typename Visit>
    bool traverse(std::int32_t root, const V3& o, const V3& d, double tMin, double& tMax, Visit&& visit) const;

    std::vector<Triangle> tris_;
    std::vector<std::int32_t> order_;
    std::vector<V3> centroids_;
    std::vector<Node> nodes_;
};

} // namespace chora
