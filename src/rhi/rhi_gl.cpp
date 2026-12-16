#include "rhi/rhi_gl.hpp"

#include <SDL.h>
#if defined(__APPLE__)
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl3.h>
#else
#include <GL/gl.h>
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace zweinx::rhi {
namespace {

constexpr const char* kDefaultVertGlsl = R"GLSL(
#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUv;
out vec2 vUv;
void main() {
    gl_Position = vec4(aPos, 1.0);
    vUv = aUv;
}
)GLSL";

constexpr const char* kDefaultFragGlsl = R"GLSL(
#version 330 core
in vec2 vUv;
uniform sampler2D uTex0;
out vec4 FragColor;
void main() {
    FragColor = texture(uTex0, vUv);
}
)GLSL";

uint32_t compile_gl_shader(GLenum type, const char* src) {
    const uint32_t s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glDeleteShader(s);
        return 0;
    }
    return s;
}

} // namespace

GlBackend::GlBackend(bool hidden_window)
    : hidden_window_(hidden_window), vs_consts_(192 * 4, 0.0f), ps_consts_(16 * 4, 0.0f) {}

GlBackend::~GlBackend() {
    shutdown();
}

bool GlBackend::init(uint32_t width, uint32_t height) {
    if (gl_ctx_) {
        return true;
    }
    width_ = width;
    height_ = height;

    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        return false;
    }

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
#if defined(__APPLE__)
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
#endif

    uint32_t win_flags = SDL_WINDOW_OPENGL;
    if (hidden_window_) {
        win_flags |= SDL_WINDOW_HIDDEN;
    }

    window_ = SDL_CreateWindow("ZweiNX", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                               static_cast<int>(width), static_cast<int>(height), win_flags);
    if (!window_) {
        return false;
    }
    gl_ctx_ = SDL_GL_CreateContext(window_);
    if (!gl_ctx_) {
        return false;
    }

    glGenVertexArrays(1, &default_vao_);
    glBindVertexArray(default_vao_);

    const uint32_t vs = compile_gl_shader(GL_VERTEX_SHADER, kDefaultVertGlsl);
    const uint32_t fs = compile_gl_shader(GL_FRAGMENT_SHADER, kDefaultFragGlsl);
    default_prog_ = glCreateProgram();
    glAttachShader(default_prog_, vs);
    glAttachShader(default_prog_, fs);
    glLinkProgram(default_prog_);
    glDeleteShader(vs);
    glDeleteShader(fs);

    // Offscreen FBO ensures deterministic readback even under hidden macOS windows.
    glGenFramebuffers(1, &offscreen_fbo_);
    glBindFramebuffer(GL_FRAMEBUFFER, offscreen_fbo_);
    glGenTextures(1, &offscreen_color_);
    glBindTexture(GL_TEXTURE_2D, offscreen_color_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(width_), static_cast<GLsizei>(height_),
                 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, offscreen_color_, 0);

    glGenRenderbuffers(1, &offscreen_depth_);
    glBindRenderbuffer(GL_RENDERBUFFER, offscreen_depth_);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, static_cast<GLsizei>(width_), static_cast<GLsizei>(height_));
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, offscreen_depth_);

    glViewport(0, 0, static_cast<GLsizei>(width_), static_cast<GLsizei>(height_));
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

void GlBackend::shutdown() {
    if (!gl_ctx_) {
        return;
    }
    for (auto& [_, b] : buffers_) glDeleteBuffers(1, &b.gl_id);
    for (auto& [_, t] : textures_) glDeleteTextures(1, &t.gl_id);
    buffers_.clear();
    textures_.clear();
    if (offscreen_depth_) glDeleteRenderbuffers(1, &offscreen_depth_);
    if (offscreen_color_) glDeleteTextures(1, &offscreen_color_);
    if (offscreen_fbo_) glDeleteFramebuffers(1, &offscreen_fbo_);
    if (default_prog_) glDeleteProgram(default_prog_);
    if (default_vao_) glDeleteVertexArrays(1, &default_vao_);
    SDL_GL_DeleteContext(gl_ctx_);
    gl_ctx_ = nullptr;
    if (window_) {
        SDL_DestroyWindow(window_);
        window_ = nullptr;
    }
    SDL_Quit();
}

