#pragma once

#include "common/Geometry.h"
#include "navmesh/NavMesh.h"
#include "scene/Scene.h"

#include <cstdint>
#include <string>
#include <vector>

namespace chora::render {

using Rgb = std::uint32_t; // 0xRRGGBB

// Flat-coloured triangles in output pixels, y down. All projection and shading happens here, on the
// CPU, so the GPU API only fills triangles.
struct Vertex {
    float x, y, z; // z in [0, 1], nearer is smaller
    std::uint8_t r, g, b, a;
};
struct Frame {
    int width = 0, height = 0;
    Rgb background = 0xffffff;
    std::vector<Vertex> solid;   // depth tested
    std::vector<Vertex> overlay; // painted in order on top
};

struct Callout {
    D2 at{}; // grid units
    std::string label;
    bool failed = true;
};
struct Heat {
    double originX = 0, originY = 0, cell = 0.5; // metres
    int width = 0, height = 0;
    std::vector<double> value;
    std::string unit;
};
struct Request {
    enum class View { Plan, Isometric, Heatmap };
    View view = View::Plan;
    int floor = 0;
    int width = 960, height = 600;
    std::string title;
    std::vector<Callout> callouts;
    std::vector<std::string> failedRooms;
    Heat heat; // Heatmap only
};
Frame draw(const Scene& scene, const std::vector<Room>& rooms, const Request& request);

struct Image {
    int width = 0, height = 0;
    std::vector<std::uint8_t> rgb;
    std::string renderer; // GL_RENDERER, e.g. "llvmpipe (LLVM 22.1.8, 128 bits)"
};
// Fills the frame with Mesa's llvmpipe through surfaceless EGL. Any other renderer, a missing EGL or a
// GL error throws Error("render.*"): there is no fallback that could yield a blank picture.
Image rasterize(const Frame& frame);
std::string pixelHash(const Image& image); // over the size and the RGB bytes

// PNG with a fixed encoder: same pixels, same bytes, no metadata.
std::string encodePng(int width, int height, const std::vector<std::uint8_t>& rgb);

} // namespace chora::render
