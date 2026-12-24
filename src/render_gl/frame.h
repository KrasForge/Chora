#pragma once

#include "chora/core/error.h"

#include <cstdint>
#include <string>
#include <vector>

namespace chora::render {

using Rgb = std::uint32_t; // 0xRRGGBB

// Flat-coloured triangles in output pixels, y down. All projection and shading happens on the CPU, so
// the GPU API only fills triangles.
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

struct Image {
    int width = 0, height = 0;
    std::vector<std::uint8_t> rgb;
    std::string renderer; // GL_RENDERER, e.g. "llvmpipe (LLVM 19.1.7, 128 bits)"
};
// Fills the frame with Mesa's llvmpipe through surfaceless EGL. Any other renderer, a missing EGL or a
// GL error throws Error("render.*"): there is no fallback that could yield a blank picture.
Image rasterize(const Frame& frame);
int checkShaders(); // compiles every shader of shaders.h and returns their number
std::string pixelHash(const Image& image); // over the size and the RGB bytes

// PNG with a fixed encoder: same pixels, same bytes, no metadata.
std::string encodePng(int width, int height, const std::vector<std::uint8_t>& rgb);

} // namespace chora::render
