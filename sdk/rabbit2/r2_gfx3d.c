/* Rabbit2 immediate-mode 3D engine over SOS2's /lib/gles (OpenGL ES 3.0 + EGL 1.5). */
#ifdef RABBIT2_RUNTIME

#include "r2_model.h"
#include <math.h>
#include <sos2/gles.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define R2_MAX_MESHES    256u
#define R2_MAX_MODELS    128u
#define R2_MAT_STACK_MAX 32u

typedef struct {
    r2_prim prim;
    uint32_t gen;
    bool used;
} r2_mesh_slot;

typedef struct {
    r2_model *model;
    uint32_t gen;
    bool used;
} r2_model_slot;

typedef struct {
    GLuint prog;
    GLint u_mvp;
    GLint u_model;
    GLint u_tint;
    GLint u_light_dir;
    GLint u_light_col;
    GLint u_ambient;
    GLint u_fog_col;
    GLint u_fog_params;
    GLint u_cam_pos;
    GLint u_tex;
    GLint u_bones;
} r2_shader_prog;

typedef struct {
    bool gl_ready;
    bool in_pass;
    EGLDisplay dpy;
    EGLContext ctx;

    GLuint fbo;
    GLuint color_rb;
    GLuint depth_rb;
    uint32_t fbo_w, fbo_h;
    uint32_t *fbo_pixels;
    uint32_t *xmap;
    uint32_t xmap_sw, xmap_fw;

    GLuint white_tex;
    r2_shader_prog sh_static;
    r2_shader_prog sh_skinned;

    float cam_pos[3];
    float view_mat[16];
    float proj_mat[16];
    float vp_mat[16];
    float inv_vp_mat[16];
    bool has_vp;

    float mat_stack[R2_MAT_STACK_MAX][16];
    uint32_t stack_top;

    float light_dir[3];
    float light_col[3];
    float ambient_col[3];
    float fog_col[3];
    float fog_near;
    float fog_inv_range;

    r2_mesh_slot meshes[R2_MAX_MESHES];
    r2_model_slot models[R2_MAX_MODELS];
} r2_gfx3d_state;

/* ---- Shaders (OpenGL ES 3.00, 64 affine 3x4 bones = 192 vec4 constants) ---- */

static const char *VS_STATIC =
    "#version 300 es\n"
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
    "void main() {\n"
    "  vec4 wpos = u_model * vec4(a_pos, 1.0);\n"
    "  gl_Position = u_mvp * vec4(a_pos, 1.0);\n"
    "  vec3 wn = mat3(u_model) * a_norm;\n"
    "  v_norm = length(wn) > 1e-6 ? normalize(wn) : vec3(0.0, 1.0, 0.0);\n"
    "  v_uv = a_uv;\n"
    "  v_col = a_col;\n"
    "  v_depth = length(wpos.xyz - u_cam_pos);\n"
    "}\n";

static const char *VS_SKINNED =
    "#version 300 es\n"
    "layout(location=0) in vec3 a_pos;\n"
    "layout(location=1) in vec3 a_norm;\n"
    "layout(location=2) in vec2 a_uv;\n"
    "layout(location=3) in vec4 a_col;\n"
    "layout(location=4) in uvec4 a_joints;\n"
    "layout(location=5) in vec4 a_weights;\n"
    "uniform mat4 u_mvp;\n"
    "uniform mat4 u_model;\n"
    "uniform vec3 u_cam_pos;\n"
    "uniform vec4 u_bones[192];\n"
    "out vec3 v_norm;\n"
    "out vec2 v_uv;\n"
    "out vec4 v_col;\n"
    "out float v_depth;\n"
    "void main() {\n"
    "  int j0 = int(a_joints.x) * 3;\n"
    "  int j1 = int(a_joints.y) * 3;\n"
    "  int j2 = int(a_joints.z) * 3;\n"
    "  int j3 = int(a_joints.w) * 3;\n"
    "  vec4 r0 = u_bones[j0]*a_weights.x + u_bones[j1]*a_weights.y + u_bones[j2]*a_weights.z + u_bones[j3]*a_weights.w;\n"
    "  vec4 r1 = u_bones[j0+1]*a_weights.x + u_bones[j1+1]*a_weights.y + u_bones[j2+1]*a_weights.z + u_bones[j3+1]*a_weights.w;\n"
    "  vec4 r2 = u_bones[j0+2]*a_weights.x + u_bones[j1+2]*a_weights.y + u_bones[j2+2]*a_weights.z + u_bones[j3+2]*a_weights.w;\n"
    "  vec4 p4 = vec4(a_pos, 1.0);\n"
    "  vec3 spos = vec3(dot(r0, p4), dot(r1, p4), dot(r2, p4));\n"
    "  vec3 snrm = vec3(dot(r0.xyz, a_norm), dot(r1.xyz, a_norm), dot(r2.xyz, a_norm));\n"
    "  vec4 wpos = u_model * vec4(spos, 1.0);\n"
    "  gl_Position = u_mvp * vec4(spos, 1.0);\n"
    "  vec3 wn = mat3(u_model) * snrm;\n"
    "  v_norm = length(wn) > 1e-6 ? normalize(wn) : vec3(0.0, 1.0, 0.0);\n"
    "  v_uv = a_uv;\n"
    "  v_col = a_col;\n"
    "  v_depth = length(wpos.xyz - u_cam_pos);\n"
    "}\n";

static const char *FS_LIT =
    "#version 300 es\n"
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

/* ---- Math Helpers (View, Projection, Inverse) ---- */

static void mat4_look_at(float out[16], const float eye[3], const float tgt[3], const float up[3]) {
    float fx = tgt[0] - eye[0], fy = tgt[1] - eye[1], fz = tgt[2] - eye[2];
    float fl = sqrtf(fx * fx + fy * fy + fz * fz);
    if (fl > 1e-8f) { fx /= fl; fy /= fl; fz /= fl; }
    else { fx = 0; fy = 0; fz = -1; }

    float sx = fy * up[2] - fz * up[1];
    float sy = fz * up[0] - fx * up[2];
    float sz = fx * up[1] - fy * up[0];
    float sl = sqrtf(sx * sx + sy * sy + sz * sz);
    if (sl > 1e-8f) { sx /= sl; sy /= sl; sz /= sl; }
    else { sx = 1; sy = 0; sz = 0; }

    float ux = sy * fz - sz * fy;
    float uy = sz * fx - sx * fz;
    float uz = sx * fy - sy * fx;

    out[0] = sx;  out[4] = sy;  out[8]  = sz;  out[12] = -(sx * eye[0] + sy * eye[1] + sz * eye[2]);
    out[1] = ux;  out[5] = uy;  out[9]  = uz;  out[13] = -(ux * eye[0] + uy * eye[1] + uz * eye[2]);
    out[2] = -fx; out[6] = -fy; out[10] = -fz; out[14] =  (fx * eye[0] + fy * eye[1] + fz * eye[2]);
    out[3] = 0;   out[7] = 0;   out[11] = 0;   out[15] = 1.0f;
}