void GlBackend::begin_frame() {
    glBindFramebuffer(GL_FRAMEBUFFER, offscreen_fbo_);
    glViewport(0, 0, static_cast<GLsizei>(width_), static_cast<GLsizei>(height_));
}

void GlBackend::end_frame_and_present() {
    glFlush();
    if (!hidden_window_ && window_) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, offscreen_fbo_);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glBlitFramebuffer(0, 0, static_cast<GLint>(width_), static_cast<GLint>(height_),
                          0, 0, static_cast<GLint>(width_), static_cast<GLint>(height_),
                          GL_COLOR_BUFFER_BIT, GL_NEAREST);
        SDL_GL_SwapWindow(window_);
    }
}

void GlBackend::set_viewport(const Viewport& vp) {
    glViewport(static_cast<GLint>(vp.x), static_cast<GLint>(vp.y),
               static_cast<GLsizei>(vp.width), static_cast<GLsizei>(vp.height));
}

void GlBackend::clear(uint32_t flags, uint32_t argb, float depth, uint8_t stencil) {
    const float a = static_cast<float>((argb >> 24) & 0xffu) / 255.0f;
    const float r = static_cast<float>((argb >> 16) & 0xffu) / 255.0f;
    const float g = static_cast<float>((argb >> 8) & 0xffu) / 255.0f;
    const float b = static_cast<float>(argb & 0xffu) / 255.0f;
    glClearColor(r, g, b, a);
    glClearDepth(depth);
    glClearStencil(stencil);
    GLbitfield mask = 0;
    if (flags & 1u) mask |= GL_COLOR_BUFFER_BIT;
    if (flags & 2u) mask |= GL_DEPTH_BUFFER_BIT;
    if (flags & 4u) mask |= GL_STENCIL_BUFFER_BIT;
    if (mask) glClear(mask);
}

BufferHandle GlBackend::create_buffer(size_t size, bool dynamic, bool is_index) {
    uint32_t id = 0;
    glGenBuffers(1, &id);
    const GLenum target = is_index ? GL_ELEMENT_ARRAY_BUFFER : GL_ARRAY_BUFFER;
    glBindBuffer(target, id);
    glBufferData(target, static_cast<GLsizeiptr>(size), nullptr, dynamic ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW);
    const uint32_t h = next_handle_++;
    buffers_[h] = GlBuffer{id, size, is_index};
    return h;
}

void GlBackend::update_buffer(BufferHandle h, size_t offset, const void* data, size_t size) {
    auto it = buffers_.find(h);
    if (it == buffers_.end() || !data) return;
    const GLenum target = it->second.is_index ? GL_ELEMENT_ARRAY_BUFFER : GL_ARRAY_BUFFER;
    glBindBuffer(target, it->second.gl_id);
    glBufferSubData(target, static_cast<GLintptr>(offset), static_cast<GLsizeiptr>(size), data);
}

void GlBackend::destroy_buffer(BufferHandle h) {
    auto it = buffers_.find(h);
    if (it == buffers_.end()) return;
    glDeleteBuffers(1, &it->second.gl_id);
    buffers_.erase(it);
}

TextureHandle GlBackend::create_texture(uint32_t width, uint32_t height, TextureFormat /*fmt*/, bool /*render_target*/) {
    uint32_t id = 0;
    glGenTextures(1, &id);
    glBindTexture(GL_TEXTURE_2D, id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(width), static_cast<GLsizei>(height),
                 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    const uint32_t h = next_handle_++;
    textures_[h] = GlTexture{id, width, height};
    return h;
}

void GlBackend::update_texture(TextureHandle h, const void* data, size_t /*size*/) {
    auto it = textures_.find(h);
    if (it == textures_.end() || !data) return;
    glBindTexture(GL_TEXTURE_2D, it->second.gl_id);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(it->second.width),
                    static_cast<GLsizei>(it->second.height), GL_RGBA, GL_UNSIGNED_BYTE, data);
}

