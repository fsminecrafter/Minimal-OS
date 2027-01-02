// libGL: the command buffer, and turning a draw call into FarcadeGL commands.
#include <stdlib.h>
#include <string.h>
#include "gl_int.h"

#define ERR(code, ...) do { gl_fail(c, code, __VA_ARGS__); return; } while (0)
#define CMD_WORDS (FGPU_MAX_COMMAND_BYTES / 4)
#define STREAM_SIZE (8u << 20)
// The most a draw writes before the draw command itself: all uniforms, 16 streams, 16 textures, state.
#define DRAW_WORDS (FGPU_GL_MAX_UNIFORMS * 4 + 1024)

/* ---- the command buffer ---- */

static void gpu_upload(uint32_t buffer, size_t at, const void* data, size_t bytes) {
    if (!bytes) return;
    syscall_gpu_request_t r = { .op = SYS_GPU_UPLOAD_BUFFER, .handle = buffer, .offset = at, .bytes = bytes, .data = data };
    if (gl_gpu(&r)) gl_note("uploading %zu bytes failed", bytes);
}
static uint32_t gpu_buffer(context_t* c, size_t bytes) {
    syscall_gpu_request_t r = { .op = SYS_GPU_CREATE_BUFFER, .bytes = bytes ? bytes : 16, .flags = FGPU_BUFFER_SYSTEM_MEMORY };
    if (gl_gpu(&r)) { gl_fail(c, GL_OUT_OF_MEMORY, "no memory for a buffer of %zu bytes", bytes); return 0; }
    return r.handle;
}
static void gpu_free(uint32_t buffer) {
    syscall_gpu_request_t r = { .op = SYS_GPU_DESTROY_BUFFER, .handle = buffer };
    if (buffer) gl_gpu(&r);
}

void gl_trash(context_t* c, uint32_t b) {
    if (!b) return;
    if (c->trash.n == c->trash.cap) {
        int cap = c->trash.cap ? c->trash.cap * 2 : 64;
        uint32_t* v = realloc(c->trash.v, (size_t)cap * 4);
        if (!v) return;
        c->trash.v = v;
        c->trash.cap = cap;
    }
    c->trash.v[c->trash.n++] = b;
}

void gl_submit(context_t* c) {
    if (c->words) {
        if (c->stream.head > c->stream.sent) gpu_upload(c->stream.gpu, c->stream.sent, c->stream.data + c->stream.sent, c->stream.head - c->stream.sent);
        syscall_gpu_request_t r = { .op = SYS_GPU_SUBMIT, .data = c->cmd, .bytes = (uint64_t)c->words * 4 };
        uint64_t e = gl_gpu(&r);
        if (e) gl_note("%u words of commands were refused: %lld", c->words, (long long)e);
        c->words = 0;
        c->serial++;
    }
    c->stream.head = c->stream.sent = 0;
    c->sent.valid = false;
    for (int i = 0; i < c->trash.n; i++) gpu_free(c->trash.v[i]);
    c->trash.n = 0;
}

static void begin_commands(context_t* c) {
    if (c->sent.valid) return;
    memset(&c->sent, 0, sizeof(c->sent));
    c->sent.valid = true;
}

static uint32_t* emit(context_t* c, uint32_t op, uint32_t n) {
    uint32_t* p = c->cmd + c->words;
    *p = FGPU_CMD(op, n + 1);
    c->words += n + 1;
    return p + 1;
}
uint32_t* gl_emit(context_t* c, uint32_t op, uint32_t n) {
    if (c->words + n + 1 > CMD_WORDS) gl_submit(c);
    begin_commands(c);
    return emit(c, op, n);
}
static void room(context_t* c, uint32_t n) {
    if (c->words + n > CMD_WORDS) gl_submit(c);
    begin_commands(c);
}

/* ---- targets ---- */

void gl_sync_target(context_t* c, framebuffer_t* fb) { (void)c; (void)fb; }