static void mat4_perspective(float out[16], float fov_deg, float aspect, float zn, float zf) {
    memset(out, 0, 16 * sizeof(float));
    if (!isfinite(fov_deg)) fov_deg = 60.0f;
    if (fov_deg < 1.0f) fov_deg = 1.0f;
    if (fov_deg > 179.0f) fov_deg = 179.0f;
    float f = 1.0f / tanf(fov_deg * 0.5f * (3.1415926535f / 180.0f));
    out[0] = f / (aspect > 1e-6f ? aspect : 1.0f);
    out[5] = f;
    out[10] = (zf + zn) / (zn - zf);
    out[11] = -1.0f;
    out[14] = (2.0f * zf * zn) / (zn - zf);
}

static void mat4_ortho(float out[16], float hw, float hh, float zn, float zf) {
    memset(out, 0, 16 * sizeof(float));
    out[0] = 1.0f / (hw > 1e-6f ? hw : 1.0f);
    out[5] = 1.0f / (hh > 1e-6f ? hh : 1.0f);
    out[10] = -2.0f / (zf - zn);
    out[14] = -(zf + zn) / (zf - zn);
    out[15] = 1.0f;
}

static bool mat4_invert(float inv[16], const float m[16]) {
    float o[16];
    o[0]  =  m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    o[4]  = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    o[8]  =  m[4]*m[9]*m[15]  - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    o[12] = -m[4]*m[9]*m[14]  + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    o[1]  = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    o[5]  =  m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    o[9]  = -m[0]*m[9]*m[15]  + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    o[13] =  m[0]*m[9]*m[14]  - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    o[2]  =  m[1]*m[6]*m[15]  - m[1]*m[7]*m[14]  - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7]  - m[13]*m[3]*m[6];
    o[6]  = -m[0]*m[6]*m[15]  + m[0]*m[7]*m[14]  + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7]  + m[12]*m[3]*m[6];
    o[10] =  m[0]*m[5]*m[15]  - m[0]*m[7]*m[13]  - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7]  - m[12]*m[3]*m[5];
    o[14] = -m[0]*m[5]*m[14]  + m[0]*m[6]*m[13]  + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6]  + m[12]*m[2]*m[5];
    o[3]  = -m[1]*m[6]*m[11]  + m[1]*m[7]*m[10]  + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7]   + m[9]*m[3]*m[6];
    o[7]  =  m[0]*m[6]*m[11]  - m[0]*m[7]*m[10]  - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7]   - m[8]*m[3]*m[6];
    o[11] = -m[0]*m[5]*m[11]  + m[0]*m[7]*m[9]   + m[4]*m[1]*m[11] - m[4]*m[3]*m[9]  - m[8]*m[1]*m[7]   + m[8]*m[3]*m[5];
    o[15] =  m[0]*m[5]*m[10]  - m[0]*m[6]*m[9]   - m[4]*m[1]*m[10] + m[4]*m[2]*m[9]  + m[8]*m[1]*m[6]   - m[8]*m[2]*m[5];
    float det = m[0]*o[0] + m[1]*o[4] + m[2]*o[8] + m[3]*o[12];
    if (fabsf(det) < 1e-10f) return false;
    float idet = 1.0f / det;
    for (int i = 0; i < 16; i++) inv[i] = o[i] * idet;
    return true;
}

static void mat4_mul_vec4(float out[4], const float m[16], const float v[4]) {
    for (int r = 0; r < 4; r++) {
        out[r] = m[0 * 4 + r] * v[0] + m[1 * 4 + r] * v[1] +
                 m[2 * 4 + r] * v[2] + m[3 * 4 + r] * v[3];
    }
}

/* ---- Lazy GLES3 Setup ---- */

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static bool build_program(r2_shader_prog *sp, const char *vs_src, const char *fs_src) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return false;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        glDeleteProgram(prog);
        return false;
    }
    sp->prog = prog;
    sp->u_mvp        = glGetUniformLocation(prog, "u_mvp");
    sp->u_model      = glGetUniformLocation(prog, "u_model");
    sp->u_tint       = glGetUniformLocation(prog, "u_tint");
    sp->u_light_dir  = glGetUniformLocation(prog, "u_light_dir");
    sp->u_light_col  = glGetUniformLocation(prog, "u_light_col");
    sp->u_ambient    = glGetUniformLocation(prog, "u_ambient");
    sp->u_fog_col    = glGetUniformLocation(prog, "u_fog_col");
    sp->u_fog_params = glGetUniformLocation(prog, "u_fog_params");
    sp->u_cam_pos    = glGetUniformLocation(prog, "u_cam_pos");
    sp->u_tex        = glGetUniformLocation(prog, "u_tex");
    sp->u_bones      = glGetUniformLocation(prog, "u_bones");
    return true;
}

static void cleanup_gl_state(r2_gfx3d_state *g) {
    if (g->ctx != EGL_NO_CONTEXT && g->dpy != EGL_NO_DISPLAY) {
        if (g->sh_static.prog)  { glDeleteProgram(g->sh_static.prog);  g->sh_static.prog = 0; }
        if (g->sh_skinned.prog) { glDeleteProgram(g->sh_skinned.prog); g->sh_skinned.prog = 0; }
        if (g->white_tex)       { glDeleteTextures(1, &g->white_tex);  g->white_tex = 0; }
        if (g->fbo)             { glDeleteFramebuffers(1, &g->fbo);    g->fbo = 0; }
        if (g->color_rb)        { glDeleteRenderbuffers(1, &g->color_rb); g->color_rb = 0; }
        if (g->depth_rb)        { glDeleteRenderbuffers(1, &g->depth_rb); g->depth_rb = 0; }
        eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(g->dpy, g->ctx);
        g->ctx = EGL_NO_CONTEXT;
    }
    if (g->dpy != EGL_NO_DISPLAY) {
        eglTerminate(g->dpy);
        g->dpy = EGL_NO_DISPLAY;
    }
    g->gl_ready = false;
}

