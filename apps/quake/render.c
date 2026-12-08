/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "render.h"
#include "engine/game/surfaceflags.h"

#include <limits.h>
#include <sos2.h>
#include <sos2/gles.h>
#include <stdlib.h>
#include <string.h>

struct vertex {
    vec3_t position;
    vec2_t uv;
    vec3_t light;
    float tile;
    byte color[4];
};

struct span {
    int first;
    int count;
};

static struct {
    unsigned width, scale, view_width, view_height;
    GLuint program, world_vao, actors_vao, actors_vbo;
    GLint eye, axes;
    const dleaf_t *leaves;
    const int *leaf_surfaces;
    struct span *surfaces;
    int leaf_count, surface_count;
    uint8_t *visible;
    uint32_t *indices;
    int cluster, index_count;
} render;

static uint32_t view[(USER_SURFACE_HEIGHT / 2u) * ((USER_SURFACE_WIDTH_MAX + 1u) / 2u)];

static const char vertex_shader[] =
    "#version 300 es\n"
    "layout(location=0) in vec3 position;\n"
    "layout(location=1) in vec2 uv;\n"
    "layout(location=2) in vec3 light;\n"
    "layout(location=3) in vec4 material;\n"
    "layout(location=4) in float tile;\n"
    "uniform vec3 eye, axes[3];\n"
    "uniform vec2 projection;\n"
    "out vec2 panel;\n"
    "out vec3 luxel;\n"
    "out float haze;\n"
    "flat out vec4 tint;\n"
    "flat out float detail_tile;\n"
    "void main() {\n"
    "    vec3 ray = position - eye;\n"
    "    float depth = dot(ray, axes[0]);\n"
    "    gl_Position = vec4(dot(ray, axes[1])*projection.x,\n"
    "                       dot(ray, axes[2])*projection.y, depth*1.002-4.004, depth);\n"
    "    haze = clamp((depth - 100.0)/750.0, 0.0, 1.0)*0.58*(1.0-material.a);\n"
    "    panel = uv; luxel = light; tint = material; detail_tile = tile;\n"
    "}\n";

static const char fragment_shader[] =
    "#version 300 es\n"
    "precision mediump float;\n"
    "precision mediump sampler2DArray;\n"
    "uniform sampler2DArray lighting, tiles;\n"
    "in vec2 panel;\n"
    "in vec3 luxel;\n"
    "in float haze;\n"
    "flat in vec4 tint;\n"
    "flat in float detail_tile;\n"
    "out vec4 color;\n"
    "void main() {\n"
    "    vec3 lit = texture(lighting, luxel).rgb;\n"
    "    float detail = texture(tiles, vec3(panel*2.0, detail_tile)).r;\n"
    "    vec3 surface = tint.rgb * lit * detail;\n"
    "    color = vec4(mix(surface, vec3(0.044, 0.067, 0.086), haze), 1.0);\n"
    "}\n";

enum { TILE_EDGE = 64 };

enum tile { TILE_WHITE, TILE_WALL, TILE_FLOOR, TILE_CEILING, TILE_STEEL, TILE_TEAL, TILE_AMBER, TILE_LIGHT, TILE_COUNT };

static const struct {
    const char *shader;
    byte color[4];
} materials[TILE_COUNT] = {
    [TILE_WALL]    = {"textures/quake/wall",    {171, 174, 170,   0}},
    [TILE_FLOOR]   = {"textures/quake/floor",   {109, 132, 145,   0}},
    [TILE_CEILING] = {"textures/quake/ceiling", {129, 143, 155,   0}},
    [TILE_STEEL]   = {"textures/quake/steel",   { 76,  98, 115,   0}},
    [TILE_TEAL]    = {"textures/quake/teal",    { 72, 207, 182,  95}},
    [TILE_AMBER]   = {"textures/quake/amber",   {253, 177,  87,  95}},
    [TILE_LIGHT]   = {"textures/quake/light",   {210, 255, 238, 255}},
};

static enum tile material(const char name[MAX_QPATH]) {
    for (enum tile i = TILE_WALL; i < TILE_COUNT; ++i)
        if (!strncmp(name, materials[i].shader, MAX_QPATH))
            return i;
    return TILE_WALL;
}

