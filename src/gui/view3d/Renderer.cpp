// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 FruitSlicer contributors
#include "view3d/Renderer.h"

#include <glad/gl.h>

#include <cmath>
#include <vector>

namespace gui {

namespace {

// GLSL 330 core, valid on macOS (4.1 core) and Mesa alike. No extensions.
const char* kMeshVs = R"(#version 330 core
layout(location = 0) in vec3 aPos;
uniform mat4 uViewProj;
uniform mat4 uModel;   // model -> printer coordinates
uniform vec4 uClip;    // kept where dot(uClip, (p, 1)) >= 0, when clipping is on
out vec3 vWorld;
void main() {
    vWorld = (uModel * vec4(aPos, 1.0)).xyz;
    gl_Position = uViewProj * vec4(vWorld, 1.0);
    gl_ClipDistance[0] = dot(uClip, vec4(vWorld, 1.0));
}
)";

// Flat shading from screen-space derivatives: meshes stay indexed (no
// per-face vertex copies). Faces seen from inside (open meshes, cut-away)
// are darkened.
const char* kMeshFs = R"(#version 330 core
in vec3 vWorld;
uniform vec3 uColor;
uniform vec3 uEye;
uniform float uOverhangSin;   // > 0: tint faces leaning more than this
uniform vec3 uOverhangColor;
uniform float uShade;         // how much the light shades it: 1 for the model, less for paint
uniform float uAlpha;         // under 1: see-through
out vec4 fragColor;
void main() {
    vec3 n = normalize(cross(dFdx(vWorld), dFdy(vWorld)));
    vec3 toEye = normalize(uEye - vWorld);
    if (dot(n, toEye) < 0.0) n = -n;            // faces the viewer
    vec3 outward = gl_FrontFacing ? n : -n;     // true outward normal
    vec3 base = uColor;
    if (uOverhangSin > 0.0 && outward.z < -uOverhangSin) base = mix(base, uOverhangColor, 0.55);
    vec3 key = normalize(vec3(-0.35, -0.55, 0.75));
    vec3 fill = normalize(vec3(0.6, 0.45, -0.25));
    float d = 0.38 + 0.55 * max(dot(n, key), 0.0) + 0.22 * max(dot(n, fill), 0.0);
    vec3 c = base * mix(1.0, d, uShade);
    if (!gl_FrontFacing) c *= 0.45;
    fragColor = vec4(c, uAlpha);
}
)";

// How much the light shades paint, against the model's 1: enough to keep the shape, not so much that a
// colour on the dark side is mistaken for another.
constexpr float kPaintShade = 0.4f;

const char* kLineVs = R"(#version 330 core
layout(location = 0) in vec3 aPos;
uniform mat4 uViewProj;
void main() { gl_Position = uViewProj * vec4(aPos, 1.0); }
)";

const char* kLineFs = R"(#version 330 core
uniform vec4 uColor;
out vec4 fragColor;
void main() { fragColor = uColor; }
)";

unsigned compile(GLenum type, const char* src, std::string* error) {
    const GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        if (error) *error = std::string("shader: ") + log;
        glDeleteShader(s);
        return 0;
    }
    return s;
}

unsigned link(const char* vs, const char* fs, std::string* error) {
    const GLuint v = compile(GL_VERTEX_SHADER, vs, error);
    if (!v) return 0;
    const GLuint f = compile(GL_FRAGMENT_SHADER, fs, error);
    if (!f) {
        glDeleteShader(v);
        return 0;
    }
    const GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetProgramInfoLog(p, sizeof log, nullptr, log);
        if (error) *error = std::string("program: ") + log;
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

void rgb(unsigned hex, float out[3]) {
    out[0] = ((hex >> 16) & 255) / 255.0f;
    out[1] = ((hex >> 8) & 255) / 255.0f;
    out[2] = (hex & 255) / 255.0f;
}

}  // namespace

Renderer::~Renderer() {
    if (!mesh_prog_) return;  // never initialised (no GL context)
    destroyMesh(plate_fill_);
    destroyMesh(plate_lines_);
    clearModels();
    clearExtras();
    destroyCap();
    destroyMarks();
    glDeleteProgram(mesh_prog_);
    glDeleteProgram(line_prog_);
    if (fbo_ms_) glDeleteFramebuffers(1, &fbo_ms_);
    if (rb_color_) glDeleteRenderbuffers(1, &rb_color_);
    if (rb_depth_) glDeleteRenderbuffers(1, &rb_depth_);
    if (fbo_) glDeleteFramebuffers(1, &fbo_);
    if (tex_) glDeleteTextures(1, &tex_);
    if (rb_depth_plain_) glDeleteRenderbuffers(1, &rb_depth_plain_);
}