static bool bind_target(context_t* c, texture_t** color, texture_t** depth, bool* bottom) {
    framebuffer_t* f = c->draw_fb;
    if (gl_fb_status(c, f) != GL_FRAMEBUFFER_COMPLETE) { gl_fail(c, GL_INVALID_FRAMEBUFFER_OPERATION, "framebuffer %u is not complete", f->name); return false; }
    if (!gl_fb_targets(c, f, color, depth)) return false;
    *bottom = f != &c->fb0;
    uint32_t cs = *color ? (*color)->surface : 0, ds = *depth ? (*depth)->surface : 0;
    if (!c->sent.raster || c->sent.color != cs || c->sent.depth != ds) {
        uint32_t* p = emit(c, FGPU_OP_BIND_TARGET, 2);
        p[0] = c->sent.color = cs;
        p[1] = c->sent.depth = ds;
        c->sent.vp[2] = -1;     // BIND_TARGET makes the viewport the whole target, so it has to be sent again
    }
    if (*color) (*color)->serial = c->serial;
    if (*depth) (*depth)->serial = c->serial;
    return true;
}
static int target_height(const texture_t* color, const texture_t* depth) { return color ? color->h : depth->h; }

static void scissor(context_t* c, int height, bool bottom) {
    int s[5] = { c->on.scissor, 0, 0, 0, 0 };
    if (s[0]) { s[1] = c->sc[0]; s[2] = bottom ? c->sc[1] : height - c->sc[1] - c->sc[3]; s[3] = c->sc[2]; s[4] = c->sc[3]; }
    if (!memcmp(s, c->sent.sc, sizeof(s))) return;
    memcpy(c->sent.sc, s, sizeof(s));
    memcpy(emit(c, FGPU_OP_SCISSOR, 5), s, sizeof(s));
}

static uint32_t to8(float f) { return f > 0.0f ? f < 1.0f ? (uint32_t)(f * 255.0f + 0.5f) : 255u : 0u; }
static uint32_t mask_bits(const context_t* c) { return (uint32_t)(c->color_mask[0] | c->color_mask[1] << 1 | c->color_mask[2] << 2 | c->color_mask[3] << 3); }

static void clear(context_t* c, GLbitfield what, const float color[4], float depth, int stencil) {
    texture_t *ct, *dt;
    bool bottom;
    room(c, 64);
    if (!bind_target(c, &ct, &dt, &bottom)) return;
    scissor(c, target_height(ct, dt), bottom);
    fgpu_clear_t k = { 0 };
    if ((what & GL_COLOR_BUFFER_BIT) && ct) k.flags |= FGPU_CLEAR_COLOR;
    if ((what & GL_DEPTH_BUFFER_BIT) && dt && c->depth_mask) k.flags |= FGPU_CLEAR_DEPTH;
    if ((what & GL_STENCIL_BUFFER_BIT) && dt && dt->stencil) k.flags |= FGPU_CLEAR_STENCIL;
    k.color = to8(color[3]) << 24 | to8(color[0]) << 16 | to8(color[1]) << 8 | to8(color[2]);
    k.depth = depth;
    k.stencil = (uint32_t)stencil & 255;
    k.color_mask = mask_bits(c);
    k.stencil_mask = c->st[0].write & 255;
    if (k.flags) memcpy(emit(c, FGPU_OP_CLEAR_MASKED, sizeof(k) / 4), &k, sizeof(k));
}
void glClear(GLbitfield what) { CTX; clear(c, what, c->clear_color, c->clear_depth, c->clear_stencil); }
void glClearBufferfv(GLenum b, GLint i, const GLfloat* v) { CTX; if (b == GL_DEPTH) clear(c, GL_DEPTH_BUFFER_BIT, v, v[0], 0); else if (!i) clear(c, GL_COLOR_BUFFER_BIT, v, 0, 0); }
void glClearBufferiv(GLenum b, GLint i, const GLint* v) { CTX; (void)i; const float z[4] = { 0 }; if (b == GL_STENCIL) clear(c, GL_STENCIL_BUFFER_BIT, z, 0, v[0]); }
void glClearBufferuiv(GLenum b, GLint i, const GLuint* v) { (void)b; (void)i; (void)v; }
void glClearBufferfi(GLenum b, GLint i, GLfloat d, GLint s) { CTX; (void)b; (void)i; const float z[4] = { 0 }; clear(c, GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, z, d, s); }

/* ---- state ---- */