/* Generate small, repeating material tiles. The BSP supplies color lighting
 * separately so the same panels pick up each room's baked lights. */
static byte tile_texel(enum tile tile, int x, int y) {
    if (tile == TILE_WHITE)
        return 255;

    uint32_t noise = (uint32_t)(x + TILE_EDGE * y + 119 * tile) * 0x9e3779b9u;
    noise = (noise ^ (noise >> 13)) * 0x85ebca6bu;
    int grain = (int)((noise >> 26) & 31u) - 15;
    int edge_x = x < TILE_EDGE / 2 ? x : TILE_EDGE - 1 - x;
    int edge_y = y < TILE_EDGE / 2 ? y : TILE_EDGE - 1 - y;
    int edge = edge_x < edge_y ? edge_x : edge_y;
    int rivet_x = edge_x - 5, rivet_y = edge_y - 5;
    int rivet = rivet_x * rivet_x + rivet_y * rivet_y;
    int shade = 228;

    switch (tile) {
    case TILE_WALL:
        shade -= edge == 0 ? 67 : edge == 1 ? 31 : 0;
        shade += (x / 9 + y / 12) % 3 * 5;
        shade += grain;
        break;
    case TILE_FLOOR:
        shade -= edge == 0 ? 65 : edge_y == 1 ? 20 : 0;
        shade -= ((x + 2 * y) % 16 < 2) && (y % 16 < 8) ? 22 : 0;
        shade += grain;
        break;
    case TILE_CEILING:
        shade -= edge_y == 0 ? 55 : x % 16 < 2 ? 34 : 0;
        shade += grain / 2;
        break;
    case TILE_STEEL:
        shade -= edge <= 1 ? 72 : edge == 2 ? 30 : 0;
        if (rivet <= 4)
            shade = 95 + y % 3 * 46;
        shade += grain;
        break;
    case TILE_TEAL:
        shade += edge_x < 3 ? -52 : grain;
        break;
    case TILE_AMBER:
        shade -= (x + y * 2) % 32 < 8 ? 105 : 0;
        shade += grain / 2;
        break;
    case TILE_LIGHT:
        shade += x % 8 < 1 ? -35 : 20;
        break;
    default:
        break;
    }

    return (byte)(shade > 255 ? 255 : shade);
}

static bool upload_tiles(void) {
    size_t layer = TILE_EDGE * TILE_EDGE;
    byte *pixels = malloc(TILE_COUNT * layer);
    if (!pixels)
        return false;
    for (enum tile tile = TILE_WHITE; tile < TILE_COUNT; ++tile)
        for (int y = 0; y < TILE_EDGE; ++y)
            for (int x = 0; x < TILE_EDGE; ++x)
                pixels[tile * layer + y * TILE_EDGE + x] = tile_texel(tile, x, y);

    glActiveTexture(GL_TEXTURE1);
    GLuint texture;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D_ARRAY, texture);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_R8, TILE_EDGE, TILE_EDGE, TILE_COUNT,
                 0, GL_RED, GL_UNSIGNED_BYTE, pixels);
    glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
    glActiveTexture(GL_TEXTURE0);
    free(pixels);
    return glGetError() == GL_NO_ERROR;
}

static bool make_program(void) {
    const char *sources[] = {vertex_shader, fragment_shader};
    const GLenum kinds[] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
    render.program = glCreateProgram();
    for (unsigned i = 0; i < 2; ++i) {
        GLuint shader = glCreateShader(kinds[i]);
        GLint compiled;
        glShaderSource(shader, 1, &sources[i], NULL);
        glCompileShader(shader);
        glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
        if (compiled)
            glAttachShader(render.program, shader);
        glDeleteShader(shader);
        if (!compiled)
            return false;
    }
    GLint linked;
    glLinkProgram(render.program);
    glGetProgramiv(render.program, GL_LINK_STATUS, &linked);
    return linked == GL_TRUE;
}

