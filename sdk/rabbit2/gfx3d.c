/* The 3D of an app in Rabbit2: OpenGL ES 3 (/lib/gles) draws into a
 * framebuffer that g3d_end() copies to the surface. */
#include "model.h"
#include <math.h>
#include <sos2/gles.h>
#include <sos2/graphics.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int32_t handle;
    r2_prim prim;
} mesh_t;

enum { MVP, MODEL, TINT, LIGHT_DIR, LIGHT, AMBIENT, FOG, FOG_RANGE, CAMERA, TEX, BONES, UNIFORMS };
static const char *const uniform_names[UNIFORMS] = {
    "u_mvp", "u_model", "u_tint", "u_light_dir", "u_light_col", "u_ambient",
    "u_fog_col", "u_fog_params", "u_cam_pos", "u_tex", "u_bones",
};

typedef struct {
    GLuint id;
    GLint at[UNIFORMS];
} program_t;

static struct {
    bool ready, in_pass, has_view;
    program_t still, skinned;
    GLuint white, target, color, depth;
    uint32_t w, h; /* the framebuffer's, and room to read it */
    uint32_t *pixels;
    float camera[3];
    float view[16], back[16]; /* from the world to the screen, and back */
    float stack[32][16];
    uint32_t top;
    float light_dir[3], light[3], ambient[3], fog[3], fog_near, fog_scale;
} gl;

static mesh_t meshes[256];
static r2_model models[128];

/* ---- Shaders ---- */

static const char vertex_shader[] =
    "layout(location=0) in vec3 a_pos;\n"
    "layout(location=1) in vec3 a_norm;\n"
    "layout(location=2) in vec2 a_uv;\n"
    "layout(location=3) in vec4 a_col;\n"
    "uniform mat4 u_mvp;\n"
    "uniform mat4 u_model;\n"
    "uniform vec3 u_cam_pos;\n"
    "out vec3 v_norm;\n"
    "out vec2 v_uv;\n"
    "out vec4 v_col;\n"
    "out float v_depth;\n"
    "#ifdef SKINNED\n"
    "layout(location=4) in uvec4 a_joints;\n"
    "layout(location=5) in vec4 a_weights;\n"
    "uniform vec4 u_bones[192];\n" /* R2_MAX_BONES matrices of three rows */
    "vec4 row(int n) {\n"
    "  ivec4 j = ivec4(a_joints) * 3 + n;\n"
    "  return u_bones[j.x] * a_weights.x + u_bones[j.y] * a_weights.y +\n"
    "         u_bones[j.z] * a_weights.z + u_bones[j.w] * a_weights.w;\n"
    "}\n"
    "#endif\n"
    "void main() {\n"
    "  vec4 pos = vec4(a_pos, 1.0);\n"
    "  vec3 norm = a_norm;\n"
    "#ifdef SKINNED\n"
    "  mat3x4 bone = mat3x4(row(0), row(1), row(2));\n"
    "  pos = vec4(pos * bone, 1.0);\n"
    "  norm = norm * mat3(bone);\n"
    "#endif\n"
    "  gl_Position = u_mvp * pos;\n"
    "  norm = mat3(u_model) * norm;\n"
    "  v_norm = length(norm) > 1e-6 ? normalize(norm) : vec3(0.0, 1.0, 0.0);\n"
    "  v_uv = a_uv;\n"
    "  v_col = a_col;\n"
    "  v_depth = length((u_model * pos).xyz - u_cam_pos);\n"
    "}\n";

static const char fragment_shader[] =
    "precision mediump float;\n"
    "in vec3 v_norm;\n"
    "in vec2 v_uv;\n"
    "in vec4 v_col;\n"
    "in float v_depth;\n"
    "uniform sampler2D u_tex;\n"
    "uniform vec4 u_tint;\n"
    "uniform vec3 u_light_dir;\n"
    "uniform vec3 u_light_col;\n"
    "uniform vec3 u_ambient;\n"
    "uniform vec3 u_fog_col;\n"
    "uniform vec2 u_fog_params;\n"
    "out vec4 o_col;\n"
    "void main() {\n"
    "  vec4 base = texture(u_tex, v_uv) * v_col * u_tint;\n"
    "  if (base.a < 0.01) discard;\n"
    "  vec3 n = normalize(v_norm);\n"
    "  if (!gl_FrontFacing) n = -n;\n"
    "  float ndl = max(dot(n, -u_light_dir), 0.0);\n"
    "  vec3 lit = base.rgb * (u_ambient + u_light_col * ndl);\n"
    "  if (u_fog_params.y > 0.0) {\n"
    "    float f = clamp((v_depth - u_fog_params.x) * u_fog_params.y, 0.0, 1.0);\n"
    "    lit = mix(lit, u_fog_col, f);\n"
    "  }\n"
    "  o_col = vec4(lit, base.a);\n"
    "}\n";

