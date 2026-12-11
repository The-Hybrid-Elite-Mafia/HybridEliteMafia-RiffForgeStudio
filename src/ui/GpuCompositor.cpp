#include "ui/GpuCompositor.hpp"
#include "ui/Theme.hpp"

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif
#include <GL/gl.h>

#include <cmath>
#include <cstddef>
#include <cstring>

#ifndef APIENTRY
#  define APIENTRY
#endif

namespace hem::ui {

namespace {

// ---- OpenGL entry points past 1.1, looked up at init ----------------------
// GL 1.1 calls (textures, clear, viewport, draw arrays, read pixels) link
// directly against opengl32 / libGL; everything newer comes from the loader.
using GLchar_     = char;
using GLsizeiptr_ = std::ptrdiff_t;

constexpr GLenum kFramebuffer         = 0x8D40;
constexpr GLenum kFramebufferBinding  = 0x8CA6;
constexpr GLenum kColorAttachment0    = 0x8CE0;
constexpr GLenum kFramebufferComplete = 0x8CD5;
constexpr GLenum kVertexShader        = 0x8B31;
constexpr GLenum kFragmentShader      = 0x8B30;
constexpr GLenum kCompileStatus       = 0x8B81;
constexpr GLenum kLinkStatus          = 0x8B82;
constexpr GLenum kArrayBuffer         = 0x8892;
constexpr GLenum kArrayBufferBinding  = 0x8894;
constexpr GLenum kStreamDraw          = 0x88E0;
constexpr GLenum kTexture0            = 0x84C0;
constexpr GLenum kActiveTexture       = 0x84E0;
constexpr GLenum kClampToEdge         = 0x812F;
constexpr GLenum kCurrentProgram      = 0x8B8D;
constexpr GLenum kVertexArrayBinding  = 0x85B5;
constexpr GLenum kRgba8               = 0x8058;

struct GlFns {
    void   (APIENTRY* GenFramebuffers)(GLsizei, GLuint*) = nullptr;
    void   (APIENTRY* DeleteFramebuffers)(GLsizei, const GLuint*) = nullptr;
    void   (APIENTRY* BindFramebuffer)(GLenum, GLuint) = nullptr;
    void   (APIENTRY* FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint) = nullptr;
    GLenum (APIENTRY* CheckFramebufferStatus)(GLenum) = nullptr;
    GLuint (APIENTRY* CreateShader)(GLenum) = nullptr;
    void   (APIENTRY* ShaderSource)(GLuint, GLsizei, const GLchar_* const*, const GLint*) = nullptr;
    void   (APIENTRY* CompileShader)(GLuint) = nullptr;
    void   (APIENTRY* GetShaderiv)(GLuint, GLenum, GLint*) = nullptr;
    void   (APIENTRY* GetShaderInfoLog)(GLuint, GLsizei, GLsizei*, GLchar_*) = nullptr;
    void   (APIENTRY* DeleteShader)(GLuint) = nullptr;
    GLuint (APIENTRY* CreateProgram)() = nullptr;
    void   (APIENTRY* AttachShader)(GLuint, GLuint) = nullptr;
    void   (APIENTRY* BindAttribLocation)(GLuint, GLuint, const GLchar_*) = nullptr;
    void   (APIENTRY* BindFragDataLocation)(GLuint, GLuint, const GLchar_*) = nullptr;
    void   (APIENTRY* LinkProgram)(GLuint) = nullptr;
    void   (APIENTRY* GetProgramiv)(GLuint, GLenum, GLint*) = nullptr;
    void   (APIENTRY* GetProgramInfoLog)(GLuint, GLsizei, GLsizei*, GLchar_*) = nullptr;
    void   (APIENTRY* DeleteProgram)(GLuint) = nullptr;
    void   (APIENTRY* UseProgram)(GLuint) = nullptr;
    GLint  (APIENTRY* GetUniformLocation)(GLuint, const GLchar_*) = nullptr;
    void   (APIENTRY* Uniform1i)(GLint, GLint) = nullptr;
    void   (APIENTRY* Uniform2f)(GLint, GLfloat, GLfloat) = nullptr;
    void   (APIENTRY* GenVertexArrays)(GLsizei, GLuint*) = nullptr;
    void   (APIENTRY* DeleteVertexArrays)(GLsizei, const GLuint*) = nullptr;
    void   (APIENTRY* BindVertexArray)(GLuint) = nullptr;
    void   (APIENTRY* GenBuffers)(GLsizei, GLuint*) = nullptr;
    void   (APIENTRY* DeleteBuffers)(GLsizei, const GLuint*) = nullptr;
    void   (APIENTRY* BindBuffer)(GLenum, GLuint) = nullptr;
    void   (APIENTRY* BufferData)(GLenum, GLsizeiptr_, const void*, GLenum) = nullptr;
    void   (APIENTRY* BufferSubData)(GLenum, std::ptrdiff_t, GLsizeiptr_, const void*) = nullptr;
    void   (APIENTRY* EnableVertexAttribArray)(GLuint) = nullptr;
    void   (APIENTRY* VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*) = nullptr;
    void   (APIENTRY* ActiveTexture)(GLenum) = nullptr;
    void   (APIENTRY* BlendFuncSeparate)(GLenum, GLenum, GLenum, GLenum) = nullptr;
};

GlFns g;

template <typename Fn>
bool load(Fn& fn, GpuCompositor::ProcLoader loader, const char* name, std::string& missing) {
    void* p = loader(name);
    if (!p) { missing += missing.empty() ? name : std::string(", ") + name; return false; }
    fn = reinterpret_cast<Fn>(p);
    return true;
}

bool loadAll(GpuCompositor::ProcLoader loader, std::string& missing) {
    bool ok = true;
    ok &= load(g.GenFramebuffers,         loader, "glGenFramebuffers",         missing);
    ok &= load(g.DeleteFramebuffers,      loader, "glDeleteFramebuffers",      missing);
    ok &= load(g.BindFramebuffer,         loader, "glBindFramebuffer",         missing);
    ok &= load(g.FramebufferTexture2D,    loader, "glFramebufferTexture2D",    missing);
    ok &= load(g.CheckFramebufferStatus,  loader, "glCheckFramebufferStatus",  missing);
    ok &= load(g.CreateShader,            loader, "glCreateShader",            missing);
    ok &= load(g.ShaderSource,            loader, "glShaderSource",            missing);
    ok &= load(g.CompileShader,           loader, "glCompileShader",           missing);
    ok &= load(g.GetShaderiv,             loader, "glGetShaderiv",             missing);
    ok &= load(g.GetShaderInfoLog,        loader, "glGetShaderInfoLog",        missing);
    ok &= load(g.DeleteShader,            loader, "glDeleteShader",            missing);
    ok &= load(g.CreateProgram,           loader, "glCreateProgram",           missing);
    ok &= load(g.AttachShader,            loader, "glAttachShader",            missing);
    ok &= load(g.BindAttribLocation,      loader, "glBindAttribLocation",      missing);
    ok &= load(g.BindFragDataLocation,    loader, "glBindFragDataLocation",    missing);
    ok &= load(g.LinkProgram,             loader, "glLinkProgram",             missing);
    ok &= load(g.GetProgramiv,            loader, "glGetProgramiv",            missing);
    ok &= load(g.GetProgramInfoLog,       loader, "glGetProgramInfoLog",       missing);
    ok &= load(g.DeleteProgram,           loader, "glDeleteProgram",           missing);
    ok &= load(g.UseProgram,              loader, "glUseProgram",              missing);
    ok &= load(g.GetUniformLocation,      loader, "glGetUniformLocation",      missing);
    ok &= load(g.Uniform1i,               loader, "glUniform1i",               missing);
    ok &= load(g.Uniform2f,               loader, "glUniform2f",               missing);
    ok &= load(g.GenVertexArrays,         loader, "glGenVertexArrays",         missing);
    ok &= load(g.DeleteVertexArrays,      loader, "glDeleteVertexArrays",      missing);
    ok &= load(g.BindVertexArray,         loader, "glBindVertexArray",         missing);
    ok &= load(g.GenBuffers,              loader, "glGenBuffers",              missing);
    ok &= load(g.DeleteBuffers,           loader, "glDeleteBuffers",           missing);
    ok &= load(g.BindBuffer,              loader, "glBindBuffer",              missing);
    ok &= load(g.BufferData,              loader, "glBufferData",              missing);
    ok &= load(g.BufferSubData,           loader, "glBufferSubData",           missing);
    ok &= load(g.EnableVertexAttribArray, loader, "glEnableVertexAttribArray", missing);
    ok &= load(g.VertexAttribPointer,     loader, "glVertexAttribPointer",     missing);
    ok &= load(g.ActiveTexture,           loader, "glActiveTexture",           missing);
    ok &= load(g.BlendFuncSeparate,       loader, "glBlendFuncSeparate",       missing);
    return ok;
}

const char* const kVertexSrc = R"(#version 150
in vec2  aPos;
in vec4  aRect;
in vec4  aColor;
in float aMode;
in vec2  aTexSize;
uniform vec2 uCanvas;
flat out vec4  vRect;
flat out vec4  vColor;
flat out float vMode;
flat out vec2  vTexSize;
void main() {
    vRect = aRect; vColor = aColor; vMode = aMode; vTexSize = aTexSize;
    // Canvas row 0 lands on framebuffer row 0, so the finished texture has
    // the same row order as the CPU buffer (canvas top first).
    gl_Position = vec4(aPos / uCanvas * 2.0 - 1.0, 0.0, 1.0);
}
)";

// Image mode reproduces Renderer::drawSprite's integer nearest-neighbour
// mapping exactly: src = (dstPixel * srcSize) / dstSize, rounded down.
const char* const kFragmentSrc = R"(#version 150
uniform sampler2D uTex;
flat in vec4  vRect;
flat in vec4  vColor;
flat in float vMode;
flat in vec2  vTexSize;
out vec4 fragColor;
void main() {
    if (vMode < 0.5) {
        ivec2 p = ivec2(floor(gl_FragCoord.xy)) - ivec2(vRect.xy);
        ivec2 r = max(ivec2(vRect.zw), ivec2(1));
        ivec2 t = ivec2(vTexSize);
        ivec2 s = ivec2((p.x * t.x) / r.x, (p.y * t.y) / r.y);
        vec4 c = texelFetch(uTex, clamp(s, ivec2(0), t - 1), 0);
        if (c.a <= 0.0) discard;
        fragColor = c;
    } else if (vMode > 1.5) {
        // Tinted image: the texture's alpha in the op's colour (text, glows).
        ivec2 p = ivec2(floor(gl_FragCoord.xy)) - ivec2(vRect.xy);
        ivec2 r = max(ivec2(vRect.zw), ivec2(1));
        ivec2 t = ivec2(vTexSize);
        ivec2 s = ivec2((p.x * t.x) / r.x, (p.y * t.y) / r.y);
        float a = texelFetch(uTex, clamp(s, ivec2(0), t - 1), 0).a * vColor.a;
        if (a <= 0.0) discard;
        fragColor = vec4(vColor.rgb, a);
    } else {
        fragColor = vColor;
    }
}
)";

