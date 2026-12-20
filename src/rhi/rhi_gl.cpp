#include "rhi/rhi_gl.hpp"
#include "builtin_shaders.hpp"
#include "shaders/shader_table.hpp"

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

#ifndef GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT1_EXT 0x83F1
#endif
#ifndef GL_COMPRESSED_RGBA_S3TC_DXT3_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT3_EXT 0x83F2
#endif
#ifndef GL_COMPRESSED_RGBA_S3TC_DXT5_EXT
#define GL_COMPRESSED_RGBA_S3TC_DXT5_EXT 0x83F3
#endif

namespace zweinx::rhi {
namespace {

std::string adapt_glsl450_to_330(const char* src450, bool is_vert) {
    std::string out;
    out.reserve(std::strlen(src450) + 64);
    const char* p = src450;
    while (*p) {
        const char* nl = std::strchr(p, '\n');
        std::string line = nl ? std::string(p, static_cast<size_t>(nl - p)) : std::string(p);
        if (line.rfind("#version 450", 0) == 0) {
            line = "#version 330 core";
        } else {
            auto pos = line.find(", binding = ");
            if (pos != std::string::npos) {
                auto end = line.find(')', pos);
                if (end != std::string::npos) line.erase(pos, end - pos);
            }
            if (line.rfind("layout(binding = ", 0) == 0) {
                auto end = line.find(") ");
                if (end != std::string::npos) line.erase(0, end + 2);
            }
            if (line.rfind("layout(location = ", 0) == 0) {
                auto end = line.find(") ");
                if (end != std::string::npos) {
                    const bool is_stage_io = (is_vert && line.find(") out ") != std::string::npos) ||
                                             (!is_vert && line.find(") in ") != std::string::npos);
                    if (is_stage_io) line.erase(0, end + 2);
                }
            }
        }
        out += line;
        out.push_back('\n');
        if (!nl) break;
        p = nl + 1;
    }
    return out;
}

uint32_t compile_gl_shader(GLenum type, const char* src) {
    const uint32_t s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512]{};
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        std::printf("[GlBackend WARN] shader compile failed: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

} // namespace

GlBackend::GlBackend(bool hidden_window)
    : hidden_window_(hidden_window), vs_consts_(97 * 4, 0.0f), ps_consts_(20 * 4, 0.0f) {}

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

    const std::string def_vs_src = adapt_glsl450_to_330(builtin_shaders::kDefaultUiVert, true);
    const std::string def_fs_src = adapt_glsl450_to_330(builtin_shaders::kDefaultUiFrag, false);
    const uint32_t vs = compile_gl_shader(GL_VERTEX_SHADER, def_vs_src.c_str());
    const uint32_t fs = compile_gl_shader(GL_FRAGMENT_SHADER, def_fs_src.c_str());
    default_prog_ = glCreateProgram();
    glAttachShader(default_prog_, vs);
    glAttachShader(default_prog_, fs);
    glLinkProgram(default_prog_);
    glDeleteShader(vs);
    glDeleteShader(fs);
    const GLuint def_ps_blk = glGetUniformBlockIndex(default_prog_, "PsConstants");
    if (def_ps_blk != GL_INVALID_INDEX) glUniformBlockBinding(default_prog_, def_ps_blk, 1);
    active_prog_ = default_prog_;

    glGenBuffers(1, &vs_ubo_);
    glBindBuffer(GL_UNIFORM_BUFFER, vs_ubo_);
    glBufferData(GL_UNIFORM_BUFFER, 97 * 16, nullptr, GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, vs_ubo_);

    glGenBuffers(1, &ps_ubo_);
    glBindBuffer(GL_UNIFORM_BUFFER, ps_ubo_);
    glBufferData(GL_UNIFORM_BUFFER, 20 * 16, nullptr, GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 1, ps_ubo_);

    // Offscreen FBO ensures deterministic readback even under hidden macOS windows.
    glGenFramebuffers(1, &offscreen_fbo_);
    active_fbo_ = offscreen_fbo_;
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

    const uint32_t white_px = 0xffffffffu;
    glGenTextures(1, &white_tex_);
    glBindTexture(GL_TEXTURE_2D, white_tex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white_px);