/* ---- The camera's matrices ---- */

static void look_at(float out[16], const float eye[3], const float target[3], const float up[3]) {
    float axes[3][3], *side = axes[0], *above = axes[1], *back = axes[2], ahead[3];
    for (int i = 0; i < 3; i++) ahead[i] = target[i] - eye[i];
    if (!r2_unit(ahead, 3)) memcpy(ahead, (float[3]){0.0f, 0.0f, -1.0f}, sizeof(ahead));
    r2_cross(side, ahead, up);
    if (!r2_unit(side, 3)) memcpy(side, r2_identity, 3 * sizeof(float));
    r2_cross(above, side, ahead);
    for (int i = 0; i < 3; i++) back[i] = -ahead[i];
    memcpy(out, r2_identity, sizeof(r2_identity));
    for (int i = 0; i < 3; i++) {
        for (int k = 0; k < 3; k++) out[k * 4 + i] = axes[i][k];
        out[12 + i] = -(axes[i][0] * eye[0] + axes[i][1] * eye[1] + axes[i][2] * eye[2]);
    }
}

/* What the camera sees: size is its angle in degrees or, without
 * perspective, its height in the world. */
static void lens(float out[16], bool perspective, float size, float aspect) {
    const float near = 0.1f, far = 500.0f;
    memcpy(out, r2_identity, sizeof(r2_identity));
    if (perspective) {
        size = !isfinite(size) ? 60.0f : size < 1.0f ? 1.0f : size > 179.0f ? 179.0f : size;
        float scale = 1.0f / tanf(size * 0.5f * (3.1415926535f / 180.0f));
        out[0] = scale / aspect;
        out[5] = scale;
        out[10] = (far + near) / (near - far);
        out[11] = -1.0f;
        out[14] = 2.0f * far * near / (near - far);
        out[15] = 0.0f;
    } else {
        float high = size * 0.5f, wide = high * aspect;
        out[0] = 1.0f / (wide > 1e-6f ? wide : 1.0f);
        out[5] = 1.0f / (high > 1e-6f ? high : 1.0f);
        out[10] = -2.0f / (far - near);
        out[14] = -(far + near) / (far - near);
    }
}

/* The inverse, out of the determinants of what is left without a row and a column. */
static bool invert(float inv[16], const float m[16]) {
    float o[16];
    for (int at = 0; at < 16; at++) {
        float r[9], sign = (at / 4 + at) & 1 ? -1.0f : 1.0f;
        for (int from = 0, n = 0; from < 16; from++) {
            if (from % 4 != at / 4 && from / 4 != at % 4) r[n++] = m[from];
        }
        float x = sign * r[0], y = sign * r[3], z = sign * r[6];
        o[at] = x * r[4] * r[8] - x * r[5] * r[7] - y * r[1] * r[8] + y * r[2] * r[7] +
                z * r[1] * r[5] - z * r[2] * r[4];
    }
    float det = m[0] * o[0] + m[1] * o[4] + m[2] * o[8] + m[3] * o[12];
    if (fabsf(det) < 1e-10f) return false;
    float scale = 1.0f / det;
    for (int i = 0; i < 16; i++) inv[i] = o[i] * scale;
    return true;
}

/* ---- OpenGL ---- */

static GLuint compile(GLenum type, const char *head, const char *text) {
    const char *parts[] = {"#version 300 es\n", head, text};
    GLuint shader = glCreateShader(type);
    GLint ok = 0;
    glShaderSource(shader, 3, parts, NULL);
    glCompileShader(shader);
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    return ok ? shader : 0;
}