static r2_gfx3d_state *ensure_g3d(r2_vm *vm) {
    r2_gfx3d_state *g = (r2_gfx3d_state *)vm->gfx3d;
    if (g && g->gl_ready) return g;
    r2_platform_ensure_graphics(vm);
    if (vm->has_error) return NULL;

    if (!g) {
        g = (r2_gfx3d_state *)calloc(1, sizeof(r2_gfx3d_state));
        if (!g) { r2_error(vm, "out of memory"); return NULL; }
        g->dpy = EGL_NO_DISPLAY;
        g->ctx = EGL_NO_CONTEXT;
        vm->gfx3d = g;
    }

    g->dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g->dpy == EGL_NO_DISPLAY || !eglInitialize(g->dpy, NULL, NULL)) {
        g->dpy = EGL_NO_DISPLAY;
        r2_error(vm, "EGL init failed");
        return NULL;
    }
    static const EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg = NULL;
    EGLint ncfg = 0;
    if (!eglChooseConfig(g->dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
        cleanup_gl_state(g);
        r2_error(vm, "EGL config failed");
        return NULL;
    }
    static const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    g->ctx = eglCreateContext(g->dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (g->ctx == EGL_NO_CONTEXT || !eglMakeCurrent(g->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g->ctx)) {
        cleanup_gl_state(g);
        r2_error(vm, "GLES3 context failed");
        return NULL;
    }

    if (!build_program(&g->sh_static, VS_STATIC, FS_LIT) ||
        !build_program(&g->sh_skinned, VS_SKINNED, FS_LIT)) {
        cleanup_gl_state(g);
        r2_error(vm, "3D shader compile failed");
        return NULL;
    }

    /* 1x1 white fallback texture. */
    uint8_t white[4] = {255, 255, 255, 255};
    glGenTextures(1, &g->white_tex);
    glBindTexture(GL_TEXTURE_2D, g->white_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);

    glGenFramebuffers(1, &g->fbo);
    glGenRenderbuffers(1, &g->color_rb);
    glGenRenderbuffers(1, &g->depth_rb);

    /* Sensible default directional light + ambient. */
    float len = sqrtf(1.0f + 4.0f + 1.0f);
    g->light_dir[0] = -1.0f / len;
    g->light_dir[1] = -2.0f / len;
    g->light_dir[2] = -1.0f / len;
    g->light_col[0] = g->light_col[1] = g->light_col[2] = 0.85f;
    g->ambient_col[0] = g->ambient_col[1] = g->ambient_col[2] = 0.25f;
    r2_mat4_identity(g->mat_stack[0]);
    g->gl_ready = true;
    return g;
}

static bool ensure_fbo(r2_vm *vm, r2_gfx3d_state *g, uint32_t w, uint32_t h) {
    if (w < 16) w = 16;
    if (h < 16) h = 16;
    if (g->fbo_w == w && g->fbo_h == h) {
        glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
        return true;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    glBindRenderbuffer(GL_RENDERBUFFER, g->color_rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, (GLsizei)w, (GLsizei)h);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, g->color_rb);
    glBindRenderbuffer(GL_RENDERBUFFER, g->depth_rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, (GLsizei)w, (GLsizei)h);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g->depth_rb);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        r2_error(vm, "3D framebuffer incomplete");
        return false;
    }
    free(g->fbo_pixels);
    g->fbo_pixels = NULL;
    g->fbo_w = w;
    g->fbo_h = h;
    return true;
}

static GLuint upload_gl_texture(const uint8_t *rgba, uint32_t w, uint32_t h) {
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    return tex;
}

static void upload_prim(r2_prim *pr) {
    if (pr->gl_vao || !pr->verts || pr->vert_count == 0) return;
    glGenVertexArrays(1, &pr->gl_vao);
    glGenBuffers(1, &pr->gl_vbo);
    glGenBuffers(1, &pr->gl_ibo);
    glBindVertexArray(pr->gl_vao);
    glBindBuffer(GL_ARRAY_BUFFER, pr->gl_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(pr->vert_count * sizeof(r2_vertex)),
                 pr->verts, GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, pr->gl_ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(pr->index_count * sizeof(uint32_t)),
                 pr->indices, GL_STATIC_DRAW);

    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(r2_vertex), (void *)offsetof(r2_vertex, pos));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(r2_vertex), (void *)offsetof(r2_vertex, norm));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(r2_vertex), (void *)offsetof(r2_vertex, uv));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(r2_vertex), (void *)offsetof(r2_vertex, color));
    if (pr->skinned) {
        glEnableVertexAttribArray(4);
        glVertexAttribIPointer(4, 4, GL_UNSIGNED_SHORT, sizeof(r2_vertex), (void *)offsetof(r2_vertex, joints));
        glEnableVertexAttribArray(5);
        glVertexAttribPointer(5, 4, GL_FLOAT, GL_FALSE, sizeof(r2_vertex), (void *)offsetof(r2_vertex, weights));
    }
    glBindVertexArray(0);
}

static void delete_prim_gl(r2_prim *pr) {
    if (pr->gl_vao) { glDeleteVertexArrays(1, &pr->gl_vao); pr->gl_vao = 0; }
    if (pr->gl_vbo) { glDeleteBuffers(1, &pr->gl_vbo); pr->gl_vbo = 0; }
    if (pr->gl_ibo) { glDeleteBuffers(1, &pr->gl_ibo); pr->gl_ibo = 0; }
}

void r2_gfx3d_delete_tex(r2_vm *vm, uint32_t gl_tex) {
    r2_gfx3d_state *g = (r2_gfx3d_state *)vm->gfx3d;
    if (g && g->gl_ready && gl_tex) {
        GLuint t = (GLuint)gl_tex;
        glDeleteTextures(1, &t);
    }
}

void r2_gfx3d_shutdown(r2_vm *vm) {
    r2_gfx3d_state *g = (r2_gfx3d_state *)vm->gfx3d;
    if (!g) return;
    for (uint32_t i = 0; i < R2_MAX_MESHES; i++) {
        if (g->meshes[i].used) {
            if (g->gl_ready) delete_prim_gl(&g->meshes[i].prim);
            free(g->meshes[i].prim.verts);
            free(g->meshes[i].prim.indices);
            g->meshes[i].used = false;
        }
    }
    for (uint32_t i = 0; i < R2_MAX_MODELS; i++) {
        if (g->models[i].used && g->models[i].model) {
            r2_model *m = g->models[i].model;
            if (g->gl_ready) {
                for (uint32_t mi = 0; mi < m->mesh_count; mi++) {
                    for (uint32_t pi = 0; pi < m->meshes[mi].prim_count; pi++) {
                        delete_prim_gl(&m->meshes[mi].prims[pi]);
                    }
                }
                for (uint32_t ii = 0; ii < m->image_count; ii++) {
                    if (m->images[ii].gl_tex) {
                        GLuint t = m->images[ii].gl_tex;
                        glDeleteTextures(1, &t);
                    }
                }
            }
            r2_model_free(m);
            g->models[i].model = NULL;
            g->models[i].used = false;
        }
    }
    cleanup_gl_state(g);
    free(g->fbo_pixels);
    free(g->xmap);
    free(g);
    vm->gfx3d = NULL;
}

/* ---- Core Drawing Helpers ---- */

static GLuint resolve_image_tex(r2_vm *vm, r2_gfx3d_state *g, int32_t img_handle) {
    if (!img_handle) return g->white_tex;
    r2_image_slot *im = r2_image_get(vm, img_handle);
    if (!im || !im->rgba) return g->white_tex;
    if (!im->gl_tex) im->gl_tex = upload_gl_texture(im->rgba, im->w, im->h);
    return im->gl_tex ? im->gl_tex : g->white_tex;
}