    glViewport(0, 0, static_cast<GLsizei>(width_), static_cast<GLsizei>(height_));
    return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

void GlBackend::shutdown() {
    if (!gl_ctx_) {
        return;
    }
    for (auto& [_, b] : buffers_) glDeleteBuffers(1, &b.gl_id);
    for (auto& [_, t] : textures_) {
        if (t.depth_rbo) glDeleteRenderbuffers(1, &t.depth_rbo);
        if (t.fbo_id) glDeleteFramebuffers(1, &t.fbo_id);
        glDeleteTextures(1, &t.gl_id);
    }
    buffers_.clear();
    textures_.clear();
    if (offscreen_depth_) glDeleteRenderbuffers(1, &offscreen_depth_);
    if (offscreen_color_) glDeleteTextures(1, &offscreen_color_);
    if (white_tex_) glDeleteTextures(1, &white_tex_);
    if (offscreen_fbo_) glDeleteFramebuffers(1, &offscreen_fbo_);
    if (self_copy_fbo_) glDeleteFramebuffers(1, &self_copy_fbo_);
    if (self_copy_tex_) glDeleteTextures(1, &self_copy_tex_);
    self_copy_fbo_ = 0;
    self_copy_tex_ = 0;
    self_copy_w_ = 0;
    self_copy_h_ = 0;
    active_rt_ = 0;
    bound_tex_.fill(0);
    for (auto& [_, p] : shader_progs_) {
        if (p && p != default_prog_) glDeleteProgram(p);
    }
    shader_progs_.clear();
    if (vs_ubo_) glDeleteBuffers(1, &vs_ubo_);
    if (ps_ubo_) glDeleteBuffers(1, &ps_ubo_);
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
    glBindFramebuffer(GL_FRAMEBUFFER, active_fbo_ ? active_fbo_ : offscreen_fbo_);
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
    GLint gl_y = static_cast<GLint>(vp.y);
    if (active_fbo_ == offscreen_fbo_) {
        gl_y = static_cast<GLint>(height_) - static_cast<GLint>(vp.y + vp.height);
    }
    glViewport(static_cast<GLint>(vp.x), gl_y,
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
    if (mask) {
        if ((flags & 2u) && !depth_write_enabled_) glDepthMask(GL_TRUE);
        glClear(mask);
        if ((flags & 2u) && !depth_write_enabled_) glDepthMask(GL_FALSE);
    }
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

TextureHandle GlBackend::create_texture(uint32_t width, uint32_t height, TextureFormat fmt, bool render_target) {
    if (fmt == TextureFormat::D24S8) {
        uint32_t rbo = 0;
        glGenRenderbuffers(1, &rbo);
        glBindRenderbuffer(GL_RENDERBUFFER, rbo);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
        GlTexture tex{0, 0, rbo, width, height};
        const uint32_t h = next_handle_++;
        textures_[h] = tex;
        return h;
    }
    uint32_t id = 0;
    glGenTextures(1, &id);
    glBindTexture(GL_TEXTURE_2D, id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    const bool opaque_alpha = (fmt == TextureFormat::RGBX8);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    if (opaque_alpha) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ONE);
    }
    const bool is_bcn = (fmt == TextureFormat::DXT1 || fmt == TextureFormat::DXT3 || fmt == TextureFormat::DXT5);
    if (is_bcn) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        const GLenum cf = (fmt == TextureFormat::DXT1) ? GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
                         : ((fmt == TextureFormat::DXT3) ? GL_COMPRESSED_RGBA_S3TC_DXT3_EXT : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT);
        const size_t blk = (fmt == TextureFormat::DXT1) ? 8u : 16u;
        const size_t csz = static_cast<size_t>((width + 3u) / 4u) * ((height + 3u) / 4u) * blk;
        glCompressedTexImage2D(GL_TEXTURE_2D, 0, cf, static_cast<GLsizei>(width), static_cast<GLsizei>(height),
                               0, static_cast<GLsizei>(csz), nullptr);
    } else {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(width), static_cast<GLsizei>(height),
                     0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    }
    GlTexture tex{id, 0, 0, width, height, opaque_alpha, fmt};
    if (render_target) {
        glGenFramebuffers(1, &tex.fbo_id);
        glBindFramebuffer(GL_FRAMEBUFFER, tex.fbo_id);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, id, 0);
        glGenRenderbuffers(1, &tex.depth_rbo);
        glBindRenderbuffer(GL_RENDERBUFFER, tex.depth_rbo);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, tex.depth_rbo);
        glClearColor(0.0f, 0.0f, 0.0f, opaque_alpha ? 1.0f : 0.0f);
        glClearDepth(1.0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        glBindFramebuffer(GL_FRAMEBUFFER, active_fbo_ ? active_fbo_ : offscreen_fbo_);
    }
    const uint32_t h = next_handle_++;
    textures_[h] = tex;
    return h;
}

void GlBackend::update_texture(TextureHandle h, const void* data, size_t size) {
    auto it = textures_.find(h);
    if (it == textures_.end() || !data) return;
    const GlTexture& t = it->second;
    glBindTexture(GL_TEXTURE_2D, t.gl_id);
    if (t.fmt == TextureFormat::DXT1 || t.fmt == TextureFormat::DXT3 || t.fmt == TextureFormat::DXT5) {
        const GLenum cf = (t.fmt == TextureFormat::DXT1) ? GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
                         : ((t.fmt == TextureFormat::DXT3) ? GL_COMPRESSED_RGBA_S3TC_DXT3_EXT : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT);
        const size_t blk = (t.fmt == TextureFormat::DXT1) ? 8u : 16u;
        const size_t expected = static_cast<size_t>((t.width + 3u) / 4u) * ((t.height + 3u) / 4u) * blk;
        const size_t csz = std::min(size, expected);
        if (csz == expected) {
            glCompressedTexImage2D(GL_TEXTURE_2D, 0, cf, static_cast<GLsizei>(t.width), static_cast<GLsizei>(t.height),
                                   0, static_cast<GLsizei>(csz), data);
        }
        return;
    }
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(t.width),
                    static_cast<GLsizei>(t.height), GL_RGBA, GL_UNSIGNED_BYTE, data);
}