static bool link_program(program_t *p, const char *head) {
    GLuint vertex = compile(GL_VERTEX_SHADER, head, vertex_shader);
    GLuint fragment = compile(GL_FRAGMENT_SHADER, "", fragment_shader);
    GLint ok = 0;
    if (!vertex || !fragment) return false;
    p->id = glCreateProgram();
    glAttachShader(p->id, vertex);
    glAttachShader(p->id, fragment);
    glLinkProgram(p->id);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    glGetProgramiv(p->id, GL_LINK_STATUS, &ok);
    for (int i = 0; i < UNIFORMS; i++) p->at[i] = glGetUniformLocation(p->id, uniform_names[i]);
    return ok;
}

static GLuint upload_texture(const uint8_t *rgba, uint32_t w, uint32_t h, GLint filter) {
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 rgba);
    return tex;
}

/* Turn graphics and GL on. An error ends the program, so nothing is undone. */
static bool start(r2_vm *vm) {
    static const EGLint config_wanted[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE,
    };
    static const EGLint context_wanted[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    static const uint8_t white[4] = {255, 255, 255, 255};
    if (gl.ready) return true;
    if (!r2_open_surface(vm)) return false;
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLConfig config = NULL;
    EGLint count = 0;
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, NULL, NULL))
        return r2_error(vm, "EGL init failed");
    if (!eglChooseConfig(display, config_wanted, &config, 1, &count) || count < 1)
        return r2_error(vm, "EGL config failed");
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, context_wanted);
    if (context == EGL_NO_CONTEXT ||
        !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context))
        return r2_error(vm, "GLES3 context failed");
    if (!link_program(&gl.still, "") || !link_program(&gl.skinned, "#define SKINNED\n"))
        return r2_error(vm, "3D shader compile failed");
    gl.white = upload_texture(white, 1, 1, GL_NEAREST);
    glGenFramebuffers(1, &gl.target);
    glGenRenderbuffers(1, &gl.color);
    glGenRenderbuffers(1, &gl.depth);

    const float len = sqrtf(6.0f); /* a light to begin with, from above */
    for (int i = 0; i < 3; i++) {
        gl.light_dir[i] = (i == 1 ? -2.0f : -1.0f) / len;
        gl.light[i] = 0.85f;
        gl.ambient[i] = 0.25f;
    }
    memcpy(gl.stack[0], r2_identity, sizeof(r2_identity));
    gl.ready = true;
    return true;
}

static bool set_target(r2_vm *vm, uint32_t w, uint32_t h) {
    glBindFramebuffer(GL_FRAMEBUFFER, gl.target);
    if (gl.w == w && gl.h == h) return true;
    glBindRenderbuffer(GL_RENDERBUFFER, gl.color);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, (GLsizei)w, (GLsizei)h);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, gl.color);
    glBindRenderbuffer(GL_RENDERBUFFER, gl.depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, (GLsizei)w, (GLsizei)h);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER,
                              gl.depth);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return r2_error(vm, "3D framebuffer incomplete");
    free(gl.pixels);
    gl.pixels = NULL;
    gl.w = w;
    gl.h = h;
    return true;
}

static void upload_prim(r2_prim *p) {
    static const struct {
        GLint count;
        size_t at;
    } fields[] = {
        {3, offsetof(r2_vertex, pos)}, {3, offsetof(r2_vertex, norm)},
        {2, offsetof(r2_vertex, uv)}, {4, offsetof(r2_vertex, color)},
        {4, offsetof(r2_vertex, joints)}, {4, offsetof(r2_vertex, weights)},
    };
    glGenVertexArrays(1, &p->vao);
    glGenBuffers(1, &p->vbo);
    glGenBuffers(1, &p->ibo);
    glBindVertexArray(p->vao);
    glBindBuffer(GL_ARRAY_BUFFER, p->vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(p->vert_count * sizeof(r2_vertex)), p->verts,
                 GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, p->ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(p->index_count * sizeof(uint32_t)),
                 p->indices, GL_STATIC_DRAW);
    for (GLuint i = 0; i < (p->skinned ? 6u : 4u); i++) {
        const GLsizei size = sizeof(r2_vertex);
        const void *at = (const void *)fields[i].at;
        glEnableVertexAttribArray(i);
        if (i == 4) glVertexAttribIPointer(i, fields[i].count, GL_UNSIGNED_SHORT, size, at);
        else glVertexAttribPointer(i, fields[i].count, GL_FLOAT, GL_FALSE, size, at);
    }
    free(p->verts);
    free(p->indices);
    p->verts = NULL;
    p->indices = NULL;
}