static void draw_prim_internal(r2_gfx3d_state *g, r2_prim *pr, const float model_mat[16],
                               GLuint tex, const float tint[4], const float *bones_3x4,
                               bool double_sided) {
    if (!pr || pr->index_count == 0) return;
    upload_prim(pr);
    if (!pr->gl_vao) return;

    if (double_sided) glDisable(GL_CULL_FACE);
    else glEnable(GL_CULL_FACE);

    bool use_skin = pr->skinned && bones_3x4 != NULL;
    const r2_shader_prog *sp = use_skin ? &g->sh_skinned : &g->sh_static;
    float mvp[16];
    r2_mat4_mul(mvp, g->vp_mat, model_mat);

    glUseProgram(sp->prog);
    glUniformMatrix4fv(sp->u_mvp, 1, GL_FALSE, mvp);
    glUniformMatrix4fv(sp->u_model, 1, GL_FALSE, model_mat);
    glUniform4fv(sp->u_tint, 1, tint);
    glUniform3fv(sp->u_light_dir, 1, g->light_dir);
    glUniform3fv(sp->u_light_col, 1, g->light_col);
    glUniform3fv(sp->u_ambient, 1, g->ambient_col);
    glUniform3fv(sp->u_fog_col, 1, g->fog_col);
    glUniform2f(sp->u_fog_params, g->fog_near, g->fog_inv_range);
    if (sp->u_cam_pos >= 0) glUniform3fv(sp->u_cam_pos, 1, g->cam_pos);
    if (use_skin && sp->u_bones >= 0) {
        glUniform4fv(sp->u_bones, (GLsizei)(R2_MAX_BONES * 3u), bones_3x4);
    }

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex ? tex : g->white_tex);
    glUniform1i(sp->u_tex, 0);

    glBindVertexArray(pr->gl_vao);
    glDrawElements(GL_TRIANGLES, (GLsizei)pr->index_count, GL_UNSIGNED_INT, 0);
    glBindVertexArray(0);
}

static void begin_3d_common(r2_vm *vm, const float pos[3], const float tgt[3], const float up[3],
                            float fov_or_ortho, bool is_ortho, float scale, const float clear[4]) {
    r2_gfx3d_state *g = ensure_g3d(vm);
    if (!g) return;
    uint32_t sw = 0, sh = 0, cols = 0, rows = 0;
    if (!r2_platform_pixels(vm, &sw, &sh, &cols, &rows)) return;
    if (!isfinite(scale)) scale = 1.0f;
    if (scale < 0.1f) scale = 0.1f;
    if (scale > 1.0f) scale = 1.0f;
    uint32_t fw = (uint32_t)floorf((float)sw * scale + 0.5f);
    uint32_t fh = (uint32_t)floorf((float)sh * scale + 0.5f);
    if (!ensure_fbo(vm, g, fw, fh)) return;

    memcpy(g->cam_pos, pos, 3 * sizeof(float));
    float aspect = (float)sw / (float)sh;
    mat4_look_at(g->view_mat, pos, tgt, up);
    if (is_ortho) {
        float hh = fov_or_ortho * 0.5f;
        mat4_ortho(g->proj_mat, hh * aspect, hh, 0.1f, 500.0f);
    } else {
        mat4_perspective(g->proj_mat, fov_or_ortho, aspect, 0.1f, 500.0f);
    }
    r2_mat4_mul(g->vp_mat, g->proj_mat, g->view_mat);
    g->has_vp = mat4_invert(g->inv_vp_mat, g->vp_mat);

    g->stack_top = 0;
    r2_mat4_identity(g->mat_stack[0]);
    g->in_pass = true;

    glViewport(0, 0, (GLsizei)g->fbo_w, (GLsizei)g->fbo_h);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(clear[0], clear[1], clear[2], clear[3]);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

/* ---- Builtins ---- */

r2_val r2_b_g3d_begin(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_VEC3 || argv[1].type != R2_VEC3 || argv[2].type != R2_VEC3 ||
        argv[3].type != R2_FLOAT || argv[4].type != R2_FLOAT || argv[5].type != R2_VEC4) {
        r2_error(vm, "g3d_begin(): expected (vec3, vec3, vec3, float, float, vec4)");
        return R2_VNIL();
    }
    begin_3d_common(vm, argv[0].v, argv[1].v, argv[2].v, argv[3].f, false, argv[4].f, argv[5].v);
    return R2_VNIL();
}

r2_val r2_b_g3d_begin_ortho(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_VEC3 || argv[1].type != R2_VEC3 || argv[2].type != R2_VEC3 ||
        argv[3].type != R2_FLOAT || argv[4].type != R2_FLOAT || argv[5].type != R2_VEC4) {
        r2_error(vm, "g3d_begin_ortho(): expected (vec3, vec3, vec3, float, float, vec4)");
        return R2_VNIL();
    }
    begin_3d_common(vm, argv[0].v, argv[1].v, argv[2].v, argv[3].f, true, argv[4].f, argv[5].v);
    return R2_VNIL();
}

r2_val r2_b_g3d_end(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc; (void)argv;
    r2_gfx3d_state *g = (r2_gfx3d_state *)vm->gfx3d;
    if (!g || !g->gl_ready || !g->in_pass) return R2_VNIL();
    g->in_pass = false;

    uint32_t sw = 0, sh = 0;
    uint32_t *surf = r2_platform_pixels(vm, &sw, &sh, NULL, NULL);
    if (!surf) return R2_VNIL();

    if (g->fbo_w == sw && g->fbo_h == sh) {
        (void)sos2_gles_read(surf, sw, sh);
        return R2_VNIL();
    }

    if (!g->fbo_pixels) {
        g->fbo_pixels = (uint32_t *)malloc((size_t)g->fbo_w * g->fbo_h * sizeof(uint32_t));
        if (!g->fbo_pixels) return R2_VNIL();
    }
    if (sos2_gles_read(g->fbo_pixels, g->fbo_w, g->fbo_h) != 0) return R2_VNIL();

    /* Cached LUT nearest-neighbor blit from scaled FBO to native surface. */
    if (!g->xmap || g->xmap_sw != sw || g->xmap_fw != g->fbo_w) {
        uint32_t *nx = (uint32_t *)realloc(g->xmap, sw * sizeof(uint32_t));
        if (!nx) return R2_VNIL();
        g->xmap = nx;
        g->xmap_sw = sw;
        g->xmap_fw = g->fbo_w;
        for (uint32_t x = 0; x < sw; x++) {
            g->xmap[x] = (uint32_t)(((uint64_t)x * g->fbo_w) / sw);
        }
    }
    const uint32_t *xmap = g->xmap;
    for (uint32_t y = 0; y < sh; y++) {
        uint32_t sy = (uint32_t)(((uint64_t)y * g->fbo_h) / sh);
        const uint32_t *srow = g->fbo_pixels + (size_t)sy * g->fbo_w;
        uint32_t *drow = surf + (size_t)y * sw;
        for (uint32_t x = 0; x < sw; x++) {
            drow[x] = srow[xmap[x]] | 0xFF000000u;
        }
    }
    return R2_VNIL();
}

r2_val r2_b_g3d_light(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_VEC3 || argv[1].type != R2_VEC4 || argv[2].type != R2_VEC4) {
        r2_error(vm, "g3d_light(): expected (vec3 dir, vec4 color, vec4 ambient)");
        return R2_VNIL();
    }
    r2_gfx3d_state *g = ensure_g3d(vm);
    if (!g) return R2_VNIL();
    float len = sqrtf(argv[0].v[0] * argv[0].v[0] + argv[0].v[1] * argv[0].v[1] +
                      argv[0].v[2] * argv[0].v[2]);
    if (len > 1e-8f) {
        g->light_dir[0] = argv[0].v[0] / len;
        g->light_dir[1] = argv[0].v[1] / len;
        g->light_dir[2] = argv[0].v[2] / len;
    }
    memcpy(g->light_col, argv[1].v, 3 * sizeof(float));
    memcpy(g->ambient_col, argv[2].v, 3 * sizeof(float));
    return R2_VNIL();
}