static bool upload_lightmaps(const byte *lightmaps, int count) {
    const size_t layer_size = LIGHTMAP_WIDTH * LIGHTMAP_HEIGHT * 3u;
    byte *pixels = malloc(((size_t)count + 1) * layer_size);
    if (!pixels)
        return false;

    /* Layer zero is white for emissive surfaces and surfaces without a lightmap.
     * Apply the ambient lift and gamma once before uploading the baked light. */
    memset(pixels, 255, layer_size);
    byte brightness[256];
    for (unsigned i = 0; i < sizeof(brightness); ++i)
        brightness[i] = (byte)(255.0f * fminf(1.0f, 0.28f + 0.97f * sqrtf(i / 255.0f)));
    for (size_t i = 0; i < count * layer_size; ++i)
        pixels[layer_size + i] = brightness[lightmaps[i]];

    GLuint texture;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D_ARRAY, texture);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGB8, LIGHTMAP_WIDTH, LIGHTMAP_HEIGHT,
                 count + 1, 0, GL_RGB, GL_UNSIGNED_BYTE, pixels);
    free(pixels);
    return glGetError() == GL_NO_ERROR;
}

static void vertex_attributes(void) {
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(struct vertex),
                          (const void *)offsetof(struct vertex, position));
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(struct vertex),
                          (const void *)offsetof(struct vertex, uv));
    glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, sizeof(struct vertex),
                          (const void *)offsetof(struct vertex, light));
    glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(struct vertex),
                          (const void *)offsetof(struct vertex, color));
    glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, sizeof(struct vertex),
                          (const void *)offsetof(struct vertex, tile));
    for (unsigned i = 0; i < 5; ++i)
        glEnableVertexAttribArray(i);
}

static bool upload_world(const void *bsp, const dheader_t *header) {
    const dsurface_t *surfaces = BSP_Lump(bsp, header, LUMP_SURFACES);
    const drawVert_t *vertices = BSP_Lump(bsp, header, LUMP_DRAWVERTS);
    const int *indices = BSP_Lump(bsp, header, LUMP_DRAWINDEXES);
    const dshader_t *shaders = BSP_Lump(bsp, header, LUMP_SHADERS);
    const byte *lightmaps = BSP_Lump(bsp, header, LUMP_LIGHTMAPS);
    int surface_count = BSP_Count(header, LUMP_SURFACES, sizeof(*surfaces));
    int vertex_count = BSP_Count(header, LUMP_DRAWVERTS, sizeof(*vertices));
    int index_count = BSP_Count(header, LUMP_DRAWINDEXES, sizeof(*indices));
    int shader_count = BSP_Count(header, LUMP_SHADERS, sizeof(*shaders));
    int lightmap_count = BSP_Count(header, LUMP_LIGHTMAPS, LIGHTMAP_WIDTH * LIGHTMAP_HEIGHT * 3u);
    int leaf_count = BSP_Count(header, LUMP_LEAFS, sizeof(*render.leaves));
    int leaf_refs = BSP_Count(header, LUMP_LEAFSURFACES, sizeof(*render.leaf_surfaces));
    if (!surface_count || !vertex_count || !index_count || !shader_count ||
        !leaf_count || !leaf_refs || !lightmap_count)
        return false;

    render.leaves = BSP_Lump(bsp, header, LUMP_LEAFS);
    render.leaf_surfaces = BSP_Lump(bsp, header, LUMP_LEAFSURFACES);
    render.leaf_count = leaf_count;
    render.surface_count = surface_count;
    for (int i = 0; i < leaf_count; ++i)
        if (!BSP_Range(render.leaves[i].firstLeafSurface, render.leaves[i].numLeafSurfaces, leaf_refs))
            return false;
    for (int i = 0; i < leaf_refs; ++i)
        if (render.leaf_surfaces[i] < 0 || render.leaf_surfaces[i] >= surface_count)
            return false;

    /* The same range of BSP indices can be referenced by several surfaces. */
    int mesh_vertices = 0;
    for (int i = 0; i < surface_count; ++i) {
        int count = surfaces[i].numIndexes;
        if (count < 0 || count > INT_MAX - mesh_vertices)
            return false;
        mesh_vertices += count;
    }

    struct vertex *mesh = malloc((size_t)mesh_vertices * sizeof(*mesh));
    render.surfaces = calloc(surface_count, sizeof(*render.surfaces));
    render.visible = malloc(surface_count);
    render.indices = malloc(mesh_vertices * sizeof(*render.indices));
    if (!mesh || !render.surfaces || !render.visible || !render.indices)
        goto invalid;

    int used = 0;
    for (int i = 0; i < surface_count; ++i) {
        const dsurface_t *in = &surfaces[i];
        if (in->shaderNum < 0 || in->shaderNum >= shader_count)
            goto invalid;
        if (shaders[in->shaderNum].surfaceFlags & SURF_NODRAW)
            continue;
        if ((in->surfaceType != MST_PLANAR && in->surfaceType != MST_TRIANGLE_SOUP) ||
            !BSP_Range(in->firstVert, in->numVerts, vertex_count) ||
            !BSP_Range(in->firstIndex, in->numIndexes, index_count) ||
            in->numIndexes % 3 != 0 || in->lightmapNum >= lightmap_count)
            goto invalid;

        render.surfaces[i] = (struct span){used, in->numIndexes};
        enum tile tile = material(shaders[in->shaderNum].shader);
        const byte *tint = materials[tile].color;
        float lightmap_layer = tint[3] == 255 || in->lightmapNum < 0 ? 0.0f : in->lightmapNum + 1.0f;
        for (int j = 0; j < in->numIndexes; ++j) {
            int index = indices[in->firstIndex + j];
            if (index < 0 || index >= in->numVerts)
                goto invalid;
            const drawVert_t *vert = &vertices[in->firstVert + index];
            struct vertex *out = &mesh[used++];
            VectorCopy(vert->xyz, out->position);
            out->uv[0] = vert->st[0];
            out->uv[1] = vert->st[1];
            VectorSet(out->light, vert->lightmap[0], vert->lightmap[1], lightmap_layer);
            out->tile = (float)tile;
            memcpy(out->color, tint, sizeof(out->color));
        }
    }
    GLuint vbo, elements;
    glGenVertexArrays(1, &render.world_vao);
    glBindVertexArray(render.world_vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, used * sizeof(*mesh), mesh, GL_STATIC_DRAW);
    free(mesh);

    vertex_attributes();

    glGenBuffers(1, &elements);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, elements);
    return used > 0 && upload_lightmaps(lightmaps, lightmap_count);