static uint32_t factor(GLenum f) {
    switch (f) {
        case GL_ZERO: return FGPU_BLEND_ZERO;
        case GL_SRC_COLOR: return FGPU_BLEND_SRC_COLOR;
        case GL_ONE_MINUS_SRC_COLOR: return FGPU_BLEND_ONE_MINUS_SRC_COLOR;
        case GL_DST_COLOR: return FGPU_BLEND_DST_COLOR;
        case GL_ONE_MINUS_DST_COLOR: return FGPU_BLEND_ONE_MINUS_DST_COLOR;
        case GL_SRC_ALPHA: return FGPU_BLEND_SRC_ALPHA;
        case GL_ONE_MINUS_SRC_ALPHA: return FGPU_BLEND_ONE_MINUS_SRC_ALPHA;
        case GL_DST_ALPHA: return FGPU_BLEND_DST_ALPHA;
        case GL_ONE_MINUS_DST_ALPHA: return FGPU_BLEND_ONE_MINUS_DST_ALPHA;
        case GL_CONSTANT_COLOR: return FGPU_BLEND_CONST_COLOR;
        case GL_ONE_MINUS_CONSTANT_COLOR: return FGPU_BLEND_ONE_MINUS_CONST_COLOR;
        case GL_CONSTANT_ALPHA: return FGPU_BLEND_CONST_ALPHA;
        case GL_ONE_MINUS_CONSTANT_ALPHA: return FGPU_BLEND_ONE_MINUS_CONST_ALPHA;
        case GL_SRC_ALPHA_SATURATE: return FGPU_BLEND_SRC_ALPHA_SATURATE;
        default: return FGPU_BLEND_ONE;
    }
}
static uint32_t equation(GLenum e) {
    return e == GL_FUNC_SUBTRACT ? FGPU_BLEND_SUBTRACT : e == GL_FUNC_REVERSE_SUBTRACT ? FGPU_BLEND_REVERSE_SUBTRACT : e == GL_MIN ? FGPU_BLEND_MIN : e == GL_MAX ? FGPU_BLEND_MAX : FGPU_BLEND_ADD;
}
static uint32_t stencil_op(GLenum o) {
    switch (o) {
        case GL_ZERO: return FGPU_STENCIL_ZERO;
        case GL_REPLACE: return FGPU_STENCIL_REPLACE;
        case GL_INCR: return FGPU_STENCIL_INCR;
        case GL_DECR: return FGPU_STENCIL_DECR;
        case GL_INVERT: return FGPU_STENCIL_INVERT;
        case GL_INCR_WRAP: return FGPU_STENCIL_INCR_WRAP;
        case GL_DECR_WRAP: return FGPU_STENCIL_DECR_WRAP;
        default: return FGPU_STENCIL_KEEP;
    }
}

static void raster_state(context_t* c, const texture_t* ct, const texture_t* dt, bool bottom, bool triangles) {
    int h = target_height(ct, dt);
    int vp[4] = { c->vp[0], bottom ? c->vp[1] : h - c->vp[1] - c->vp[3], c->vp[2], c->vp[3] };
    if (!c->sent.raster || memcmp(vp, c->sent.vp, sizeof(vp))) { memcpy(c->sent.vp, vp, sizeof(vp)); memcpy(emit(c, FGPU_OP_VIEWPORT, 4), vp, sizeof(vp)); }
    scissor(c, h, bottom);

    uint32_t st = 0;
    if (c->on.depth_test && dt) st |= FGPU_STATE_DEPTH_TEST | (c->depth_mask ? FGPU_STATE_DEPTH_WRITE : 0);
    if (c->on.cull) st |= c->cull_face == GL_FRONT ? FGPU_STATE_CULL_FRONT : FGPU_STATE_CULL_BACK;
    if (c->on.blend) st |= FGPU_STATE_BLEND;
    if (!c->sent.raster || st != c->sent.state) *emit(c, FGPU_OP_SET_STATE, 1) = c->sent.state = st;

    fgpu_raster_state_t r = { 0 };
    bool lines = triangles && c->polygon_mode == GL_LINE;
    if (bottom) r.flags |= FGPU_RASTER_ROW0_BOTTOM;
    if (c->front_face == GL_CW) r.flags |= FGPU_RASTER_FRONT_CW;
    if (c->on.stencil && dt && dt->stencil) r.flags |= FGPU_RASTER_STENCIL;
    if (c->on.alpha_test) r.flags |= FGPU_RASTER_ALPHA_TEST;
    if (lines) r.flags |= FGPU_RASTER_LINES;
    if (triangles && (lines ? c->on.offset_line : c->on.offset_fill)) r.flags |= FGPU_RASTER_OFFSET;
    r.blend_rgb = FGPU_BLEND_FUNC(factor(c->blend_src), factor(c->blend_dst), equation(c->blend_eq));
    r.blend_alpha = FGPU_BLEND_FUNC(factor(c->blend_src_a), factor(c->blend_dst_a), equation(c->blend_eq_a));
    memcpy(r.blend_color, c->blend_color, 16);
    r.color_mask = ct ? mask_bits(c) : 0;
    r.depth_func = c->depth_func - GL_NEVER;
    r.depth_near = c->depth_range[0];
    r.depth_far = c->depth_range[1];
    if (r.flags & FGPU_RASTER_OFFSET) { r.offset_factor = c->offset_factor; r.offset_units = c->offset_units; }
    r.alpha_func = c->alpha_func - GL_NEVER;
    r.alpha_ref = c->alpha_ref;
    r.line_width = c->line_width > 64.0f ? 64.0f : c->line_width;
    r.point_size = c->point_size > 256.0f ? 256.0f : c->point_size;
    for (int i = 0; i < 2; i++) {
        int ref = c->st[i].ref;
        r.stencil[i] = (fgpu_stencil_t){ c->st[i].func - GL_NEVER, (uint32_t)(ref < 0 ? 0 : ref > 255 ? 255 : ref), c->st[i].mask & 255, c->st[i].write & 255,
                                         stencil_op(c->st[i].sfail), stencil_op(c->st[i].zfail), stencil_op(c->st[i].zpass) };
    }
    if (!c->sent.raster || memcmp(&r, &c->sent.rs, sizeof(r))) { c->sent.rs = r; memcpy(emit(c, FGPU_OP_SET_RASTER_STATE, sizeof(r) / 4), &r, sizeof(r)); }
    c->sent.raster = true;
}