r2_val r2_b_g3d_fog(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_FLOAT || argv[1].type != R2_FLOAT || argv[2].type != R2_VEC4) {
        r2_error(vm, "g3d_fog(): expected (float near, float far, vec4 color)");
        return R2_VNIL();
    }
    r2_gfx3d_state *g = ensure_g3d(vm);
    if (!g) return R2_VNIL();
    g->fog_near = argv[0].f;
    g->fog_inv_range = argv[1].f > argv[0].f ? 1.0f / (argv[1].f - argv[0].f) : 0.0f;
    memcpy(g->fog_col, argv[2].v, 3 * sizeof(float));
    return R2_VNIL();
}

r2_val r2_b_g3d_push(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc; (void)argv;
    r2_gfx3d_state *g = ensure_g3d(vm);
    if (!g) return R2_VNIL();
    if (g->stack_top + 1 >= R2_MAT_STACK_MAX) {
        r2_error(vm, "g3d_push(): matrix stack overflow");
        return R2_VNIL();
    }
    memcpy(g->mat_stack[g->stack_top + 1], g->mat_stack[g->stack_top], 16 * sizeof(float));
    g->stack_top++;
    return R2_VNIL();
}

r2_val r2_b_g3d_pop(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc; (void)argv;
    r2_gfx3d_state *g = ensure_g3d(vm);
    if (!g) return R2_VNIL();
    if (g->stack_top == 0) {
        r2_error(vm, "g3d_pop(): matrix stack underflow");
        return R2_VNIL();
    }
    g->stack_top--;
    return R2_VNIL();
}

r2_val r2_b_g3d_transform(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_VEC3 || (argv[1].type != R2_VEC3 && argv[1].type != R2_VEC4) ||
        argv[2].type != R2_VEC3) {
        r2_error(vm, "g3d_transform(): expected (vec3 pos, vec3|vec4 rot, vec3 scale)");
        return R2_VNIL();
    }
    r2_gfx3d_state *g = ensure_g3d(vm);
    if (!g) return R2_VNIL();
    float q[4];
    if (argv[1].type == R2_VEC4) {
        memcpy(q, argv[1].v, sizeof(q));
        float ql = sqrtf(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
        if (ql > 1e-8f) { q[0] /= ql; q[1] /= ql; q[2] /= ql; q[3] /= ql; }
        else { q[0] = q[1] = q[2] = 0.0f; q[3] = 1.0f; }
    } else {
        float hx = argv[1].v[0] * 0.5f, hy = argv[1].v[1] * 0.5f, hz = argv[1].v[2] * 0.5f;
        float cx = cosf(hx), sx = sinf(hx), cy = cosf(hy), sy = sinf(hy), cz = cosf(hz), sz = sinf(hz);
        q[0] = sx * cy * cz - cx * sy * sz;
        q[1] = cx * sy * cz + sx * cy * sz;
        q[2] = cx * cy * sz - sx * sy * cz;
        q[3] = cx * cy * cz + sx * sy * sz;
    }
    float trs[16];
    r2_mat4_from_trs(trs, argv[0].v, q, argv[2].v);
    r2_mat4_mul(g->mat_stack[g->stack_top], g->mat_stack[g->stack_top], trs);
    return R2_VNIL();
}

static r2_mesh_slot *mesh_get(r2_vm *vm, int32_t handle) {
    r2_gfx3d_state *g = (r2_gfx3d_state *)vm->gfx3d;
    if (!g || r2_handle_kind(handle) != R2_HANDLE_MESH) return NULL;
    uint32_t slot = r2_handle_slot(handle);
    if (slot >= R2_MAX_MESHES || !g->meshes[slot].used ||
        g->meshes[slot].gen != r2_handle_gen(handle)) return NULL;
    return &g->meshes[slot];
}

static r2_model_slot *model_get(r2_vm *vm, int32_t handle) {
    r2_gfx3d_state *g = (r2_gfx3d_state *)vm->gfx3d;
    if (!g || r2_handle_kind(handle) != R2_HANDLE_MODEL) return NULL;
    uint32_t slot = r2_handle_slot(handle);
    if (slot >= R2_MAX_MODELS || !g->models[slot].used ||
        g->models[slot].gen != r2_handle_gen(handle)) return NULL;
    return &g->models[slot];
}

r2_val r2_b_g3d_mesh(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_LIST || argv[1].type != R2_LIST ||
        argv[2].type != R2_LIST || argv[3].type != R2_LIST) {
        r2_error(vm, "g3d_mesh(): expected 4 lists (positions, normals, uvs, indices)");
        return R2_VNIL();
    }
    r2_gfx3d_state *g = ensure_g3d(vm);
    if (!g) return R2_VNIL();

    r2_list *lpos = (r2_list *)argv[0].obj;
    r2_list *lnrm = (r2_list *)argv[1].obj;
    r2_list *luvs = (r2_list *)argv[2].obj;
    r2_list *lidx = (r2_list *)argv[3].obj;
    if (lpos->len == 0 || lidx->len == 0) {
        r2_error(vm, "g3d_mesh(): empty positions or indices");
        return R2_VNIL();
    }

    int slot = -1;
    for (uint32_t i = 0; i < R2_MAX_MESHES; i++) {
        if (!g->meshes[i].used) { slot = (int)i; break; }
    }
    if (slot < 0) { r2_error(vm, "too many meshes"); return R2_VNIL(); }

    r2_vertex *verts = (r2_vertex *)calloc(lpos->len, sizeof(r2_vertex));
    uint32_t *indices = (uint32_t *)malloc(lidx->len * sizeof(uint32_t));
    if (!verts || !indices) {
        free(verts); free(indices);
        r2_error(vm, "out of memory");
        return R2_VNIL();
    }

    float bmin[3] = {1e30f, 1e30f, 1e30f}, bmax[3] = {-1e30f, -1e30f, -1e30f};
    for (uint32_t i = 0; i < lpos->len; i++) {
        if (lpos->items[i].type != R2_VEC3) {
            free(verts); free(indices);
            r2_error(vm, "g3d_mesh(): positions must be vec3");
            return R2_VNIL();
        }
        for (int k = 0; k < 3; k++) {
            float v = lpos->items[i].v[k];
            verts[i].pos[k] = v;
            if (v < bmin[k]) bmin[k] = v;
            if (v > bmax[k]) bmax[k] = v;
        }
        if (i < lnrm->len && lnrm->items[i].type == R2_VEC3) {
            memcpy(verts[i].norm, lnrm->items[i].v, 3 * sizeof(float));
        } else {
            verts[i].norm[1] = 1.0f;
        }
        if (i < luvs->len && luvs->items[i].type == R2_VEC2) {
            verts[i].uv[0] = luvs->items[i].v[0];
            verts[i].uv[1] = luvs->items[i].v[1];
        }
        verts[i].color[0] = verts[i].color[1] = verts[i].color[2] = verts[i].color[3] = 1.0f;
        verts[i].weights[0] = 1.0f;
    }
    for (uint32_t i = 0; i < lidx->len; i++) {
        if (lidx->items[i].type != R2_INT || lidx->items[i].i < 0 ||
            (uint32_t)lidx->items[i].i >= lpos->len) {
            free(verts); free(indices);
            r2_error(vm, "g3d_mesh(): invalid index");
            return R2_VNIL();
        }
        indices[i] = (uint32_t)lidx->items[i].i;
    }

    r2_mesh_slot *ms = &g->meshes[slot];
    memset(&ms->prim, 0, sizeof(ms->prim));
    ms->prim.verts = verts;
    ms->prim.vert_count = lpos->len;
    ms->prim.indices = indices;
    ms->prim.index_count = lidx->len;
    ms->prim.material_idx = -1;
    memcpy(ms->prim.bounds_min, bmin, sizeof(bmin));
    memcpy(ms->prim.bounds_max, bmax, sizeof(bmax));
    ms->used = true;
    ms->gen = (ms->gen % 4095u) + 1u;
    return R2_VINT(r2_handle_make(R2_HANDLE_MESH, ms->gen, (uint32_t)slot));
}