bool GlBackend::read_texture(TextureHandle h, uint8_t* rgba_out, size_t size) {
    auto it = textures_.find(h);
    if (it == textures_.end() || !rgba_out || it->second.fbo_id == 0) return false;
    const size_t needed = static_cast<size_t>(it->second.width) * it->second.height * 4u;
    if (size < needed) return false;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, it->second.fbo_id);
    glReadPixels(0, 0, static_cast<GLsizei>(it->second.width), static_cast<GLsizei>(it->second.height),
                 GL_RGBA, GL_UNSIGNED_BYTE, rgba_out);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, active_fbo_);
    return true;
}

void GlBackend::destroy_texture(TextureHandle h) {
    auto it = textures_.find(h);
    if (it == textures_.end()) return;
    if (active_rt_ == h) active_rt_ = 0;
    for (auto& bt : bound_tex_) {
        if (bt == h) bt = 0;
    }
    if (it->second.depth_rbo) glDeleteRenderbuffers(1, &it->second.depth_rbo);
    if (it->second.fbo_id) glDeleteFramebuffers(1, &it->second.fbo_id);
    glDeleteTextures(1, &it->second.gl_id);
    textures_.erase(it);
}

void GlBackend::set_render_target(TextureHandle color, TextureHandle depth) {
    if (color == 0) {
        active_rt_ = 0;
        active_fbo_ = offscreen_fbo_;
        glBindFramebuffer(GL_FRAMEBUFFER, active_fbo_);
        uint32_t rbo = offscreen_depth_;
        if (depth == UINT32_MAX) {
            rbo = 0;
        } else if (depth != 0) {
            auto dit = textures_.find(depth);
            if (dit != textures_.end() && dit->second.depth_rbo != 0 &&
                dit->second.width == width_ && dit->second.height == height_) {
                rbo = dit->second.depth_rbo;
            }
        }
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rbo);
        glViewport(0, 0, static_cast<GLsizei>(width_), static_cast<GLsizei>(height_));
        return;
    }
    auto it = textures_.find(color);
    if (it != textures_.end() && it->second.fbo_id != 0) {
        active_rt_ = color;
        active_fbo_ = it->second.fbo_id;
        glBindFramebuffer(GL_FRAMEBUFFER, active_fbo_);
        uint32_t rbo = it->second.depth_rbo;
        if (depth == UINT32_MAX) {
            rbo = 0;
        } else if (depth != 0) {
            auto dit = textures_.find(depth);
            if (dit != textures_.end() && dit->second.depth_rbo != 0 &&
                dit->second.width == it->second.width && dit->second.height == it->second.height) {
                rbo = dit->second.depth_rbo;
            }
        }
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rbo);
        glViewport(0, 0, static_cast<GLsizei>(it->second.width), static_cast<GLsizei>(it->second.height));
    } else {
        active_rt_ = 0;
        active_fbo_ = offscreen_fbo_;
        glBindFramebuffer(GL_FRAMEBUFFER, active_fbo_);
        glViewport(0, 0, static_cast<GLsizei>(width_), static_cast<GLsizei>(height_));
    }
}