static uint32_t wrap_bits(GLint mode, uint32_t clamp, uint32_t mirror) { return mode == GL_REPEAT ? 0 : mode == GL_MIRRORED_REPEAT ? mirror : clamp; }

static void textures(context_t* c, program_t* p) {
    for (int s = 0; s < p->p.samplers && s < (int)FGPU_TEXTURE_UNITS; s++) {
        int unit = p->units[s];
        texture_t* t = c->tex[unit];
        const sampler_t* o = c->sampler[unit];
        uint32_t surface = t->surface, f = 0;
        float lod[3] = { 0, 0, 16 };
        if (surface) {
            GLint mn = o ? o->min_filter : t->min_filter, mg = o ? o->mag_filter : t->mag_filter;
            bool linear = mn == GL_LINEAR || mn == GL_LINEAR_MIPMAP_NEAREST || mn == GL_LINEAR_MIPMAP_LINEAR;
            if (linear) f |= FGPU_TEXTURE_LINEAR | (mg == GL_NEAREST ? FGPU_TEXTURE_MAG_NEAREST : 0);
            else if (mg == GL_LINEAR) f |= FGPU_TEXTURE_MAG_LINEAR;
            int top = t->levels - 1 < t->max_level ? t->levels - 1 : t->max_level;
            if (t->mips && mn != GL_NEAREST && mn != GL_LINEAR && top > 0) {
                f |= mn == GL_NEAREST_MIPMAP_LINEAR || mn == GL_LINEAR_MIPMAP_LINEAR ? FGPU_TEXTURE_MIP_LINEAR : FGPU_TEXTURE_MIP_NEAREST;
                lod[0] = o ? o->lod_bias : t->lod_bias;
                lod[1] = o ? o->min_lod : t->min_lod;
                lod[2] = o ? o->max_lod : t->max_lod;
                if (lod[1] < (float)t->base_level) lod[1] = (float)t->base_level;
                if (lod[1] < 0) lod[1] = 0;
                if (lod[2] > (float)top) lod[2] = (float)top;
                if (lod[2] < lod[1]) lod[2] = lod[1];
            }
            f |= wrap_bits(o ? o->wrap_s : t->wrap_s, FGPU_TEXTURE_CLAMP_U, FGPU_TEXTURE_MIRROR_U) | wrap_bits(o ? o->wrap_t : t->wrap_t, FGPU_TEXTURE_CLAMP_V, FGPU_TEXTURE_MIRROR_V);
            t->serial = c->serial;
        }
        if (c->sent.tex[s].surface == surface && (!surface || (c->sent.tex[s].flags == f && !memcmp(c->sent.tex[s].lod, lod, 12)))) continue;
        c->sent.tex[s].surface = surface;
        c->sent.tex[s].flags = f;
        memcpy(c->sent.tex[s].lod, lod, 12);
        uint32_t* q = emit(c, FGPU_OP_BIND_TEXTURE, 6);
        q[0] = (uint32_t)s;
        q[1] = surface;
        q[2] = f;
        memcpy(q + 3, lod, 12);
    }
}