r2_val r2_b_free_mesh(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT) { r2_error(vm, "free_mesh(): expected int"); return R2_VNIL(); }
    r2_mesh_slot *ms = mesh_get(vm, argv[0].i);
    if (!ms) return R2_VBOOL(0);
    delete_prim_gl(&ms->prim);
    free(ms->prim.verts);
    free(ms->prim.indices);
    ms->prim.verts = NULL;
    ms->prim.indices = NULL;
    ms->used = false;
    return R2_VBOOL(1);
}

static r2_val make_bounds_map(r2_vm *vm, const float bmin[3], const float bmax[3]) {
    r2_map *m = r2_map_new(vm);
    if (!m) return R2_VNIL();
    r2_gc_push(vm, R2_VOBJ(R2_MAP, m));
    r2_map_set_cstr(vm, m, "min", R2_VVEC3(bmin[0], bmin[1], bmin[2]));
    r2_map_set_cstr(vm, m, "max", R2_VVEC3(bmax[0], bmax[1], bmax[2]));
    r2_gc_pop(vm, 1);
    return R2_VOBJ(R2_MAP, m);
}

r2_val r2_b_mesh_bounds(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT) { r2_error(vm, "mesh_bounds(): expected int"); return R2_VNIL(); }
    r2_mesh_slot *ms = mesh_get(vm, argv[0].i);
    if (!ms) { r2_error(vm, "mesh_bounds(): invalid mesh handle"); return R2_VNIL(); }
    return make_bounds_map(vm, ms->prim.bounds_min, ms->prim.bounds_max);
}

r2_val r2_b_g3d_draw(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT || (argv[1].type != R2_NIL && argv[1].type != R2_INT) ||
        argv[2].type != R2_VEC4) {
        r2_error(vm, "g3d_draw(): expected (int mesh, int|nil tex, vec4 color)");
        return R2_VNIL();
    }
    r2_gfx3d_state *g = (r2_gfx3d_state *)vm->gfx3d;
    if (!g || !g->in_pass) return R2_VNIL();
    r2_mesh_slot *ms = mesh_get(vm, argv[0].i);
    if (!ms) { r2_error(vm, "g3d_draw(): invalid mesh handle"); return R2_VNIL(); }
    GLuint tex = argv[1].type == R2_INT ? resolve_image_tex(vm, g, argv[1].i) : g->white_tex;
    draw_prim_internal(g, &ms->prim, g->mat_stack[g->stack_top], tex, argv[2].v, NULL, false);
    return R2_VNIL();
}

/* ---- Animated .glb Model Builtins ---- */

r2_val r2_b_load_model(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_STR) { r2_error(vm, "load_model(): expected str"); return R2_VNIL(); }
    r2_gfx3d_state *g = ensure_g3d(vm);
    if (!g) return R2_VNIL();
    int slot = -1;
    for (uint32_t i = 0; i < R2_MAX_MODELS; i++) {
        if (!g->models[i].used) { slot = (int)i; break; }
    }
    if (slot < 0) { r2_error(vm, "too many models"); return R2_VNIL(); }

    r2_model *m = r2_load_glb(vm, ((r2_str *)argv[0].obj)->data);
    if (!m) return R2_VNIL();

    /* Upload model embedded/external textures to GLES3. */
    for (uint32_t i = 0; i < m->image_count; i++) {
        if (m->images[i].rgba) {
            m->images[i].gl_tex = upload_gl_texture(m->images[i].rgba, m->images[i].w, m->images[i].h);
        }
    }
    g->models[slot].model = m;
    g->models[slot].used = true;
    g->models[slot].gen = (g->models[slot].gen % 4095u) + 1u;
    return R2_VINT(r2_handle_make(R2_HANDLE_MODEL, g->models[slot].gen, (uint32_t)slot));
}

r2_val r2_b_free_model(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT) { r2_error(vm, "free_model(): expected int"); return R2_VNIL(); }
    r2_model_slot *ms = model_get(vm, argv[0].i);
    if (!ms) return R2_VBOOL(0);
    r2_model *m = ms->model;
    for (uint32_t mi = 0; mi < m->mesh_count; mi++) {
        for (uint32_t pi = 0; pi < m->meshes[mi].prim_count; pi++) {
            delete_prim_gl(&m->meshes[mi].prims[pi]);
        }
    }
    for (uint32_t ii = 0; ii < m->image_count; ii++) {
        if (m->images[ii].gl_tex) {
            GLuint t = m->images[ii].gl_tex;
            glDeleteTextures(1, &t);
        }
    }
    r2_model_free(m);
    ms->model = NULL;
    ms->used = false;
    return R2_VBOOL(1);
}

r2_val r2_b_model_set_tex(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT || argv[1].type != R2_INT ||
        (argv[2].type != R2_NIL && argv[2].type != R2_INT)) {
        r2_error(vm, "model_set_tex(): expected (int model, int mat_idx, int|nil img)");
        return R2_VNIL();
    }
    r2_model_slot *ms = model_get(vm, argv[0].i);
    if (!ms) { r2_error(vm, "model_set_tex(): invalid model handle"); return R2_VNIL(); }
    int32_t midx = argv[1].i;
    if (midx < 0 || (uint32_t)midx >= ms->model->material_count) return R2_VBOOL(0);
    ms->model->materials[midx].override_img = argv[2].type == R2_INT ? argv[2].i : 0;
    return R2_VBOOL(1);
}

r2_val r2_b_model_anims(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT) { r2_error(vm, "model_anims(): expected int"); return R2_VNIL(); }
    r2_model_slot *ms = model_get(vm, argv[0].i);
    if (!ms) { r2_error(vm, "model_anims(): invalid model handle"); return R2_VNIL(); }
    r2_list *l = r2_list_new(vm, ms->model->clip_count);
    if (!l) return R2_VNIL();
    r2_gc_push(vm, R2_VOBJ(R2_LIST, l));
    for (uint32_t i = 0; i < ms->model->clip_count; i++) {
        r2_str *nm = r2_str_from_cstr(vm, ms->model->clips[i].name);
        if (!nm) break;
        r2_list_push(vm, l, R2_VOBJ(R2_STR, nm));
    }
    r2_gc_pop(vm, 1);
    return R2_VOBJ(R2_LIST, l);
}