invalid:
    free(mesh);
    free(render.surfaces);
    free(render.visible);
    free(render.indices);
    return false;
}

const char *renderer_start(const void *bsp, const dheader_t *header, unsigned width) {
    const EGLint config_attribs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_NONE
    };
    const EGLint context_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLConfig config;
    EGLint configs;
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, NULL, NULL) ||
        !eglBindAPI(EGL_OPENGL_ES_API) ||
        !eglChooseConfig(display, config_attribs, &config, 1, &configs) || !configs)
        return "OpenGL ES unavailable";
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, context_attribs);
    if (context == EGL_NO_CONTEXT || !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context))
        return "Could not start OpenGL ES";

    render.width = width;
    const char *driver = (const char *)glGetString(GL_RENDERER);
    render.scale = driver && strstr(driver, "softpipe") ? 4u : 2u;
    render.view_width = (width + render.scale - 1u) / render.scale;
    render.view_height = (USER_SURFACE_HEIGHT + render.scale - 1u) / render.scale;
    render.cluster = INT_MIN;
    GLuint framebuffer, color, depth;
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glGenRenderbuffers(1, &color);
    glBindRenderbuffer(GL_RENDERBUFFER, color);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, render.view_width, render.view_height);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color);
    glGenRenderbuffers(1, &depth);
    glBindRenderbuffer(GL_RENDERBUFFER, depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, render.view_width, render.view_height);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return "Could not create the 3D framebuffer";

    if (!make_program())
        return "Could not compile the level shaders";
    if (!upload_world(bsp, header))
        return "Could not upload the level geometry";

    if (!upload_tiles())
        return "Could not create the arena materials";
    glGenVertexArrays(1, &render.actors_vao);
    glBindVertexArray(render.actors_vao);
    glGenBuffers(1, &render.actors_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, render.actors_vbo);
    vertex_attributes();

    glUseProgram(render.program);
    render.eye = glGetUniformLocation(render.program, "eye");
    render.axes = glGetUniformLocation(render.program, "axes[0]");
    glUniform1i(glGetUniformLocation(render.program, "lighting"), 0);
    glUniform1i(glGetUniformLocation(render.program, "tiles"), 1);
    glUniform2f(glGetUniformLocation(render.program, "projection"),
                1.6f * render.view_height / render.view_width, 1.6f);
    glViewport(0, 0, render.view_width, render.view_height);
    glEnable(GL_DEPTH_TEST);
    glClearColor(0.044f, 0.067f, 0.086f, 1.0f);
    return NULL;
}