bool compile(GLuint sh, const char* src, std::string& err) {
    g.ShaderSource(sh, 1, &src, nullptr);
    g.CompileShader(sh);
    GLint ok = 0;
    g.GetShaderiv(sh, kCompileStatus, &ok);
    if (ok) return true;
    char log[1024] = {};
    g.GetShaderInfoLog(sh, static_cast<GLsizei>(sizeof log), nullptr, log);
    err = std::string("shader did not compile: ") + log;
    return false;
}

float c01(std::uint8_t v) noexcept { return static_cast<float>(v) / 255.0f; }

} // namespace

GpuCompositor::~GpuCompositor() {
    // GL objects need a current context; App calls shutdown() while it has
    // one. Nothing to do here if that already happened.
}

bool GpuCompositor::init(const Renderer& renderer, ProcLoader loader) {
    shutdown();
    error_.clear();
    if (!loader) { error_ = "no OpenGL function loader"; return false; }

    std::string missing;
    if (!loadAll(loader, missing)) {
        error_ = "OpenGL 3.2 functions missing: " + missing;
        return false;
    }

    // Shader program.
    const GLuint vs = g.CreateShader(kVertexShader);
    const GLuint fs = g.CreateShader(kFragmentShader);
    std::string err;
    if (!compile(vs, kVertexSrc, err) || !compile(fs, kFragmentSrc, err)) {
        g.DeleteShader(vs); g.DeleteShader(fs);
        error_ = err;
        return false;
    }
    program_ = g.CreateProgram();
    g.AttachShader(program_, vs);
    g.AttachShader(program_, fs);
    g.BindAttribLocation(program_, 0, "aPos");
    g.BindAttribLocation(program_, 1, "aRect");
    g.BindAttribLocation(program_, 2, "aColor");
    g.BindAttribLocation(program_, 3, "aMode");
    g.BindAttribLocation(program_, 4, "aTexSize");
    g.BindFragDataLocation(program_, 0, "fragColor");
    g.LinkProgram(program_);
    g.DeleteShader(vs);
    g.DeleteShader(fs);
    GLint linked = 0;
    g.GetProgramiv(program_, kLinkStatus, &linked);
    if (!linked) {
        char log[1024] = {};
        g.GetProgramInfoLog(program_, static_cast<GLsizei>(sizeof log), nullptr, log);
        error_ = std::string("shader did not link: ") + log;
        shutdown();
        return false;
    }
    locCanvas_ = g.GetUniformLocation(program_, "uCanvas");
    locTex_    = g.GetUniformLocation(program_, "uTex");

    // Vertex layout.
    g.GenVertexArrays(1, &vao_);
    g.GenBuffers(1, &vbo_);
    GLint prevVao = 0, prevBuf = 0;
    glGetIntegerv(kVertexArrayBinding, &prevVao);
    glGetIntegerv(kArrayBufferBinding, &prevBuf);
    g.BindVertexArray(vao_);
    g.BindBuffer(kArrayBuffer, vbo_);
    const auto stride = static_cast<GLsizei>(sizeof(Vertex));
    const auto off = [](std::size_t o) { return reinterpret_cast<const void*>(o); };
    for (GLuint i = 0; i < 5; ++i) g.EnableVertexAttribArray(i);
    g.VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, stride, off(offsetof(Vertex, x)));
    g.VertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, stride, off(offsetof(Vertex, rx)));
    g.VertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, off(offsetof(Vertex, r)));
    g.VertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, stride, off(offsetof(Vertex, mode)));
    g.VertexAttribPointer(4, 2, GL_FLOAT, GL_FALSE, stride, off(offsetof(Vertex, tw)));
    g.BindVertexArray(static_cast<GLuint>(prevVao));
    g.BindBuffer(kArrayBuffer, static_cast<GLuint>(prevBuf));

    // Every plate and sprite goes to the GPU once, at its own resolution.
    GLint prevTex = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    const auto makeTex = [&](int w, int h, const void* px, bool linear) {
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        const GLint f = linear ? GL_LINEAR : GL_NEAREST;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, f);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, f);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, static_cast<GLint>(kClampToEdge));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, static_cast<GLint>(kClampToEdge));
        glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(kRgba8), w, h, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, px);
        vram_ += static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u;
        return t;
    };
    textures_.assign(renderer.imageCount(), 0u);
    texW_.assign(renderer.imageCount(), 0);
    texH_.assign(renderer.imageCount(), 0);
    for (std::size_t i = 0; i < renderer.imageCount(); ++i) {
        const auto& img = renderer.imageAt(i);
        if (!img.valid()) continue;
        textures_[i] = makeTex(img.w, img.h, img.rgba.data(), false);
        texW_[i] = img.w;
        texH_[i] = img.h;
    }
    const std::uint8_t white[4] = {255, 255, 255, 255};
    whiteTex_ = makeTex(1, 1, white, false);

    // The off-screen frame. Linear filtering because the window shows it
    // stretched to whatever size the window is, as before.
    colorTex_ = makeTex(kCanvasWidth, kCanvasHeight, nullptr, true);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));

    GLint prevFbo = 0;
    glGetIntegerv(kFramebufferBinding, &prevFbo);
    g.GenFramebuffers(1, &fbo_);
    g.BindFramebuffer(kFramebuffer, fbo_);
    g.FramebufferTexture2D(kFramebuffer, kColorAttachment0, GL_TEXTURE_2D, colorTex_, 0);
    const GLenum status = g.CheckFramebufferStatus(kFramebuffer);
    g.BindFramebuffer(kFramebuffer, static_cast<GLuint>(prevFbo));
    if (status != kFramebufferComplete) {
        error_ = "off-screen frame could not be created (status 0x" +
                 std::to_string(status) + ")";
        shutdown();
        return false;
    }

    verts_.reserve(16384);
    ready_ = true;
    return true;
}