ShaderHandle GlBackend::load_shader_pair(uint32_t vs_id, uint32_t ps_id) {
    if (vs_id == 0 && ps_id == 0) return default_prog_;
    const uint64_t key = (static_cast<uint64_t>(vs_id) << 32) | ps_id;
    auto it = shader_progs_.find(key);
    if (it != shader_progs_.end()) return it->second;

    std::string vs_src;
    if (vs_id >= 100u && (vs_id - 100u) < zweinx::shaders::kEmbeddedShaderCount &&
        zweinx::shaders::kEmbeddedShaders[vs_id - 100u].is_vert) {
        vs_src = adapt_glsl450_to_330(zweinx::shaders::kEmbeddedShaders[vs_id - 100u].glsl, true);
    } else if (vs_id == 0 && ps_id >= 100u) {
        vs_src = adapt_glsl450_to_330(builtin_shaders::kQuad4UvVert, true);
    } else {
        shader_progs_[key] = default_prog_;
        return default_prog_;
    }

    std::string fs_src;
    if (ps_id >= 100u && (ps_id - 100u) < zweinx::shaders::kEmbeddedShaderCount &&
        !zweinx::shaders::kEmbeddedShaders[ps_id - 100u].is_vert) {
        fs_src = adapt_glsl450_to_330(zweinx::shaders::kEmbeddedShaders[ps_id - 100u].glsl, false);
    } else {
        fs_src = adapt_glsl450_to_330(builtin_shaders::kMeshFfFrag, false);
        if (vs_src.find("out vec4 v_oT1;") == std::string::npos) {
            if (auto p = fs_src.find("in vec4 v_oT1;"); p != std::string::npos) {
                fs_src.replace(p, 14, "const vec4 v_oT1 = vec4(0.0);");
            }
        }
        if (vs_src.find("out float v_oFog;") == std::string::npos) {
            if (auto p = fs_src.find("in float v_oFog;"); p != std::string::npos) {
                fs_src.replace(p, 16, "const float v_oFog = 1.0;");
            }
        }
    }

    const uint32_t vs = compile_gl_shader(GL_VERTEX_SHADER, vs_src.c_str());
    const uint32_t fs = compile_gl_shader(GL_FRAGMENT_SHADER, fs_src.c_str());
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        shader_progs_[key] = default_prog_;
        return default_prog_;
    }
    const uint32_t prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512]{};
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        std::printf("[GlBackend WARN] program link (%u,%u) failed: %s\n", vs_id, ps_id, log);
        glDeleteProgram(prog);
        shader_progs_[key] = default_prog_;
        return default_prog_;
    }
    const GLuint vs_blk = glGetUniformBlockIndex(prog, "VsConstants");
    if (vs_blk != GL_INVALID_INDEX) glUniformBlockBinding(prog, vs_blk, 0);
    const GLuint ps_blk = glGetUniformBlockIndex(prog, "PsConstants");
    if (ps_blk != GL_INVALID_INDEX) glUniformBlockBinding(prog, ps_blk, 1);
    glUseProgram(prog);
    for (int i = 0; i < 4; ++i) {
        char uname[16];
        std::snprintf(uname, sizeof(uname), "u_tex%d", i);
        const GLint loc = glGetUniformLocation(prog, uname);
        if (loc >= 0) glUniform1i(loc, i);
    }
    shader_progs_[key] = prog;
    return prog;
}