static void update_visibility(const vec3_t eye) {
    int cluster = CM_LeafCluster(CM_PointLeafnum(eye));
    if (cluster == render.cluster)
        return;
    render.cluster = cluster;

    const byte *pvs = CM_ClusterPVS(cluster);
    if (pvs) {
        memset(render.visible, 0, render.surface_count);
        for (int i = 0; i < render.leaf_count; ++i) {
            const dleaf_t *leaf = &render.leaves[i];
            int candidate = leaf->cluster;
            if (candidate < 0 || !(pvs[candidate / 8] & (1u << (candidate % 8))))
                continue;
            for (int j = 0; j < leaf->numLeafSurfaces; ++j)
                render.visible[render.leaf_surfaces[leaf->firstLeafSurface + j]] = 1;
        }
    }
    int count = 0;
    for (int i = 0; i < render.surface_count; ++i) {
        if (pvs && !render.visible[i])
            continue;
        struct span span = render.surfaces[i];
        for (int j = 0; j < span.count; ++j)
            render.indices[count++] = span.first + j;
    }
    render.index_count = count;
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, count * sizeof(*render.indices), render.indices, GL_DYNAMIC_DRAW);
}

const uint32_t fighter_colors[ARENA_FIGHTERS] = {0x65efd5, 0xffad65, 0xbea2ff, 0x82f0a3};
const uint32_t weapon_colors[WEAPON_COUNT] = {0x6df8e7, 0xffa450};

enum { MAX_DYNAMIC_VERTICES = 4096 };
static struct vertex dynamic_vertices[MAX_DYNAMIC_VERTICES];
static int dynamic_count;

static void emit_vertex(const vec3_t point, uint32_t rgb) {
    struct vertex *v = &dynamic_vertices[dynamic_count++];
    *v = (struct vertex){.color = {(byte)(rgb >> 16), (byte)(rgb >> 8), (byte)rgb, 255}};
    VectorCopy(point, v->position);
}

static uint32_t tone(uint32_t rgb, float factor) {
    uint32_t adjusted = 0;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        unsigned channel = (rgb >> shift) & 255u;
        adjusted |= (uint32_t)fminf(255.0f, factor * channel) << shift;
    }
    return adjusted;
}

static void box(const vec3_t origin, const vec3_t axis[3], const vec3_t low, const vec3_t high,
                uint32_t rgb) {
    if (dynamic_count > MAX_DYNAMIC_VERTICES - 36)
        return;
    vec3_t points[8];
    for (int i = 0; i < 8; ++i) {
        VectorCopy(origin, points[i]);
        for (int a = 0; a < 3; ++a) {
            float distance = i & (1 << a) ? high[a] : low[a];
            VectorMA(points[i], distance, axis[a], points[i]);
        }
    }
    static const byte faces[6][4] = {
        {0, 2, 6, 4}, {1, 5, 7, 3}, {0, 4, 5, 1},
        {2, 3, 7, 6}, {0, 1, 3, 2}, {4, 6, 7, 5},
    };
    static const float shades[] = {0.65f, 0.93f, 0.79f, 0.82f, 0.52f, 1.12f};
    static const byte tris[] = {0, 1, 2, 0, 2, 3};
    for (unsigned face = 0; face < sizeof(shades) / sizeof(shades[0]); ++face) {
        uint32_t color = tone(rgb, shades[face]);
        for (unsigned i = 0; i < sizeof(tris); ++i)
            emit_vertex(points[faces[face][tris[i]]], color);
    }
}