static void delete_prim(r2_prim *p) {
    glDeleteVertexArrays(1, &p->vao);
    glDeleteBuffers(1, &p->vbo);
    glDeleteBuffers(1, &p->ibo);
}

void r2_gfx3d_delete_tex(uint32_t tex) {
    glDeleteTextures(1, &tex);
}

/* A script's image as a texture, 0 if there is none by this number. */
static GLuint image_texture(int32_t handle) {
    r2_image *im = handle ? r2_image_get(handle) : NULL;
    if (im && !im->gl_tex) im->gl_tex = upload_texture(im->rgba, im->w, im->h, GL_LINEAR);
    return im ? im->gl_tex : 0;
}

/* rows: the joints' matrices, or NULL. */
static void draw_prim(r2_prim *p, const float model[16], GLuint tex, const float tint[4],
                      const r2_rows *rows, uint32_t row_count, bool both_sides) {
    const program_t *use = rows ? &gl.skinned : &gl.still;
    float mvp[16];
    if (!p->vao) upload_prim(p);
    if (both_sides) glDisable(GL_CULL_FACE);
    else glEnable(GL_CULL_FACE);
    r2_mat4_mul(mvp, gl.view, model);
    glUseProgram(use->id);
    glUniformMatrix4fv(use->at[MVP], 1, GL_FALSE, mvp);
    glUniformMatrix4fv(use->at[MODEL], 1, GL_FALSE, model);
    glUniform4fv(use->at[TINT], 1, tint);
    glUniform3fv(use->at[LIGHT_DIR], 1, gl.light_dir);
    glUniform3fv(use->at[LIGHT], 1, gl.light);
    glUniform3fv(use->at[AMBIENT], 1, gl.ambient);
    glUniform3fv(use->at[FOG], 1, gl.fog);
    glUniform2f(use->at[FOG_RANGE], gl.fog_near, gl.fog_scale);
    glUniform3fv(use->at[CAMERA], 1, gl.camera);
    if (rows) glUniform4fv(use->at[BONES], (GLsizei)row_count * 3, rows[0]);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex ? tex : gl.white);
    glUniform1i(use->at[TEX], 0);
    glBindVertexArray(p->vao);
    glDrawElements(GL_TRIANGLES, (GLsizei)p->index_count, GL_UNSIGNED_INT, 0);
    glBindVertexArray(0);
}

/* ---- A frame ---- */

static r2_val begin(r2_vm *vm, const r2_val *argv, bool perspective) {
    if (!start(vm)) return R2_VNIL();
    float scale = argv[4].f, looking[16], seen[16];
    scale = !isfinite(scale) || scale > 1.0f ? 1.0f : scale < 0.1f ? 0.1f : scale;
    uint32_t w = (uint32_t)floorf((float)r2_surface.width * scale + 0.5f);
    uint32_t h = (uint32_t)floorf((float)r2_surface.height * scale + 0.5f);
    if (!set_target(vm, w < 16 ? 16 : w, h < 16 ? 16 : h)) return R2_VNIL();

    memcpy(gl.camera, argv[0].v, sizeof(gl.camera));
    look_at(looking, argv[0].v, argv[1].v, argv[2].v);
    lens(seen, perspective, argv[3].f, (float)r2_surface.width / (float)r2_surface.height);
    r2_mat4_mul(gl.view, seen, looking);
    gl.has_view = invert(gl.back, gl.view);
    gl.top = 0;
    memcpy(gl.stack[0], r2_identity, sizeof(r2_identity));
    gl.in_pass = true;

    glViewport(0, 0, (GLsizei)gl.w, (GLsizei)gl.h);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(argv[5].v[0], argv[5].v[1], argv[5].v[2], argv[5].v[3]);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    return R2_VNIL();
}

R2_BUILTIN(g3d_begin) { return begin(vm, argv, true); }
R2_BUILTIN(g3d_begin_ortho) { return begin(vm, argv, false); }

