#include "render_gl/frame.h"
#include "render_gl/shaders.h"

#if defined(__linux__) && !defined(__ANDROID__)
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <iterator>
#include <mutex>
#include <unistd.h>
#endif

namespace chora::render {

#if defined(__linux__) && !defined(__ANDROID__)
namespace {

[[noreturn]] void fail(const std::string& what) { throw Error("render.failed", what); }

// The few EGL and OpenGL ES 3 entry points in use, declared here so that building needs no GL headers.
using Handle = void*;
struct Egl {
    void* lib = nullptr;
    void* (*GetProcAddress)(const char*) = nullptr;
    Handle (*GetPlatformDisplayEXT)(unsigned, void*, const std::int32_t*) = nullptr;
    unsigned (*Initialize)(Handle, std::int32_t*, std::int32_t*) = nullptr;
    unsigned (*Terminate)(Handle) = nullptr;
    unsigned (*BindAPI)(unsigned) = nullptr;
    unsigned (*ChooseConfig)(Handle, const std::int32_t*, Handle*, std::int32_t, std::int32_t*) = nullptr;
    Handle (*CreateContext)(Handle, Handle, Handle, const std::int32_t*) = nullptr;
    unsigned (*DestroyContext)(Handle, Handle) = nullptr;
    unsigned (*MakeCurrent)(Handle, Handle, Handle, Handle) = nullptr;
};
template <typename Fn>
void load(void* lib, Fn& fn, const char* name) {
    fn = reinterpret_cast<Fn>(dlsym(lib, name));
    if (!fn) throw Error("render.unavailable", std::string("libEGL has no ") + name);
}

const Egl& egl() {
    static Egl e;
    static std::once_flag once;
    std::call_once(once, [] {
        // Before the first load: Mesa rather than a vendor driver, llvmpipe rather than a GPU, and a
        // fixed vector width and instruction set so that every x86-64 machine runs the same code.
        const char* mesa = "/usr/share/glvnd/egl_vendor.d/50_mesa.json";
        if (access(mesa, R_OK) == 0) setenv("__EGL_VENDOR_LIBRARY_FILENAMES", mesa, 1);
        setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
        setenv("EGL_LOG_LEVEL", "fatal", 0); // or it reports the GPU that it is told not to use
        setenv("GALLIUM_DRIVER", "llvmpipe", 1);
        setenv("LP_NATIVE_VECTOR_WIDTH", "128", 1);
        setenv("GALLIUM_OVERRIDE_CPU_CAPS", "sse4.1", 1);
        void* lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib) throw Error("render.unavailable", "libEGL.so.1 is not installed");
        load(lib, e.GetProcAddress, "eglGetProcAddress");
        load(lib, e.Initialize, "eglInitialize");
        load(lib, e.Terminate, "eglTerminate");
        load(lib, e.BindAPI, "eglBindAPI");
        load(lib, e.ChooseConfig, "eglChooseConfig");
        load(lib, e.CreateContext, "eglCreateContext");
        load(lib, e.DestroyContext, "eglDestroyContext");
        load(lib, e.MakeCurrent, "eglMakeCurrent");
        e.GetPlatformDisplayEXT = reinterpret_cast<decltype(e.GetPlatformDisplayEXT)>(e.GetProcAddress("eglGetPlatformDisplayEXT"));
        if (!e.GetPlatformDisplayEXT) throw Error("render.unavailable", "EGL has no platform displays");
        e.lib = lib;
    });
    return e;
}

struct Gl {
    using U = unsigned;
    using I = int;
    const unsigned char* (*GetString)(U);
    U (*GetError)();
    void (*GenTextures)(I, U*);
    void (*GenFramebuffers)(I, U*);
    void (*BindFramebuffer)(U, U);
    void (*GenRenderbuffers)(I, U*);
    void (*BindRenderbuffer)(U, U);
    void (*RenderbufferStorage)(U, U, I, I);
    void (*FramebufferRenderbuffer)(U, U, U, U);
    U (*CheckFramebufferStatus)(U);
    U (*CreateShader)(U);
    void (*ShaderSource)(U, I, const char* const*, const I*);
    void (*CompileShader)(U);
    void (*GetShaderiv)(U, U, I*);
    U (*CreateProgram)();
    void (*AttachShader)(U, U);
    void (*BindAttribLocation)(U, U, const char*);
    void (*LinkProgram)(U);
    void (*GetProgramiv)(U, U, I*);
    void (*UseProgram)(U);
    I (*GetUniformLocation)(U, const char*);
    void (*Uniform2f)(I, float, float);
    void (*GenBuffers)(I, U*);
    void (*BindBuffer)(U, U);
    void (*BufferData)(U, std::ptrdiff_t, const void*, U);
    void (*EnableVertexAttribArray)(U);
    void (*VertexAttribPointer)(U, I, U, unsigned char, I, const void*);
    void (*Viewport)(I, I, I, I);
    void (*ClearColor)(float, float, float, float);
    void (*Clear)(U);
    void (*Enable)(U);
    void (*Disable)(U);
    void (*DepthFunc)(U);
    void (*DrawArrays)(U, I, I);
    void (*Finish)();
    void (*PixelStorei)(U, I);
    void (*ReadPixels)(I, I, I, I, U, U, void*);