void Renderer::destroyMesh(Mesh& m) {
    if (m.vao) glDeleteVertexArrays(1, &m.vao);
    if (m.vbo) glDeleteBuffers(1, &m.vbo);
    if (m.ibo) glDeleteBuffers(1, &m.ibo);
    m = Mesh{};
}

namespace {

void upload(unsigned& vao, unsigned& vbo, unsigned& ibo, const std::vector<float>& pos,
            const std::vector<unsigned>& idx) {
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(pos.size() * sizeof(float)), pos.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), nullptr);
    glGenBuffers(1, &ibo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(idx.size() * sizeof(unsigned)), idx.data(),
                 GL_STATIC_DRAW);
    glBindVertexArray(0);
}

// Plain triangles (x, y, z per corner, not indexed), for glDrawArrays.
void uploadFlat(unsigned& vao, unsigned& vbo, const std::vector<float>& triangles) {
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(triangles.size() * sizeof(float)), triangles.data(),
                 GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), nullptr);
    glBindVertexArray(0);
}

}  // namespace

bool Renderer::init(const fruit::PrinterProfile& printer, std::string* error) {
    mesh_prog_ = link(kMeshVs, kMeshFs, error);
    if (!mesh_prog_) return false;
    line_prog_ = link(kLineVs, kLineFs, error);
    if (!line_prog_) return false;
    const float hx = static_cast<float>(printer.build_x / 2), hy = static_cast<float>(printer.build_y / 2);
    upload(plate_fill_.vao, plate_fill_.vbo, plate_fill_.ibo, {-hx, -hy, 0, hx, -hy, 0, hx, hy, 0, -hx, hy, 0},
           {0, 1, 2, 0, 2, 3});
    plate_fill_.count = 6;
    std::vector<float> lp;
    std::vector<unsigned> li;
    auto seg = [&](float x0, float y0, float x1, float y1) {
        const unsigned b = static_cast<unsigned>(lp.size() / 3);
        lp.insert(lp.end(), {x0, y0, 0.02f, x1, y1, 0.02f});
        li.insert(li.end(), {b, b + 1});
    };
    for (float x = 0; x <= hx; x += 10) {
        seg(x, -hy, x, hy);
        if (x > 0) seg(-x, -hy, -x, hy);
    }
    for (float y = 0; y <= hy; y += 10) {
        seg(-hx, y, hx, y);
        if (y > 0) seg(-hx, -y, hx, -y);
    }
    upload(plate_lines_.vao, plate_lines_.vbo, plate_lines_.ibo, lp, li);
    plate_lines_.count = static_cast<int>(li.size());
    return true;
}

void Renderer::setModels(const std::vector<ModelDraw>& models) {
    // A model already on the GPU keeps its buffers, wherever it is in the list.
    std::vector<Model> next(models.size());
    for (std::size_t i = 0; i < models.size(); ++i) {
        const ModelDraw& d = models[i];
        Model& m = next[i];
        for (Model& old : models_)
            if (old.mesh.vao && old.geometry == d.geometry) {
                m.mesh = old.mesh;
                old.mesh = Mesh{};
                break;
            }
        m.geometry = d.geometry;
        if (!m.mesh.vao && d.mesh && !d.mesh->empty()) {
            std::vector<float> pos;
            pos.reserve(d.mesh->vertices.size() * 3);
            for (const auto& v : d.mesh->vertices)
                pos.insert(pos.end(), {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)});
            std::vector<unsigned> idx;
            idx.reserve(d.mesh->faces.size() * 3);
            for (const auto& f : d.mesh->faces)
                idx.insert(idx.end(),
                           {static_cast<unsigned>(f[0]), static_cast<unsigned>(f[1]), static_cast<unsigned>(f[2])});
            upload(m.mesh.vao, m.mesh.vbo, m.mesh.ibo, pos, idx);
            m.mesh.count = static_cast<int>(idx.size());
        }
        // Column-major 4x4 from p' = R p + t.
        const fruit::Transform& t = d.transform;
        for (int c = 0; c < 3; ++c)
            for (int r = 0; r < 3; ++r) m.matrix[c * 4 + r] = static_cast<float>(t.m[r][c]);
        m.matrix[3] = m.matrix[7] = m.matrix[11] = 0;
        m.matrix[12] = static_cast<float>(t.t.x);
        m.matrix[13] = static_cast<float>(t.t.y);
        m.matrix[14] = static_cast<float>(t.t.z);
        m.matrix[15] = 1;
        m.mirrored = t.determinant() < 0;
        m.rgb = d.rgb;
        m.tint_first = d.tint_first;
        m.tint_count = d.tint_count;
        m.tint_rgb = d.tint_rgb;
    }
    for (Model& old : models_) destroyMesh(old.mesh);
    models_ = std::move(next);
}

