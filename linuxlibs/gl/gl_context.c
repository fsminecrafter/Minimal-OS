// libGL: contexts, plain state, glGet, queries, and the calls into the kernel.
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "gl_int.h"
#include "mosgl.h"

#define ERR(code, ...) do { gl_fail(c, code, __VA_ARGS__); return; } while (0)

__thread context_t* gl_current;

static int debug_level(void) {
    static int level = -1;
    if (level < 0) { const char* e = getenv("MOS_GL_DEBUG"); level = e ? atoi(e) : 0; }
    return level;
}

void gl_note(const char* fmt, ...) {
    if (!debug_level()) return;
    static int said;
    if (said > 500) return;
    said++;
    va_list ap;
    va_start(ap, fmt);
    fputs("libGL: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

void gl_fail(context_t* c, GLenum error, const char* fmt, ...) {
    char text[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    gl_note("error 0x%x: %s", error, text);
    if (!c->error) c->error = error;
    if (c->on.debug && c->debug_proc)
        c->debug_proc(GL_DEBUG_SOURCE_API, GL_DEBUG_TYPE_ERROR, error, GL_DEBUG_SEVERITY_HIGH, (GLsizei)strlen(text), text, c->debug_user);
}

/* ---- the kernel ---- */

#ifdef MOS_GL_HOST          // tests on Linux: the kernel's FarcadeGL linked into the program
uint64_t mos_gl_host_syscall(void* request);
#define kernel_call mos_gl_host_syscall
#else
static uint64_t kernel_call(void* r) {
    uint64_t result;
    __asm__ volatile("int $0x80" : "=a"(result) : "a"((uint64_t)SYS_GPU), "D"(r), "S"(0ull), "d"(0ull) : "rcx", "r8", "r9", "r10", "r11", "memory", "cc");
    return result;
}
#endif

uint64_t gl_gpu(syscall_gpu_request_t* r) {
    r->size = sizeof(*r);
    r->version = SYS_GPU_ABI_VERSION;
    return kernel_call(r);
}

/* ---- names ---- */

void* table_get(const table_t* t, GLuint name) { return name && name < t->cap ? t->v[name] : NULL; }

void table_set(table_t* t, GLuint name, void* v) {
    if (!name || name > (1u << 24)) return;
    if (name >= t->cap) {
        if (!v) return;
        GLuint cap = t->cap ? t->cap : 64;
        while (cap <= name) cap *= 2;
        void** n = realloc(t->v, cap * sizeof(*n));
        if (!n) abort();
        memset(n + t->cap, 0, (cap - t->cap) * sizeof(*n));
        t->v = n;
        t->cap = cap;
    }
    t->v[name] = v;
    if (!v && name < t->next) t->next = name;
}

GLuint table_new(table_t* t) {
    GLuint n = t->next ? t->next : 1;
    while (table_get(t, n)) n++;
    t->next = n + 1;
    return n;
}

/* ---- contexts ---- */

static void back_buffer(context_t* c, int w, int h) {
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (w > MAX_SIZE) w = MAX_SIZE;
    if (h > MAX_SIZE) h = MAX_SIZE;
    if (c->back.surface && c->back.w == w && c->back.h == h) return;
    if (c->words) gl_submit(c);
    c->back.alpha = false;
    gl_surface_make(c, &c->back, w, h, false);
    c->back_depth.depth = c->back_depth.stencil = true;
    gl_surface_make(c, &c->back_depth, w, h, false);
    c->width = w;
    c->height = h;
}

mosgl_context_t* mosgl_create(uint32_t window, int w, int h, mosgl_context_t* share) {
    syscall_gpu_info_t info = { .size = sizeof(info) };
    syscall_gpu_request_t r = { .op = SYS_GPU_INFO, .out = &info };
    if (gl_gpu(&r) || !(info.caps & FGPU_CAP_GL_STATE)) { gl_note("this system has no FarcadeGL with OpenGL state"); return NULL; }
    context_t* c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->cmd = malloc(FGPU_MAX_COMMAND_BYTES);
    c->shared = share ? share->shared : calloc(1, sizeof(shared_t));
    if (!c->cmd || !c->shared) { free(c->cmd); free(c); return NULL; }
    c->shared->refs++;
    c->serial = 1;
    c->window = window;
    c->swap_interval = 1;
    c->vao = &c->vao0;
    for (int i = 0; i < ATTRIBS; i++) { c->vao0.a[i].size = 4; c->vao0.a[i].type = GL_FLOAT; c->attrib[i][3] = 1.0f; }
    c->attrib[2][2] = 1.0f;
    for (int i = 0; i < 4; i++) c->attrib[3][i] = 1.0f;
    gl_texture_defaults(&c->tex0, 0, GL_TEXTURE_2D);
    for (int i = 0; i < UNITS; i++) c->tex[i] = &c->tex0;
    gl_texture_defaults(&c->back, 0, GL_TEXTURE_2D);
    gl_texture_defaults(&c->back_depth, 0, GL_TEXTURE_2D);
    gl_texture_defaults(&c->front, 0, GL_TEXTURE_2D);
    c->draw_fb = c->read_fb = &c->fb0;
    c->fb0.draw[0] = c->fb0.read = GL_BACK;
    c->on.dither = c->on.multisample = true;
    c->depth_range[1] = c->clear_depth = 1.0f;
    memset(c->color_mask, 1, 4);
    c->depth_mask = 1;
    c->depth_func = GL_LESS;
    c->alpha_func = GL_ALWAYS;
    c->blend_src = c->blend_src_a = GL_ONE;
    c->blend_eq = c->blend_eq_a = GL_FUNC_ADD;
    c->cull_face = GL_BACK;
    c->front_face = GL_CCW;
    c->polygon_mode = GL_FILL;
    c->shade_model = GL_SMOOTH;
    c->logic_op = GL_COPY;
    c->provoking = GL_LAST_VERTEX_CONVENTION;
    c->line_width = c->point_size = c->point_att[0] = c->point_fade = 1.0f;
    c->point_max = 256.0f;
    for (int i = 0; i < 2; i++) {
        c->st[i].func = GL_ALWAYS;
        c->st[i].mask = c->st[i].write = ~0u;
        c->st[i].sfail = c->st[i].zfail = c->st[i].zpass = GL_KEEP;
    }
    for (int i = 0; i < 8; i++) c->hints[i] = GL_DONT_CARE;
    c->pack.align = c->unpack.align = 4;
    gl_fixed_init(c);
    back_buffer(c, w, h);
    if (c->error) { gl_note("no memory for a context"); mosgl_destroy(c); return NULL; }
    c->vp[2] = c->sc[2] = c->width;
    c->vp[3] = c->sc[3] = c->height;
    uint32_t* k = gl_emit(c, FGPU_OP_BIND_TARGET, 2);
    k[0] = c->back.surface;
    k[1] = c->back_depth.surface;
    fgpu_clear_t clear = { FGPU_CLEAR_COLOR | FGPU_CLEAR_DEPTH | FGPU_CLEAR_STENCIL, 0, 1.0f, 0, 15, 255 };
    memcpy(gl_emit(c, FGPU_OP_CLEAR_MASKED, sizeof(clear) / 4), &clear, sizeof(clear));
    return c;
}

static void drop_shared(context_t* c) {
    shared_t* s = c->shared;
    if (--s->refs) return;
    for (GLuint i = 1; i < s->buffers.cap; i++) {
        buffer_t* b = s->buffers.v[i];
        if (b) { gl_trash(c, b->gpu); free(b->data); free(b); }
    }
    for (GLuint i = 1; i < s->textures.cap; i++) if (s->textures.v[i]) { gl_texture_clear(c, s->textures.v[i]); free(s->textures.v[i]); }
    for (GLuint i = 1; i < s->renderbuffers.cap; i++) if (s->renderbuffers.v[i]) { gl_surface_drop(c, s->renderbuffers.v[i]); free(s->renderbuffers.v[i]); }
    for (GLuint i = 1; i < s->samplers.cap; i++) free(s->samplers.v[i]);
    for (GLuint i = 1; i < s->programs.cap; i++)
        if (s->programs.v[i] && !(i < s->is_shader_cap && s->is_shader[i])) gl_program_free(c, s->programs.v[i]);
    for (GLuint i = 1; i < s->programs.cap; i++) if (s->programs.v[i] && i < s->is_shader_cap && s->is_shader[i]) gl_shader_free(c, s->programs.v[i]);
    gl_submit(c);
    free(s->buffers.v); free(s->textures.v); free(s->renderbuffers.v); free(s->samplers.v); free(s->programs.v);
    free(s->is_shader);
    free(s->scratch);
    free(s);
}

void mosgl_destroy(mosgl_context_t* c) {
    if (!c) return;
    gl_submit(c);
    drop_shared(c);
    gl_surface_drop(c, &c->back);
    gl_surface_drop(c, &c->back_depth);
    gl_surface_drop(c, &c->front);
    if (c->blit) gl_program_free(c, c->blit);
    gl_fixed_free(c);
    gl_trash(c, c->stream.gpu);
    gl_submit(c);
    if (gl_current == c) gl_current = NULL;
    free(c->stream.data);
    free(c->trash.v);
    free(c->im);
    free(c->cmd);
    for (GLuint i = 1; i < c->framebuffers.cap; i++) free(c->framebuffers.v[i]);
    for (GLuint i = 1; i < c->vaos.cap; i++) free(c->vaos.v[i]);
    for (GLuint i = 1; i < c->queries.cap; i++) free(c->queries.v[i]);
    free(c->framebuffers.v); free(c->vaos.v); free(c->queries.v);
    free(c);
}

void mosgl_make_current(mosgl_context_t* c) {
    if (gl_current && gl_current != c) gl_submit(gl_current);
    gl_current = c;
}
mosgl_context_t* mosgl_current(void) { return gl_current; }
void mosgl_resize(mosgl_context_t* c, int w, int h) { if (c) back_buffer(c, w, h); }
void mosgl_show_size(mosgl_context_t* c, int w, int h) {
    if (!c || (w == c->show_w && h == c->show_h)) return;
    c->show_w = w;
    c->show_h = h;
    if (!w) gl_surface_drop(c, &c->front);
}
void mosgl_swap_interval(mosgl_context_t* c, int n) { if (c) c->swap_interval = n; }

void mosgl_swap(mosgl_context_t* c) {
    if (!c) return;
    texture_t* image = &c->back;
    if (c->window && c->show_w > 0 && c->show_h > 0 && (c->show_w != c->back.w || c->show_h != c->back.h)) {
        image = gl_enlarged_back(c, c->show_w, c->show_h);
        if (!image) image = &c->back;
    }
    gl_submit(c);
    if (!c->window) return;
    syscall_gpu_request_t r = { .op = SYS_GPU_PRESENT, .handle = image->surface, .window_id = c->window, .flags = c->swap_interval ? FGPU_PRESENT_PACED : 0 };
    uint64_t e = gl_gpu(&r);
    if (e) gl_note("showing the image failed: %lld", (long long)e);
}

typedef struct { const char* name; void* f; } entry_t;
static const entry_t k_functions[];
void* mosgl_proc(const char* name) {
    for (int i = 0; k_functions[i].name; i++) if (!strcmp(k_functions[i].name, name)) return k_functions[i].f;
    return NULL;
}
#pragma GCC visibility push(default)
void (*glXGetProcAddress(const GLubyte* name))(void) { return (void (*)(void))(uintptr_t)mosgl_proc((const char*)name); }
void (*glXGetProcAddressARB(const GLubyte* name))(void) { return glXGetProcAddress(name); }
void* glXGetCurrentContext(void) { return gl_current; }
#pragma GCC visibility pop

/* ---- plain state ---- */

GLenum glGetError(void) { context_t* c = gl_current; if (!c) return 0; GLenum e = c->error; c->error = 0; return e; }

static bool* enable_slot(context_t* c, GLenum what) {
    switch (what) {
        case GL_BLEND: return &c->on.blend;
        case GL_DEPTH_TEST: return &c->on.depth_test;
        case GL_CULL_FACE: return &c->on.cull;
        case GL_SCISSOR_TEST: return &c->on.scissor;
        case GL_STENCIL_TEST: return &c->on.stencil;
        case GL_ALPHA_TEST: return &c->on.alpha_test;
        case GL_FOG: return &c->on.fog;
        case GL_LIGHTING: return &c->on.lighting;
        case GL_COLOR_MATERIAL: return &c->on.color_material;
        case GL_NORMALIZE: return &c->on.normalize;
        case GL_RESCALE_NORMAL: return &c->on.rescale;
        case GL_POLYGON_OFFSET_FILL: return &c->on.offset_fill;
        case GL_POLYGON_OFFSET_LINE: return &c->on.offset_line;
        case GL_POLYGON_OFFSET_POINT: return &c->on.offset_point;
        case GL_POINT_SPRITE: return &c->on.point_sprite;
        case GL_PROGRAM_POINT_SIZE: return &c->on.program_point_size;
        case GL_TEXTURE_2D: return &c->on.texture_2d[c->active];
        case GL_DITHER: return &c->on.dither;
        case GL_MULTISAMPLE: return &c->on.multisample;
        case GL_COLOR_SUM: return &c->on.color_sum;
        case GL_PRIMITIVE_RESTART: return &c->on.restart;
        case GL_LINE_SMOOTH: return &c->on.line_smooth;
        case GL_LINE_STIPPLE: return &c->on.line_stipple;
        case GL_POLYGON_SMOOTH: return &c->on.polygon_smooth;
        case GL_POLYGON_STIPPLE: return &c->on.polygon_stipple;
        case GL_POINT_SMOOTH: return &c->on.point_smooth;
        case GL_FRAMEBUFFER_SRGB: return &c->on.srgb;
        case GL_DEBUG_OUTPUT: return &c->on.debug;
        case GL_RASTERIZER_DISCARD: return &c->on.rasterizer_discard;
        case GL_DEPTH_CLAMP: return &c->on.depth_clamp;
        case GL_SAMPLE_ALPHA_TO_COVERAGE: return &c->on.alpha_to_coverage;
        case GL_SAMPLE_COVERAGE: return &c->on.sample_coverage;
        case GL_COLOR_LOGIC_OP: return &c->on.logic_op;
        case GL_TEXTURE_GEN_S: case GL_TEXTURE_GEN_T: case GL_TEXTURE_GEN_R: case GL_TEXTURE_GEN_Q:
            return c->active < FF_UNITS ? &c->env[c->active].texgen[what - GL_TEXTURE_GEN_S] : NULL;
        default: break;
    }
    if (what >= GL_LIGHT0 && what < GL_LIGHT0 + LIGHTS) return &c->on.light[what - GL_LIGHT0];
    if (what >= GL_CLIP_PLANE0 && what < GL_CLIP_PLANE0 + 8) return &c->on.clip[what - GL_CLIP_PLANE0];
    return NULL;
}
static bool harmless(GLenum w) {
    return w == GL_TEXTURE_1D || w == GL_TEXTURE_3D || w == GL_TEXTURE_CUBE_MAP || w == GL_TEXTURE_RECTANGLE || w == GL_DEBUG_OUTPUT_SYNCHRONOUS || w == GL_SAMPLE_ALPHA_TO_ONE ||
           w == GL_INDEX_LOGIC_OP || w == GL_AUTO_NORMAL || w == GL_TEXTURE_CUBE_MAP_SEAMLESS || w == GL_VERTEX_PROGRAM_TWO_SIDE ||
           (w >= GL_MAP1_COLOR_4 && w <= GL_MAP2_VERTEX_4);
}
static void enable(GLenum what, bool on) {
    CTX;
    bool* b = enable_slot(c, what);
    if (b) *b = on;
    else if (!harmless(what)) ERR(GL_INVALID_ENUM, "glEnable / glDisable 0x%x", what);
}
void glEnable(GLenum what) { enable(what, true); }
void glDisable(GLenum what) { enable(what, false); }
GLboolean glIsEnabled(GLenum what) {
    CTX0;
    static const struct { GLenum e; int a; } arr[] = { { GL_VERTEX_ARRAY, 0 }, { GL_NORMAL_ARRAY, 2 }, { GL_COLOR_ARRAY, 3 }, { GL_SECONDARY_COLOR_ARRAY, 4 }, { GL_FOG_COORD_ARRAY, 5 } };
    for (int i = 0; i < 5; i++) if (arr[i].e == what) return c->vao->a[arr[i].a].on;
    if (what == GL_TEXTURE_COORD_ARRAY) return c->vao->a[8 + c->client_active].on;
    bool* b = enable_slot(c, what);
    if (!b && !harmless(what)) gl_fail(c, GL_INVALID_ENUM, "glIsEnabled 0x%x", what);
    return b && *b;
}
void glEnablei(GLenum what, GLuint i) { if (!i) enable(what, true); }
void glDisablei(GLenum what, GLuint i) { if (!i) enable(what, false); }
GLboolean glIsEnabledi(GLenum what, GLuint i) { return i ? 0 : glIsEnabled(what); }

void glViewport(GLint x, GLint y, GLsizei w, GLsizei h) { CTX; if (w < 0 || h < 0) ERR(GL_INVALID_VALUE, "glViewport"); c->vp[0] = x; c->vp[1] = y; c->vp[2] = w > MAX_SIZE ? MAX_SIZE : w; c->vp[3] = h > MAX_SIZE ? MAX_SIZE : h; }
void glScissor(GLint x, GLint y, GLsizei w, GLsizei h) { CTX; if (w < 0 || h < 0) ERR(GL_INVALID_VALUE, "glScissor"); c->sc[0] = x; c->sc[1] = y; c->sc[2] = w; c->sc[3] = h; }
static float unit(double v) { return v > 0 ? v < 1 ? (float)v : 1.0f : 0.0f; }
void glDepthRange(GLdouble n, GLdouble f) { CTX; c->depth_range[0] = unit(n); c->depth_range[1] = unit(f); }
void glDepthRangef(GLfloat n, GLfloat f) { glDepthRange(n, f); }
void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { CTX; c->clear_color[0] = r; c->clear_color[1] = g; c->clear_color[2] = b; c->clear_color[3] = a; }
void glClearDepth(GLdouble d) { CTX; c->clear_depth = unit(d); }
void glClearDepthf(GLfloat d) { glClearDepth(d); }
void glClearStencil(GLint s) { CTX; c->clear_stencil = s; }
void glClearAccum(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { (void)r; (void)g; (void)b; (void)a; }
void glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) { CTX; c->color_mask[0] = !!r; c->color_mask[1] = !!g; c->color_mask[2] = !!b; c->color_mask[3] = !!a; }
void glColorMaski(GLuint i, GLboolean r, GLboolean g, GLboolean b, GLboolean a) { if (!i) glColorMask(r, g, b, a); }
void glDepthMask(GLboolean m) { CTX; c->depth_mask = !!m; }
static bool compare_ok(context_t* c, GLenum f) { if (f >= GL_NEVER && f <= GL_ALWAYS) return true; gl_fail(c, GL_INVALID_ENUM, "comparison 0x%x", f); return false; }
void glDepthFunc(GLenum f) { CTX; if (compare_ok(c, f)) c->depth_func = f; }
void glAlphaFunc(GLenum f, GLfloat ref) { CTX; if (compare_ok(c, f)) { c->alpha_func = f; c->alpha_ref = unit(ref); } }
void glBlendFuncSeparate(GLenum s, GLenum d, GLenum sa, GLenum da) { CTX; c->blend_src = s; c->blend_dst = d; c->blend_src_a = sa; c->blend_dst_a = da; }
void glBlendFunc(GLenum s, GLenum d) { glBlendFuncSeparate(s, d, s, d); }
void glBlendEquationSeparate(GLenum e, GLenum a) { CTX; c->blend_eq = e; c->blend_eq_a = a; }
void glBlendEquation(GLenum e) { glBlendEquationSeparate(e, e); }
void glBlendColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { CTX; c->blend_color[0] = r; c->blend_color[1] = g; c->blend_color[2] = b; c->blend_color[3] = a; }
void glCullFace(GLenum f) { CTX; if (f != GL_FRONT && f != GL_BACK && f != GL_FRONT_AND_BACK) ERR(GL_INVALID_ENUM, "glCullFace"); c->cull_face = f; }
void glFrontFace(GLenum f) { CTX; if (f != GL_CW && f != GL_CCW) ERR(GL_INVALID_ENUM, "glFrontFace"); c->front_face = f; }
void glPolygonMode(GLenum face, GLenum m) { CTX; (void)face; if (m < GL_POINT || m > GL_FILL) ERR(GL_INVALID_ENUM, "glPolygonMode"); c->polygon_mode = m; }
void glPolygonOffset(GLfloat f, GLfloat u) { CTX; c->offset_factor = f; c->offset_units = u; }
void glLineWidth(GLfloat w) { CTX; if (!(w > 0)) ERR(GL_INVALID_VALUE, "glLineWidth"); c->line_width = w; }
void glLineStipple(GLint f, GLushort p) { (void)f; (void)p; }
void glPolygonStipple(const GLubyte* m) { (void)m; }
void glPointSize(GLfloat s) { CTX; if (!(s > 0)) ERR(GL_INVALID_VALUE, "glPointSize"); c->point_size = s; }
void glPointParameterfv(GLenum what, const GLfloat* v) {
    CTX;
    switch (what) {
        case GL_POINT_SIZE_MIN: c->point_min = v[0]; break;
        case GL_POINT_SIZE_MAX: c->point_max = v[0]; break;
        case GL_POINT_FADE_THRESHOLD_SIZE: c->point_fade = v[0]; break;
        case GL_POINT_DISTANCE_ATTENUATION: memcpy(c->point_att, v, 12); break;
        default: break;
    }
}
void glPointParameterf(GLenum what, GLfloat v) { glPointParameterfv(what, (GLfloat[4]){ v }); }
void glPointParameteri(GLenum what, GLint v) { glPointParameterf(what, (GLfloat)v); }
void glPointParameteriv(GLenum what, const GLint* v) { GLfloat f[3] = { (GLfloat)v[0], what == GL_POINT_DISTANCE_ATTENUATION ? (GLfloat)v[1] : 0, what == GL_POINT_DISTANCE_ATTENUATION ? (GLfloat)v[2] : 0 }; glPointParameterfv(what, f); }
void glShadeModel(GLenum m) { CTX; c->shade_model = m; }
void glLogicOp(GLenum o) { CTX; c->logic_op = o; }
void glProvokingVertex(GLenum m) { CTX; c->provoking = m; }
void glSampleCoverage(GLfloat v, GLboolean i) { (void)v; (void)i; }
void glSampleMaski(GLuint i, GLbitfield m) { (void)i; (void)m; }
void glHint(GLenum t, GLenum m) { (void)t; (void)m; }
void glClampColor(GLenum t, GLenum m) { (void)t; (void)m; }
void glPrimitiveRestartIndex(GLuint i) { CTX; c->restart_index = i; }
void glPrimitiveRestartIndexNV(GLuint i) { glPrimitiveRestartIndex(i); }

static int st_first(GLenum face) { return face == GL_BACK; }
static int st_last(GLenum face) { return face != GL_FRONT; }
void glStencilFuncSeparate(GLenum face, GLenum f, GLint ref, GLuint mask) {
    CTX;
    if (!compare_ok(c, f)) return;
    for (int i = st_first(face); i <= st_last(face); i++) { c->st[i].func = f; c->st[i].ref = ref; c->st[i].mask = mask; }
}
void glStencilFunc(GLenum f, GLint ref, GLuint mask) { glStencilFuncSeparate(GL_FRONT_AND_BACK, f, ref, mask); }
void glStencilOpSeparate(GLenum face, GLenum s, GLenum z, GLenum p) { CTX; for (int i = st_first(face); i <= st_last(face); i++) { c->st[i].sfail = s; c->st[i].zfail = z; c->st[i].zpass = p; } }
void glStencilOp(GLenum s, GLenum z, GLenum p) { glStencilOpSeparate(GL_FRONT_AND_BACK, s, z, p); }
void glStencilMaskSeparate(GLenum face, GLuint m) { CTX; for (int i = st_first(face); i <= st_last(face); i++) c->st[i].write = m; }
void glStencilMask(GLuint m) { glStencilMaskSeparate(GL_FRONT_AND_BACK, m); }

void glFlush(void) { CTX; gl_submit(c); }
void glFinish(void) { glFlush(); }

/* ---- queries and sync ---- */

typedef struct { GLenum target; uint64_t start, result; bool active; } query_t;
static uint64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }

void glGenQueries(GLsizei n, GLuint* names) {
    CTX;
    for (int i = 0; i < n; i++) { names[i] = table_new(&c->queries); query_t* q = calloc(1, sizeof(*q)); if (!q) ERR(GL_OUT_OF_MEMORY, "glGenQueries"); table_set(&c->queries, names[i], q); }
}
void glDeleteQueries(GLsizei n, const GLuint* names) { CTX; for (int i = 0; i < n; i++) { free(table_get(&c->queries, names[i])); table_set(&c->queries, names[i], NULL); } }
GLboolean glIsQuery(GLuint n) { CTX0; return table_get(&c->queries, n) != NULL; }
void glBeginQuery(GLenum target, GLuint name) {
    CTX;
    query_t* q = table_get(&c->queries, name);
    if (!q) ERR(GL_INVALID_OPERATION, "glBeginQuery");
    *q = (query_t){ target, now(), 0, true };
    c->query_active = name;
}
void glEndQuery(GLenum target) {
    CTX;
    query_t* q = table_get(&c->queries, c->query_active);
    if (!q || q->target != target) ERR(GL_INVALID_OPERATION, "glEndQuery");
    if (target == GL_TIME_ELAPSED) { gl_submit(c); q->result = now() - q->start; }
    else q->result = 1;             // nothing counts pixels: everything is visible
    q->active = false;
    c->query_active = 0;
}
void glQueryCounter(GLuint name, GLenum target) { CTX; query_t* q = table_get(&c->queries, name); if (!q) ERR(GL_INVALID_OPERATION, "glQueryCounter"); gl_submit(c); q->target = target; q->result = now(); }
void glGetQueryObjectui64v(GLuint name, GLenum what, GLuint64* out) { CTX; query_t* q = table_get(&c->queries, name); if (!q) ERR(GL_INVALID_OPERATION, "glGetQueryObject"); *out = what == GL_QUERY_RESULT_AVAILABLE ? 1 : q->result; }
void glGetQueryObjecti64v(GLuint n, GLenum w, GLint64* out) { glGetQueryObjectui64v(n, w, (GLuint64*)out); }
void glGetQueryObjectuiv(GLuint n, GLenum w, GLuint* out) { GLuint64 v = 0; glGetQueryObjectui64v(n, w, &v); *out = v > ~0u ? ~0u : (GLuint)v; }
void glGetQueryObjectiv(GLuint n, GLenum w, GLint* out) { GLuint v; glGetQueryObjectuiv(n, w, &v); *out = (GLint)(v & 0x7FFFFFFF); }
void glGetQueryiv(GLenum t, GLenum what, GLint* out) { CTX; (void)t; *out = what == GL_CURRENT_QUERY ? (GLint)c->query_active : 64; }
void glBeginConditionalRender(GLuint id, GLenum mode) { (void)id; (void)mode; }
void glEndConditionalRender(void) {}

static int the_sync;        // submits are finished when they return
GLsync glFenceSync(GLenum cond, GLbitfield flags) { (void)cond; (void)flags; CTX0; gl_submit(c); return (GLsync)&the_sync; }
void glDeleteSync(GLsync s) { (void)s; }
GLboolean glIsSync(GLsync s) { return (void*)s == &the_sync; }
GLenum glClientWaitSync(GLsync s, GLbitfield f, GLuint64 t) { (void)s; (void)f; (void)t; return GL_ALREADY_SIGNALED; }
void glWaitSync(GLsync s, GLbitfield f, GLuint64 t) { (void)s; (void)f; (void)t; }
void glGetSynciv(GLsync s, GLenum what, GLsizei n, GLsizei* len, GLint* v) {
    (void)s;
    if (n < 1) return;
    if (len) *len = 1;
    *v = what == GL_SYNC_STATUS ? GL_SIGNALED : what == GL_OBJECT_TYPE ? GL_SYNC_FENCE : what == GL_SYNC_CONDITION ? GL_SYNC_GPU_COMMANDS_COMPLETE : 0;
}

void glDebugMessageCallback(GLDEBUGPROC p, const void* user) { CTX; c->debug_proc = p; c->debug_user = user; c->on.debug = true; }
void glDebugMessageControl(GLenum a, GLenum b, GLenum d, GLsizei n, const GLuint* ids, GLboolean on) { (void)a; (void)b; (void)d; (void)n; (void)ids; (void)on; }
void glDebugMessageInsert(GLenum a, GLenum b, GLuint id, GLenum d, GLsizei n, const GLchar* s) { (void)a; (void)b; (void)id; (void)d; (void)n; (void)s; }
GLuint glGetDebugMessageLog(GLuint n, GLsizei sz, GLenum* a, GLenum* b, GLuint* i, GLenum* d, GLsizei* l, GLchar* s) { (void)n; (void)sz; (void)a; (void)b; (void)i; (void)d; (void)l; (void)s; return 0; }
void glPushDebugGroup(GLenum a, GLuint i, GLsizei n, const GLchar* s) { (void)a; (void)i; (void)n; (void)s; }
void glPopDebugGroup(void) {}
void glObjectLabel(GLenum a, GLuint i, GLsizei n, const GLchar* s) { (void)a; (void)i; (void)n; (void)s; }
void glObjectPtrLabel(const void* p, GLsizei n, const GLchar* s) { (void)p; (void)n; (void)s; }

/* ---- glGet ---- */

static const char* const k_extensions[] = {
    "GL_ARB_framebuffer_object", "GL_EXT_framebuffer_object", "GL_EXT_framebuffer_blit", "GL_EXT_framebuffer_multisample", "GL_ARB_vertex_buffer_object",
    "GL_ARB_vertex_array_object", "GL_ARB_shader_objects", "GL_ARB_vertex_shader", "GL_ARB_fragment_shader", "GL_ARB_shading_language_100", "GL_ARB_multitexture",
    "GL_ARB_texture_compression", "GL_EXT_texture_compression_s3tc", "GL_ARB_map_buffer_range", "GL_ARB_draw_instanced", "GL_EXT_draw_instanced", "GL_ARB_instanced_arrays",
    "GL_ARB_draw_elements_base_vertex", "GL_ARB_uniform_buffer_object", "GL_ARB_copy_buffer", "GL_ARB_sync", "GL_ARB_sampler_objects", "GL_EXT_blend_func_separate",
    "GL_EXT_blend_equation_separate", "GL_EXT_blend_color", "GL_EXT_blend_minmax", "GL_ARB_texture_rg", "GL_ARB_depth_texture", "GL_ARB_shadow", "GL_EXT_packed_depth_stencil",
    "GL_EXT_bgra", "GL_EXT_texture_filter_anisotropic", "GL_KHR_debug", "GL_ARB_debug_output", "GL_ARB_texture_non_power_of_two", "GL_ARB_texture_env_add",
    "GL_ARB_texture_env_combine", "GL_ARB_texture_env_crossbar", "GL_ARB_texture_env_dot3", "GL_ARB_point_parameters", "GL_ARB_point_sprite", "GL_ARB_texture_mirrored_repeat",
    "GL_EXT_texture_edge_clamp", "GL_SGIS_texture_edge_clamp", "GL_SGIS_generate_mipmap", "GL_ARB_pixel_buffer_object", "GL_ARB_half_float_vertex", "GL_ARB_explicit_attrib_location",
    "GL_ARB_occlusion_query", "GL_ARB_timer_query", "GL_ARB_vertex_type_2_10_10_10_rev", "GL_EXT_secondary_color", "GL_EXT_fog_coord", "GL_EXT_draw_range_elements",
    "GL_EXT_multi_draw_arrays", "GL_EXT_stencil_wrap", "GL_EXT_texture_object", "GL_EXT_rescale_normal", "GL_EXT_abgr", "GL_ARB_transpose_matrix", "GL_ARB_window_pos",
};
#define EXTENSIONS ((int)(sizeof(k_extensions) / sizeof(k_extensions[0])))

const GLubyte* glGetString(GLenum what) {
    context_t* c = gl_current;
    static char all[4096];
    switch (what) {
        case GL_VENDOR: return (const GLubyte*)"Minimal-OS";
        case GL_RENDERER: return (const GLubyte*)"FarcadeGL (CPU)";
        case GL_VERSION: return (const GLubyte*)"3.3.0 Compatibility Profile Minimal-OS";
        case GL_SHADING_LANGUAGE_VERSION: return (const GLubyte*)"3.30";
        case GL_EXTENSIONS:
            if (!all[0]) {
                size_t n = 0;
                for (int i = 0; i < EXTENSIONS; i++) n += (size_t)snprintf(all + n, sizeof(all) - n, "%s%s", i ? " " : "", k_extensions[i]);
            }
            return (const GLubyte*)all;
        default: if (c) gl_fail(c, GL_INVALID_ENUM, "glGetString 0x%x", what); return NULL;
    }
}
const GLubyte* glGetStringi(GLenum what, GLuint i) {
    CTX0;
    if (what != GL_EXTENSIONS || i >= (GLuint)EXTENSIONS) { gl_fail(c, GL_INVALID_VALUE, "glGetStringi"); return NULL; }
    return (const GLubyte*)k_extensions[i];
}

#define NAME(p) ((p) ? (double)(p)->name : 0.0)

static int get(context_t* c, GLenum what, double* v) {
    #define ONE(e, x) case e: v[0] = (double)(x); return 1
    #define TWO(e, x, y) case e: v[0] = (double)(x); v[1] = (double)(y); return 2
    #define FOUR(e, p) case e: for (int i_ = 0; i_ < 4; i_++) v[i_] = (double)(p)[i_]; return 4
    switch (what) {
        ONE(GL_MAJOR_VERSION, 3); ONE(GL_MINOR_VERSION, 3); ONE(GL_NUM_EXTENSIONS, EXTENSIONS);
        ONE(GL_CONTEXT_FLAGS, 0); ONE(GL_CONTEXT_PROFILE_MASK, GL_CONTEXT_COMPATIBILITY_PROFILE_BIT);
        ONE(GL_MAX_TEXTURE_SIZE, MAX_SIZE); ONE(GL_MAX_RENDERBUFFER_SIZE, MAX_SIZE); ONE(GL_MAX_RECTANGLE_TEXTURE_SIZE, MAX_SIZE);
        ONE(GL_MAX_3D_TEXTURE_SIZE, 64); ONE(GL_MAX_CUBE_MAP_TEXTURE_SIZE, 64); ONE(GL_MAX_ARRAY_TEXTURE_LAYERS, 1);
        ONE(GL_MAX_TEXTURE_UNITS, FF_UNITS); ONE(GL_MAX_TEXTURE_COORDS, FF_UNITS); ONE(GL_MAX_TEXTURE_IMAGE_UNITS, UNITS);
        ONE(GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS, UNITS); ONE(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, UNITS); ONE(GL_MAX_VERTEX_ATTRIBS, ATTRIBS);
        ONE(GL_MAX_VERTEX_UNIFORM_COMPONENTS, 4096); ONE(GL_MAX_FRAGMENT_UNIFORM_COMPONENTS, 4096); ONE(GL_MAX_VARYING_FLOATS, 60);
        ONE(GL_MAX_VERTEX_UNIFORM_VECTORS, 1024); ONE(GL_MAX_FRAGMENT_UNIFORM_VECTORS, 1024); ONE(GL_MAX_VARYING_VECTORS, 15);
        ONE(GL_MAX_VERTEX_OUTPUT_COMPONENTS, 60); ONE(GL_MAX_FRAGMENT_INPUT_COMPONENTS, 60);
        ONE(GL_MAX_UNIFORM_BUFFER_BINDINGS, 36); ONE(GL_MAX_UNIFORM_BLOCK_SIZE, 16384); ONE(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, 16);
        ONE(GL_MAX_VERTEX_UNIFORM_BLOCKS, 12); ONE(GL_MAX_FRAGMENT_UNIFORM_BLOCKS, 12); ONE(GL_MAX_COMBINED_UNIFORM_BLOCKS, 24);
        ONE(GL_MAX_COLOR_ATTACHMENTS, 8); ONE(GL_MAX_DRAW_BUFFERS, 8); ONE(GL_MAX_SAMPLES, 0); ONE(GL_MAX_LIGHTS, LIGHTS); ONE(GL_MAX_CLIP_PLANES, 6);
        ONE(GL_MAX_ELEMENTS_VERTICES, 65536); ONE(GL_MAX_ELEMENTS_INDICES, 65536); ONE(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, 1); ONE(GL_MAX_TEXTURE_LOD_BIAS, 16);
        ONE(GL_MAX_MODELVIEW_STACK_DEPTH, 32); ONE(GL_MAX_PROJECTION_STACK_DEPTH, 32); ONE(GL_MAX_TEXTURE_STACK_DEPTH, 32); ONE(GL_MAX_ATTRIB_STACK_DEPTH, 16);
        ONE(GL_MAX_CLIENT_ATTRIB_STACK_DEPTH, 16); ONE(GL_MAX_NAME_STACK_DEPTH, 64); ONE(GL_MAX_TEXTURE_BUFFER_SIZE, 65536); ONE(GL_MAX_DUAL_SOURCE_DRAW_BUFFERS, 0);
        TWO(GL_MAX_VIEWPORT_DIMS, MAX_SIZE, MAX_SIZE); TWO(GL_ALIASED_LINE_WIDTH_RANGE, 1, 64); TWO(GL_SMOOTH_LINE_WIDTH_RANGE, 1, 64); TWO(GL_ALIASED_POINT_SIZE_RANGE, 1, 256);
        TWO(GL_SMOOTH_POINT_SIZE_RANGE, 1, 256); ONE(GL_SMOOTH_POINT_SIZE_GRANULARITY, 1); ONE(GL_SMOOTH_LINE_WIDTH_GRANULARITY, 1);
        ONE(GL_NUM_COMPRESSED_TEXTURE_FORMATS, 4);
        case GL_COMPRESSED_TEXTURE_FORMATS: for (int i = 0; i < 4; i++) v[i] = GL_COMPRESSED_RGB_S3TC_DXT1_EXT + i; return 4;
        ONE(GL_SAMPLES, 0); ONE(GL_SAMPLE_BUFFERS, 0); ONE(GL_SUBPIXEL_BITS, 4); ONE(GL_DOUBLEBUFFER, 1); ONE(GL_STEREO, 0); ONE(GL_RGBA_MODE, 1);
        ONE(GL_RED_BITS, 8); ONE(GL_GREEN_BITS, 8); ONE(GL_BLUE_BITS, 8); ONE(GL_ALPHA_BITS, c->draw_fb != &c->fb0 ? 8 : 0); ONE(GL_DEPTH_BITS, 24); ONE(GL_STENCIL_BITS, 8);
        ONE(GL_ACCUM_RED_BITS, 0); ONE(GL_ACCUM_GREEN_BITS, 0); ONE(GL_ACCUM_BLUE_BITS, 0); ONE(GL_ACCUM_ALPHA_BITS, 0); ONE(GL_AUX_BUFFERS, 0);
        ONE(GL_IMPLEMENTATION_COLOR_READ_FORMAT, GL_BGRA); ONE(GL_IMPLEMENTATION_COLOR_READ_TYPE, GL_UNSIGNED_BYTE); ONE(GL_NUM_PROGRAM_BINARY_FORMATS, 0);
        FOUR(GL_VIEWPORT, c->vp); FOUR(GL_SCISSOR_BOX, c->sc); FOUR(GL_COLOR_CLEAR_VALUE, c->clear_color); FOUR(GL_COLOR_WRITEMASK, c->color_mask); FOUR(GL_BLEND_COLOR, c->blend_color);
        TWO(GL_DEPTH_RANGE, c->depth_range[0], c->depth_range[1]); ONE(GL_DEPTH_CLEAR_VALUE, c->clear_depth); ONE(GL_STENCIL_CLEAR_VALUE, c->clear_stencil);
        ONE(GL_DEPTH_WRITEMASK, c->depth_mask); ONE(GL_DEPTH_FUNC, c->depth_func); ONE(GL_ALPHA_TEST_FUNC, c->alpha_func); ONE(GL_ALPHA_TEST_REF, c->alpha_ref);
        ONE(GL_BLEND_SRC, c->blend_src); ONE(GL_BLEND_DST, c->blend_dst); ONE(GL_BLEND_SRC_RGB, c->blend_src); ONE(GL_BLEND_DST_RGB, c->blend_dst);
        ONE(GL_BLEND_SRC_ALPHA, c->blend_src_a); ONE(GL_BLEND_DST_ALPHA, c->blend_dst_a); ONE(GL_BLEND_EQUATION_RGB, c->blend_eq); ONE(GL_BLEND_EQUATION_ALPHA, c->blend_eq_a);
        ONE(GL_CULL_FACE_MODE, c->cull_face); ONE(GL_FRONT_FACE, c->front_face); TWO(GL_POLYGON_MODE, c->polygon_mode, c->polygon_mode);
        ONE(GL_POLYGON_OFFSET_FACTOR, c->offset_factor); ONE(GL_POLYGON_OFFSET_UNITS, c->offset_units); ONE(GL_LINE_WIDTH, c->line_width); ONE(GL_POINT_SIZE, c->point_size);
        ONE(GL_SHADE_MODEL, c->shade_model); ONE(GL_LOGIC_OP_MODE, c->logic_op); ONE(GL_PRIMITIVE_RESTART_INDEX, c->restart_index); ONE(GL_PROVOKING_VERTEX, c->provoking);
        ONE(GL_STENCIL_FUNC, c->st[0].func); ONE(GL_STENCIL_REF, c->st[0].ref); ONE(GL_STENCIL_VALUE_MASK, c->st[0].mask); ONE(GL_STENCIL_WRITEMASK, c->st[0].write);
        ONE(GL_STENCIL_FAIL, c->st[0].sfail); ONE(GL_STENCIL_PASS_DEPTH_FAIL, c->st[0].zfail); ONE(GL_STENCIL_PASS_DEPTH_PASS, c->st[0].zpass);
        ONE(GL_STENCIL_BACK_FUNC, c->st[1].func); ONE(GL_STENCIL_BACK_REF, c->st[1].ref); ONE(GL_STENCIL_BACK_VALUE_MASK, c->st[1].mask); ONE(GL_STENCIL_BACK_WRITEMASK, c->st[1].write);
        ONE(GL_STENCIL_BACK_FAIL, c->st[1].sfail); ONE(GL_STENCIL_BACK_PASS_DEPTH_FAIL, c->st[1].zfail); ONE(GL_STENCIL_BACK_PASS_DEPTH_PASS, c->st[1].zpass);
        ONE(GL_ACTIVE_TEXTURE, GL_TEXTURE0 + c->active); ONE(GL_CLIENT_ACTIVE_TEXTURE, GL_TEXTURE0 + c->client_active);
        ONE(GL_TEXTURE_BINDING_2D, c->tex[c->active]->name); ONE(GL_SAMPLER_BINDING, NAME(c->sampler[c->active]));
        ONE(GL_TEXTURE_BINDING_1D, 0); ONE(GL_TEXTURE_BINDING_3D, 0); ONE(GL_TEXTURE_BINDING_CUBE_MAP, 0); ONE(GL_TEXTURE_BINDING_RECTANGLE, 0);
        ONE(GL_ARRAY_BUFFER_BINDING, NAME(c->array_buffer)); ONE(GL_ELEMENT_ARRAY_BUFFER_BINDING, NAME(c->vao->elements)); ONE(GL_PIXEL_PACK_BUFFER_BINDING, NAME(c->pack_buffer));
        ONE(GL_PIXEL_UNPACK_BUFFER_BINDING, NAME(c->unpack_buffer)); ONE(GL_UNIFORM_BUFFER_BINDING, NAME(c->uniform_buffer)); ONE(GL_VERTEX_ARRAY_BINDING, c->vao->name);
        ONE(GL_COPY_READ_BUFFER, NAME(c->copy_read)); ONE(GL_COPY_WRITE_BUFFER, NAME(c->copy_write));
        ONE(GL_VERTEX_ARRAY_BUFFER_BINDING, NAME(c->vao->a[0].buffer)); ONE(GL_COLOR_ARRAY_BUFFER_BINDING, NAME(c->vao->a[3].buffer)); ONE(GL_NORMAL_ARRAY_BUFFER_BINDING, NAME(c->vao->a[2].buffer));
        ONE(GL_TEXTURE_COORD_ARRAY_BUFFER_BINDING, NAME(c->vao->a[8 + c->client_active].buffer));
        ONE(GL_DRAW_FRAMEBUFFER_BINDING, c->draw_fb->name); ONE(GL_READ_FRAMEBUFFER_BINDING, c->read_fb->name); ONE(GL_RENDERBUFFER_BINDING, NAME(c->renderbuffer));
        ONE(GL_CURRENT_PROGRAM, NAME(c->program)); ONE(GL_DRAW_BUFFER, c->draw_fb->draw[0]); ONE(GL_READ_BUFFER, c->read_fb->read);
        ONE(GL_PACK_ALIGNMENT, c->pack.align); ONE(GL_PACK_ROW_LENGTH, c->pack.row_length); ONE(GL_PACK_SKIP_ROWS, c->pack.skip_rows); ONE(GL_PACK_SKIP_PIXELS, c->pack.skip_pixels);
        ONE(GL_PACK_IMAGE_HEIGHT, c->pack.image_height); ONE(GL_PACK_SKIP_IMAGES, c->pack.skip_images); ONE(GL_PACK_SWAP_BYTES, c->pack.swap); ONE(GL_PACK_LSB_FIRST, c->pack.lsb);
        ONE(GL_UNPACK_ALIGNMENT, c->unpack.align); ONE(GL_UNPACK_ROW_LENGTH, c->unpack.row_length); ONE(GL_UNPACK_SKIP_ROWS, c->unpack.skip_rows); ONE(GL_UNPACK_SKIP_PIXELS, c->unpack.skip_pixels);
        ONE(GL_UNPACK_IMAGE_HEIGHT, c->unpack.image_height); ONE(GL_UNPACK_SKIP_IMAGES, c->unpack.skip_images); ONE(GL_UNPACK_SWAP_BYTES, c->unpack.swap); ONE(GL_UNPACK_LSB_FIRST, c->unpack.lsb);
        ONE(GL_ATTRIB_STACK_DEPTH, c->attrib_top); ONE(GL_CLIENT_ATTRIB_STACK_DEPTH, c->client_top); ONE(GL_TIMESTAMP, now());
        ONE(GL_PERSPECTIVE_CORRECTION_HINT, GL_DONT_CARE); ONE(GL_LINE_SMOOTH_HINT, GL_DONT_CARE); ONE(GL_FOG_HINT, GL_DONT_CARE); ONE(GL_GENERATE_MIPMAP_HINT, GL_DONT_CARE);
        ONE(GL_TEXTURE_COMPRESSION_HINT, GL_DONT_CARE); ONE(GL_POINT_SMOOTH_HINT, GL_DONT_CARE); ONE(GL_POLYGON_SMOOTH_HINT, GL_DONT_CARE); ONE(GL_FRAGMENT_SHADER_DERIVATIVE_HINT, GL_DONT_CARE);
        ONE(GL_MAX_DEBUG_MESSAGE_LENGTH, 256); ONE(GL_MAX_LABEL_LENGTH, 256); ONE(GL_MAX_DEBUG_GROUP_STACK_DEPTH, 64); ONE(GL_MAX_DEBUG_LOGGED_MESSAGES, 1); ONE(GL_DEBUG_LOGGED_MESSAGES, 0);
        default: break;
    }
    if (what >= GL_DRAW_BUFFER0 && what < GL_DRAW_BUFFER0 + 8) { v[0] = c->draw_fb->draw[what - GL_DRAW_BUFFER0]; return 1; }
    float f[16];
    int n = 0;
    if (gl_fixed_get(c, what, f, &n)) { for (int i = 0; i < n; i++) v[i] = f[i]; return n; }
    bool* b = enable_slot(c, what);
    if (b || harmless(what) || (what >= GL_VERTEX_ARRAY && what <= GL_EDGE_FLAG_ARRAY)) { v[0] = glIsEnabled(what); return 1; }
    gl_fail(c, GL_INVALID_ENUM, "glGet 0x%x", what);
    return 0;
}
static bool is_unit_float(GLenum w) { return w == GL_COLOR_CLEAR_VALUE || w == GL_BLEND_COLOR || w == GL_CURRENT_COLOR || w == GL_DEPTH_RANGE || w == GL_DEPTH_CLEAR_VALUE || w == GL_ALPHA_TEST_REF || w == GL_FOG_COLOR; }
void glGetIntegerv(GLenum w, GLint* out) { CTX; double v[16]; int n = get(c, w, v); for (int i = 0; i < n; i++) out[i] = is_unit_float(w) ? (GLint)(v[i] * 2147483647.0) : (GLint)(GLuint)(GLint64)llrint(v[i]); }
void glGetInteger64v(GLenum w, GLint64* out) { CTX; double v[16]; int n = get(c, w, v); for (int i = 0; i < n; i++) out[i] = (GLint64)v[i]; }
void glGetFloatv(GLenum w, GLfloat* out) { CTX; double v[16]; int n = get(c, w, v); for (int i = 0; i < n; i++) out[i] = (GLfloat)v[i]; }
void glGetDoublev(GLenum w, GLdouble* out) { CTX; double v[16]; int n = get(c, w, v); for (int i = 0; i < n; i++) out[i] = v[i]; }
void glGetBooleanv(GLenum w, GLboolean* out) { CTX; double v[16]; int n = get(c, w, v); for (int i = 0; i < n; i++) out[i] = v[i] != 0; }
void glGetIntegeri_v(GLenum w, GLuint i, GLint* out) {
    CTX;
    if (i >= 36) ERR(GL_INVALID_VALUE, "glGetIntegeri_v");
    switch (w) {
        case GL_UNIFORM_BUFFER_BINDING: *out = (GLint)NAME(c->uniform_bind[i].b); break;
        case GL_UNIFORM_BUFFER_START: *out = (GLint)c->uniform_bind[i].offset; break;
        case GL_UNIFORM_BUFFER_SIZE: *out = (GLint)c->uniform_bind[i].size; break;
        default: glGetIntegerv(w, out);
    }
}
void glGetInteger64i_v(GLenum w, GLuint i, GLint64* out) { GLint v = 0; glGetIntegeri_v(w, i, &v); *out = v; }
void glGetBooleani_v(GLenum w, GLuint i, GLboolean* out) { (void)i; glGetBooleanv(w, out); }
void glGetPointerv(GLenum w, void** out) {
    CTX;
    *out = w == GL_VERTEX_ARRAY_POINTER ? (void*)c->vao->a[0].ptr : w == GL_NORMAL_ARRAY_POINTER ? (void*)c->vao->a[2].ptr : w == GL_COLOR_ARRAY_POINTER ? (void*)c->vao->a[3].ptr
         : w == GL_TEXTURE_COORD_ARRAY_POINTER ? (void*)c->vao->a[8 + c->client_active].ptr : w == GL_DEBUG_CALLBACK_FUNCTION ? (void*)(uintptr_t)c->debug_proc : w == GL_DEBUG_CALLBACK_USER_PARAM ? (void*)c->debug_user : NULL;
}
void glGetInternalformativ(GLenum t, GLenum f, GLenum w, GLsizei n, GLint* out) { (void)t; (void)f; (void)w; if (n > 0) *out = 0; }

/* ---- glPushAttrib: everything but the objects ---- */

typedef struct { char state[offsetof(context_t, matrix_mode) - offsetof(context_t, vp)]; enables_t on; char fixed[offsetof(context_t, ff) - offsetof(context_t, attrib)]; GLenum matrix_mode;
                 int active; GLuint tex[UNITS]; GLbitfield mask; } saved_t;

// Which state a bit of the mask covers is followed for the common groups only.
void glPushAttrib(GLbitfield mask) {
    CTX;
    if (c->attrib_top == 16) ERR(GL_STACK_OVERFLOW, "glPushAttrib");
    saved_t* s = malloc(sizeof(*s));
    if (!s) ERR(GL_OUT_OF_MEMORY, "glPushAttrib");
    memcpy(s->state, c->vp, sizeof(s->state));
    memcpy(s->fixed, c->attrib, sizeof(s->fixed));
    s->on = c->on;
    s->matrix_mode = c->matrix_mode;
    s->active = c->active;
    for (int i = 0; i < UNITS; i++) s->tex[i] = c->tex[i]->name;
    s->mask = mask;
    c->attrib_stack[c->attrib_top++] = s;
}
#define BACK(f) memcpy((char*)&c->f, s->state + (offsetof(context_t, f) - offsetof(context_t, vp)), sizeof(c->f))
#define BACKF(f) memcpy((char*)&c->f, s->fixed + (offsetof(context_t, f) - offsetof(context_t, attrib)), sizeof(c->f))
void glPopAttrib(void) {
    CTX;
    if (!c->attrib_top) ERR(GL_STACK_UNDERFLOW, "glPopAttrib");
    saved_t* s = c->attrib_stack[--c->attrib_top];
    GLbitfield m = s->mask;
    if (m & GL_CURRENT_BIT) BACKF(attrib);
    if (m & GL_VIEWPORT_BIT) { BACK(vp); BACK(depth_range); }
    if (m & GL_SCISSOR_BIT) { BACK(sc); c->on.scissor = s->on.scissor; }
    if (m & GL_COLOR_BUFFER_BIT) {
        BACK(clear_color); BACK(color_mask); BACK(blend_src); BACK(blend_dst); BACK(blend_src_a); BACK(blend_dst_a); BACK(blend_eq); BACK(blend_eq_a); BACK(blend_color); BACK(alpha_func); BACK(alpha_ref); BACK(logic_op);
        c->on.blend = s->on.blend; c->on.alpha_test = s->on.alpha_test; c->on.logic_op = s->on.logic_op; c->on.dither = s->on.dither;
    }
    if (m & GL_DEPTH_BUFFER_BIT) { BACK(depth_func); BACK(depth_mask); BACK(clear_depth); c->on.depth_test = s->on.depth_test; }
    if (m & GL_STENCIL_BUFFER_BIT) { BACK(st); BACK(clear_stencil); c->on.stencil = s->on.stencil; }
    if (m & GL_POLYGON_BIT) { BACK(cull_face); BACK(front_face); BACK(polygon_mode); BACK(offset_factor); BACK(offset_units); c->on.cull = s->on.cull; c->on.offset_fill = s->on.offset_fill; c->on.offset_line = s->on.offset_line; }
    if (m & GL_LINE_BIT) { BACK(line_width); c->on.line_smooth = s->on.line_smooth; c->on.line_stipple = s->on.line_stipple; }
    if (m & GL_POINT_BIT) { BACK(point_size); BACK(point_att); c->on.point_smooth = s->on.point_smooth; c->on.point_sprite = s->on.point_sprite; }
    if (m & GL_LIGHTING_BIT) {
        BACKF(lights); BACKF(material); BACKF(color_material_face); BACKF(color_material_mode); BACKF(light_ambient); BACKF(local_viewer); BACKF(two_side); BACKF(separate_specular); BACK(shade_model);
        c->on.lighting = s->on.lighting; c->on.color_material = s->on.color_material; memcpy(c->on.light, s->on.light, sizeof(c->on.light));
    }
    if (m & GL_FOG_BIT) { BACKF(fog_color); BACKF(fog_density); BACKF(fog_start); BACKF(fog_end); BACKF(fog_mode); BACKF(fog_coord); c->on.fog = s->on.fog; }
    if (m & GL_TEXTURE_BIT) { BACKF(env); for (int i = 0; i < UNITS; i++) { texture_t* t = table_get(&c->shared->textures, s->tex[i]); c->tex[i] = t ? t : &c->tex0; } c->active = s->active; memcpy(c->on.texture_2d, s->on.texture_2d, sizeof(c->on.texture_2d)); }
    if (m & GL_TRANSFORM_BIT) { c->matrix_mode = s->matrix_mode; BACKF(clip_plane); c->on.normalize = s->on.normalize; c->on.rescale = s->on.rescale; memcpy(c->on.clip, s->on.clip, sizeof(c->on.clip)); }
    if (m & GL_ENABLE_BIT) c->on = s->on;
    free(s);
}
typedef struct { __typeof__(((context_t*)0)->pack) pack, unpack; array_t a[ATTRIBS]; buffer_t *elements, *array; GLbitfield mask; } client_t;
void glPushClientAttrib(GLbitfield mask) {
    CTX;
    if (c->client_top == 16) ERR(GL_STACK_OVERFLOW, "glPushClientAttrib");
    client_t* s = malloc(sizeof(*s));
    if (!s) ERR(GL_OUT_OF_MEMORY, "glPushClientAttrib");
    memcpy(&s->pack, &c->pack, sizeof(s->pack));
    memcpy(&s->unpack, &c->unpack, sizeof(s->unpack));
    memcpy(s->a, c->vao->a, sizeof(s->a));
    s->elements = c->vao->elements; s->array = c->array_buffer; s->mask = mask;
    c->client_stack[c->client_top++] = s;
}
void glPopClientAttrib(void) {
    CTX;
    if (!c->client_top) ERR(GL_STACK_UNDERFLOW, "glPopClientAttrib");
    client_t* s = c->client_stack[--c->client_top];
    if (s->mask & GL_CLIENT_PIXEL_STORE_BIT) { memcpy(&c->pack, &s->pack, sizeof(s->pack)); memcpy(&c->unpack, &s->unpack, sizeof(s->unpack)); }
    if (s->mask & GL_CLIENT_VERTEX_ARRAY_BIT) { memcpy(c->vao->a, s->a, sizeof(s->a)); c->vao->elements = s->elements; c->array_buffer = s->array; }
    free(s);
}

/* ---- every function by name ---- */

#define ENTRY(ret, name, params) { #name, (void*)(uintptr_t)name },
static const entry_t k_functions[] = { GL_FUNCTIONS(ENTRY) { NULL, NULL } };