static void constants(context_t* c, program_t* p) {
    if (c->sent.program != p) {
        *emit(c, FGPU_OP_SET_SHADER, 1) = p->gpu;
        c->sent.program = p;
        p->dirty_lo = 0;
        p->dirty_hi = p->p.registers - 1;
    }
    if (p->dirty_lo > p->dirty_hi) return;
    uint32_t n = (uint32_t)(p->dirty_hi - p->dirty_lo + 1);
    uint32_t* q = emit(c, FGPU_OP_SET_CONSTANTS, 2 + n * 4);
    q[0] = (uint32_t)p->dirty_lo;
    q[1] = n;
    memcpy(q + 2, p->regs[p->dirty_lo], n * 16);
    p->dirty_lo = 1 << 30;
    p->dirty_hi = -1;
}

/* ---- vertices ---- */

// The GPU's copy of a whole buffer.
static void upload_buffer(context_t* c, buffer_t* b) {
    if (b->clean) return;
    if (!b->gpu || b->gpu_size < b->size || b->gpu_serial == c->serial) {
        gl_trash(c, b->gpu);
        b->gpu = gpu_buffer(c, b->size);
        b->gpu_size = b->size;
    }
    if (!b->gpu) return;
    gpu_upload(b->gpu, 0, b->data, b->size);
    b->clean = true;
}
// Changing buffers go through the stream; those that keep their data get a copy of their own.
static bool settled(context_t* c, buffer_t* b, size_t used) {
    if (b->clean) return true;
    if (b->usage == GL_STATIC_DRAW || b->quiet++ >= 3 || used * 2 > b->size || used > STREAM_SIZE / 4) { upload_buffer(c, b); return b->clean; }
    return false;
}

static bool stream_room(context_t* c, size_t bytes) {
    if (c->stream.head + bytes <= c->stream.size) return true;
    gl_submit(c);
    begin_commands(c);
    if (bytes <= c->stream.size) return true;
    size_t size = STREAM_SIZE;
    while (size < bytes) size *= 2;
    gpu_free(c->stream.gpu);
    free(c->stream.data);
    c->stream.size = 0;
    c->stream.data = malloc(size);
    c->stream.gpu = gpu_buffer(c, size);
    if (!c->stream.data || !c->stream.gpu) return false;
    c->stream.size = size;
    return true;
}
static uint32_t stream(context_t* c, const void* data, size_t bytes) {
    size_t at = c->stream.head;
    memcpy(c->stream.data + at, data, bytes);
    c->stream.head = (at + bytes + 15) & ~(size_t)15;
    if (c->stream.head > c->stream.size) c->stream.head = c->stream.size;
    return (uint32_t)at;
}

static uint32_t stream_type(const array_t* a) {
    static const struct { GLenum t; uint32_t k; } k[] = { { GL_FLOAT, FGPU_TYPE_FLOAT }, { GL_UNSIGNED_BYTE, FGPU_TYPE_U8 }, { GL_BYTE, FGPU_TYPE_I8 }, { GL_UNSIGNED_SHORT, FGPU_TYPE_U16 },
        { GL_SHORT, FGPU_TYPE_I16 }, { GL_UNSIGNED_INT, FGPU_TYPE_U32 }, { GL_INT, FGPU_TYPE_I32 }, { GL_HALF_FLOAT, FGPU_TYPE_HALF }, { GL_DOUBLE, FGPU_TYPE_DOUBLE },
        { GL_INT_2_10_10_10_REV, FGPU_TYPE_I2_10_10_10 }, { GL_UNSIGNED_INT_2_10_10_10_REV, FGPU_TYPE_U2_10_10_10 } };
    uint32_t t = FGPU_TYPE_FLOAT;
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) if (k[i].t == a->type) t = k[i].k;
    return FGPU_STREAM_FORMAT(t, (uint32_t)a->size) | (a->normalized ? FGPU_STREAM_NORMALIZED : 0) | (a->bgra ? FGPU_STREAM_BGRA : 0);
}
static size_t element_bytes(const array_t* a) { return a->type == GL_INT_2_10_10_10_REV || a->type == GL_UNSIGNED_INT_2_10_10_10_REV ? 4 : (size_t)a->size * (size_t)gl_type_bytes(a->type); }

typedef struct {
    GLenum mode;
    uint32_t prim, first, count;
    const uint8_t* indices;     // the program's view
    buffer_t* ib;
    size_t ib_offset;
    uint32_t index_bytes;
    int64_t base;
    uint32_t lo, hi;            // indices used
    uint32_t instances, base_instance;
} draw_t;