void GpuCompositor::beginBatch(unsigned int tex, bool blend) {
    if (!verts_.empty() && (tex != batchTex_ || blend != batchBlend_)) flush();
    batchTex_   = tex;
    batchBlend_ = blend;
}

void GpuCompositor::pushQuad(int x, int y, int w, int h, const Rect& map,
                             const Rgba8& color, float mode, int tw, int th) {
    if (w <= 0 || h <= 0) return;
    const auto f = [](int v) { return static_cast<float>(v); };
    const Vertex base{0, 0, f(map.x), f(map.y), f(map.w), f(map.h),
                      c01(color.r), c01(color.g), c01(color.b), c01(color.a),
                      mode, f(tw), f(th)};
    const float x0 = f(x), y0 = f(y), x1 = f(x + w), y1 = f(y + h);
    const float pts[6][2] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y0}, {x1, y1}, {x0, y1}};
    for (const auto& p : pts) {
        Vertex v = base;
        v.x = p[0];
        v.y = p[1];
        verts_.push_back(v);
    }
}

void GpuCompositor::flush() {
    if (verts_.empty()) return;
    const auto bytes = verts_.size() * sizeof(Vertex);
    if (bytes > vboCapacity_) {
        vboCapacity_ = bytes * 2;
        g.BufferData(kArrayBuffer, static_cast<GLsizeiptr_>(vboCapacity_), nullptr, kStreamDraw);
    }
    g.BufferSubData(kArrayBuffer, 0, static_cast<GLsizeiptr_>(bytes), verts_.data());
    if (batchBlend_) {
        glEnable(GL_BLEND);
        // colour: src*a + dst*(1-a)   alpha: saturates to opaque (CPU writes 255)
        g.BlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE);
    } else {
        glDisable(GL_BLEND);   // solid ops overwrite, alpha included, like PixelBuffer
    }
    glBindTexture(GL_TEXTURE_2D, batchTex_);
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(verts_.size()));
    verts_.clear();
}