R2_BUILTIN(g3d_end) {
    const struct framebuffer *s = &r2_surface;
    if (!gl.in_pass) return R2_VNIL();
    gl.in_pass = false;
    if (gl.w == s->width && gl.h == s->height) {
        (void)sos2_gles_read(s->pixels, s->width, s->height);
        return R2_VNIL();
    }
    if (!gl.pixels) gl.pixels = (uint32_t *)malloc((size_t)gl.w * gl.h * sizeof(uint32_t));
    if (!gl.pixels || sos2_gles_read(gl.pixels, gl.w, gl.h) != 0) return R2_VNIL();
    const uint32_t narrow = gl.w, wide = s->width;
    for (uint32_t y = 0; y < s->height; y++) {
        const uint32_t *from = gl.pixels + (size_t)((uint64_t)y * gl.h / s->height) * narrow;
        uint32_t *to = (uint32_t *)s->pixels + (size_t)y * wide, *end = to + wide;
        for (uint32_t rest = 0; to < end; to++) { /* from[x * narrow / wide] */
            *to = *from | 0xFF000000u;
            for (rest += narrow; rest >= wide; rest -= wide) from++;
        }
    }
    return R2_VNIL();
}

R2_BUILTIN(g3d_light) {
    if (!start(vm)) return R2_VNIL();
    float dir[3];
    memcpy(dir, argv[0].v, sizeof(dir));
    if (r2_unit(dir, 3)) memcpy(gl.light_dir, dir, sizeof(dir));
    memcpy(gl.light, argv[1].v, sizeof(gl.light));
    memcpy(gl.ambient, argv[2].v, sizeof(gl.ambient));
    return R2_VNIL();
}

R2_BUILTIN(g3d_fog) {
    if (!start(vm)) return R2_VNIL();
    gl.fog_near = argv[0].f;
    gl.fog_scale = argv[1].f > argv[0].f ? 1.0f / (argv[1].f - argv[0].f) : 0.0f;
    memcpy(gl.fog, argv[2].v, sizeof(gl.fog));
    return R2_VNIL();
}

R2_BUILTIN(g3d_push) {
    if (!start(vm)) return R2_VNIL();
    if (gl.top + 1 == sizeof(gl.stack) / sizeof(gl.stack[0]))
        return r2_fail(vm, "g3d_push(): matrix stack overflow");
    memcpy(gl.stack[gl.top + 1], gl.stack[gl.top], sizeof(gl.stack[0]));
    gl.top++;
    return R2_VNIL();
}

R2_BUILTIN(g3d_pop) {
    if (!start(vm)) return R2_VNIL();
    if (gl.top == 0) return r2_fail(vm, "g3d_pop(): matrix stack underflow");
    gl.top--;
    return R2_VNIL();
}

R2_BUILTIN(g3d_transform) {
    if (argv[1].type != R2_VEC3 && argv[1].type != R2_VEC4)
        return r2_fail(vm, "g3d_transform(): expected (vec3 pos, vec3|vec4 rot, vec3 scale)");
    if (!start(vm)) return R2_VNIL();
    r2_trs to;
    float m[16];
    memcpy(to.t, argv[0].v, sizeof(to.t));
    memcpy(to.r, argv[1].v, sizeof(to.r));
    memcpy(to.s, argv[2].v, sizeof(to.s));
    if (argv[1].type == R2_VEC3) r2_quat_from_euler(to.r, argv[1].v);
    else if (!r2_unit(to.r, 4)) memcpy(to.r, r2_identity + 12, sizeof(to.r));
    r2_mat4_from_trs(m, &to);
    r2_mat4_mul(gl.stack[gl.top], gl.stack[gl.top], m);
    return R2_VNIL();
}

/* ---- A script's meshes ---- */

static r2_prim *mesh_get(int32_t handle) {
    mesh_t *mesh = (mesh_t *)r2_slot_get(R2_TABLE(meshes), handle);
    return mesh ? &mesh->prim : NULL;
}