    explicit Gl(const Egl& e) {
#define CHORA_GL(name)                                                             \
    name = reinterpret_cast<decltype(name)>(e.GetProcAddress("gl" #name));         \
    if (!name) throw Error("render.unavailable", "OpenGL ES has no gl" #name)
        CHORA_GL(GetString); CHORA_GL(GetError); CHORA_GL(GenTextures); CHORA_GL(GenFramebuffers); CHORA_GL(BindFramebuffer);
        CHORA_GL(GenRenderbuffers); CHORA_GL(BindRenderbuffer); CHORA_GL(RenderbufferStorage); CHORA_GL(FramebufferRenderbuffer);
        CHORA_GL(CheckFramebufferStatus); CHORA_GL(CreateShader); CHORA_GL(ShaderSource); CHORA_GL(CompileShader); CHORA_GL(GetShaderiv);
        CHORA_GL(CreateProgram); CHORA_GL(AttachShader); CHORA_GL(BindAttribLocation); CHORA_GL(LinkProgram); CHORA_GL(GetProgramiv);
        CHORA_GL(UseProgram); CHORA_GL(GetUniformLocation); CHORA_GL(Uniform2f); CHORA_GL(GenBuffers); CHORA_GL(BindBuffer);
        CHORA_GL(BufferData); CHORA_GL(EnableVertexAttribArray); CHORA_GL(VertexAttribPointer); CHORA_GL(Viewport); CHORA_GL(ClearColor);
        CHORA_GL(Clear); CHORA_GL(Enable); CHORA_GL(Disable); CHORA_GL(DepthFunc); CHORA_GL(DrawArrays); CHORA_GL(Finish);
        CHORA_GL(PixelStorei); CHORA_GL(ReadPixels);
#undef CHORA_GL
    }
};

struct Context { // destroying the context frees every GL object made in it
    const Egl& e;
    Handle display = nullptr, context = nullptr;
    explicit Context(const Egl& api) : e(api) {
        display = e.GetPlatformDisplayEXT(0x31DD /* EGL_PLATFORM_SURFACELESS_MESA */, nullptr, nullptr);
        std::int32_t major = 0, minor = 0;
        if (!display || !e.Initialize(display, &major, &minor)) {
            display = nullptr;
            throw Error("render.unavailable", "surfaceless EGL display cannot be opened");
        }
    }
    void create() {
        const std::int32_t want[] = {0x3033, 1 /* pbuffer */, 0x3040, 0x40 /* ES3 */, 0x3038};
        Handle config = nullptr;
        std::int32_t n = 0;
        if (!e.BindAPI(0x30A0 /* OpenGL ES */) || !e.ChooseConfig(display, want, &config, 1, &n) || n < 1) fail("no EGL configuration for OpenGL ES 3");
        const std::int32_t version[] = {0x3098, 3, 0x3038};
        context = e.CreateContext(display, config, nullptr, version);
        if (!context || !e.MakeCurrent(display, nullptr, nullptr, context)) fail("no OpenGL ES 3 context");
    }
    ~Context() {
        if (!display) return;
        e.MakeCurrent(display, nullptr, nullptr, nullptr);
        if (context) e.DestroyContext(display, context);
        e.Terminate(display);
    }
};

unsigned link(const Gl& gl, const shaders::Source& source) {
    const auto compile = [&](unsigned type, const char* src) {
        const unsigned s = gl.CreateShader(type);
        gl.ShaderSource(s, 1, &src, nullptr);
        gl.CompileShader(s);
        int ok = 0;
        gl.GetShaderiv(s, 0x8B81, &ok);
        if (!ok) fail(std::string("shader '") + source.name + "' does not compile");
        return s;
    };
    const unsigned prog = gl.CreateProgram();
    gl.AttachShader(prog, compile(0x8B31, source.vertex));
    gl.AttachShader(prog, compile(0x8B30, source.fragment));
    if (&source == &shaders::kAll[0]) {
        gl.BindAttribLocation(prog, 0, "p");
        gl.BindAttribLocation(prog, 1, "c");
    }
    gl.LinkProgram(prog);
    int linked = 0;
    gl.GetProgramiv(prog, 0x8B82, &linked);
    if (!linked) fail(std::string("shader program '") + source.name + "' does not link");
    return prog;
}

} // namespace

int checkShaders() {
    Context ctx(egl());
    ctx.create();
    const Gl gl(egl());
    for (const shaders::Source& s : shaders::kAll) link(gl, s);
    return static_cast<int>(std::size(shaders::kAll));
}

Image rasterize(const Frame& frame) {
    constexpr int kSuper = 2; // samples per axis, averaged in integers below
    if (frame.width < 64 || frame.height < 64 || frame.width > 2048 || frame.height > 2048) throw Error("render.size", "picture must be 64 to 2048 pixels a side");
    if (frame.solid.empty() && frame.overlay.empty()) throw Error("render.empty", "nothing to draw");
    static std::mutex one;
    const std::lock_guard<std::mutex> lock(one);
    const Egl& e = egl();
    Context ctx(e);
    ctx.create();
    const Gl gl(e);

    Image out;
    out.width = frame.width;
    out.height = frame.height;
    const unsigned char* name = gl.GetString(0x1F01);
    out.renderer = name ? reinterpret_cast<const char*>(name) : "";
    if (out.renderer.rfind("llvmpipe", 0) != 0) throw Error("render.wrong_driver", "expected llvmpipe, got '" + out.renderer + "'");

    const int w = frame.width * kSuper, h = frame.height * kSuper;
    unsigned fbo = 0, rb[2] = {0, 0};
    gl.GenFramebuffers(1, &fbo);
    gl.BindFramebuffer(0x8D40, fbo);
    gl.GenRenderbuffers(2, rb);
    gl.BindRenderbuffer(0x8D41, rb[0]);
    gl.RenderbufferStorage(0x8D41, 0x8058 /* RGBA8 */, w, h);
    gl.FramebufferRenderbuffer(0x8D40, 0x8CE0, 0x8D41, rb[0]);
    gl.BindRenderbuffer(0x8D41, rb[1]);
    gl.RenderbufferStorage(0x8D41, 0x81A6 /* DEPTH_COMPONENT24 */, w, h);
    gl.FramebufferRenderbuffer(0x8D40, 0x8D00, 0x8D41, rb[1]);
    if (gl.CheckFramebufferStatus(0x8D40) != 0x8CD5) fail("framebuffer is incomplete");

    const unsigned prog = link(gl, shaders::kAll[0]);
    gl.UseProgram(prog);
    gl.Uniform2f(gl.GetUniformLocation(prog, "s"), 2.0f / static_cast<float>(frame.width), 2.0f / static_cast<float>(frame.height));

    gl.Viewport(0, 0, w, h);
    gl.Disable(0x0BD0); // dithering
    gl.ClearColor(static_cast<float>(frame.background >> 16 & 255) / 255.0f, static_cast<float>(frame.background >> 8 & 255) / 255.0f,
                  static_cast<float>(frame.background & 255) / 255.0f, 1.0f);
    gl.Clear(0x4000 | 0x0100);
    unsigned vbo = 0;
    gl.GenBuffers(1, &vbo);
    gl.BindBuffer(0x8892, vbo);
    gl.EnableVertexAttribArray(0);
    gl.EnableVertexAttribArray(1);
    gl.VertexAttribPointer(0, 3, 0x1406, 0, sizeof(Vertex), nullptr);
    gl.VertexAttribPointer(1, 4, 0x1401, 1, sizeof(Vertex), reinterpret_cast<const void*>(std::size_t{12}));
    const auto pass = [&](const std::vector<Vertex>& v) {
        if (v.empty()) return;
        gl.BufferData(0x8892, static_cast<std::ptrdiff_t>(v.size() * sizeof(Vertex)), v.data(), 0x88E4);
        gl.DrawArrays(4, 0, static_cast<int>(v.size()));
    };
    gl.Enable(0x0B71); // depth test
    gl.DepthFunc(0x0203);
    pass(frame.solid);
    gl.Disable(0x0B71);
    pass(frame.overlay);
    gl.Finish();

    std::vector<std::uint8_t> big(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4);
    gl.PixelStorei(0x0D05, 1);
    gl.ReadPixels(0, 0, w, h, 0x1908, 0x1401, big.data());
    if (const unsigned err = gl.GetError()) fail("OpenGL error " + std::to_string(err));

    out.rgb.resize(static_cast<std::size_t>(frame.width) * static_cast<std::size_t>(frame.height) * 3);
    bool drawn = false;
    const std::uint8_t bg[3] = {static_cast<std::uint8_t>(frame.background >> 16), static_cast<std::uint8_t>(frame.background >> 8),
                                static_cast<std::uint8_t>(frame.background)};
    for (int y = 0; y < frame.height; ++y)
        for (int x = 0; x < frame.width; ++x)
            for (int c = 0; c < 3; ++c) {
                unsigned sum = kSuper * kSuper / 2;
                for (int sy = 0; sy < kSuper; ++sy)
                    for (int sx = 0; sx < kSuper; ++sx) // GL rows run bottom-up
                        sum += big[(static_cast<std::size_t>(h - 1 - (y * kSuper + sy)) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x * kSuper + sx)) * 4 + static_cast<std::size_t>(c)];
                const auto v = static_cast<std::uint8_t>(sum / (kSuper * kSuper));
                out.rgb[(static_cast<std::size_t>(y) * static_cast<std::size_t>(frame.width) + static_cast<std::size_t>(x)) * 3 + static_cast<std::size_t>(c)] = v;
                drawn = drawn || v != bg[c];
            }
    if (!drawn) fail("the picture came out blank");
    return out;
}

#else

int checkShaders() { throw Error("render.unavailable", "rendering needs surfaceless EGL, which this platform does not have"); }
Image rasterize(const Frame&) { throw Error("render.unavailable", "rendering needs surfaceless EGL, which this platform does not have"); }

#endif

} // namespace chora::render