static void bot_model(const struct arena *arena, int index) {
    const struct fighter *bot = &arena->fighters[index];
    const float *origin = bot->move.origin;
    const vec3_t yaw = {0, bot->angles[YAW], 0};
    vec3_t axis[3];
    AngleVectors(yaw, axis[0], axis[1], axis[2]);

    uint32_t armor = fighter_colors[index];
    uint32_t shell = bot->shield_until > arena->time ? 0x8198ab : 0x405565;
    uint32_t visor = bot->hurt_until > arena->time ? 0xffffff : armor;
    box(origin, axis, (vec3_t){-8,-11,-9}, (vec3_t){9,11,13}, shell);
    box(origin, axis, (vec3_t){ 3,-11, 2}, (vec3_t){10,11,11}, armor);
    box(origin, axis, (vec3_t){-7, -8,13}, (vec3_t){9, 8,28}, 0x657989);
    box(origin, axis, (vec3_t){ 9, -6,20}, (vec3_t){10,6,24}, visor);
    box(origin, axis, (vec3_t){-7,-15,-5}, (vec3_t){8,-11,9}, shell);
    box(origin, axis, (vec3_t){-5, 10,-3}, (vec3_t){12,15,7}, shell);
    box(origin, axis, (vec3_t){ 8, 11, 0}, (vec3_t){18,14,4}, weapon_colors[bot->weapon]);

    float speed = hypotf(bot->move.velocity[0], bot->move.velocity[1]);
    float stride = fminf(speed / 120.0f, 1.0f) * 4.0f * sinf(arena->time * 13.0f + index);
    box(origin, axis, (vec3_t){-4+stride,-9,-24}, (vec3_t){6+stride,-3,-8}, shell);
    box(origin, axis, (vec3_t){-4-stride, 3,-24}, (vec3_t){6-stride, 9,-8}, shell);
}

static void diamond(const vec3_t origin, float size, uint32_t rgb) {
    if (dynamic_count > MAX_DYNAMIC_VERTICES - 24)
        return;
    const vec3_t directions[] = {
        {0,0,1}, {0,0,-1}, {1,0,0}, {0,1,0}, {-1,0,0}, {0,-1,0}
    };
    static const float shades[] = {1.0f, 0.81f, 0.62f, 0.94f};
    for (unsigned i = 0; i < 8; ++i) {
        unsigned triangle[] = {i / 4, 2 + i % 4, 2 + (i + 1) % 4};
        uint32_t color = tone(rgb, shades[i % 4]);
        for (unsigned j = 0; j < 3; ++j) {
            vec3_t point;
            VectorMA(origin, size, directions[triangle[j]], point);
            emit_vertex(point, color);
        }
    }
}

static void line(const vec3_t start, const vec3_t end, uint32_t color) {
    if (dynamic_count > MAX_DYNAMIC_VERTICES - 2)
        return;
    emit_vertex(start, color);
    emit_vertex(end, color);
}

static void weapon_model(const struct arena *arena, const vec3_t eye, const vec3_t axis[3]) {
    const struct fighter *player = &arena->fighters[0];
    bool orb = player->weapon == WEAPON_ORB;
    float glow = fmaxf(0, (player->muzzle_until - arena->time) / 0.11f);
    vec3_t position;
    VectorMA(eye, 17.0f - 2.1f * glow, axis[0], position);
    VectorMA(position, 8.4f, axis[1], position);
    VectorMA(position, -8.2f, axis[2], position);

    box(position, axis, (vec3_t){-8,-2.8f,-2.6f}, (vec3_t){6,2.8f,2.1f}, 0x2c414e);
    box(position, axis, (vec3_t){-6,-2.1f, 2.0f}, (vec3_t){4,2.1f,2.9f}, 0x718490);
    box(position, axis, (vec3_t){-4,-2.9f,-1.0f}, (vec3_t){3,-2.7f,0.8f}, weapon_colors[player->weapon]);
    float barrel = orb ? 2.2f : 1.25f;
    box(position, axis, (vec3_t){4,-barrel, -barrel}, (vec3_t){10, barrel, barrel}, 0x4f626e);
    box(position, axis, (vec3_t){9.5f,-barrel,-barrel}, (vec3_t){10.5f, barrel, barrel},
        weapon_colors[player->weapon]);
    if (glow > 0) {
        vec3_t muzzle;
        VectorMA(position, 11, axis[0], muzzle);
        diamond(muzzle, 1.8f * glow, tone(weapon_colors[player->weapon], 1.35f));
    }
}