r2_val r2_b_model_anim_len(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT || argv[1].type != R2_STR) {
        r2_error(vm, "model_anim_len(): expected (int model, str clip)");
        return R2_VNIL();
    }
    r2_model_slot *ms = model_get(vm, argv[0].i);
    if (!ms) { r2_error(vm, "model_anim_len(): invalid model handle"); return R2_VNIL(); }
    int32_t ci = r2_model_find_clip(ms->model, ((r2_str *)argv[1].obj)->data);
    return ci < 0 ? R2_VFLT(0.0f) : R2_VFLT(ms->model->clips[ci].duration);
}

r2_val r2_b_model_bounds(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT) { r2_error(vm, "model_bounds(): expected int"); return R2_VNIL(); }
    r2_model_slot *ms = model_get(vm, argv[0].i);
    if (!ms) { r2_error(vm, "model_bounds(): invalid model handle"); return R2_VNIL(); }
    return make_bounds_map(vm, ms->model->bounds_min, ms->model->bounds_max);
}

r2_val r2_b_model_node_xform(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT || (argv[1].type != R2_NIL && argv[1].type != R2_STR) ||
        argv[2].type != R2_FLOAT || argv[3].type != R2_STR) {
        r2_error(vm, "model_node_xform(): expected (int model, str|nil clip, float time, str node)");
        return R2_VNIL();
    }
    r2_model_slot *ms = model_get(vm, argv[0].i);
    if (!ms) { r2_error(vm, "model_node_xform(): invalid model handle"); return R2_VNIL(); }
    int32_t ni = r2_model_find_node(ms->model, ((r2_str *)argv[3].obj)->data);
    if (ni < 0) return R2_VNIL();
    int32_t ci = argv[1].type == R2_STR ? r2_model_find_clip(ms->model, ((r2_str *)argv[1].obj)->data) : -1;

    r2_pose pose = {0};
    if (!r2_pose_alloc(&pose, ms->model->node_count)) return R2_VNIL();
    r2_model_eval_pose(ms->model, ci, argv[2].f, -1, 0.0f, 0.0f, &pose);
    float t[3], q[4], s[3];
    r2_mat4_decompose_trs(&pose.world_mat[ni * 16], t, q, s);
    r2_pose_free(&pose);

    r2_map *m = r2_map_new(vm);
    if (!m) return R2_VNIL();
    r2_gc_push(vm, R2_VOBJ(R2_MAP, m));
    r2_map_set_cstr(vm, m, "pos", R2_VVEC3(t[0], t[1], t[2]));
    r2_map_set_cstr(vm, m, "rot", R2_VVEC4(q[0], q[1], q[2], q[3]));
    r2_map_set_cstr(vm, m, "scale", R2_VVEC3(s[0], s[1], s[2]));
    r2_gc_pop(vm, 1);
    return R2_VOBJ(R2_MAP, m);
}

static GLuint resolve_prim_material(r2_vm *vm, r2_gfx3d_state *g, const r2_model *m,
                                    const r2_prim *pr, int32_t tex_override, const float tint[4],
                                    float col_out[4], bool *double_sided_out) {
    for (int k = 0; k < 4; k++) col_out[k] = tint[k];
    GLuint tex = g->white_tex;
    bool double_sided = false;
    GLuint override_tex = tex_override ? resolve_image_tex(vm, g, tex_override) : g->white_tex;
    bool has_ext_override = (override_tex != g->white_tex);

    if (pr->material_idx >= 0 && (uint32_t)pr->material_idx < m->material_count) {
        const r2_material *mat = &m->materials[pr->material_idx];
        double_sided = mat->double_sided;
        if (mat->override_img) {
            GLuint mat_ov = resolve_image_tex(vm, g, mat->override_img);
            if (mat_ov != g->white_tex) {
                tex = mat_ov;
                has_ext_override = true;
            }
        } else if (mat->image_idx >= 0 && m->images[mat->image_idx].gl_tex) {
            tex = m->images[mat->image_idx].gl_tex;
        }
        /* Skip untextured placeholder RGB baseColorFactor when an external texture overrides it. */
        if (!(has_ext_override && mat->image_idx < 0)) {
            for (int k = 0; k < 3; k++) col_out[k] *= mat->base_color[k];
        }
        col_out[3] *= mat->base_color[3];
    }
    if (override_tex != g->white_tex) tex = override_tex;
    *double_sided_out = double_sided;
    return tex;
}

static void draw_model_posed(r2_vm *vm, r2_gfx3d_state *g, r2_model *m,
                             int32_t clip_a, float time_a, int32_t clip_b, float time_b, float weight,
                             int32_t tex_override, const float tint[4]) {
    if (!g->in_pass || !m) return;
    r2_pose pose = {0};
    if (m->node_count > 0) {
        if (!r2_pose_alloc(&pose, m->node_count)) return;
        r2_model_eval_pose(m, clip_a, time_a, clip_b, time_b, weight, &pose);
    }

    float bones[R2_MAX_BONES * 12];
    const float *root_m = g->mat_stack[g->stack_top];

    if (m->node_count == 0) {
        for (uint32_t mi = 0; mi < m->mesh_count; mi++) {
            for (uint32_t pi = 0; pi < m->meshes[mi].prim_count; pi++) {
                r2_prim *pr = &m->meshes[mi].prims[pi];
                float col[4];
                bool double_sided = false;
                GLuint tex = resolve_prim_material(vm, g, m, pr, tex_override, tint, col, &double_sided);
                draw_prim_internal(g, pr, root_m, tex, col, NULL, double_sided);
            }
        }
        return;
    }

    for (uint32_t ni = 0; ni < m->node_count; ni++) {
        int32_t mi = m->nodes[ni].mesh_idx;
        if (mi < 0 || (uint32_t)mi >= m->mesh_count) continue;
        int32_t si = m->nodes[ni].skin_idx;
        bool skinned_node = si >= 0 && (uint32_t)si < m->skin_count && m->skins[si].joint_count > 0;
        bool has_unmapped_bones = false;
        float node_m[16];
        if (skinned_node) {
            /* glTF 2.0 spec: ignore skinned mesh node's own transform; joints drive world pose. */
            memcpy(node_m, root_m, sizeof(node_m));
        } else {
            r2_mat4_mul(node_m, root_m, &pose.world_mat[ni * 16]);
        }

        for (uint32_t pi = 0; pi < m->meshes[mi].prim_count; pi++) {
            r2_prim *pr = &m->meshes[mi].prims[pi];
            float col[4];
            bool double_sided = false;
            GLuint tex = resolve_prim_material(vm, g, m, pr, tex_override, tint, col, &double_sided);

            const float *prim_bones = NULL;
            if (skinned_node && pr->skinned) {
                if (pr->bone_map && pr->bone_map_count > 0) {
                    r2_model_compute_bones_3x4_mapped(m, &pose, (uint32_t)si,
                                                      pr->bone_map, pr->bone_map_count, bones);
                    has_unmapped_bones = false;
                } else if (!has_unmapped_bones) {
                    r2_model_compute_bones_3x4(m, &pose, (uint32_t)si, bones);
                    has_unmapped_bones = true;
                }
                prim_bones = bones;
            }
            draw_prim_internal(g, pr, node_m, tex, col, prim_bones, double_sided);
        }
    }
    r2_pose_free(&pose);
}