/* What is wrong with the lists, or NULL. */
static const char *fill_mesh(r2_prim *p, const r2_list *const lists[4]) {
    const r2_list *pos = lists[0], *norm = lists[1], *uv = lists[2], *index = lists[3];
    if (!p->verts || !p->indices) return "out of memory";
    for (uint32_t i = 0; i < pos->len; i++) {
        r2_vertex *v = &p->verts[i];
        *v = (r2_vertex){.norm = {0.0f, 1.0f, 0.0f}, .color = {1.0f, 1.0f, 1.0f, 1.0f},
                         .weights = {1.0f}};
        if (pos->items[i].type != R2_VEC3) return "g3d_mesh(): positions must be vec3";
        memcpy(v->pos, pos->items[i].v, sizeof(v->pos));
        r2_bounds_add(&p->bounds, v->pos);
        if (i < norm->len && norm->items[i].type == R2_VEC3)
            memcpy(v->norm, norm->items[i].v, sizeof(v->norm));
        if (i < uv->len && uv->items[i].type == R2_VEC2)
            memcpy(v->uv, uv->items[i].v, sizeof(v->uv));
    }
    for (uint32_t i = 0; i < index->len; i++) {
        p->indices[i] = (uint32_t)index->items[i].i;
        if (index->items[i].type != R2_INT || p->indices[i] >= pos->len)
            return "g3d_mesh(): invalid index";
    }
    return NULL;
}

R2_BUILTIN(g3d_mesh) {
    if (!start(vm)) return R2_VNIL();
    const r2_list *const lists[4] = {(r2_list *)argv[0].obj, (r2_list *)argv[1].obj,
                                     (r2_list *)argv[2].obj, (r2_list *)argv[3].obj};
    uint32_t vertices = lists[0]->len, indices = lists[3]->len;
    if (!vertices || !indices) return r2_fail(vm, "g3d_mesh(): empty positions or indices");
    mesh_t *mesh = (mesh_t *)r2_slot_new(R2_TABLE(meshes));
    if (!mesh) return r2_fail(vm, "too many meshes");
    mesh->prim = (r2_prim){
        .verts = (r2_vertex *)malloc(vertices * sizeof(r2_vertex)), .vert_count = vertices,
        .indices = (uint32_t *)malloc(indices * sizeof(uint32_t)), .index_count = indices,
        .material = -1, .bounds = R2_NO_BOUNDS,
    };
    const char *wrong = fill_mesh(&mesh->prim, lists);
    return wrong ? r2_fail(vm, "%s", wrong) : R2_VINT(mesh->handle);
}

R2_BUILTIN(free_mesh) {
    mesh_t *mesh = (mesh_t *)r2_slot_get(R2_TABLE(meshes), argv[0].i);
    if (!mesh) return R2_VBOOL(0);
    delete_prim(&mesh->prim);
    free(mesh->prim.verts);
    free(mesh->prim.indices);
    mesh->handle = 0;
    return R2_VBOOL(1);
}

static r2_val vec3(const float v[3]) {
    return R2_VVEC3(v[0], v[1], v[2]);
}

R2_BUILTIN(mesh_bounds) {
    const r2_prim *p = mesh_get(argv[0].i);
    if (!p) return r2_fail(vm, "mesh_bounds(): invalid mesh handle");
    return R2_MAP_OF(vm, {"min", vec3(p->bounds.min)}, {"max", vec3(p->bounds.max)});
}

R2_BUILTIN(g3d_draw) {
    if (!gl.in_pass) return R2_VNIL();
    r2_prim *p = mesh_get(argv[0].i);
    if (!p) return r2_fail(vm, "g3d_draw(): invalid mesh handle");
    GLuint tex = image_texture(argv[1].i); /* 0 for nil */
    draw_prim(p, gl.stack[gl.top], tex, argv[2].v, NULL, 0, false);
    return R2_VNIL();
}

/* ---- Models ---- */

static r2_model *model_get(r2_vm *vm, const char *name, r2_val handle) {
    r2_model *m = (r2_model *)r2_slot_get(R2_TABLE(models), handle.i);
    if (!m) r2_error(vm, "%s(): invalid model handle", name);
    return m;
}

R2_BUILTIN(load_model) {
    if (!start(vm)) return R2_VNIL();
    r2_model *m = (r2_model *)r2_slot_new(R2_TABLE(models));
    if (!m) return r2_fail(vm, "too many models");
    if (!r2_model_load(vm, ((r2_str *)argv[0].obj)->data, m)) return R2_VNIL();
    for (r2_image *im = m->images; im < m->images + m->image_count; im++) {
        if (im->rgba) im->gl_tex = upload_texture(im->rgba, im->w, im->h, GL_LINEAR);
        free(im->rgba);
        im->rgba = NULL;
    }
    return R2_VINT(m->handle);
}