void Renderer::clearModels() {
    for (Model& m : models_) destroyMesh(m.mesh);
    models_.clear();
}

void Renderer::setExtras(const std::vector<const fruit::TriangleMesh*>& meshes, int key) {
    if (key == extras_key_ && extras_.size() == meshes.size()) return;
    clearExtras();
    for (const fruit::TriangleMesh* m : meshes) {
        Extra e;
        if (m && !m->empty()) {
            std::vector<float> pos;
            pos.reserve(m->vertices.size() * 3);
            for (const auto& v : m->vertices)
                pos.insert(pos.end(), {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)});
            std::vector<unsigned> idx;
            idx.reserve(m->faces.size() * 3);
            for (const auto& f : m->faces)
                idx.insert(idx.end(),
                           {static_cast<unsigned>(f[0]), static_cast<unsigned>(f[1]), static_cast<unsigned>(f[2])});
            upload(e.mesh.vao, e.mesh.vbo, e.mesh.ibo, pos, idx);
            e.mesh.count = static_cast<int>(idx.size());
        }
        extras_.push_back(e);
    }
    extras_key_ = key;
}

void Renderer::clearExtras() {
    for (Extra& e : extras_) destroyMesh(e.mesh);
    extras_.clear();
    extras_key_ = -1;
}

void Renderer::destroyCap() {
    for (Cap& c : cap_) {
        if (c.vao) glDeleteVertexArrays(1, &c.vao);
        if (c.vbo) glDeleteBuffers(1, &c.vbo);
    }
    cap_.clear();
    cap_key_ = -1;
}

void Renderer::setCut(const float plane[4], const std::vector<CapGroup>& cap, int key) {
    cut_ = true;
    for (int i = 0; i < 4; ++i) cut_plane_[i] = plane[i];
    if (key == cap_key_) return;
    destroyCap();
    for (const CapGroup& g : cap) {
        Cap c;
        c.rgb = g.rgb;
        c.count = static_cast<int>(g.triangles.size() / 3);
        if (c.count > 0) uploadFlat(c.vao, c.vbo, g.triangles);
        cap_.push_back(c);
    }
    cap_key_ = key;
}

void Renderer::clearCut() {
    cut_ = false;
    destroyCap();
}

void Renderer::destroyMarks() {
    for (Mark& m : marks_) {
        if (m.vao) glDeleteVertexArrays(1, &m.vao);
        if (m.vbo) glDeleteBuffers(1, &m.vbo);
    }
    marks_.clear();
    marks_key_ = -1;
}

void Renderer::setPlateMarks(const std::vector<PlateMark>& marks, int key) {
    if (key == marks_key_) return;
    destroyMarks();
    for (const PlateMark& p : marks) {
        Mark m;
        m.rgb = p.rgb;
        m.above = p.above;
        m.below = p.below;
        m.count = static_cast<int>(p.triangles.size() / 3);
        if (m.count > 0) uploadFlat(m.vao, m.vbo, p.triangles);
        marks_.push_back(m);
    }
    marks_key_ = key;
}

void Renderer::setExtraStyle(std::size_t i, unsigned rgb, bool visible, bool paint, float alpha, bool xray) {
    if (i >= extras_.size()) return;
    extras_[i].rgb = rgb;
    extras_[i].visible = visible;
    extras_[i].paint = paint;
    extras_[i].alpha = alpha;
    extras_[i].xray = xray;
}

unsigned Renderer::uploadMask(int w, int h, const std::vector<unsigned char>& alpha, unsigned rgb) {
    if (w <= 0 || h <= 0 || alpha.size() != static_cast<std::size_t>(w) * h) return 0;
    std::vector<unsigned char> px(alpha.size() * 4);
    for (std::size_t i = 0; i < alpha.size(); ++i) {
        px[i * 4 + 0] = static_cast<unsigned char>(rgb >> 16);
        px[i * 4 + 1] = static_cast<unsigned char>(rgb >> 8);
        px[i * 4 + 2] = static_cast<unsigned char>(rgb);
        px[i * 4 + 3] = alpha[i];
    }
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    return tex;
}