static bool vertices(context_t* c, program_t* p, draw_t* d, uint32_t* index_buffer, uint32_t* index_offset) {
    const fgpu_shader_header_t* hd = (const fgpu_shader_header_t*)p->p.blob;
    const array_t* arrays = c->vao->a;
    int64_t lo = (int64_t)d->lo + d->base, hi = (int64_t)d->hi + d->base;       // vertices
    if (lo < 0) lo = 0;
    if (hi < lo) return false;
    // What goes through the stream. Interleaved arrays are copied together.
    struct { const uint8_t *from, *to; uint32_t at; } run[ATTRIBS];
    int runs = 0, run_of[ATTRIBS];
    size_t total = 0;
    bool streamed = false;
    for (int i = 0; i < ATTRIBS; i++) {
        const array_t* a = &arrays[i];
        run_of[i] = -1;
        if (!(hd->attrib_mask & (1u << i)) || !a->on) continue;
        size_t eb = element_bytes(a), stride = a->stride ? (size_t)a->stride : eb;
        uint64_t from = a->divisor ? d->base_instance : (uint64_t)lo, to = a->divisor ? d->base_instance + (d->instances - 1) / a->divisor : (uint64_t)hi;
        const uint8_t *s, *e;
        if (a->buffer) {
            buffer_t* b = a->buffer;
            size_t off = (size_t)(uintptr_t)a->ptr, x = off + from * stride, y = off + to * stride + eb;
            if (y > b->size) y = b->size;
            if (x >= y) { s = e = b->data; }
            else {
                if (settled(c, b, y - x)) { b->gpu_serial = c->serial; continue; }
                s = b->data + x;
                e = b->data + y;
            }
        } else {
            if (!a->ptr) { gl_fail(c, GL_INVALID_OPERATION, "vertex array %d has no data", i); return false; }
            s = a->ptr + from * stride;
            e = a->ptr + to * stride + eb;
        }
        if (!a->divisor) streamed = true;
        int r = 0;
        for (; r < runs; r++) {     // next to or inside of one that is there, with the same stride
            if (s >= run[r].from - stride && s <= run[r].to && e <= run[r].to + stride && e >= run[r].from && a->buffer == arrays[run[r].at].buffer && a->divisor == arrays[run[r].at].divisor && a->stride == arrays[run[r].at].stride) break;
        }
        if (r == runs) { run[runs].from = s; run[runs].to = e; run[runs++].at = (uint32_t)i; }
        else { if (s < run[r].from) run[r].from = s; if (e > run[r].to) run[r].to = e; }
        run_of[i] = r;
    }
    for (int r = 0; r < runs; r++) total += (size_t)(run[r].to - run[r].from) + 16;
    *index_buffer = 0;
    bool stream_index = false;
    size_t ibytes = (size_t)d->count * d->index_bytes;
    if (d->indices) {
        if (d->ib && settled(c, d->ib, ibytes)) { *index_buffer = d->ib->gpu; *index_offset = (uint32_t)d->ib_offset; d->ib->gpu_serial = c->serial; }
        else { stream_index = true; total += ibytes + 16; }
    }
    if (total && !stream_room(c, total)) return false;
    for (int r = 0; r < runs; r++) run[r].at = stream(c, run[r].from, (size_t)(run[r].to - run[r].from));
    if (*index_buffer) d->ib->gpu_serial = c->serial;
    if (stream_index) { *index_offset = stream(c, d->indices, ibytes); *index_buffer = c->stream.gpu; }

    int64_t shift = streamed ? lo : 0;      // the stream holds vertices from `lo` on
    fgpu_stream_t out[ATTRIBS];
    memset(out, 0, sizeof(out));
    uint32_t n = 0;
    for (int i = 0; i < ATTRIBS; i++) {
        if (!(hd->attrib_mask & (1u << i))) continue;
        const array_t* a = &arrays[i];
        fgpu_stream_t* s = &out[n++];
        s->location = (uint32_t)i;
        if (!a->on) { s->format = FGPU_STREAM_FORMAT(FGPU_TYPE_CONSTANT, 4); memcpy(s->value, c->attrib[i], 16); continue; }
        size_t stride = a->stride ? (size_t)a->stride : element_bytes(a);
        s->format = stream_type(a);
        s->stride = (uint32_t)stride;
        s->divisor = a->divisor;
        if (run_of[i] < 0) {
            s->buffer = a->buffer->gpu;
            a->buffer->gpu_serial = c->serial;     // stream_room() may have begun a new command buffer
            s->offset = (uint32_t)((size_t)(uintptr_t)a->ptr + (a->divisor ? 0 : (size_t)shift * stride));
        } else {
            uint64_t from = a->divisor ? d->base_instance : (uint64_t)lo;
            const uint8_t* q = (a->buffer ? a->buffer->data + (uintptr_t)a->ptr : a->ptr) + from * stride;
            s->buffer = c->stream.gpu;
            s->offset = run[run_of[i]].at + (uint32_t)(q - run[run_of[i]].from);
            if (a->divisor) s->offset -= (uint32_t)(d->base_instance * stride);
        }
    }
    d->base -= shift;
    if (!c->sent.streams || c->sent.stream_count != n || memcmp(c->sent.st, out, n * sizeof(out[0]))) {
        uint32_t* q = emit(c, FGPU_OP_SET_STREAMS, 1 + n * (uint32_t)(sizeof(out[0]) / 4));
        q[0] = n;
        memcpy(q + 1, out, n * sizeof(out[0]));
        memcpy(c->sent.st, out, n * sizeof(out[0]));
        c->sent.stream_count = n;
        c->sent.streams = true;
    }
    return true;
}