R2_BUILTIN(free_model) {
    r2_model *m = (r2_model *)r2_slot_get(R2_TABLE(models), argv[0].i);
    if (!m) return R2_VBOOL(0);
    for (r2_mesh *mesh = m->meshes; mesh < m->meshes + m->mesh_count; mesh++) {
        for (uint32_t i = 0; i < mesh->prim_count; i++) delete_prim(&mesh->prims[i]);
    }
    for (uint32_t i = 0; i < m->image_count; i++) glDeleteTextures(1, &m->images[i].gl_tex);
    r2_model_free(m);
    return R2_VBOOL(1);
}

R2_BUILTIN(model_set_tex) {
    r2_model *m = model_get(vm, "model_set_tex", argv[0]);
    if (!m || (uint32_t)argv[1].i >= m->material_count) return m ? R2_VBOOL(0) : R2_VNIL();
    m->materials[argv[1].i].override = argv[2].i;
    return R2_VBOOL(1);
}

R2_BUILTIN(model_anims) {
    r2_model *m = model_get(vm, "model_anims", argv[0]);
    r2_list *l = m ? r2_list_new(vm, m->clip_count) : NULL;
    if (!l) return R2_VNIL();
    for (uint32_t i = 0; i < m->clip_count && m->clips[i].name; i++) {
        r2_list_push(vm, l, r2_str_val(r2_str_from_cstr(vm, m->clips[i].name)));
    }
    return R2_VOBJ(R2_LIST, l);
}

R2_BUILTIN(model_anim_len) {
    r2_model *m = model_get(vm, "model_anim_len", argv[0]);
    int32_t clip = m ? r2_model_clip(m, ((r2_str *)argv[1].obj)->data) : -1;
    return !m ? R2_VNIL() : R2_VFLT(clip < 0 ? 0.0f : m->clips[clip].duration);
}

R2_BUILTIN(model_bounds) {
    r2_model *m = model_get(vm, "model_bounds", argv[0]);
    if (!m) return R2_VNIL();
    return R2_MAP_OF(vm, {"min", vec3(m->bounds.min)}, {"max", vec3(m->bounds.max)});
}

R2_BUILTIN(model_node_xform) {
    r2_model *m = model_get(vm, "model_node_xform", argv[0]);
    if (!m) return R2_VNIL();
    const char *name = ((r2_str *)argv[3].obj)->data;
    uint32_t node = 0;
    for (; node < m->node_count; node++) {
        if (m->nodes[node].name && strcmp(m->nodes[node].name, name) == 0) break;
    }
    if (node == m->node_count) return R2_VNIL();
    int32_t clip = argv[1].type == R2_STR ? r2_model_clip(m, ((r2_str *)argv[1].obj)->data) : -1;
    r2_pose *pose = r2_model_pose(m, clip, argv[2].f, -1, 0.0f, 0.0f);
    if (!pose) return R2_VNIL();
    r2_trs at;
    r2_mat4_to_trs(&at, pose[node].world);
    free(pose);
    return R2_MAP_OF(vm, {"pos", vec3(at.t)}, {"rot", R2_VVEC4(at.r[0], at.r[1], at.r[2], at.r[3])},
                     {"scale", vec3(at.s)});
}

/* A part of a model in its material, with the script's image and tint. */
static void draw_material(const r2_model *m, r2_prim *p, const float at[16], r2_val image,
                          const float tint[4], const r2_rows *rows, uint32_t row_count) {
    static const r2_material none = {.color = {1.0f, 1.0f, 1.0f, 1.0f}, .image = -1};
    const r2_material *mat = p->material >= 0 ? &m->materials[p->material] : &none;
    GLuint given = image_texture(image.i), own = image_texture(mat->override);
    GLuint tex = given ? given : own;
    if (!tex && !mat->override && mat->image >= 0) tex = m->images[mat->image].gl_tex;
    /* Without a picture a material's colour only stands for the one given. */
    bool keep = !(given || own) || mat->image >= 0;
    float color[4];
    for (int i = 0; i < 4; i++) color[i] = keep || i == 3 ? tint[i] * mat->color[i] : tint[i];
    draw_prim(p, at, tex, color, rows, row_count, mat->double_sided);
}