unsigned Renderer::uploadRgba(int w, int h, const std::vector<unsigned char>& rgba) {
    if (w <= 0 || h <= 0 || rgba.size() != static_cast<std::size_t>(w) * h * 4) return 0;
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    return tex;
}

void Renderer::freeTexture(unsigned tex) {
    if (!tex) return;
    const GLuint t = tex;
    glDeleteTextures(1, &t);
}

void Renderer::ensureTarget(int w, int h, int samples) {
    if (w == w_ && h == h_ && samples == samples_) return;
    if (fbo_ms_) glDeleteFramebuffers(1, &fbo_ms_), fbo_ms_ = 0;
    if (rb_color_) glDeleteRenderbuffers(1, &rb_color_), rb_color_ = 0;
    if (rb_depth_) glDeleteRenderbuffers(1, &rb_depth_), rb_depth_ = 0;
    if (fbo_) glDeleteFramebuffers(1, &fbo_), fbo_ = 0;
    if (tex_) glDeleteTextures(1, &tex_), tex_ = 0;
    if (rb_depth_plain_) glDeleteRenderbuffers(1, &rb_depth_plain_), rb_depth_plain_ = 0;
    w_ = w, h_ = h, samples_ = samples;
    glGenTextures(1, &tex_);
    glBindTexture(GL_TEXTURE_2D, tex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &fbo_);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex_, 0);
    if (samples <= 1) {
        glGenRenderbuffers(1, &rb_depth_plain_);
        glBindRenderbuffer(GL_RENDERBUFFER, rb_depth_plain_);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb_depth_plain_);
    } else {
        glGenFramebuffers(1, &fbo_ms_);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_ms_);
        glGenRenderbuffers(1, &rb_color_);
        glBindRenderbuffer(GL_RENDERBUFFER, rb_color_);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_RGBA8, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb_color_);
        glGenRenderbuffers(1, &rb_depth_);
        glBindRenderbuffer(GL_RENDERBUFFER, rb_depth_);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_DEPTH24_STENCIL8, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb_depth_);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