void GlBackend::destroy_texture(TextureHandle h) {
    auto it = textures_.find(h);
    if (it == textures_.end()) return;
    glDeleteTextures(1, &it->second.gl_id);
    textures_.erase(it);
}

void GlBackend::set_render_target(TextureHandle /*color*/, TextureHandle /*depth*/) {
    glBindFramebuffer(GL_FRAMEBUFFER, offscreen_fbo_);
}

ShaderHandle GlBackend::load_shader_pair(uint32_t /*vs_id*/, uint32_t /*ps_id*/) {
    return 1;
}

void GlBackend::bind_shaders(ShaderHandle /*pair*/) {
    glUseProgram(default_prog_);
}

void GlBackend::set_vs_constants(uint32_t start_reg, const float* vec4_data, uint32_t vec4_count) {
    if (!vec4_data || start_reg + vec4_count > 192) return;
    std::memcpy(vs_consts_.data() + start_reg * 4u, vec4_data, vec4_count * 16u);
}

void GlBackend::set_ps_constants(uint32_t start_reg, const float* vec4_data, uint32_t vec4_count) {
    if (!vec4_data || start_reg + vec4_count > 16) return;
    std::memcpy(ps_consts_.data() + start_reg * 4u, vec4_data, vec4_count * 16u);
}

void GlBackend::set_blend_state(const BlendState& state) {
    if (state.enabled) {
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    } else {
        glDisable(GL_BLEND);
    }
}

void GlBackend::set_depth_state(const DepthState& state) {
    if (state.test_enabled) glEnable(GL_DEPTH_TEST);
    else glDisable(GL_DEPTH_TEST);
    glDepthMask(state.write_enabled ? GL_TRUE : GL_FALSE);
}

void GlBackend::bind_texture(uint32_t stage, TextureHandle tex) {
    glActiveTexture(GL_TEXTURE0 + stage);
    auto it = textures_.find(tex);
    glBindTexture(GL_TEXTURE_2D, it != textures_.end() ? it->second.gl_id : 0);
}

void GlBackend::draw_indexed(PrimitiveTopology /*topo*/, BufferHandle vb, uint32_t stride, BufferHandle ib, uint32_t index_count) {
    auto vbit = buffers_.find(vb);
    auto ibit = buffers_.find(ib);
    if (vbit == buffers_.end() || ibit == buffers_.end()) return;

    glUseProgram(default_prog_);
    glUniform1i(glGetUniformLocation(default_prog_, "uTex0"), 0);
    glBindVertexArray(default_vao_);
    glBindBuffer(GL_ARRAY_BUFFER, vbit->second.gl_id);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibit->second.gl_id);

    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(stride), reinterpret_cast<void*>(0));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(stride), reinterpret_cast<void*>(12));

    glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(index_count), GL_UNSIGNED_SHORT, nullptr);
}

bool GlBackend::save_framebuffer_ppm(const std::string& path) const {
    if (!gl_ctx_ || width_ == 0 || height_ == 0) return false;
    std::vector<uint8_t> rgba(static_cast<size_t>(width_) * height_ * 4u);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, offscreen_fbo_);
    glReadPixels(0, 0, static_cast<GLsizei>(width_), static_cast<GLsizei>(height_), GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());

    std::FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) return false;
    std::fprintf(fp, "P6\n%u %u\n255\n", width_, height_);
    for (int y = static_cast<int>(height_) - 1; y >= 0; --y) {
        const uint8_t* row = rgba.data() + static_cast<size_t>(y) * width_ * 4u;
        for (uint32_t x = 0; x < width_; ++x) {
            std::fwrite(row + x * 4u, 1, 3, fp);
        }
    }
    std::fclose(fp);
    return true;
}

} // namespace zweinx::rhi