static r2_val draw_model(const r2_model *m, int32_t a, float time_a, int32_t b, float time_b,
                         float weight, r2_val image, const float tint[4]) {
    const float *root = gl.stack[gl.top];
    r2_pose *pose = gl.in_pass ? r2_model_pose(m, a, time_a, b, time_b, weight) : NULL;
    for (uint32_t i = 0; pose && i < m->node_count; i++) {
        const r2_node *node = &m->nodes[i];
        if (node->mesh < 0) continue;
        const r2_mesh *mesh = &m->meshes[node->mesh];
        const r2_skin *skin = node->skin >= 0 ? &m->skins[node->skin] : NULL;
        r2_rows *rows = skin ? r2_skin_rows(skin, pose) : NULL;
        float at[16];
        r2_mat4_mul(at, root, skin ? r2_identity : pose[i].world); /* its joints place a skin */
        for (r2_prim *p = mesh->prims; p < mesh->prims + mesh->prim_count; p++) {
            r2_rows bones[R2_MAX_BONES];
            const r2_rows *use = p->skinned ? rows : NULL;
            uint32_t count = use ? skin->count : 0;
            if (use && p->bone_count) {
                use = bones;
                count = p->bone_count;
                for (uint32_t k = 0; k < count; k++) {
                    memcpy(bones[k], rows[p->bones[k]], sizeof(bones[k]));
                }
            }
            draw_material(m, p, at, image, tint, use, count);
        }
        free(rows);
    }
    free(pose);
    return R2_VNIL();
}

R2_BUILTIN(g3d_draw_model) {
    r2_model *m = model_get(vm, "g3d_draw_model", argv[0]);
    return m ? draw_model(m, -1, 0.0f, -1, 0.0f, 0.0f, argv[1], argv[2].v) : R2_VNIL();
}

R2_BUILTIN(g3d_draw_anim) {
    r2_model *m = model_get(vm, "g3d_draw_anim", argv[0]);
    if (!m) return R2_VNIL();
    int32_t clip = r2_model_clip(m, ((r2_str *)argv[1].obj)->data);
    return draw_model(m, clip, argv[2].f, -1, 0.0f, 0.0f, argv[3], argv[4].v);
}

R2_BUILTIN(g3d_draw_anim_blend) {
    r2_model *m = model_get(vm, "g3d_draw_anim_blend", argv[0]);
    if (!m) return R2_VNIL();
    int32_t a = r2_model_clip(m, ((r2_str *)argv[1].obj)->data);
    int32_t b = r2_model_clip(m, ((r2_str *)argv[3].obj)->data);
    return draw_model(m, a, argv[2].f, b, argv[4].f, argv[5].f, argv[6], argv[7].v);
}

/* ---- From the world to the screen and back ---- */

R2_BUILTIN(g3d_project) {
    float in[4] = {argv[0].v[0], argv[0].v[1], argv[0].v[2], 1.0f}, out[4] = {0};
    if (gl.has_view) r2_mat4_apply(out, gl.view, in);
    if (!(out[3] > 1e-6f)) return R2_VVEC3(-1.0f, -1.0f, -1.0f);
    return R2_VVEC3((out[0] / out[3] * 0.5f + 0.5f) * (float)r2_surface.columns,
                    (0.5f - out[1] / out[3] * 0.5f) * (float)r2_surface.rows, out[2] / out[3]);
}

R2_BUILTIN(g3d_ray) {
    if (!gl.has_view) return R2_VNIL();
    float x = argv[0].f / (float)r2_surface.columns * 2.0f - 1.0f;
    float y = 1.0f - argv[1].f / (float)r2_surface.rows * 2.0f;
    float from[4], to[4];
    r2_mat4_apply(from, gl.back, (float[4]){x, y, -1.0f, 1.0f});
    r2_mat4_apply(to, gl.back, (float[4]){x, y, 1.0f, 1.0f});
    if (fabsf(from[3]) < 1e-6f || fabsf(to[3]) < 1e-6f) return R2_VNIL();
    for (int i = 0; i < 3; i++) {
        from[i] /= from[3];
        to[i] = to[i] / to[3] - from[i];
    }
    r2_unit(to, 3);
    return R2_MAP_OF(vm, {"origin", vec3(from)}, {"dir", vec3(to)});
}
