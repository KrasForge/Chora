#pragma once

#include "render_gl/frame.h"

#include <cstdint>
#include <string>
#include <vector>

// Pictures as triangles, computed on the CPU. The same input gives the same triangles on every machine.
namespace chora::render {

// One panel. Panels of a chart lie below each other; each has its own scale.
struct Panel {
    std::string x, y;            // names of the axes
    std::vector<double> xs, ys;  // a value that is not finite breaks the line
    bool line = true;            // else single points
    std::vector<double> marks;   // vertical lines, for example the tick of a breach
    std::int64_t at = -1;        // a point to point out
};
Frame drawChart(int width, int height, const std::string& title, const std::vector<Panel>& panels);

// A layer of a grid, x fastest and y up. Cells without a number stay white.
struct Slice {
    std::uint32_t nx = 0, ny = 0;
    double dx = 1, dy = 1;       // size of a cell in metres
    std::vector<double> values;
    double low = 0, high = 1;    // of the colours
    bool centred = false;        // two colours around zero, for sound; else one from light to dark
    std::string x, y, unit;
};
Frame drawSlice(int width, int height, const std::string& title, const Slice& slice);

struct GraphView {
    const float* position = nullptr;        // two for each node
    const float* size = nullptr;            // or null; 1 is an average node
    const std::uint32_t* cluster = nullptr; // or null
    std::size_t nodes = 0;
    const std::uint32_t* edge = nullptr;    // two node numbers for each edge
    std::size_t edges = 0;
    std::int64_t focus = -1;                // a cluster that fills the picture
};
Frame drawGraph(int width, int height, const std::string& title, const GraphView& graph);

} // namespace chora::render