static uint32_t index_at(const uint8_t* p, uint32_t bytes, size_t i) {
    if (bytes == 1) return p[i];
    if (bytes == 2) { uint16_t v; memcpy(&v, p + 2 * i, 2); return v; }
    uint32_t v;
    memcpy(&v, p + 4 * i, 4);
    return v;
}
#define RANGE(T) do { const T* x = (const T*)(const void*)p; for (uint32_t i = 0; i < n; i++) { uint32_t v = x[i]; if (v < lo) lo = v; if (v > hi) hi = v; } } while (0)
static void index_range(const uint8_t* p, uint32_t bytes, uint32_t n, uint32_t* l, uint32_t* h) {
    uint32_t lo = ~0u, hi = 0;
    if (bytes == 1) RANGE(uint8_t);
    else if (bytes == 2) RANGE(uint16_t);
    else RANGE(uint32_t);
    *l = lo;
    *h = hi;
}

static void draw_one(context_t* c, draw_t* d) {
    texture_t *ct, *dt;
    bool bottom;
    if (!d->count || !d->instances) return;
    bool triangles = d->mode >= GL_TRIANGLES;
    if (c->on.rasterizer_discard || (triangles && c->on.cull && c->cull_face == GL_FRONT_AND_BACK)) return;
    if (d->indices) index_range(d->indices, d->index_bytes, d->count, &d->lo, &d->hi);
    else { d->lo = d->first; d->hi = d->first + d->count - 1; }

    program_t* p = c->program ? c->program : gl_fixed_program(c, d->mode == GL_POINTS);
    if (!p || !p->linked) return;
    if (p->any_builtin) gl_builtins(c, p);
    if (p->p.block_count) gl_program_blocks(c, p);
    for (int pass = 0; pass < 2; pass++)       // the second finds those that had to go for the others
        for (int s = 0; s < p->p.samplers && s < (int)FGPU_TEXTURE_UNITS; s++) gl_resident(c, c->tex[p->units[s]]);
    room(c, DRAW_WORDS);
    uint32_t ib = 0, ioff = 0;
    if (!vertices(c, p, d, &ib, &ioff)) return;     // may submit, so it comes first
    if (!bind_target(c, &ct, &dt, &bottom)) return;
    raster_state(c, ct, dt, bottom, triangles);
    constants(c, p);
    textures(c, p);
    fgpu_primitives_t k = { d->prim, 0, d->count, ib, ioff, d->indices ? d->index_bytes : 0, 0, d->instances, d->base_instance };
    if (d->indices) k.base_vertex = (int32_t)d->base;
    else k.first = (uint32_t)((int64_t)d->first + d->base);
    memcpy(emit(c, FGPU_OP_DRAW_PRIMITIVES, sizeof(k) / 4), &k, sizeof(k));
}

