#pragma once

#include "common/Geometry.h"

#include <array>
#include <cstdint>
#include <utility>
#include <vector>

namespace chora {

struct Segment {
    P2 a, b;
};

// Splits segments until they only meet at endpoints. New points are rounded to the grid, which can
// bend a segment by one unit (0.1 mm); the pass repeats until nothing crosses.
// Throws limit.crossings when they meet more than 100,000 times.
std::vector<Segment> arrange(std::vector<Segment> segments);

// Constrained Delaunay triangulation of a rectangle holding all points. Exact predicates and a fixed
// insertion order make the result a function of the input set, not of its order.
class Cdt {
public:
    struct Tri {
        std::array<std::int32_t, 3> v; // counter-clockwise
        std::array<std::int32_t, 3> n; // neighbour across the edge opposite v[i], -1 at the hull
        std::array<bool, 3> fixed{};   // edge opposite v[i] is a constraint
    };
    // `segments` must come from arrange().
    Cdt(P2 lo, P2 hi, const std::vector<Segment>& segments);

    const std::vector<P2>& points() const { return pts_; }
    const std::vector<Tri>& triangles() const { return tris_; }

private:
    std::int32_t locate(P2 p, std::int32_t hint) const;
    void insert(std::int32_t v);
    void legalize(std::vector<std::pair<std::int32_t, int>>& stack);
    bool flip(std::int32_t t, int e);
    void constrain(std::int32_t a, std::int32_t b);
    int indexOf(std::int32_t t, std::int32_t v) const;
    int edgeTo(std::int32_t t, std::int32_t nb) const;
    bool findEdge(std::int32_t a, std::int32_t b, std::int32_t& t, int& e) const;
    std::vector<std::int32_t> star(std::int32_t v) const;

    std::vector<P2> pts_;
    std::vector<Tri> tris_;
    std::vector<std::int32_t> vt_; // some triangle at each vertex
    std::int32_t last_ = 0;
};

} // namespace chora