void GlBackend::bind_shaders(ShaderHandle pair) {
    active_prog_ = (pair != 0) ? pair : default_prog_;
    glUseProgram(active_prog_);
}

void GlBackend::set_vs_constants(uint32_t start_reg, const float* vec4_data, uint32_t vec4_count) {
    if (!vec4_data || start_reg + vec4_count > 97) return;
    std::memcpy(vs_consts_.data() + start_reg * 4u, vec4_data, vec4_count * 16u);
    vs_consts_dirty_ = true;
}

void GlBackend::set_ps_constants(uint32_t start_reg, const float* vec4_data, uint32_t vec4_count) {
    if (!vec4_data || start_reg + vec4_count > 20) return;
    std::memcpy(ps_consts_.data() + start_reg * 4u, vec4_data, vec4_count * 16u);
    ps_consts_dirty_ = true;
}

GLenum map_d3d_blend(uint8_t f) {
    switch (f) {
        case 1: return GL_ZERO;
        case 2: return GL_ONE;
        case 3: return GL_SRC_COLOR;
        case 4: return GL_ONE_MINUS_SRC_COLOR;
        case 5: return GL_SRC_ALPHA;
        case 6: return GL_ONE_MINUS_SRC_ALPHA;
        case 7: return GL_DST_ALPHA;
        case 8: return GL_ONE_MINUS_DST_ALPHA;
        case 9: return GL_DST_COLOR;
        case 10: return GL_ONE_MINUS_DST_COLOR;
        default: return GL_ONE;
    }
}

GLenum map_d3d_blend_op(uint8_t op) {
    switch (op) {
        case 2: return GL_FUNC_SUBTRACT;
        case 3: return GL_FUNC_REVERSE_SUBTRACT;
        case 4: return GL_MIN;
        case 5: return GL_MAX;
        default: return GL_FUNC_ADD;
    }
}

void GlBackend::set_blend_state(const BlendState& state) {
    if (state.enabled) {
        glEnable(GL_BLEND);
        glBlendFunc(map_d3d_blend(state.src_factor), map_d3d_blend(state.dst_factor));
        glBlendEquation(map_d3d_blend_op(state.op));
    } else {
        glDisable(GL_BLEND);
    }
}

GLenum map_d3d_cmp(uint8_t f) {
    switch (f) {
        case 1: return GL_NEVER;
        case 2: return GL_LESS;
        case 3: return GL_EQUAL;
        case 4: return GL_LEQUAL;
        case 5: return GL_GREATER;
        case 6: return GL_NOTEQUAL;
        case 7: return GL_GEQUAL;
        case 8: return GL_ALWAYS;
        default: return GL_LEQUAL;
    }
}

void GlBackend::set_depth_state(const DepthState& state) {
    if (state.test_enabled) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(map_d3d_cmp(state.compare_func));
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    depth_write_enabled_ = state.write_enabled;
    glDepthMask(state.write_enabled ? GL_TRUE : GL_FALSE);
}

void GlBackend::set_cull_mode(uint8_t d3d_cull_mode, bool flip_winding) {
    if (d3d_cull_mode == 1u) {
        glDisable(GL_CULL_FACE);
    } else {
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        const bool cull_ccw = (d3d_cull_mode != 2u);
        glFrontFace((cull_ccw ^ flip_winding) ? GL_CW : GL_CCW);
    }
}

static GLint map_d3d_wrap_gl(uint8_t addr) {
    switch (addr) {
        case 2u: return GL_MIRRORED_REPEAT;
        case 3u: return GL_CLAMP_TO_EDGE;
        case 4u: return GL_CLAMP_TO_BORDER;
        case 5u: return GL_CLAMP_TO_EDGE;
        default: return GL_REPEAT;
    }
}