void gl_draw(context_t* c, GLenum mode, GLint first, GLsizei count, GLenum itype, const void* indices, GLint base, GLsizei instances, GLuint base_instance) {
    static const uint32_t prims[] = { FGPU_PRIM_POINTS, FGPU_PRIM_LINES, FGPU_PRIM_LINE_LOOP, FGPU_PRIM_LINE_STRIP, FGPU_PRIM_TRIANGLES, FGPU_PRIM_TRIANGLE_STRIP,
                                      FGPU_PRIM_TRIANGLE_FAN, FGPU_PRIM_QUADS, FGPU_PRIM_QUAD_STRIP, FGPU_PRIM_TRIANGLE_FAN };
    if (c->begin) ERR(GL_INVALID_OPERATION, "a draw between glBegin and glEnd");
    if (mode > GL_POLYGON) ERR(GL_INVALID_ENUM, "primitive 0x%x", mode);
    if (first < 0 || count < 0 || instances < 0) ERR(GL_INVALID_VALUE, "a negative count");
    if (!count || !instances) return;
    draw_t d = { .mode = mode, .prim = prims[mode], .first = (uint32_t)first, .count = (uint32_t)count, .base = base, .instances = (uint32_t)instances, .base_instance = base_instance };
    if (itype) {
        d.index_bytes = itype == GL_UNSIGNED_BYTE ? 1 : itype == GL_UNSIGNED_SHORT ? 2 : itype == GL_UNSIGNED_INT ? 4 : 0;
        if (!d.index_bytes) ERR(GL_INVALID_ENUM, "index type 0x%x", itype);
        d.ib = c->vao->elements;
        d.ib_offset = (size_t)(uintptr_t)indices;
        if (d.ib) {
            if (d.ib_offset + (size_t)count * d.index_bytes > d.ib->size) ERR(GL_INVALID_OPERATION, "indices outside of their buffer");
            d.indices = d.ib->data + d.ib_offset;
            if (d.ib_offset % d.index_bytes) d.ib = NULL;       // the kernel wants them aligned
        } else d.indices = indices;
        if (!d.indices) ERR(GL_INVALID_OPERATION, "no indices");
        if (c->on.restart) {
            uint32_t from = 0;
            for (uint32_t i = 0; i <= (uint32_t)count; i++) {
                if (i < (uint32_t)count && index_at(d.indices, d.index_bytes, i) != c->restart_index) continue;
                draw_t part = d;
                part.indices += (size_t)from * d.index_bytes;
                part.ib_offset += (size_t)from * d.index_bytes;
                part.count = i - from;
                draw_one(c, &part);
                from = i + 1;
            }
            return;
        }
    }
    draw_one(c, &d);
}

/* ---- the calls ---- */

void glDrawArrays(GLenum m, GLint first, GLsizei n) { CTX; gl_draw(c, m, first, n, 0, NULL, 0, 1, 0); }
void glDrawArraysInstanced(GLenum m, GLint first, GLsizei n, GLsizei inst) { CTX; gl_draw(c, m, first, n, 0, NULL, 0, inst, 0); }
void glDrawElements(GLenum m, GLsizei n, GLenum t, const void* i) { CTX; gl_draw(c, m, 0, n, t ? t : ~0u, i, 0, 1, 0); }
void glDrawRangeElements(GLenum m, GLuint s, GLuint e, GLsizei n, GLenum t, const void* i) { (void)s; (void)e; glDrawElements(m, n, t, i); }
void glDrawElementsInstanced(GLenum m, GLsizei n, GLenum t, const void* i, GLsizei inst) { CTX; gl_draw(c, m, 0, n, t ? t : ~0u, i, 0, inst, 0); }
void glDrawElementsBaseVertex(GLenum m, GLsizei n, GLenum t, const void* i, GLint base) { CTX; gl_draw(c, m, 0, n, t ? t : ~0u, i, base, 1, 0); }
void glDrawRangeElementsBaseVertex(GLenum m, GLuint s, GLuint e, GLsizei n, GLenum t, const void* i, GLint base) { (void)s; (void)e; glDrawElementsBaseVertex(m, n, t, i, base); }
void glDrawElementsInstancedBaseVertex(GLenum m, GLsizei n, GLenum t, const void* i, GLsizei inst, GLint base) { CTX; gl_draw(c, m, 0, n, t ? t : ~0u, i, base, inst, 0); }
void glMultiDrawArrays(GLenum m, const GLint* first, const GLsizei* n, GLsizei k) { for (int i = 0; i < k; i++) if (n[i]) glDrawArrays(m, first[i], n[i]); }
void glMultiDrawElements(GLenum m, const GLsizei* n, GLenum t, const void* const* i, GLsizei k) { for (int j = 0; j < k; j++) if (n[j]) glDrawElements(m, n[j], t, i[j]); }
void glMultiDrawElementsBaseVertex(GLenum m, const GLsizei* n, GLenum t, const void* const* i, GLsizei k, const GLint* base) { for (int j = 0; j < k; j++) if (n[j]) glDrawElementsBaseVertex(m, n[j], t, i[j], base[j]); }