unsigned Renderer::render(int w, int h, const Camera& cam, int msaa_samples) {
    if (w <= 0 || h <= 0 || !mesh_prog_) return 0;
    GLint prev_fbo = 0, prev_vp[4];
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    glGetIntegerv(GL_VIEWPORT, prev_vp);
    ensureTarget(w, h, msaa_samples);
    glBindFramebuffer(GL_FRAMEBUFFER, msaa_samples > 1 ? fbo_ms_ : fbo_);
    glViewport(0, 0, w, h);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    float bg[3];
    rgb(0x0E1014, bg);
    glClearColor(bg[0], bg[1], bg[2], 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    const M4 vp = cam.proj(static_cast<float>(w) / static_cast<float>(h)) * cam.view();
    const V3 eye = cam.eye();
    // Plate: filled, pushed back so a model standing on it wins the depth test.
    glUseProgram(mesh_prog_);
    glUniformMatrix4fv(glGetUniformLocation(mesh_prog_, "uViewProj"), 1, GL_FALSE, vp.m);
    const M4 identity;
    glUniformMatrix4fv(glGetUniformLocation(mesh_prog_, "uModel"), 1, GL_FALSE, identity.m);
    glUniform3f(glGetUniformLocation(mesh_prog_, "uEye"), eye.x, eye.y, eye.z);
    glUniform1f(glGetUniformLocation(mesh_prog_, "uOverhangSin"), 0.0f);
    glUniform1f(glGetUniformLocation(mesh_prog_, "uShade"), 1.0f);
    glUniform1f(glGetUniformLocation(mesh_prog_, "uAlpha"), 1.0f);
    glUniform4f(glGetUniformLocation(mesh_prog_, "uClip"), 0, 0, 0, 1);
    float c[3];
    rgb(0x1C2028, c);
    glUniform3f(glGetUniformLocation(mesh_prog_, "uColor"), c[0], c[1], c[2]);
    // Seen from below, the plate is left out so the model's underside (where
    // the supports go) stays visible; only the grid remains, fainter.
    const bool from_below = eye.z < 0;
    if (!from_below) {
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(1.0f, 4.0f);
        glBindVertexArray(plate_fill_.vao);
        glDrawElements(GL_TRIANGLES, plate_fill_.count, GL_UNSIGNED_INT, nullptr);
        glDisable(GL_POLYGON_OFFSET_FILL);
    }
    // Grid.
    glUseProgram(line_prog_);
    glUniformMatrix4fv(glGetUniformLocation(line_prog_, "uViewProj"), 1, GL_FALSE, vp.m);
    const float g = from_below ? 0.45f : 1.0f;
    glUniform4f(glGetUniformLocation(line_prog_, "uColor"), g * 0x2E / 255.0f, g * 0x34 / 255.0f, g * 0x3F / 255.0f, 1);
    glBindVertexArray(plate_lines_.vao);
    glDrawElements(GL_LINES, plate_lines_.count, GL_UNSIGNED_INT, nullptr);
    // The plate's marks beside it (which side is the front, the vat's hinge), fainter from below as the grid is.
    for (const Mark& mk : marks_) {
        if (!mk.vao || !(from_below ? mk.below : mk.above)) continue;
        rgb(mk.rgb, c);
        glUniform4f(glGetUniformLocation(line_prog_, "uColor"), g * c[0], g * c[1], g * c[2], 1);
        glBindVertexArray(mk.vao);
        glDrawArrays(GL_TRIANGLES, 0, mk.count);
    }
    // Model, and what stands on it, cut away on one side of the plane.
    if (cut_) {
        glUseProgram(mesh_prog_);
        glUniform4fv(glGetUniformLocation(mesh_prog_, "uClip"), 1, cut_plane_);
        glEnable(GL_CLIP_DISTANCE0);
    }
    for (const Model& md : models_) {
        if (!md.mesh.vao) continue;
        glUseProgram(mesh_prog_);
        rgb(md.rgb, c);
        glUniform3f(glGetUniformLocation(mesh_prog_, "uColor"), c[0], c[1], c[2]);
        glUniformMatrix4fv(glGetUniformLocation(mesh_prog_, "uModel"), 1, GL_FALSE, md.matrix);
        // Faces that need supports, when asked: tinted by how they lean.
        // As the planner decides (OrientationSearch, PointGenerator): a face
        // needs tips when its normal points down past sin(angle from vertical).
        const float overhang_sin =
            overhang_deg_ > 0 ? static_cast<float>(std::sin(overhang_deg_ * 3.14159265358979 / 180.0)) : 0.0f;
        glUniform1f(glGetUniformLocation(mesh_prog_, "uOverhangSin"), overhang_sin);
        glUniform3f(glGetUniformLocation(mesh_prog_, "uOverhangColor"), 0x4F / 255.0f, 0x8A / 255.0f, 0xC9 / 255.0f);
        glBindVertexArray(md.mesh.vao);
        // A mirror image turns the triangles inside out on their way to the
        // plate: tell GL which way round the front now is.
        if (md.mirrored) glFrontFace(GL_CW);
        glDrawElements(GL_TRIANGLES, md.mesh.count, GL_UNSIGNED_INT, nullptr);
        glUniform1f(glGetUniformLocation(mesh_prog_, "uOverhangSin"), 0.0f);
        // The tinted faces once more, over themselves: the same points
        // through the same shader land at the same depth, which passes.
        if (md.tint_count > 0 && (md.tint_first + md.tint_count) * 3 <= static_cast<std::size_t>(md.mesh.count)) {
            rgb(md.tint_rgb, c);
            glUniform3f(glGetUniformLocation(mesh_prog_, "uColor"), c[0], c[1], c[2]);
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(md.tint_count * 3), GL_UNSIGNED_INT,
                           reinterpret_cast<const void*>(md.tint_first * 3 * sizeof(unsigned)));
        }
        glFrontFace(GL_CCW);
    }
    // Supports and tips, already in printer coordinates.
    if (!extras_.empty()) {
        glUseProgram(mesh_prog_);
        const M4 identity;
        glUniformMatrix4fv(glGetUniformLocation(mesh_prog_, "uModel"), 1, GL_FALSE, identity.m);
        for (const Extra& e : extras_) {
            if (!e.visible || !e.mesh.vao || e.paint || e.alpha < 1.0f) continue;
            rgb(e.rgb, c);
            glUniform3f(glGetUniformLocation(mesh_prog_, "uColor"), c[0], c[1], c[2]);
            glBindVertexArray(e.mesh.vao);
            glDrawElements(GL_TRIANGLES, e.mesh.count, GL_UNSIGNED_INT, nullptr);
        }
        // Paint lies on the model's own surface, which is already drawn: a
        // little nearer the eye, so it wins there and nowhere else.
        // Shaded only lightly, so a colour reads the same on the model's dark side as on its lit one.
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(-1.0f, -4.0f);
        glUniform1f(glGetUniformLocation(mesh_prog_, "uShade"), kPaintShade);
        for (const Extra& e : extras_) {
            if (!e.visible || !e.mesh.vao || !e.paint || e.alpha < 1.0f) continue;
            rgb(e.rgb, c);
            glUniform3f(glGetUniformLocation(mesh_prog_, "uColor"), c[0], c[1], c[2]);
            glBindVertexArray(e.mesh.vao);
            glDrawElements(GL_TRIANGLES, e.mesh.count, GL_UNSIGNED_INT, nullptr);
        }
        glUniform1f(glGetUniformLocation(mesh_prog_, "uShade"), 1.0f);
        glDisable(GL_POLYGON_OFFSET_FILL);
    }
    if (cut_) {
        glDisable(GL_CLIP_DISTANCE0);
        // The cap, flat, in the plane: tested against what is behind it
        // but not against itself, so each group paints over the last.
        glUseProgram(line_prog_);
        glDepthMask(GL_FALSE);
        for (const Cap& cp : cap_) {
            if (!cp.vao) continue;
            rgb(cp.rgb, c);
            glUniform4f(glGetUniformLocation(line_prog_, "uColor"), c[0], c[1], c[2], 1);
            glBindVertexArray(cp.vao);
            glDrawArrays(GL_TRIANGLES, 0, cp.count);
        }
        glDepthMask(GL_TRUE);
    }
    // See-through extras last, over what is drawn: tested against it, not
    // written, so what lies behind them still shows. Cut away like the rest.
    bool glass = false;
    for (const Extra& e : extras_) glass = glass || (e.visible && e.mesh.vao && e.alpha < 1.0f);
    if (glass) {
        glUseProgram(mesh_prog_);
        const M4 identity;
        glUniformMatrix4fv(glGetUniformLocation(mesh_prog_, "uModel"), 1, GL_FALSE, identity.m);
        glUniform1f(glGetUniformLocation(mesh_prog_, "uOverhangSin"), 0.0f);
        glUniform1f(glGetUniformLocation(mesh_prog_, "uShade"), kPaintShade);
        if (cut_) glEnable(GL_CLIP_DISTANCE0);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glDepthMask(GL_FALSE);
        for (const Extra& e : extras_) {
            if (!e.visible || !e.mesh.vao || e.alpha >= 1.0f) continue;
            rgb(e.rgb, c);
            glUniform3f(glGetUniformLocation(mesh_prog_, "uColor"), c[0], c[1], c[2]);
            glUniform1f(glGetUniformLocation(mesh_prog_, "uAlpha"), e.alpha);
            // Seen through the model, and not cut away: a marker of where something is.
            if (e.xray) {
                glDisable(GL_DEPTH_TEST);
                if (cut_) glDisable(GL_CLIP_DISTANCE0);
            }
            glBindVertexArray(e.mesh.vao);
            glDrawElements(GL_TRIANGLES, e.mesh.count, GL_UNSIGNED_INT, nullptr);
            if (e.xray) {
                glEnable(GL_DEPTH_TEST);
                if (cut_) glEnable(GL_CLIP_DISTANCE0);
            }
        }
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
        glUniform1f(glGetUniformLocation(mesh_prog_, "uAlpha"), 1.0f);
        glUniform1f(glGetUniformLocation(mesh_prog_, "uShade"), 1.0f);
        if (cut_) glDisable(GL_CLIP_DISTANCE0);
    }
    glBindVertexArray(0);
    glUseProgram(0);
    if (msaa_samples > 1) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_ms_);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo_);
        glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo));
    glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    glDisable(GL_DEPTH_TEST);
    return tex_;
}

std::string Renderer::glInfo() {
    auto str = [](GLenum e) {
        const auto* s = reinterpret_cast<const char*>(glGetString(e));
        return std::string(s ? s : "?");
    };
    return str(GL_VENDOR) + " · " + str(GL_RENDERER) + " · GL " + str(GL_VERSION) + " · GLSL " +
           str(GL_SHADING_LANGUAGE_VERSION);
}

}  // namespace gui