r2_val r2_b_g3d_draw_model(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT || (argv[1].type != R2_NIL && argv[1].type != R2_INT) ||
        argv[2].type != R2_VEC4) {
        r2_error(vm, "g3d_draw_model(): expected (int model, int|nil tex, vec4 color)");
        return R2_VNIL();
    }
    r2_gfx3d_state *g = (r2_gfx3d_state *)vm->gfx3d;
    r2_model_slot *ms = model_get(vm, argv[0].i);
    if (!g || !ms) { r2_error(vm, "g3d_draw_model(): invalid model handle"); return R2_VNIL(); }
    draw_model_posed(vm, g, ms->model, -1, 0.0f, -1, 0.0f, 0.0f,
                     argv[1].type == R2_INT ? argv[1].i : 0, argv[2].v);
    return R2_VNIL();
}

r2_val r2_b_g3d_draw_anim(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT || argv[1].type != R2_STR || argv[2].type != R2_FLOAT ||
        (argv[3].type != R2_NIL && argv[3].type != R2_INT) || argv[4].type != R2_VEC4) {
        r2_error(vm, "g3d_draw_anim(): expected (int model, str clip, float time, int|nil tex, vec4 color)");
        return R2_VNIL();
    }
    r2_gfx3d_state *g = (r2_gfx3d_state *)vm->gfx3d;
    r2_model_slot *ms = model_get(vm, argv[0].i);
    if (!g || !ms) { r2_error(vm, "g3d_draw_anim(): invalid model handle"); return R2_VNIL(); }
    int32_t ci = r2_model_find_clip(ms->model, ((r2_str *)argv[1].obj)->data);
    draw_model_posed(vm, g, ms->model, ci, argv[2].f, -1, 0.0f, 0.0f,
                     argv[3].type == R2_INT ? argv[3].i : 0, argv[4].v);
    return R2_VNIL();
}

r2_val r2_b_g3d_draw_anim_blend(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_INT || argv[1].type != R2_STR || argv[2].type != R2_FLOAT ||
        argv[3].type != R2_STR || argv[4].type != R2_FLOAT || argv[5].type != R2_FLOAT ||
        (argv[6].type != R2_NIL && argv[6].type != R2_INT) || argv[7].type != R2_VEC4) {
        r2_error(vm, "g3d_draw_anim_blend(): expected (int, str, float, str, float, float, int|nil, vec4)");
        return R2_VNIL();
    }
    r2_gfx3d_state *g = (r2_gfx3d_state *)vm->gfx3d;
    r2_model_slot *ms = model_get(vm, argv[0].i);
    if (!g || !ms) { r2_error(vm, "g3d_draw_anim_blend(): invalid model handle"); return R2_VNIL(); }
    int32_t ca = r2_model_find_clip(ms->model, ((r2_str *)argv[1].obj)->data);
    int32_t cb = r2_model_find_clip(ms->model, ((r2_str *)argv[3].obj)->data);
    draw_model_posed(vm, g, ms->model, ca, argv[2].f, cb, argv[4].f, argv[5].f,
                     argv[6].type == R2_INT ? argv[6].i : 0, argv[7].v);
    return R2_VNIL();
}

/* ---- Projection & Ray Picking ---- */

r2_val r2_b_g3d_project(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_VEC3) { r2_error(vm, "g3d_project(): expected vec3"); return R2_VNIL(); }
    r2_gfx3d_state *g = (r2_gfx3d_state *)vm->gfx3d;
    uint32_t cols = 0, rows = 0;
    if (!g || !g->has_vp || !r2_platform_pixels(vm, NULL, NULL, &cols, &rows)) {
        return R2_VVEC3(-1.0f, -1.0f, -1.0f);
    }
    float in[4] = {argv[0].v[0], argv[0].v[1], argv[0].v[2], 1.0f}, clip[4];
    mat4_mul_vec4(clip, g->vp_mat, in);
    if (clip[3] <= 1e-6f) return R2_VVEC3(-1.0f, -1.0f, -1.0f);
    float ndc_x = clip[0] / clip[3];
    float ndc_y = clip[1] / clip[3];
    float ndc_z = clip[2] / clip[3];
    float sx = (ndc_x * 0.5f + 0.5f) * (float)cols;
    float sy = (0.5f - ndc_y * 0.5f) * (float)rows;
    return R2_VVEC3(sx, sy, ndc_z);
}

r2_val r2_b_g3d_ray(r2_vm *vm, int argc, r2_val *argv) {
    (void)argc;
    if (argv[0].type != R2_FLOAT || argv[1].type != R2_FLOAT) {
        r2_error(vm, "g3d_ray(): expected (float sx, float sy)");
        return R2_VNIL();
    }
    r2_gfx3d_state *g = (r2_gfx3d_state *)vm->gfx3d;
    uint32_t cols = 0, rows = 0;
    if (!g || !g->has_vp || !r2_platform_pixels(vm, NULL, NULL, &cols, &rows) || !cols || !rows) {
        return R2_VNIL();
    }
    float nx = (argv[0].f / (float)cols) * 2.0f - 1.0f;
    float ny = 1.0f - (argv[1].f / (float)rows) * 2.0f;
    float p_near[4] = {nx, ny, -1.0f, 1.0f}, p_far[4] = {nx, ny, 1.0f, 1.0f};
    float w_near[4], w_far[4];
    mat4_mul_vec4(w_near, g->inv_vp_mat, p_near);
    mat4_mul_vec4(w_far, g->inv_vp_mat, p_far);
    if (fabsf(w_near[3]) < 1e-6f || fabsf(w_far[3]) < 1e-6f) return R2_VNIL();
    float ox = w_near[0] / w_near[3], oy = w_near[1] / w_near[3], oz = w_near[2] / w_near[3];
    float dx = w_far[0] / w_far[3] - ox, dy = w_far[1] / w_far[3] - oy, dz = w_far[2] / w_far[3] - oz;
    float dl = sqrtf(dx * dx + dy * dy + dz * dz);
    if (dl > 1e-8f) { dx /= dl; dy /= dl; dz /= dl; }

    r2_map *m = r2_map_new(vm);
    if (!m) return R2_VNIL();
    r2_gc_push(vm, R2_VOBJ(R2_MAP, m));
    r2_map_set_cstr(vm, m, "origin", R2_VVEC3(ox, oy, oz));
    r2_map_set_cstr(vm, m, "dir", R2_VVEC3(dx, dy, dz));
    r2_gc_pop(vm, 1);
    return R2_VOBJ(R2_MAP, m);
}

#endif /* RABBIT2_RUNTIME */