static void draw_actors(const struct arena *arena, const vec3_t eye, const vec3_t axes[3]) {
    dynamic_count = 0;
    for (int i = 1; i < ARENA_FIGHTERS; ++i)
        if (arena->fighters[i].health > 0)
            bot_model(arena, i);
    for (int i = 0; i < ARENA_ORBS; ++i)
        if (arena->orbs[i].expires > arena->time)
            diamond(arena->orbs[i].position, 6.5f, weapon_colors[WEAPON_ORB]);
    for (int i = 0; i < ARENA_EFFECTS; ++i) {
        const struct effect *effect = &arena->effects[i];
        if (effect->kind != EFFECT_IMPACT || effect->expires <= arena->time)
            continue;
        float left = effect->expires - arena->time;
        float size = effect->weapon == WEAPON_ORB ? 8.0f + (0.31f - left) * 31.0f : 3.7f;
        diamond(effect->from, size, tone(weapon_colors[effect->weapon], 0.52f + left * 2.8f));
    }

    int lines = dynamic_count;
    for (int i = 0; i < ARENA_EFFECTS; ++i) {
        const struct effect *effect = &arena->effects[i];
        if (effect->kind != EFFECT_BEAM || effect->expires <= arena->time)
            continue;
        vec3_t start;
        VectorCopy(effect->from, start);
        if (effect->owner == 0) {
            VectorMA(start, 22, axes[0], start);
            VectorMA(start, 7, axes[1], start);
            VectorMA(start, -5, axes[2], start);
        } else {
            start[2] -= 9;
        }
        line(start, effect->to, weapon_colors[WEAPON_PULSE]);
    }
    for (int i = 0; i < ARENA_ORBS; ++i) {
        const struct orb *orb = &arena->orbs[i];
        if (orb->expires > arena->time) {
            vec3_t tail;
            VectorMA(orb->position, -0.046f, orb->velocity, tail);
            line(tail, orb->position, 0xf6b478);
        }
    }

    int weapon = dynamic_count;
    if (arena->fighters[0].health > 0)
        weapon_model(arena, eye, axes);

    glBindVertexArray(render.actors_vao);
    glBindBuffer(GL_ARRAY_BUFFER, render.actors_vbo);
    glBufferData(GL_ARRAY_BUFFER, dynamic_count * sizeof(*dynamic_vertices), dynamic_vertices, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, lines);
    glDrawArrays(GL_LINES, lines, weapon - lines);
    if (weapon < dynamic_count) {
        glClear(GL_DEPTH_BUFFER_BIT);
        glDrawArrays(GL_TRIANGLES, weapon, dynamic_count - weapon);
    }
}

bool renderer_draw(uint32_t *pixels, const struct arena *arena) {
    vec3_t eye, axes[3];
    arena_eye(&arena->fighters[0], eye);
    AngleVectors(arena->fighters[0].angles, axes[0], axes[1], axes[2]);
    glBindVertexArray(render.world_vao);
    update_visibility(eye);

    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glUniform3fv(render.eye, 1, eye);
    glUniform3fv(render.axes, 3, axes[0]);
    glDrawElements(GL_TRIANGLES, render.index_count, GL_UNSIGNED_INT, NULL);
    draw_actors(arena, eye, axes);
    if (sos2_gles_read(view, render.view_width, render.view_height) < 0)
        return false;

    for (unsigned y = 0; y < USER_SURFACE_HEIGHT; ++y) {
        const uint32_t *row = view + (y / render.scale) * render.view_width;
        uint32_t *output = pixels + y * render.width;
        for (unsigned x = 0; x < render.width; ++x)
            output[x] = row[x / render.scale];
    }
    return true;
}