void GlBackend::bind_texture(uint32_t stage, TextureHandle tex) {
    if (stage < bound_tex_.size()) bound_tex_[stage] = tex;
    glActiveTexture(GL_TEXTURE0 + stage);
    auto it = textures_.find(tex);
    glBindTexture(GL_TEXTURE_2D, it != textures_.end() ? it->second.gl_id : white_tex_);
    if (stage < wrap_u_.size()) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, map_d3d_wrap_gl(wrap_u_[stage]));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, map_d3d_wrap_gl(wrap_v_[stage]));
        const GLint flt = point_filter_[stage] ? GL_NEAREST : GL_LINEAR;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, flt);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, flt);
    }
}

void GlBackend::set_sampler_wrap(uint32_t stage, uint8_t addr_u, uint8_t addr_v) {
    if (stage >= wrap_u_.size()) return;
    wrap_u_[stage] = addr_u;
    wrap_v_[stage] = addr_v;
    glActiveTexture(GL_TEXTURE0 + stage);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, map_d3d_wrap_gl(addr_u));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, map_d3d_wrap_gl(addr_v));
}

void GlBackend::set_sampler_filter(uint32_t stage, bool point_filter, bool /*no_mip*/) {
    if (stage >= point_filter_.size()) return;
    point_filter_[stage] = point_filter;
    glActiveTexture(GL_TEXTURE0 + stage);
    const GLint flt = point_filter ? GL_NEAREST : GL_LINEAR;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, flt);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, flt);
}