void GpuCompositor::render(const std::vector<DrawOp>& ops) {
    if (!ready_) return;

    // Save what ImGui / the caller had bound.
    GLint prevFbo = 0, prevProg = 0, prevVao = 0, prevBuf = 0, prevTex = 0, prevActive = 0;
    GLint prevViewport[4] = {0, 0, 0, 0};
    glGetIntegerv(kFramebufferBinding, &prevFbo);
    glGetIntegerv(kCurrentProgram, &prevProg);
    glGetIntegerv(kVertexArrayBinding, &prevVao);
    glGetIntegerv(kArrayBufferBinding, &prevBuf);
    glGetIntegerv(kActiveTexture, &prevActive);
    glGetIntegerv(GL_VIEWPORT, prevViewport);
    const GLboolean prevBlend   = glIsEnabled(GL_BLEND);
    const GLboolean prevScissor = glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean prevDepth   = glIsEnabled(GL_DEPTH_TEST);
    const GLboolean prevCull    = glIsEnabled(GL_CULL_FACE);
    g.ActiveTexture(kTexture0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);

    g.BindFramebuffer(kFramebuffer, fbo_);
    glViewport(0, 0, kCanvasWidth, kCanvasHeight);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    g.UseProgram(program_);
    g.Uniform2f(locCanvas_, static_cast<GLfloat>(kCanvasWidth), static_cast<GLfloat>(kCanvasHeight));
    g.Uniform1i(locTex_, 0);
    g.BindVertexArray(vao_);
    g.BindBuffer(kArrayBuffer, vbo_);

    verts_.clear();
    batchTex_ = 0;
    const Rect none{0, 0, 1, 1};
    for (const DrawOp& op : ops) {
        switch (op.type) {
            case DrawOp::Type::Image: {
                const auto i = static_cast<std::size_t>(op.image);
                if (op.image < 0 || i >= textures_.size() || textures_[i] == 0) break;
                beginBatch(textures_[i], true);
                pushQuad(op.rect.x, op.rect.y, op.rect.w, op.rect.h, op.rect,
                         Rgba8{}, 0.0f, texW_[i], texH_[i]);
                break;
            }
            case DrawOp::Type::TintImage: {
                const auto i = static_cast<std::size_t>(op.image);
                if (op.image < 0 || i >= textures_.size() || textures_[i] == 0) break;
                beginBatch(textures_[i], true);
                pushQuad(op.rect.x, op.rect.y, op.rect.w, op.rect.h, op.rect,
                         op.color, 2.0f, texW_[i], texH_[i]);
                break;
            }
            case DrawOp::Type::Clear:
                flush();
                glClearColor(c01(op.color.r), c01(op.color.g), c01(op.color.b), c01(op.color.a));
                glClear(GL_COLOR_BUFFER_BIT);
                break;
            case DrawOp::Type::FillRect:
            case DrawOp::Type::Bar:
                beginBatch(whiteTex_, false);
                pushQuad(op.rect.x, op.rect.y, op.rect.w, op.rect.h, none, op.color, 1.0f, 1, 1);
                break;
            case DrawOp::Type::StrokeRect: {
                const Rect& r = op.rect;
                if (r.w <= 0 || r.h <= 0) break;
                beginBatch(whiteTex_, false);
                pushQuad(r.x, r.y,           r.w, 1, none, op.color, 1.0f, 1, 1);
                pushQuad(r.x, r.y + r.h - 1, r.w, 1, none, op.color, 1.0f, 1, 1);
                pushQuad(r.x, r.y,           1, r.h, none, op.color, 1.0f, 1, 1);
                pushQuad(r.x + r.w - 1, r.y, 1, r.h, none, op.color, 1.0f, 1, 1);
                break;
            }
            case DrawOp::Type::KnobNeedle: {
                // Same pixel stamps as Renderer::drawKnobNeedle.
                beginBatch(whiteTex_, false);
                const int cx = op.rect.x + op.rect.w / 2;
                const int cy = op.rect.y + op.rect.h / 2;
                const double sa = std::sin(static_cast<double>(op.angleRad));
                const double ca = std::cos(static_cast<double>(op.angleRad));
                for (int i = 2; i < op.radius; ++i) {
                    const double fi = static_cast<double>(i);
                    const int x = cx + static_cast<int>(sa * fi);
                    const int y = cy - static_cast<int>(ca * fi);
                    pushQuad(x, y, 2, 1, none, op.color, 1.0f, 1, 1);   // (x,y) and (x+1,y)
                    pushQuad(x, y + 1, 1, 1, none, op.color, 1.0f, 1, 1);
                }
                break;
            }
        }
    }
    flush();

    // Put everything back.
    g.BindFramebuffer(kFramebuffer, static_cast<GLuint>(prevFbo));
    glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
    g.UseProgram(static_cast<GLuint>(prevProg));
    g.BindVertexArray(static_cast<GLuint>(prevVao));
    g.BindBuffer(kArrayBuffer, static_cast<GLuint>(prevBuf));
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
    g.ActiveTexture(static_cast<GLenum>(prevActive));
    if (prevBlend)   glEnable(GL_BLEND);        else glDisable(GL_BLEND);
    if (prevScissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    if (prevDepth)   glEnable(GL_DEPTH_TEST);   else glDisable(GL_DEPTH_TEST);
    if (prevCull)    glEnable(GL_CULL_FACE);    else glDisable(GL_CULL_FACE);
}

bool GpuCompositor::readBack(std::vector<std::uint8_t>& rgba) const {
    if (!ready_) return false;
    rgba.assign(static_cast<std::size_t>(kCanvasWidth) * kCanvasHeight * 4u, 0);
    GLint prevFbo = 0;
    glGetIntegerv(kFramebufferBinding, &prevFbo);
    g.BindFramebuffer(kFramebuffer, fbo_);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    // Framebuffer row 0 is canvas row 0, so this is already canvas-top-first.
    glReadPixels(0, 0, kCanvasWidth, kCanvasHeight, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    g.BindFramebuffer(kFramebuffer, static_cast<GLuint>(prevFbo));
    return glGetError() == GL_NO_ERROR;
}

void GpuCompositor::shutdown() {
    if (fbo_ && g.DeleteFramebuffers)     g.DeleteFramebuffers(1, &fbo_);
    if (vbo_ && g.DeleteBuffers)          g.DeleteBuffers(1, &vbo_);
    if (vao_ && g.DeleteVertexArrays)     g.DeleteVertexArrays(1, &vao_);
    if (program_ && g.DeleteProgram)      g.DeleteProgram(program_);
    for (GLuint t : textures_) if (t) glDeleteTextures(1, &t);
    if (whiteTex_) glDeleteTextures(1, &whiteTex_);
    if (colorTex_) glDeleteTextures(1, &colorTex_);
    fbo_ = vbo_ = vao_ = program_ = whiteTex_ = colorTex_ = 0;
    textures_.clear();
    texW_.clear();
    texH_.clear();
    vram_ = 0;
    vboCapacity_ = 0;
    ready_ = false;
}

} // namespace hem::ui