void GlBackend::draw_indexed(PrimitiveTopology topo, BufferHandle vb, uint32_t stride, BufferHandle ib, uint32_t index_count,
                             uint32_t start_index, int32_t base_vertex, VertexLayout layout, bool index_32bit) {
    auto vbit = buffers_.find(vb);
    auto ibit = buffers_.find(ib);
    if (vbit == buffers_.end() || ibit == buffers_.end() || index_count == 0) return;

    if (vs_consts_dirty_ && vs_ubo_) {
        glBindBuffer(GL_UNIFORM_BUFFER, vs_ubo_);
        glBufferSubData(GL_UNIFORM_BUFFER, 0, 97 * 16, vs_consts_.data());
        vs_consts_dirty_ = false;
    }
    if (ps_consts_dirty_ && ps_ubo_) {
        glBindBuffer(GL_UNIFORM_BUFFER, ps_ubo_);
        glBufferSubData(GL_UNIFORM_BUFFER, 0, 20 * 16, ps_consts_.data());
        ps_consts_dirty_ = false;
    }

    const uint32_t prog = active_prog_ ? active_prog_ : default_prog_;
    glUseProgram(prog);
    if (prog == default_prog_) {
        glUniform1i(glGetUniformLocation(default_prog_, "uTex0"), 0);
    }
    glBindVertexArray(default_vao_);
    glBindBuffer(GL_ARRAY_BUFFER, vbit->second.gl_id);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibit->second.gl_id);

    for (GLuint i = 0; i < 7; ++i) glDisableVertexAttribArray(i);

    if (layout == VertexLayout::Mesh7Vec4) {
        const uint32_t max_attrs = std::min<uint32_t>(7u, stride / 16u);
        for (uint32_t i = 0; i < max_attrs; ++i) {
            glEnableVertexAttribArray(i);
            glVertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(stride),
                                  reinterpret_cast<void*>(static_cast<uintptr_t>(i * 16u)));
        }
    } else if (layout == VertexLayout::Quad4Uv) {
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(stride), reinterpret_cast<void*>(0));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(stride), reinterpret_cast<void*>(12));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(stride), reinterpret_cast<void*>(28));
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(stride), reinterpret_cast<void*>(36));
        glEnableVertexAttribArray(4);
        glVertexAttribPointer(4, 2, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(stride), reinterpret_cast<void*>(44));
        glEnableVertexAttribArray(5);
        glVertexAttribPointer(5, 2, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(stride), reinterpret_cast<void*>(52));
        if (stride >= 76) {
            glEnableVertexAttribArray(6);
            glVertexAttribPointer(6, 4, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(stride), reinterpret_cast<void*>(60));
        } else {
            glVertexAttrib4f(6, 0.0f, 0.0f, 0.0f, 0.0f);
        }
    } else {
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(stride), reinterpret_cast<void*>(0));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(stride), reinterpret_cast<void*>(12));
        if (stride >= 36) {
            glEnableVertexAttribArray(2);
            glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(stride), reinterpret_cast<void*>(20));
        } else {
            glVertexAttrib4f(2, 1.0f, 1.0f, 1.0f, 1.0f);
        }
        if (stride >= 52) {
            glEnableVertexAttribArray(3);
            glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, static_cast<GLsizei>(stride), reinterpret_cast<void*>(36));
        } else {
            glVertexAttrib4f(3, 0.0f, 0.0f, 0.0f, 0.0f);
        }
    }

    GLenum gl_topo = GL_TRIANGLES;
    if (topo == PrimitiveTopology::TriangleStrip) gl_topo = GL_TRIANGLE_STRIP;
    else if (topo == PrimitiveTopology::TriangleFan) gl_topo = GL_TRIANGLE_FAN;
    else if (topo == PrimitiveTopology::LineList) gl_topo = GL_LINES;

    uint32_t self_sample_mask = 0;
    uint32_t self_rt_gl_id = 0;
    if (active_rt_ != 0) {
        for (uint32_t s = 0; s < 4u; ++s) {
            if (bound_tex_[s] == active_rt_) self_sample_mask |= (1u << s);
        }
        if (self_sample_mask != 0) {
            auto rtit = textures_.find(active_rt_);
            if (rtit != textures_.end() && rtit->second.fbo_id != 0) {
                const GlTexture& rt = rtit->second;
                self_rt_gl_id = rt.gl_id;
                if (!self_copy_tex_ || self_copy_w_ != rt.width || self_copy_h_ != rt.height) {
                    if (!self_copy_tex_) glGenTextures(1, &self_copy_tex_);
                    if (!self_copy_fbo_) glGenFramebuffers(1, &self_copy_fbo_);
                    glBindTexture(GL_TEXTURE_2D, self_copy_tex_);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(rt.width), static_cast<GLsizei>(rt.height),
                                 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                    glBindFramebuffer(GL_FRAMEBUFFER, self_copy_fbo_);
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, self_copy_tex_, 0);
                    self_copy_w_ = rt.width;
                    self_copy_h_ = rt.height;
                }
                glBindFramebuffer(GL_READ_FRAMEBUFFER, rt.fbo_id);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, self_copy_fbo_);
                glBlitFramebuffer(0, 0, static_cast<GLint>(rt.width), static_cast<GLint>(rt.height),
                                  0, 0, static_cast<GLint>(rt.width), static_cast<GLint>(rt.height),
                                  GL_COLOR_BUFFER_BIT, GL_NEAREST);
                glBindFramebuffer(GL_FRAMEBUFFER, active_fbo_);
                glBindTexture(GL_TEXTURE_2D, self_copy_tex_);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, rt.opaque_alpha ? GL_ONE : GL_ALPHA);
                for (uint32_t s = 0; s < 4u; ++s) {
                    if ((self_sample_mask & (1u << s)) == 0) continue;
                    glActiveTexture(GL_TEXTURE0 + s);
                    glBindTexture(GL_TEXTURE_2D, self_copy_tex_);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, map_d3d_wrap_gl(wrap_u_[s]));
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, map_d3d_wrap_gl(wrap_v_[s]));
                }
            } else {
                self_sample_mask = 0;
            }
        }
    }

    const GLenum idx_type = index_32bit ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
    const size_t idx_stride = index_32bit ? sizeof(uint32_t) : sizeof(uint16_t);
    const void* idx_ptr = reinterpret_cast<const void*>(static_cast<uintptr_t>(start_index) * idx_stride);
    if (base_vertex != 0) {
        glDrawElementsBaseVertex(gl_topo, static_cast<GLsizei>(index_count), idx_type, idx_ptr, base_vertex);
    } else {
        glDrawElements(gl_topo, static_cast<GLsizei>(index_count), idx_type, idx_ptr);
    }

    if (self_sample_mask != 0 && self_rt_gl_id != 0) {
        for (uint32_t s = 0; s < 4u; ++s) {
            if ((self_sample_mask & (1u << s)) == 0) continue;
            glActiveTexture(GL_TEXTURE0 + s);
            glBindTexture(GL_TEXTURE_2D, self_rt_gl_id);
        }
    }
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
