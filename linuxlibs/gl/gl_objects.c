// libGL: buffers, vertex arrays, textures, samplers, renderbuffers, framebuffers, reading pixels.
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "gl_int.h"

#define ERR(code, ...) do { gl_fail(c, code, __VA_ARGS__); return; } while (0)
#define ERR0(code, ...) do { gl_fail(c, code, __VA_ARGS__); return 0; } while (0)

/* ---- buffers ---- */

buffer_t** gl_buffer_binding(context_t* c, GLenum target) {
    switch (target) {
        case GL_ARRAY_BUFFER: return &c->array_buffer;
        case GL_ELEMENT_ARRAY_BUFFER: return &c->vao->elements;
        case GL_PIXEL_PACK_BUFFER: return &c->pack_buffer;
        case GL_PIXEL_UNPACK_BUFFER: return &c->unpack_buffer;
        case GL_COPY_READ_BUFFER: return &c->copy_read;
        case GL_COPY_WRITE_BUFFER: return &c->copy_write;
        case GL_UNIFORM_BUFFER: return &c->uniform_buffer;
        case GL_TEXTURE_BUFFER: case GL_TRANSFORM_FEEDBACK_BUFFER: return &c->other_buffer;
        default: gl_fail(c, GL_INVALID_ENUM, "buffer target 0x%x", target); return NULL;
    }
}

static buffer_t* bound(context_t* c, GLenum target) {
    buffer_t** b = gl_buffer_binding(c, target);
    if (b && !*b) gl_fail(c, GL_INVALID_OPERATION, "no buffer bound");
    return b ? *b : NULL;
}

void glGenBuffers(GLsizei n, GLuint* names) {
    CTX;
    for (int i = 0; i < n; i++) {
        buffer_t* b = calloc(1, sizeof(*b));
        if (!b) ERR(GL_OUT_OF_MEMORY, "glGenBuffers");
        b->name = names[i] = table_new(&c->shared->buffers);
        b->usage = GL_STATIC_DRAW;
        table_set(&c->shared->buffers, b->name, b);
    }
}

static buffer_t* named_buffer(context_t* c, GLuint name) {
    if (!name) return NULL;
    buffer_t* b = table_get(&c->shared->buffers, name);
    if (b) return b;
    b = calloc(1, sizeof(*b));          // names the program made up are allowed
    if (!b) return NULL;
    b->name = name;
    b->usage = GL_STATIC_DRAW;
    table_set(&c->shared->buffers, name, b);
    return b;
}

void glBindBuffer(GLenum target, GLuint name) {
    CTX;
    buffer_t** b = gl_buffer_binding(c, target);
    if (b) *b = named_buffer(c, name);
}

GLboolean glIsBuffer(GLuint name) { CTX0; return table_get(&c->shared->buffers, name) != NULL; }

void glDeleteBuffers(GLsizei n, const GLuint* names) {
    CTX;
    for (int i = 0; i < n; i++) {
        buffer_t* b = names[i] ? table_get(&c->shared->buffers, names[i]) : NULL;
        if (!b) continue;
        buffer_t** all[] = { &c->array_buffer, &c->pack_buffer, &c->unpack_buffer, &c->copy_read, &c->copy_write, &c->uniform_buffer, &c->other_buffer };
        for (size_t k = 0; k < sizeof(all) / sizeof(all[0]); k++) if (*all[k] == b) *all[k] = NULL;
        for (int k = 0; k < 36; k++) if (c->uniform_bind[k].b == b) c->uniform_bind[k].b = NULL;
        for (GLuint k = 0; k <= c->vaos.cap; k++) {
            vao_t* v = k ? table_get(&c->vaos, k) : &c->vao0;
            if (!v) continue;
            if (v->elements == b) v->elements = NULL;
            for (int a = 0; a < ATTRIBS; a++) if (v->a[a].buffer == b) { v->a[a].buffer = NULL; v->a[a].on = false; }
        }
        for (GLuint k = 1; k < c->shared->programs.cap; k++) {
            program_t* p = k < c->shared->is_shader_cap && c->shared->is_shader[k] ? NULL : table_get(&c->shared->programs, k);
            if (p) for (int q = 0; q < 32; q++) if (p->block_seen[q].b == b) p->block_seen[q].b = NULL;
        }
        gl_trash(c, b->gpu);
        table_set(&c->shared->buffers, names[i], NULL);
        free(b->data);
        free(b);
    }
}

static void changed(buffer_t* b) {
    b->clean = false;
    b->quiet = 0;
    b->version++;
}

void glBufferData(GLenum target, GLsizeiptr size, const void* data, GLenum usage) {
    CTX;
    buffer_t* b = bound(c, target);
    if (!b) return;
    if (size < 0) ERR(GL_INVALID_VALUE, "glBufferData: size");
    if ((size_t)size != b->size || !b->data) {
        uint8_t* p = malloc(size ? (size_t)size : 1);
        if (!p) ERR(GL_OUT_OF_MEMORY, "glBufferData: %ld bytes", (long)size);
        free(b->data);
        b->data = p;
        b->size = (size_t)size;
    }
    if (data) memcpy(b->data, data, (size_t)size);
    b->usage = usage;
    b->mapped = false;
    changed(b);
}

void glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void* data) {
    CTX;
    buffer_t* b = bound(c, target);
    if (!b) return;
    if (offset < 0 || size < 0 || (size_t)offset + (size_t)size > b->size) ERR(GL_INVALID_VALUE, "glBufferSubData: range");
    if (!size) return;
    memcpy(b->data + offset, data, (size_t)size);
    changed(b);
}

void glGetBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, void* data) {
    CTX;
    buffer_t* b = bound(c, target);
    if (!b) return;
    if (offset < 0 || size < 0 || (size_t)offset + (size_t)size > b->size) ERR(GL_INVALID_VALUE, "glGetBufferSubData: range");
    memcpy(data, b->data + offset, (size_t)size);
}

void glCopyBufferSubData(GLenum from, GLenum to, GLintptr a, GLintptr z, GLsizeiptr size) {
    CTX;
    buffer_t *s = bound(c, from), *d = bound(c, to);
    if (!s || !d) return;
    if (a < 0 || z < 0 || size < 0 || (size_t)(a + size) > s->size || (size_t)(z + size) > d->size) ERR(GL_INVALID_VALUE, "glCopyBufferSubData: range");
    memmove(d->data + z, s->data + a, (size_t)size);
    changed(d);
}

void* glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) {
    CTX0;
    buffer_t* b = bound(c, target);
    if (!b) return NULL;
    if (b->mapped) ERR0(GL_INVALID_OPERATION, "the buffer is mapped already");
    if (offset < 0 || length < 0 || (size_t)offset + (size_t)length > b->size) ERR0(GL_INVALID_VALUE, "glMapBufferRange: range");
    b->mapped = true;
    b->map_offset = (size_t)offset;
    b->map_length = (size_t)length;
    b->map_access = access;
    return b->data + offset;
}

void* glMapBuffer(GLenum target, GLenum access) {
    CTX0;
    buffer_t* b = bound(c, target);
    if (!b) return NULL;
    GLbitfield a = access == GL_READ_ONLY ? GL_MAP_READ_BIT : access == GL_WRITE_ONLY ? GL_MAP_WRITE_BIT : GL_MAP_READ_BIT | GL_MAP_WRITE_BIT;
    return glMapBufferRange(target, 0, (GLsizeiptr)b->size, a);
}

void glFlushMappedBufferRange(GLenum target, GLintptr offset, GLsizeiptr length) {
    (void)offset; (void)length;
    CTX;
    buffer_t* b = bound(c, target);
    if (b) changed(b);
}

GLboolean glUnmapBuffer(GLenum target) {
    CTX0;
    buffer_t* b = bound(c, target);
    if (!b) return GL_FALSE;
    if (!b->mapped) ERR0(GL_INVALID_OPERATION, "the buffer is not mapped");
    b->mapped = false;
    if (b->map_access & GL_MAP_WRITE_BIT) changed(b);
    return GL_TRUE;
}

void glGetBufferParameteriv(GLenum target, GLenum what, GLint* out) {
    CTX;
    buffer_t* b = bound(c, target);
    if (!b) return;
    switch (what) {
        case GL_BUFFER_SIZE: *out = (GLint)b->size; break;
        case GL_BUFFER_USAGE: *out = (GLint)b->usage; break;
        case GL_BUFFER_MAPPED: *out = b->mapped; break;
        case GL_BUFFER_ACCESS: *out = !b->mapped || (b->map_access & 3) == 3 ? GL_READ_WRITE : (b->map_access & 1) ? GL_READ_ONLY : GL_WRITE_ONLY; break;
        case GL_BUFFER_ACCESS_FLAGS: *out = b->mapped ? (GLint)b->map_access : 0; break;
        case GL_BUFFER_MAP_OFFSET: *out = (GLint)b->map_offset; break;
        case GL_BUFFER_MAP_LENGTH: *out = b->mapped ? (GLint)b->map_length : 0; break;
        default: ERR(GL_INVALID_ENUM, "glGetBufferParameteriv 0x%x", what);
    }
}
void glGetBufferParameteri64v(GLenum target, GLenum what, GLint64* out) { GLint v = 0; glGetBufferParameteriv(target, what, &v); *out = v; }
void glGetBufferPointerv(GLenum target, GLenum what, void** out) {
    (void)what;
    CTX;
    buffer_t* b = bound(c, target);
    *out = b && b->mapped ? b->data + b->map_offset : NULL;
}

void glBindBufferRange(GLenum target, GLuint index, GLuint name, GLintptr offset, GLsizeiptr size) {
    CTX;
    buffer_t** b = gl_buffer_binding(c, target);
    if (!b) return;
    *b = named_buffer(c, name);
    if (target != GL_UNIFORM_BUFFER) return;
    if (index >= 36) ERR(GL_INVALID_VALUE, "glBindBufferRange: index");
    c->uniform_bind[index].b = *b;
    c->uniform_bind[index].offset = (size_t)offset;
    c->uniform_bind[index].size = (size_t)size;
}
void glBindBufferBase(GLenum target, GLuint index, GLuint name) { glBindBufferRange(target, index, name, 0, 0); }

/* ---- vertex arrays ---- */

void glGenVertexArrays(GLsizei n, GLuint* names) {
    CTX;
    for (int i = 0; i < n; i++) {
        vao_t* v = calloc(1, sizeof(*v));
        if (!v) ERR(GL_OUT_OF_MEMORY, "glGenVertexArrays");
        v->name = names[i] = table_new(&c->vaos);
        for (int a = 0; a < ATTRIBS; a++) { v->a[a].size = 4; v->a[a].type = GL_FLOAT; }
        table_set(&c->vaos, v->name, v);
    }
}
void glBindVertexArray(GLuint name) {
    CTX;
    vao_t* v = name ? table_get(&c->vaos, name) : &c->vao0;
    if (!v) ERR(GL_INVALID_OPERATION, "glBindVertexArray: %u", name);
    c->vao = v;
}
void glDeleteVertexArrays(GLsizei n, const GLuint* names) {
    CTX;
    for (int i = 0; i < n; i++) {
        vao_t* v = names[i] ? table_get(&c->vaos, names[i]) : NULL;
        if (!v) continue;
        if (c->vao == v) c->vao = &c->vao0;
        table_set(&c->vaos, names[i], NULL);
        free(v);
    }
}
GLboolean glIsVertexArray(GLuint name) { CTX0; return name && table_get(&c->vaos, name); }

int gl_type_bytes(GLenum t) {
    switch (t) {
        case GL_BYTE: case GL_UNSIGNED_BYTE: return 1;
        case GL_SHORT: case GL_UNSIGNED_SHORT: case GL_HALF_FLOAT: return 2;
        case GL_INT: case GL_UNSIGNED_INT: case GL_FLOAT: case GL_INT_2_10_10_10_REV: case GL_UNSIGNED_INT_2_10_10_10_REV: return 4;
        case GL_DOUBLE: return 8;
        default: return 0;
    }
}

static void array(GLuint i, GLint size, GLenum type, GLboolean norm, bool integer, GLsizei stride, const void* ptr) {
    CTX;
    if (i >= ATTRIBS || stride < 0) ERR(GL_INVALID_VALUE, "vertex array %u, stride %d", i, stride);
    bool bgra = size == GL_BGRA;
    if (!bgra && (size < 1 || size > 4)) ERR(GL_INVALID_VALUE, "vertex array size %d", size);
    if (!gl_type_bytes(type)) ERR(GL_INVALID_ENUM, "vertex array type 0x%x", type);
    array_t* a = &c->vao->a[i];
    a->size = bgra ? 4 : size;
    a->bgra = bgra;
    a->type = type;
    a->normalized = norm;
    a->integer = integer;
    a->stride = stride;
    a->ptr = ptr;
    a->buffer = c->array_buffer;
}
void glVertexAttribPointer(GLuint i, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void* p) { array(i, size, type, norm, false, stride, p); }
void glVertexAttribIPointer(GLuint i, GLint size, GLenum type, GLsizei stride, const void* p) { array(i, size, type, GL_FALSE, true, stride, p); }

static void array_on(GLuint i, bool on) {
    CTX;
    if (i >= ATTRIBS) ERR(GL_INVALID_VALUE, "vertex array %u", i);
    c->vao->a[i].on = on;
}
void glEnableVertexAttribArray(GLuint i) { array_on(i, true); }
void glDisableVertexAttribArray(GLuint i) { array_on(i, false); }
void glVertexAttribDivisor(GLuint i, GLuint d) { CTX; if (i < ATTRIBS) c->vao->a[i].divisor = d; }

// The arrays of the fixed pipeline are attributes too (glsl_gen.c, fixed_location).
void glVertexPointer(GLint size, GLenum type, GLsizei stride, const void* p) { array(0, size, type, 0, false, stride, p); }
void glNormalPointer(GLenum type, GLsizei stride, const void* p) { array(2, 3, type, 1, false, stride, p); }
void glColorPointer(GLint size, GLenum type, GLsizei stride, const void* p) { array(3, size, type, 1, false, stride, p); }
void glSecondaryColorPointer(GLint size, GLenum type, GLsizei stride, const void* p) { array(4, size, type, 1, false, stride, p); }
void glFogCoordPointer(GLenum type, GLsizei stride, const void* p) { array(5, 1, type, 0, false, stride, p); }
void glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const void* p) { CTX; array(8 + (GLuint)c->client_active, size, type, 0, false, stride, p); }

static void client_state(GLenum what, bool on) {
    CTX;
    switch (what) {
        case GL_VERTEX_ARRAY: array_on(0, on); break;
        case GL_NORMAL_ARRAY: array_on(2, on); break;
        case GL_COLOR_ARRAY: array_on(3, on); break;
        case GL_SECONDARY_COLOR_ARRAY: array_on(4, on); break;
        case GL_FOG_COORD_ARRAY: array_on(5, on); break;
        case GL_TEXTURE_COORD_ARRAY: array_on(8 + (GLuint)c->client_active, on); break;
        case GL_INDEX_ARRAY: case GL_EDGE_FLAG_ARRAY: break;
        case GL_PRIMITIVE_RESTART_NV: c->on.restart = on; break;
        default: ERR(GL_INVALID_ENUM, "client state 0x%x", what);
    }
}
void glEnableClientState(GLenum what) { client_state(what, true); }
void glDisableClientState(GLenum what) { client_state(what, false); }
void glClientActiveTexture(GLenum t) { CTX; if (t - GL_TEXTURE0 < FF_UNITS) c->client_active = (int)(t - GL_TEXTURE0); else ERR(GL_INVALID_ENUM, "glClientActiveTexture"); }

void glInterleavedArrays(GLenum format, GLsizei stride, const void* p) {
    static const struct { GLenum f; int t, c, n, v; GLenum ct; int size; } k[] = {     // components, in floats
        { GL_V2F, 0, 0, 0, 2, 0, 8 }, { GL_V3F, 0, 0, 0, 3, 0, 12 }, { GL_C4UB_V2F, 0, 4, 0, 2, GL_UNSIGNED_BYTE, 12 },
        { GL_C4UB_V3F, 0, 4, 0, 3, GL_UNSIGNED_BYTE, 16 }, { GL_C3F_V3F, 0, 3, 0, 3, GL_FLOAT, 24 }, { GL_N3F_V3F, 0, 0, 3, 3, 0, 24 },
        { GL_C4F_N3F_V3F, 0, 4, 3, 3, GL_FLOAT, 40 }, { GL_T2F_V3F, 2, 0, 0, 3, 0, 20 }, { GL_T4F_V4F, 4, 0, 0, 4, 0, 32 },
        { GL_T2F_C4UB_V3F, 2, 4, 0, 3, GL_UNSIGNED_BYTE, 24 }, { GL_T2F_C3F_V3F, 2, 3, 0, 3, GL_FLOAT, 32 },
        { GL_T2F_N3F_V3F, 2, 0, 3, 3, 0, 32 }, { GL_T2F_C4F_N3F_V3F, 2, 4, 3, 3, GL_FLOAT, 48 }, { GL_T4F_C4F_N3F_V4F, 4, 4, 3, 4, GL_FLOAT, 60 } };
    CTX;
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        if (k[i].f != format) continue;
        const uint8_t* q = p;
        int s = stride ? stride : k[i].size;
        client_state(GL_TEXTURE_COORD_ARRAY, k[i].t); client_state(GL_COLOR_ARRAY, k[i].c);
        client_state(GL_NORMAL_ARRAY, k[i].n); client_state(GL_VERTEX_ARRAY, true);
        if (k[i].t) { glTexCoordPointer(k[i].t, GL_FLOAT, s, q); q += k[i].t * 4; }
        if (k[i].c) { glColorPointer(k[i].c, k[i].ct, s, q); q += k[i].ct == GL_FLOAT ? k[i].c * 4 : 4; }
        if (k[i].n) { glNormalPointer(GL_FLOAT, s, q); q += 12; }
        glVertexPointer(k[i].v, GL_FLOAT, s, q);
        return;
    }
    ERR(GL_INVALID_ENUM, "glInterleavedArrays 0x%x", format);
}

void glGetVertexAttribiv(GLuint i, GLenum what, GLint* out) {
    CTX;
    if (i >= ATTRIBS) ERR(GL_INVALID_VALUE, "glGetVertexAttrib %u", i);
    const array_t* a = &c->vao->a[i];
    switch (what) {
        case GL_VERTEX_ATTRIB_ARRAY_ENABLED: *out = a->on; break;
        case GL_VERTEX_ATTRIB_ARRAY_SIZE: *out = a->bgra ? GL_BGRA : a->size; break;
        case GL_VERTEX_ATTRIB_ARRAY_STRIDE: *out = a->stride; break;
        case GL_VERTEX_ATTRIB_ARRAY_TYPE: *out = (GLint)a->type; break;
        case GL_VERTEX_ATTRIB_ARRAY_NORMALIZED: *out = a->normalized; break;
        case GL_VERTEX_ATTRIB_ARRAY_INTEGER: *out = a->integer; break;
        case GL_VERTEX_ATTRIB_ARRAY_DIVISOR: *out = (GLint)a->divisor; break;
        case GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING: *out = a->buffer ? (GLint)a->buffer->name : 0; break;
        case GL_CURRENT_VERTEX_ATTRIB: for (int k = 0; k < 4; k++) out[k] = (GLint)c->attrib[i][k]; break;
        default: ERR(GL_INVALID_ENUM, "glGetVertexAttrib 0x%x", what);
    }
}
void glGetVertexAttribfv(GLuint i, GLenum what, GLfloat* out) {
    CTX;
    if (what == GL_CURRENT_VERTEX_ATTRIB && i < ATTRIBS) { memcpy(out, c->attrib[i], 16); return; }
    GLint v = 0;
    glGetVertexAttribiv(i, what, &v);
    *out = (GLfloat)v;
}
void glGetVertexAttribPointerv(GLuint i, GLenum what, void** out) { (void)what; CTX; *out = i < ATTRIBS ? (void*)c->vao->a[i].ptr : NULL; }

/* ---- pixels ---- */

enum { BASE_RGBA = 0, BASE_RGB, BASE_ALPHA, BASE_LUM, BASE_LUM_ALPHA, BASE_INTENSITY, BASE_RED, BASE_RG, BASE_DEPTH, BASE_DEPTH_STENCIL };

static int base_format(GLenum f) {
    switch (f) {
        case GL_ALPHA: case GL_ALPHA4: case GL_ALPHA8: case GL_ALPHA12: case GL_ALPHA16: case GL_ALPHA32F_ARB: case GL_ALPHA16F_ARB: case GL_COMPRESSED_ALPHA: return BASE_ALPHA;
        case 1: case GL_LUMINANCE: case GL_LUMINANCE4: case GL_LUMINANCE8: case GL_LUMINANCE12: case GL_LUMINANCE16: case GL_LUMINANCE32F_ARB: case GL_LUMINANCE16F_ARB:
        case GL_COMPRESSED_LUMINANCE: case GL_SLUMINANCE: case GL_SLUMINANCE8: return BASE_LUM;
        case 2: case GL_LUMINANCE_ALPHA: case GL_LUMINANCE4_ALPHA4: case GL_LUMINANCE6_ALPHA2: case GL_LUMINANCE8_ALPHA8: case GL_LUMINANCE12_ALPHA4:
        case GL_LUMINANCE12_ALPHA12: case GL_LUMINANCE16_ALPHA16: case GL_LUMINANCE_ALPHA32F_ARB: case GL_LUMINANCE_ALPHA16F_ARB:
        case GL_COMPRESSED_LUMINANCE_ALPHA: case GL_SLUMINANCE_ALPHA: case GL_SLUMINANCE8_ALPHA8: return BASE_LUM_ALPHA;
        case GL_INTENSITY: case GL_INTENSITY4: case GL_INTENSITY8: case GL_INTENSITY12: case GL_INTENSITY16: case GL_INTENSITY32F_ARB: case GL_INTENSITY16F_ARB:
        case GL_COMPRESSED_INTENSITY: return BASE_INTENSITY;
        case GL_RED: case GL_R8: case GL_R16: case GL_R16F: case GL_R32F: case GL_R8_SNORM: case GL_R16_SNORM: case GL_COMPRESSED_RED: case GL_R8UI: case GL_R8I:
        case GL_R16UI: case GL_R16I: case GL_R32UI: case GL_R32I: return BASE_RED;
        case GL_RG: case GL_RG8: case GL_RG16: case GL_RG16F: case GL_RG32F: case GL_RG8_SNORM: case GL_RG16_SNORM: case GL_COMPRESSED_RG: case GL_RG8UI: case GL_RG8I:
        case GL_RG16UI: case GL_RG16I: case GL_RG32UI: case GL_RG32I: return BASE_RG;
        case 3: case GL_RGB: case GL_BGR: case GL_R3_G3_B2: case GL_RGB4: case GL_RGB5: case GL_RGB8: case GL_RGB10: case GL_RGB12: case GL_RGB16: case GL_RGB16F: case GL_RGB32F:
        case GL_R11F_G11F_B10F: case GL_RGB9_E5: case GL_SRGB: case GL_SRGB8: case GL_COMPRESSED_RGB: case GL_COMPRESSED_SRGB: case GL_RGB8_SNORM: case GL_RGB16_SNORM:
        case GL_RGB565: case GL_COMPRESSED_RGB_S3TC_DXT1_EXT: case GL_RGB8UI: case GL_RGB8I: return BASE_RGB;
        case GL_DEPTH_COMPONENT: case GL_DEPTH_COMPONENT16: case GL_DEPTH_COMPONENT24: case GL_DEPTH_COMPONENT32: case GL_DEPTH_COMPONENT32F: return BASE_DEPTH;
        case GL_DEPTH_STENCIL: case GL_DEPTH24_STENCIL8: case GL_DEPTH32F_STENCIL8:
        case GL_STENCIL_INDEX: case GL_STENCIL_INDEX1: case GL_STENCIL_INDEX4: case GL_STENCIL_INDEX8: case GL_STENCIL_INDEX16: return BASE_DEPTH_STENCIL;
        default: return BASE_RGBA;
    }
}

typedef struct { int n; int8_t at[4]; } order_t;        // component k of a pixel is r, g, b or a; -2: all of rgb
static bool format_order(GLenum f, order_t* o) {
    switch (f) {
        case GL_RGBA: case GL_RGBA_INTEGER: *o = (order_t){ 4, { 0, 1, 2, 3 } }; break;
        case GL_BGRA: case GL_BGRA_INTEGER: *o = (order_t){ 4, { 2, 1, 0, 3 } }; break;
        case GL_RGB: case GL_RGB_INTEGER: *o = (order_t){ 3, { 0, 1, 2, 0 } }; break;
        case GL_BGR: case GL_BGR_INTEGER: *o = (order_t){ 3, { 2, 1, 0, 0 } }; break;
        case GL_RG: case GL_RG_INTEGER: *o = (order_t){ 2, { 0, 1, 0, 0 } }; break;
        case GL_RED: case GL_RED_INTEGER: *o = (order_t){ 1, { 0, 0, 0, 0 } }; break;
        case GL_GREEN: *o = (order_t){ 1, { 1, 0, 0, 0 } }; break;
        case GL_BLUE: *o = (order_t){ 1, { 2, 0, 0, 0 } }; break;
        case GL_ALPHA: *o = (order_t){ 1, { 3, 0, 0, 0 } }; break;
        case GL_LUMINANCE: *o = (order_t){ 1, { -2, 0, 0, 0 } }; break;
        case GL_LUMINANCE_ALPHA: *o = (order_t){ 2, { -2, 3, 0, 0 } }; break;
        case GL_DEPTH_COMPONENT: case GL_STENCIL_INDEX: case GL_DEPTH_STENCIL: *o = (order_t){ 1, { 0, 0, 0, 0 } }; break;
        default: return false;
    }
    return true;
}

// Packed types: bits of the components from the lowest up, in the order the format names them.
static bool packed(GLenum type, int bits[4], int* bytes, bool* rev) {
    static const struct { GLenum t; int8_t b[4]; int8_t bytes; bool rev; } k[] = {
        { GL_UNSIGNED_INT_8_8_8_8, { 8, 8, 8, 8 }, 4, false }, { GL_UNSIGNED_INT_8_8_8_8_REV, { 8, 8, 8, 8 }, 4, true },
        { GL_UNSIGNED_SHORT_5_6_5, { 5, 6, 5, 0 }, 2, false }, { GL_UNSIGNED_SHORT_5_6_5_REV, { 5, 6, 5, 0 }, 2, true },
        { GL_UNSIGNED_SHORT_4_4_4_4, { 4, 4, 4, 4 }, 2, false }, { GL_UNSIGNED_SHORT_4_4_4_4_REV, { 4, 4, 4, 4 }, 2, true },
        { GL_UNSIGNED_SHORT_5_5_5_1, { 5, 5, 5, 1 }, 2, false }, { GL_UNSIGNED_SHORT_1_5_5_5_REV, { 5, 5, 5, 1 }, 2, true },
        { GL_UNSIGNED_INT_10_10_10_2, { 10, 10, 10, 2 }, 4, false }, { GL_UNSIGNED_INT_2_10_10_10_REV, { 10, 10, 10, 2 }, 4, true },
        { GL_UNSIGNED_BYTE_3_3_2, { 3, 3, 2, 0 }, 1, false }, { GL_UNSIGNED_BYTE_2_3_3_REV, { 3, 3, 2, 0 }, 1, true } };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        if (k[i].t != type) continue;
        for (int j = 0; j < 4; j++) bits[j] = k[i].b[j];
        *bytes = k[i].bytes;
        *rev = k[i].rev;
        return true;
    }
    return false;
}

static float half(uint32_t h) {
    uint32_t e = (h >> 10) & 31, m = h & 1023;
    float f = e == 31 ? 65504.0f : e ? ldexpf((float)(m | 1024), (int)e - 25) : ldexpf((float)m, -24);
    return h & 0x8000 ? -f : f;
}

static int pixel_bytes(GLenum format, GLenum type) {
    order_t o;
    int bits[4], bytes;
    bool rev;
    if (!format_order(format, &o)) return 0;
    if (type == GL_UNSIGNED_INT_24_8) return 4;
    if (type == GL_FLOAT_32_UNSIGNED_INT_24_8_REV) return 8;
    if (packed(type, bits, &bytes, &rev)) return bytes;
    return o.n * gl_type_bytes(type);
}

static float component(const uint8_t* p, GLenum type, int i) {
    switch (type) {
        case GL_UNSIGNED_BYTE: return p[i] * (1.0f / 255.0f);
        case GL_BYTE: return (int8_t)p[i] * (1.0f / 127.0f);
        case GL_UNSIGNED_SHORT: { uint16_t v; memcpy(&v, p + 2 * i, 2); return v * (1.0f / 65535.0f); }
        case GL_SHORT: { int16_t v; memcpy(&v, p + 2 * i, 2); return v * (1.0f / 32767.0f); }
        case GL_UNSIGNED_INT: { uint32_t v; memcpy(&v, p + 4 * i, 4); return (float)(v / 4294967295.0); }
        case GL_INT: { int32_t v; memcpy(&v, p + 4 * i, 4); return (float)(v / 2147483647.0); }
        case GL_HALF_FLOAT: { uint16_t v; memcpy(&v, p + 2 * i, 2); return half(v); }
        case GL_FLOAT: { float v; memcpy(&v, p + 4 * i, 4); return v; }
        default: return 0.0f;
    }
}

static uint32_t to8(float f) { return f > 0.0f ? f < 1.0f ? (uint32_t)(f * 255.0f + 0.5f) : 255u : 0u; }

static uint32_t rebase(int base, uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    switch (base) {
        case BASE_RGB: a = 255; break;
        case BASE_ALPHA: r = g = b = 0; break;
        case BASE_LUM: g = b = r; a = 255; break;
        case BASE_LUM_ALPHA: g = b = r; break;
        case BASE_INTENSITY: g = b = a = r; break;
        case BASE_RED: g = b = 0; a = 255; break;
        case BASE_RG: b = 0; a = 255; break;
    }
    return a << 24 | r << 16 | g << 8 | b;
}

// One row of the program's pixels as ARGB8888.
static void unpack_row(const uint8_t* p, GLenum format, GLenum type, int base, uint32_t* out, int n) {
    if (type == GL_UNSIGNED_INT_8_8_8_8_REV) type = GL_UNSIGNED_BYTE;       // the same bytes on this CPU
    if (type == GL_UNSIGNED_BYTE && (format == GL_RGBA || format == GL_BGRA) && base <= BASE_RGB) {
        uint32_t set = base == BASE_RGB ? 0xFF000000u : 0;
        for (int i = 0; i < n; i++) {
            uint32_t v;
            memcpy(&v, p + 4 * i, 4);
            if (format == GL_RGBA) v = (v & 0xFF00FF00u) | ((v & 0xFF) << 16) | ((v >> 16) & 0xFF);
            out[i] = v | set;
        }
        return;
    }
    order_t o;
    int bits[4], bytes;
    bool rev;
    format_order(format, &o);
    if (packed(type, bits, &bytes, &rev)) {
        for (int i = 0; i < n; i++) {
            uint32_t v = 0;
            memcpy(&v, p + i * bytes, (size_t)bytes);
            uint32_t rgba[4] = { 0, 0, 0, 255 };
            int at = rev ? 0 : bytes * 8;
            for (int k = 0; k < 4 && bits[k]; k++) {
                if (!rev) at -= bits[k];
                uint32_t m = (1u << bits[k]) - 1, x = (v >> at) & m;
                if (rev) at += bits[k];
                if (k < o.n) rgba[o.at[k]] = (x * 255 + m / 2) / m;
            }
            out[i] = rebase(base, rgba[0], rgba[1], rgba[2], rgba[3]);
        }
        return;
    }
    int size = o.n * gl_type_bytes(type);
    for (int i = 0; i < n; i++, p += size) {
        uint32_t rgba[4] = { 0, 0, 0, 255 };
        for (int k = 0; k < o.n; k++) {
            uint32_t v = type == GL_UNSIGNED_BYTE ? p[k] : to8(component(p, type, k));
            if (o.at[k] == -2) rgba[0] = rgba[1] = rgba[2] = v;
            else rgba[o.at[k]] = v;
        }
        out[i] = rebase(base, rgba[0], rgba[1], rgba[2], rgba[3]);
    }
}

static void pack_row(const uint32_t* in, GLenum format, GLenum type, uint8_t* p, int n) {
    if (type == GL_UNSIGNED_INT_8_8_8_8_REV) type = GL_UNSIGNED_BYTE;
    order_t o;
    int bits[4], bytes;
    bool rev;
    format_order(format, &o);
    bool pk = packed(type, bits, &bytes, &rev);
    int size = pk ? bytes : o.n * gl_type_bytes(type);
    for (int i = 0; i < n; i++, p += size) {
        uint32_t rgba[4] = { (in[i] >> 16) & 255, (in[i] >> 8) & 255, in[i] & 255, in[i] >> 24 };
        if (pk) {
            uint32_t v = 0;
            int at = rev ? 0 : bytes * 8;
            for (int k = 0; k < 4 && bits[k]; k++) {
                if (!rev) at -= bits[k];
                uint32_t m = (1u << bits[k]) - 1, x = k < o.n ? (rgba[o.at[k]] * m + 127) / 255 : m;
                v |= x << at;
                if (rev) at += bits[k];
            }
            memcpy(p, &v, (size_t)bytes);
            continue;
        }
        for (int k = 0; k < o.n; k++) {
            uint32_t v = rgba[o.at[k] == -2 ? 0 : o.at[k]];
            if (o.at[k] == -2) { v = rgba[0] + rgba[1] + rgba[2]; if (v > 255) v = 255; }
            switch (type) {
                case GL_UNSIGNED_BYTE: p[k] = (uint8_t)v; break;
                case GL_BYTE: p[k] = (uint8_t)(v / 2); break;
                case GL_UNSIGNED_SHORT: { uint16_t x = (uint16_t)(v * 257); memcpy(p + 2 * k, &x, 2); break; }
                case GL_SHORT: { int16_t x = (int16_t)(v * 32767 / 255); memcpy(p + 2 * k, &x, 2); break; }
                case GL_UNSIGNED_INT: { uint32_t x = v * 0x01010101u; memcpy(p + 4 * k, &x, 4); break; }
                case GL_INT: { uint32_t x = (v * 0x01010101u) >> 1; memcpy(p + 4 * k, &x, 4); break; }
                case GL_FLOAT: { float x = (float)v / 255.0f; memcpy(p + 4 * k, &x, 4); break; }
                case GL_HALF_FLOAT: {
                    float x = (float)v / 255.0f;
                    int e = 0;
                    float m = frexpf(x, &e);
                    uint16_t h = x == 0.0f ? 0 : (uint16_t)(((e + 14) << 10) | ((uint32_t)(m * 2048.0f) & 1023));
                    memcpy(p + 2 * k, &h, 2);
                    break;
                }
            }
        }
    }
}

typedef struct { uint8_t* base; size_t pitch; int bytes; } layout_t;

// Where rows of w pixels are in the program's memory (or the bound pixel buffer).
static bool pixel_layout(context_t* c, bool pack, GLenum format, GLenum type, int w, int h, const void* ptr, layout_t* l) {
    l->bytes = pixel_bytes(format, type);
    if (!l->bytes) { gl_fail(c, GL_INVALID_ENUM, "pixel format 0x%x, type 0x%x", format, type); return false; }
    int align = pack ? c->pack.align : c->unpack.align, rl = pack ? c->pack.row_length : c->unpack.row_length;
    size_t row = (size_t)(rl ? rl : w) * (size_t)l->bytes;
    l->pitch = (row + (size_t)align - 1) & ~((size_t)align - 1);
    size_t skip = (size_t)(pack ? c->pack.skip_rows : c->unpack.skip_rows) * l->pitch + (size_t)(pack ? c->pack.skip_pixels : c->unpack.skip_pixels) * (size_t)l->bytes;
    buffer_t* b = pack ? c->pack_buffer : c->unpack_buffer;
    l->base = (uint8_t*)(uintptr_t)ptr;
    if (b) {
        size_t at = (size_t)(uintptr_t)ptr + skip, need = h ? l->pitch * (size_t)(h - 1) + (size_t)w * (size_t)l->bytes : 0;
        if (at + need > b->size) { gl_fail(c, GL_INVALID_OPERATION, "the pixel buffer is too small"); return false; }
        if (pack) changed(b);
        l->base = b->data + at;
    } else l->base += skip;
    return true;
}

/* ---- surfaces ---- */

void gl_texture_touch(context_t* c, texture_t* t) { if (t->serial == c->serial && c->words) gl_submit(c); }

void gl_surface_drop(context_t* c, texture_t* t) {
    if (!t->surface) return;
    gl_texture_touch(c, t);
    syscall_gpu_request_t r = { .op = SYS_GPU_DESTROY_SURFACE, .handle = t->surface };
    gl_gpu(&r);
    t->surface = 0;
}

static void rect_io(texture_t* t, int level, int x, int y, int w, int h, void* data, size_t pitch, bool write, bool stencil) {
    syscall_gpu_request_t r = { .op = write ? SYS_GPU_WRITE_RECT : SYS_GPU_READ_RECT, .handle = t->surface, .x = x, .y = y, .width = (uint32_t)w, .height = (uint32_t)h,
                                .offset = (uint64_t)level, .pitch = (uint32_t)pitch, .format = stencil ? FGPU_FORMAT_STENCIL8 : 0 };
    if (write) r.data = data; else r.out = data;
    if (gl_gpu(&r)) gl_note("%s of a %dx%d rectangle failed", write ? "writing" : "reading", w, h);
}

static void copy_cmd(context_t* c, texture_t* s, int sl, int sx, int sy, int w, int h, texture_t* d, int dl, int dx, int dy, bool flip) {
    if (!s->surface || !d->surface || w <= 0 || h <= 0) return;
    fgpu_copy_t k = { s->surface, (uint32_t)sl, sx, sy, (uint32_t)w, (uint32_t)h, d->surface, (uint32_t)dl, dx, dy, flip ? FGPU_COPY_FLIP : 0 };
    memcpy(gl_emit(c, FGPU_OP_COPY_RECT, sizeof(k) / 4), &k, sizeof(k));
    s->serial = d->serial = c->serial;
}

bool gl_surface_try(context_t* c, texture_t* t, int w, int h, bool mips) {
    syscall_gpu_request_t r = { .op = SYS_GPU_CREATE_SURFACE, .width = (uint32_t)w, .height = (uint32_t)h,
                                .format = t->depth ? FGPU_FORMAT_DEPTH32F : FGPU_FORMAT_XRGB8888 };
    mips = mips && !t->depth;
    r.flags = FGPU_SURFACE_SYSTEM_MEMORY | (mips ? FGPU_SURFACE_MIPMAPS : 0) | (t->depth ? (t->stencil ? FGPU_SURFACE_STENCIL : 0) : (t->alpha ? FGPU_SURFACE_ALPHA : 0));
    gl_surface_drop(c, t);
    if (gl_gpu(&r)) return false;
    t->surface = r.handle;
    t->w = w;
    t->h = h;
    t->mips = mips;
    return true;
}
void gl_surface_make(context_t* c, texture_t* t, int w, int h, bool mips) {
    if (!gl_surface_try(c, t, w, h, mips)) gl_fail(c, GL_OUT_OF_MEMORY, "no memory for a %dx%d image", w, h);
}
void gl_surface_write(texture_t* t, int level, int w, int h, const uint32_t* px) { rect_io(t, level, 0, 0, w, h, (void*)(uintptr_t)px, (size_t)w * 4, true, false); }

// Room for the smaller levels, keeping level 0.
static void add_mips(context_t* c, texture_t* t) {
    if (t->mips || t->depth || !t->surface || (t->w == 1 && t->h == 1)) return;
    texture_t old = *t;
    t->surface = 0;
    gl_surface_make(c, t, old.w, old.h, true);
    if (!t->surface) { *t = old; return; }
    copy_cmd(c, &old, 0, 0, 0, old.w, old.h, t, 0, 0, 0, false);
    gl_surface_drop(c, &old);
}

static void make_mipmaps(context_t* c, texture_t* t) {
    if (t->lazy) { gl_lazy_mipmaps(c, t); return; }
    if (!t->surface || t->depth) return;
    add_mips(c, t);
    if (!t->mips) return;
    *gl_emit(c, FGPU_OP_GENERATE_MIPMAPS, 1) = t->surface;
    t->serial = c->serial;
    for (t->levels = 1; (t->w | t->h) >> t->levels; t->levels++) {}
}

/* ---- textures ---- */

void gl_texture_defaults(texture_t* t, GLuint name, GLenum target) {
    memset(t, 0, sizeof(*t));
    t->name = name;
    t->target = target;
    t->min_filter = GL_NEAREST_MIPMAP_LINEAR;
    t->mag_filter = GL_LINEAR;
    t->wrap_s = t->wrap_t = t->wrap_r = GL_REPEAT;
    t->max_level = 1000;
    t->min_lod = -1000.0f;
    t->max_lod = 1000.0f;
    t->aniso = t->priority = 1.0f;
    t->compare_func = GL_LEQUAL;
    t->format = GL_RGBA;
    t->alpha = true;
    if (target == GL_TEXTURE_RECTANGLE) { t->min_filter = GL_LINEAR; t->wrap_s = t->wrap_t = t->wrap_r = GL_CLAMP_TO_EDGE; }
}

void glGenTextures(GLsizei n, GLuint* names) {
    CTX;
    for (int i = 0; i < n; i++) {
        texture_t* t = calloc(1, sizeof(*t));
        if (!t) ERR(GL_OUT_OF_MEMORY, "glGenTextures");
        gl_texture_defaults(t, names[i] = table_new(&c->shared->textures), 0);
        table_set(&c->shared->textures, t->name, t);
    }
}

static bool known_target(GLenum t) { return t == GL_TEXTURE_2D || t == GL_TEXTURE_1D || t == GL_TEXTURE_RECTANGLE; }

void glBindTexture(GLenum target, GLuint name) {
    CTX;
    if (!known_target(target)) {
        if (target == GL_TEXTURE_3D || target == GL_TEXTURE_CUBE_MAP || target == GL_TEXTURE_2D_ARRAY || target == GL_TEXTURE_1D_ARRAY ||
            target == GL_TEXTURE_BUFFER || target == GL_TEXTURE_2D_MULTISAMPLE || target == GL_TEXTURE_2D_MULTISAMPLE_ARRAY) {
            if (name) gl_note("texture target 0x%x is not supported", target);
            return;
        }
        ERR(GL_INVALID_ENUM, "glBindTexture: target 0x%x", target);
    }
    texture_t* t = &c->tex0;
    if (name) {
        t = table_get(&c->shared->textures, name);
        if (!t) {
            t = calloc(1, sizeof(*t));
            if (!t) ERR(GL_OUT_OF_MEMORY, "glBindTexture");
            gl_texture_defaults(t, name, target);
            table_set(&c->shared->textures, name, t);
        }
        if (!t->target) gl_texture_defaults(t, name, target);
        if (t->target != target) ERR(GL_INVALID_OPERATION, "texture %u has another target", name);
    } else if (c->tex[c->active]->target != target && c->tex[c->active]->name) return;       // that target had nothing bound
    c->tex[c->active] = t;
}

static void detach(context_t* c, const texture_t* t) {
    for (GLuint k = 0; k <= c->framebuffers.cap; k++) {
        framebuffer_t* f = k ? table_get(&c->framebuffers, k) : NULL;
        if (!f) continue;
        for (int i = 0; i < 8; i++) if (f->color[i].t == t) f->color[i].t = NULL;
        if (f->depth.t == t) f->depth.t = NULL;
        if (f->stencil.t == t) f->stencil.t = NULL;
    }
}

void glDeleteTextures(GLsizei n, const GLuint* names) {
    CTX;
    for (int i = 0; i < n; i++) {
        texture_t* t = names[i] ? table_get(&c->shared->textures, names[i]) : NULL;
        if (!t) continue;
        for (int u = 0; u < UNITS; u++) if (c->tex[u] == t) c->tex[u] = &c->tex0;
        detach(c, t);
        gl_texture_clear(c, t);
        table_set(&c->shared->textures, names[i], NULL);
        free(t);
    }
}
GLboolean glIsTexture(GLuint name) { CTX0; texture_t* t = name ? table_get(&c->shared->textures, name) : NULL; return t && t->target; }
void glActiveTexture(GLenum t) { CTX; if (t - GL_TEXTURE0 < UNITS) c->active = (int)(t - GL_TEXTURE0); else ERR(GL_INVALID_ENUM, "glActiveTexture"); }

static bool proxy(GLenum t) { return t == GL_PROXY_TEXTURE_2D || t == GL_PROXY_TEXTURE_1D || t == GL_PROXY_TEXTURE_RECTANGLE; }

static texture_t* target_texture(context_t* c, GLenum target) {
    if (!known_target(target)) {
        if (target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z) { gl_note("cube textures are not supported"); return NULL; }
        gl_fail(c, GL_INVALID_ENUM, "texture target 0x%x", target);
        return NULL;
    }
    return c->tex[c->active];
}

static void set_format(texture_t* t, GLenum internal) {
    int b = base_format(internal);
    t->format = internal;
    t->depth = b == BASE_DEPTH || b == BASE_DEPTH_STENCIL;
    t->stencil = b == BASE_DEPTH_STENCIL;
    t->alpha = b == BASE_RGBA || b == BASE_ALPHA || b == BASE_LUM_ALPHA || b == BASE_INTENSITY;
}

static int level_size(int s, int level) { s >>= level; return s ? s : 1; }

// Prepares level `level` of w x h texels. False: nothing to fill.
static bool define_level(context_t* c, texture_t* t, int level, GLenum internal, int w, int h) {
    if (w < 0 || h < 0 || level < 0 || level > 12 || w > MAX_SIZE || h > MAX_SIZE) { gl_fail(c, GL_INVALID_VALUE, "texture of %dx%d, level %d", w, h, level); return false; }
    if (t->lazy) { if (level) gl_texture_own(c, t); else gl_texture_clear(c, t); }
    if (!level) {
        texture_t want = *t;
        set_format(&want, internal);
        if (!w || !h) { gl_surface_drop(c, t); t->w = t->h = t->levels = 0; return false; }
        bool same = t->surface && t->w == w && t->h == h && want.depth == t->depth && want.stencil == t->stencil && want.alpha == t->alpha;
        if (!same) {
            bool mips = t->auto_mips;
            gl_surface_drop(c, t);
            set_format(t, internal);
            gl_surface_make(c, t, w, h, mips);
        } else t->format = internal;
        t->levels = 1;
        return t->surface != 0;
    }
    if (!w || !h) return false;
    if (!t->surface || level_size(t->w, level) != w || level_size(t->h, level) != h) {
        // Levels from the smallest up, or level 0 that is still to come: made from this size.
        if (t->surface && t->levels > 0) { gl_note("texture %u: level %d has a wrong size", t->name, level); return false; }
        set_format(t, internal);
        gl_surface_make(c, t, w << level, h << level, true);
        if (!t->surface) return false;
    }
    add_mips(c, t);
    if (t->levels <= level) t->levels = level + 1;
    return t->mips;
}

// A whole level with its texels, for a texture that is kept packed (gl_store.c).
static bool define_lazy(context_t* c, texture_t* t, int level, GLenum internal, int w, int h) {
    if (w < 1 || h < 1 || level < 0 || w > MAX_SIZE || h > MAX_SIZE) return false;
    if (level) return t->lazy && !t->generated && level < GL_LEVELS && level_size(t->w, level) == w && level_size(t->h, level) == h;
    texture_t want = *t;
    set_format(&want, internal);
    if (want.depth || !gl_lazy_begin(c, t, w, h)) return false;
    set_format(t, internal);
    return true;
}

// Texels of a level or of a part of it.
static void put(context_t* c, texture_t* t, int level, int x, int y, int w, int h, uint32_t* px) {
    if (!t->lazy) { rect_io(t, level, x, y, w, h, px, (size_t)w * 4, true, false); return; }
    if (level) t->generated = false;
    if (!gl_lazy_store(c, t, level, px)) gl_fail(c, GL_OUT_OF_MEMORY, "texture upload");
}

static void fill(context_t* c, texture_t* t, int level, int x, int y, int w, int h, GLenum format, GLenum type, const void* data) {
    if (!data && !c->unpack_buffer) return;
    layout_t l;
    if (!w || !h || !pixel_layout(c, false, format, type, w, h, data, &l)) return;
    if (level >= 1 && !t->mips && !t->lazy) { gl_fail(c, GL_INVALID_OPERATION, "no level %d", level); return; }
    if (x < 0 || y < 0 || x + w > level_size(t->w, level) || y + h > level_size(t->h, level)) { gl_fail(c, GL_INVALID_VALUE, "outside of the texture"); return; }
    gl_texture_touch(c, t);
    uint32_t* px = malloc((size_t)w * (size_t)h * 4);
    if (!px) { gl_fail(c, GL_OUT_OF_MEMORY, "texture upload"); return; }
    if (t->depth) {
        uint8_t* st = t->stencil && (type == GL_UNSIGNED_INT_24_8 || format == GL_STENCIL_INDEX) ? malloc((size_t)w * (size_t)h) : NULL;
        for (int j = 0; j < h; j++) {
            const uint8_t* p = l.base + (size_t)j * l.pitch;
            for (int i = 0; i < w; i++) {
                float d;
                size_t k = (size_t)j * (size_t)w + (size_t)i;
                if (type == GL_UNSIGNED_INT_24_8) {
                    uint32_t v;
                    memcpy(&v, p + 4 * i, 4);
                    d = (float)((v >> 8) / 16777215.0);
                    if (st) st[k] = (uint8_t)v;
                } else if (type == GL_FLOAT_32_UNSIGNED_INT_24_8_REV) memcpy(&d, p + 8 * i, 4);
                else if (format == GL_STENCIL_INDEX) { d = 1.0f; if (st) st[k] = p[i * l.bytes]; }
                else d = component(p + i * l.bytes, type, 0);
                if (!(d >= 0.0f)) d = 0.0f;
                if (d > 1.0f) d = 1.0f;
                memcpy(&px[k], &d, 4);
            }
        }
        if (format != GL_STENCIL_INDEX) rect_io(t, level, x, y, w, h, px, (size_t)w * 4, true, false);
        if (st) rect_io(t, level, x, y, w, h, st, (size_t)w, true, true);
        free(st);
    } else {
        int base = base_format(t->format);
        for (int j = 0; j < h; j++) unpack_row(l.base + (size_t)j * l.pitch, format, type, base, px + (size_t)j * (size_t)w, w);
        put(c, t, level, x, y, w, h, px);
    }
    free(px);
    if (!level && t->auto_mips) make_mipmaps(c, t);
}

static int proxy_w, proxy_h;

void glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h, GLint border, GLenum format, GLenum type, const void* data) {
    CTX;
    (void)border;
    if (proxy(target)) { bool ok = w <= MAX_SIZE && h <= MAX_SIZE; proxy_w = ok ? w : 0; proxy_h = ok ? h : 0; return; }
    texture_t* t = target_texture(c, target);
    if (!t) return;
    if (!pixel_bytes(format, type)) ERR(GL_INVALID_ENUM, "glTexImage2D: format 0x%x, type 0x%x", format, type);
    if (((data || c->unpack_buffer) && define_lazy(c, t, level, (GLenum)internal, w, h)) || define_level(c, t, level, (GLenum)internal, w, h)) fill(c, t, level, 0, 0, w, h, format, type, data);
}
void glTexImage1D(GLenum target, GLint level, GLint internal, GLsizei w, GLint border, GLenum format, GLenum type, const void* data) {
    glTexImage2D(target, level, internal, w, 1, border, format, type, data);
}
void glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, const void* data) {
    CTX;
    texture_t* t = target_texture(c, target);
    if (!t) return;
    gl_texture_own(c, t);
    if (!t->surface) ERR(GL_INVALID_OPERATION, "glTexSubImage2D: the texture has no image");
    fill(c, t, level, x, y, w, h, format, type, data);
}
void glTexSubImage1D(GLenum target, GLint level, GLint x, GLsizei w, GLenum format, GLenum type, const void* data) { glTexSubImage2D(target, level, x, 0, w, 1, format, type, data); }

void glTexStorage2D(GLenum target, GLsizei levels, GLenum internal, GLsizei w, GLsizei h) {
    CTX;
    texture_t* t = target_texture(c, target);
    if (!t || !define_level(c, t, 0, internal, w, h)) return;
    if (levels > 1) { add_mips(c, t); t->levels = levels; }
}

void glGenerateMipmap(GLenum target) { CTX; texture_t* t = target_texture(c, target); if (t) make_mipmaps(c, t); }

// The attachment to read from, and whether its rows start at the bottom.
static texture_t* read_source(context_t* c, bool depth, int* w, int* h, bool* bottom) {
    framebuffer_t* f = c->read_fb;
    *bottom = f != &c->fb0;
    texture_t* t;
    if (f == &c->fb0) { gl_sync_target(c, f); t = depth ? &c->back_depth : &c->back; }
    else if (depth) t = f->depth.t ? f->depth.t : f->stencil.t;
    else t = f->read >= GL_COLOR_ATTACHMENT0 && f->read < GL_COLOR_ATTACHMENT0 + 8 ? f->color[f->read - GL_COLOR_ATTACHMENT0].t : NULL;
    if (!t || !t->surface) { gl_fail(c, GL_INVALID_OPERATION, "nothing to read from"); return NULL; }
    *w = t->w;
    *h = t->h;
    return t;
}

// A copy from the read framebuffer; what is outside of it is left alone.
static void copy_in(context_t* c, texture_t* t, int level, int dx, int dy, int x, int y, int w, int h) {
    int sw, sh;
    bool bottom;
    texture_t* s = read_source(c, t->depth, &sw, &sh, &bottom);
    if (!s) return;
    if (x < 0) { dx -= x; w += x; x = 0; }
    if (y < 0) { dy -= y; h += y; y = 0; }
    if (x + w > sw) w = sw - x;
    if (y + h > sh) h = sh - y;
    int tw = level_size(t->w, level), th = level_size(t->h, level);
    if (dx < 0 || dy < 0 || dx + w > tw || dy + h > th) { gl_fail(c, GL_INVALID_VALUE, "outside of the texture"); return; }
    copy_cmd(c, s, 0, x, bottom ? y : sh - y - h, w, h, t, level, dx, dy, !bottom);
}
void glCopyTexImage2D(GLenum target, GLint level, GLenum internal, GLint x, GLint y, GLsizei w, GLsizei h, GLint border) {
    CTX;
    (void)border;
    texture_t* t = target_texture(c, target);
    if (t && define_level(c, t, level, internal, w, h)) copy_in(c, t, level, 0, 0, x, y, w, h);
}
void glCopyTexSubImage2D(GLenum target, GLint level, GLint dx, GLint dy, GLint x, GLint y, GLsizei w, GLsizei h) {
    CTX;
    texture_t* t = target_texture(c, target);
    if (t) gl_texture_own(c, t);
    if (t && t->surface) copy_in(c, t, level, dx, dy, x, y, w, h);
    else if (t) ERR(GL_INVALID_OPERATION, "the texture has no image");
}
void glCopyTexImage1D(GLenum target, GLint level, GLenum internal, GLint x, GLint y, GLsizei w, GLint border) { glCopyTexImage2D(target, level, internal, x, y, w, 1, border); }
void glCopyTexSubImage1D(GLenum target, GLint level, GLint dx, GLint x, GLint y, GLsizei w) { glCopyTexSubImage2D(target, level, dx, 0, x, y, w, 1); }

// S3TC blocks.
static uint32_t rgb565(uint32_t v) {
    uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    return (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
}
static uint32_t blend(uint32_t a, uint32_t b, uint32_t wa, uint32_t wb) {
    uint32_t r = 0;
    for (int s = 0; s < 24; s += 8) r |= ((((a >> s) & 255) * wa + ((b >> s) & 255) * wb) / (wa + wb)) << s;
    return r;
}
static void dxt_block(const uint8_t* p, GLenum format, uint32_t out[16]) {
    uint8_t alpha[16];
    bool dxt1 = format == GL_COMPRESSED_RGB_S3TC_DXT1_EXT || format == GL_COMPRESSED_RGBA_S3TC_DXT1_EXT;
    if (!dxt1) {
        uint64_t bits = 0;
        for (int i = 0; i < 8; i++) bits |= (uint64_t)p[i] << (8 * i);
        if (format == GL_COMPRESSED_RGBA_S3TC_DXT3_EXT) for (int i = 0; i < 16; i++) alpha[i] = (uint8_t)(((bits >> (4 * i)) & 15) * 17);
        else {
            uint32_t a[8] = { p[0], p[1] };
            if (a[0] > a[1]) for (uint32_t i = 1; i < 7; i++) a[i + 1] = ((7 - i) * a[0] + i * a[1]) / 7;
            else { for (uint32_t i = 1; i < 5; i++) a[i + 1] = ((5 - i) * a[0] + i * a[1]) / 5; a[6] = 0; a[7] = 255; }
            for (int i = 0; i < 16; i++) alpha[i] = (uint8_t)a[(bits >> (16 + 3 * i)) & 7];
        }
        p += 8;
    }
    uint32_t c0 = p[0] | (uint32_t)p[1] << 8, c1 = p[2] | (uint32_t)p[3] << 8;
    uint32_t idx = p[4] | (uint32_t)p[5] << 8 | (uint32_t)p[6] << 16 | (uint32_t)p[7] << 24;
    uint32_t k[4] = { rgb565(c0) | 0xFF000000u, rgb565(c1) | 0xFF000000u };
    if (!dxt1 || c0 > c1) { k[2] = blend(k[0], k[1], 2, 1) | 0xFF000000u; k[3] = blend(k[0], k[1], 1, 2) | 0xFF000000u; }
    else { k[2] = blend(k[0], k[1], 1, 1) | 0xFF000000u; k[3] = format == GL_COMPRESSED_RGB_S3TC_DXT1_EXT ? 0xFF000000u : 0; }
    for (int i = 0; i < 16; i++) {
        out[i] = k[(idx >> (2 * i)) & 3];
        if (!dxt1) out[i] = (out[i] & 0xFFFFFFu) | (uint32_t)alpha[i] << 24;
    }
}
static void fill_dxt(context_t* c, texture_t* t, int level, int x, int y, int w, int h, GLenum format, GLsizei size, const void* data) {
    if (!data && !c->unpack_buffer) return;
    int bytes = format == GL_COMPRESSED_RGB_S3TC_DXT1_EXT || format == GL_COMPRESSED_RGBA_S3TC_DXT1_EXT ? 8 : 16;
    int bw = (w + 3) / 4, bh = (h + 3) / 4;
    if (size < bw * bh * bytes) { gl_fail(c, GL_INVALID_VALUE, "compressed data is too short"); return; }
    const uint8_t* p = data;
    if (c->unpack_buffer) {
        if ((size_t)(uintptr_t)data + (size_t)size > c->unpack_buffer->size) { gl_fail(c, GL_INVALID_OPERATION, "the pixel buffer is too small"); return; }
        p = c->unpack_buffer->data + (uintptr_t)data;
    }
    if (x < 0 || y < 0 || x + w > level_size(t->w, level) || y + h > level_size(t->h, level)) { gl_fail(c, GL_INVALID_VALUE, "outside of the texture"); return; }
    uint32_t* px = malloc((size_t)w * (size_t)h * 4);
    if (!px) { gl_fail(c, GL_OUT_OF_MEMORY, "texture upload"); return; }
    for (int by = 0; by < bh; by++)
        for (int bx = 0; bx < bw; bx++, p += bytes) {
            uint32_t b[16];
            dxt_block(p, format, b);
            for (int j = 0; j < 4 && by * 4 + j < h; j++)
                for (int i = 0; i < 4 && bx * 4 + i < w; i++) px[(size_t)(by * 4 + j) * (size_t)w + (size_t)(bx * 4 + i)] = b[j * 4 + i];
        }
    gl_texture_touch(c, t);
    put(c, t, level, x, y, w, h, px);
    free(px);
    if (!level && t->auto_mips) make_mipmaps(c, t);
}
static bool is_dxt(GLenum f) { return f >= GL_COMPRESSED_RGB_S3TC_DXT1_EXT && f <= GL_COMPRESSED_RGBA_S3TC_DXT5_EXT; }
void glCompressedTexImage2D(GLenum target, GLint level, GLenum format, GLsizei w, GLsizei h, GLint border, GLsizei size, const void* data) {
    CTX;
    (void)border;
    if (!is_dxt(format)) ERR(GL_INVALID_ENUM, "compressed format 0x%x", format);
    texture_t* t = target_texture(c, target);
    if (t && (((data || c->unpack_buffer) && define_lazy(c, t, level, format, w, h)) || define_level(c, t, level, format, w, h))) fill_dxt(c, t, level, 0, 0, w, h, format, size, data);
}
void glCompressedTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLsizei size, const void* data) {
    CTX;
    if (!is_dxt(format)) ERR(GL_INVALID_ENUM, "compressed format 0x%x", format);
    texture_t* t = target_texture(c, target);
    if (t) gl_texture_own(c, t);
    if (t && t->surface && (!level || t->mips)) fill_dxt(c, t, level, x, y, w, h, format, size, data);
}

void glTexParameterf(GLenum target, GLenum what, GLfloat v) {
    CTX;
    if (!known_target(target)) return;
    texture_t* t = c->tex[c->active];
    GLint i = (GLint)v;
    switch (what) {
        case GL_TEXTURE_MIN_FILTER: t->min_filter = i; break;
        case GL_TEXTURE_MAG_FILTER: t->mag_filter = i; break;
        case GL_TEXTURE_WRAP_S: t->wrap_s = i; break;
        case GL_TEXTURE_WRAP_T: t->wrap_t = i; break;
        case GL_TEXTURE_WRAP_R: t->wrap_r = i; break;
        case GL_TEXTURE_BASE_LEVEL: t->base_level = i; break;
        case GL_TEXTURE_MAX_LEVEL: t->max_level = i; break;
        case GL_TEXTURE_MIN_LOD: t->min_lod = v; break;
        case GL_TEXTURE_MAX_LOD: t->max_lod = v; break;
        case GL_TEXTURE_LOD_BIAS: t->lod_bias = v; break;
        case GL_TEXTURE_PRIORITY: t->priority = v; break;
        case GL_TEXTURE_MAX_ANISOTROPY_EXT: t->aniso = v; break;
        case GL_TEXTURE_COMPARE_MODE: t->compare_mode = i; break;
        case GL_TEXTURE_COMPARE_FUNC: t->compare_func = i; break;
        case GL_GENERATE_MIPMAP: t->auto_mips = i != 0; break;
        case GL_DEPTH_TEXTURE_MODE: case GL_TEXTURE_SWIZZLE_R: case GL_TEXTURE_SWIZZLE_G: case GL_TEXTURE_SWIZZLE_B: case GL_TEXTURE_SWIZZLE_A: break;
        default: ERR(GL_INVALID_ENUM, "glTexParameter 0x%x", what);
    }
}
void glTexParameteri(GLenum target, GLenum what, GLint v) { glTexParameterf(target, what, (GLfloat)v); }
void glTexParameterfv(GLenum target, GLenum what, const GLfloat* v) {
    CTX;
    if (what == GL_TEXTURE_BORDER_COLOR && known_target(target)) memcpy(c->tex[c->active]->border, v, 16);
    else if (what != GL_TEXTURE_SWIZZLE_RGBA) glTexParameterf(target, what, v[0]);
}
void glTexParameteriv(GLenum target, GLenum what, const GLint* v) {
    if (what == GL_TEXTURE_BORDER_COLOR || what == GL_TEXTURE_SWIZZLE_RGBA) return;
    glTexParameterf(target, what, (GLfloat)v[0]);
}
void glGetTexParameterfv(GLenum target, GLenum what, GLfloat* out) {
    CTX;
    if (!known_target(target)) return;
    const texture_t* t = c->tex[c->active];
    switch (what) {
        case GL_TEXTURE_MIN_FILTER: *out = (GLfloat)t->min_filter; break;
        case GL_TEXTURE_MAG_FILTER: *out = (GLfloat)t->mag_filter; break;
        case GL_TEXTURE_WRAP_S: *out = (GLfloat)t->wrap_s; break;
        case GL_TEXTURE_WRAP_T: *out = (GLfloat)t->wrap_t; break;
        case GL_TEXTURE_WRAP_R: *out = (GLfloat)t->wrap_r; break;
        case GL_TEXTURE_BASE_LEVEL: *out = (GLfloat)t->base_level; break;
        case GL_TEXTURE_MAX_LEVEL: *out = (GLfloat)t->max_level; break;
        case GL_TEXTURE_MIN_LOD: *out = t->min_lod; break;
        case GL_TEXTURE_MAX_LOD: *out = t->max_lod; break;
        case GL_TEXTURE_LOD_BIAS: *out = t->lod_bias; break;
        case GL_TEXTURE_PRIORITY: *out = t->priority; break;
        case GL_TEXTURE_MAX_ANISOTROPY_EXT: *out = t->aniso; break;
        case GL_TEXTURE_COMPARE_MODE: *out = (GLfloat)t->compare_mode; break;
        case GL_TEXTURE_COMPARE_FUNC: *out = (GLfloat)t->compare_func; break;
        case GL_GENERATE_MIPMAP: *out = t->auto_mips; break;
        case GL_TEXTURE_RESIDENT: *out = 1; break;
        case GL_TEXTURE_BORDER_COLOR: memcpy(out, t->border, 16); break;
        default: ERR(GL_INVALID_ENUM, "glGetTexParameter 0x%x", what);
    }
}
void glGetTexParameteriv(GLenum target, GLenum what, GLint* out) { GLfloat v[4] = { 0 }; glGetTexParameterfv(target, what, v); *out = (GLint)v[0]; }

void glGetTexLevelParameteriv(GLenum target, GLint level, GLenum what, GLint* out) {
    CTX;
    if (proxy(target)) { *out = what == GL_TEXTURE_WIDTH ? proxy_w >> level : what == GL_TEXTURE_HEIGHT ? proxy_h >> level : 0; return; }
    texture_t* t = target_texture(c, target);
    *out = 0;
    if (!t || !gl_has_image(t) || level >= t->levels || level < 0) return;
    switch (what) {
        case GL_TEXTURE_WIDTH: *out = level_size(t->w, level); break;
        case GL_TEXTURE_HEIGHT: *out = level_size(t->h, level); break;
        case GL_TEXTURE_DEPTH: *out = 1; break;
        case GL_TEXTURE_INTERNAL_FORMAT: *out = (GLint)t->format; break;
        case GL_TEXTURE_RED_SIZE: case GL_TEXTURE_GREEN_SIZE: case GL_TEXTURE_BLUE_SIZE: *out = t->depth ? 0 : 8; break;
        case GL_TEXTURE_ALPHA_SIZE: *out = t->alpha && !t->depth ? 8 : 0; break;
        case GL_TEXTURE_DEPTH_SIZE: *out = t->depth ? 24 : 0; break;
        case GL_TEXTURE_STENCIL_SIZE: *out = t->stencil ? 8 : 0; break;
        case GL_TEXTURE_COMPRESSED: *out = is_dxt(t->format); break;
        default: break;
    }
}
void glGetTexLevelParameterfv(GLenum target, GLint level, GLenum what, GLfloat* out) { GLint v; glGetTexLevelParameteriv(target, level, what, &v); *out = (GLfloat)v; }

static void read_out(context_t* c, texture_t* t, int level, int x, int y, int w, int h, bool flip, GLenum format, GLenum type, void* data) {
    layout_t l;
    if (w <= 0 || h <= 0 || !pixel_layout(c, true, format, type, w, h, data, &l)) return;
    int tw = level_size(t->w, level), th = level_size(t->h, level);
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y, x1 = x + w > tw ? tw : x + w, y1 = y + h > th ? th : y + h;     // inside
    if (x0 >= x1 || y0 >= y1) return;
    if (c->words) gl_submit(c);
    int iw = x1 - x0, ih = y1 - y0;
    uint32_t* px = malloc((size_t)iw * (size_t)ih * 4);
    uint8_t* st = t->stencil && (format == GL_DEPTH_STENCIL || format == GL_STENCIL_INDEX) ? malloc((size_t)iw * (size_t)ih) : NULL;
    if (!px) { gl_fail(c, GL_OUT_OF_MEMORY, "reading pixels"); free(st); return; }
    rect_io(t, level, x0, flip ? th - y1 : y0, iw, ih, px, (size_t)iw * 4, false, false);
    if (st) rect_io(t, level, x0, flip ? th - y1 : y0, iw, ih, st, (size_t)iw, false, true);
    for (int j = 0; j < ih; j++) {
        size_t row = (size_t)(flip ? ih - 1 - j : j) * (size_t)iw;
        uint8_t* p = l.base + (size_t)(y0 - y + j) * l.pitch + (size_t)(x0 - x) * (size_t)l.bytes;
        if (!t->depth) { pack_row(px + row, format, type, p, iw); continue; }
        for (int i = 0; i < iw; i++, p += l.bytes) {
            float d;
            memcpy(&d, &px[row + (size_t)i], 4);
            uint32_t s = st ? st[row + (size_t)i] : 0;
            if (format == GL_STENCIL_INDEX) {
                if (type == GL_UNSIGNED_BYTE) *p = (uint8_t)s;
                else if (l.bytes == 2) { uint16_t v = (uint16_t)s; memcpy(p, &v, 2); }
                else if (type == GL_FLOAT) { float v = (float)s; memcpy(p, &v, 4); }
                else memcpy(p, &s, 4);
            } else if (type == GL_UNSIGNED_INT_24_8) { uint32_t v = (uint32_t)(d * 16777215.0) << 8 | s; memcpy(p, &v, 4); }
            else if (type == GL_FLOAT) memcpy(p, &d, 4);
            else if (type == GL_UNSIGNED_INT) { uint32_t v = (uint32_t)(d * 4294967295.0); memcpy(p, &v, 4); }
            else if (type == GL_UNSIGNED_SHORT) { uint16_t v = (uint16_t)(d * 65535.0f); memcpy(p, &v, 2); }
            else if (type == GL_UNSIGNED_BYTE) *p = (uint8_t)(d * 255.0f);
        }
    }
    free(px);
    free(st);
}

void glGetTexImage(GLenum target, GLint level, GLenum format, GLenum type, void* data) {
    CTX;
    texture_t* t = target_texture(c, target);
    if (!t || level < 0 || level >= t->levels) return;
    gl_resident(c, t);
    if (!t->surface) return;
    read_out(c, t, level, 0, 0, level_size(t->w, level), level_size(t->h, level), false, format, type, data);
}
void glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, void* data) {
    CTX;
    int sw, sh;
    bool bottom;
    texture_t* s = read_source(c, format == GL_DEPTH_COMPONENT || format == GL_STENCIL_INDEX || format == GL_DEPTH_STENCIL, &sw, &sh, &bottom);
    if (s) read_out(c, s, 0, x, y, w, h, !bottom, format, type, data);
}

static void store_i(GLenum what, GLint v) {
    CTX;
    switch (what) {
        case GL_UNPACK_ALIGNMENT: case GL_PACK_ALIGNMENT:
            if (v != 1 && v != 2 && v != 4 && v != 8) ERR(GL_INVALID_VALUE, "alignment %d", v);
            if (what == GL_PACK_ALIGNMENT) c->pack.align = v; else c->unpack.align = v;
            break;
        case GL_UNPACK_ROW_LENGTH: c->unpack.row_length = v; break;
        case GL_UNPACK_SKIP_ROWS: c->unpack.skip_rows = v; break;
        case GL_UNPACK_SKIP_PIXELS: c->unpack.skip_pixels = v; break;
        case GL_UNPACK_IMAGE_HEIGHT: c->unpack.image_height = v; break;
        case GL_UNPACK_SKIP_IMAGES: c->unpack.skip_images = v; break;
        case GL_UNPACK_SWAP_BYTES: c->unpack.swap = v; break;
        case GL_UNPACK_LSB_FIRST: c->unpack.lsb = v; break;
        case GL_PACK_ROW_LENGTH: c->pack.row_length = v; break;
        case GL_PACK_SKIP_ROWS: c->pack.skip_rows = v; break;
        case GL_PACK_SKIP_PIXELS: c->pack.skip_pixels = v; break;
        case GL_PACK_IMAGE_HEIGHT: c->pack.image_height = v; break;
        case GL_PACK_SKIP_IMAGES: c->pack.skip_images = v; break;
        case GL_PACK_SWAP_BYTES: c->pack.swap = v; break;
        case GL_PACK_LSB_FIRST: c->pack.lsb = v; break;
        default: ERR(GL_INVALID_ENUM, "glPixelStore 0x%x", what);
    }
}
void glPixelStorei(GLenum what, GLint v) { store_i(what, v); }
void glPixelStoref(GLenum what, GLfloat v) { store_i(what, (GLint)v); }

/* ---- samplers ---- */

void glGenSamplers(GLsizei n, GLuint* names) {
    CTX;
    for (int i = 0; i < n; i++) {
        sampler_t* s = calloc(1, sizeof(*s));
        if (!s) ERR(GL_OUT_OF_MEMORY, "glGenSamplers");
        *s = (sampler_t){ .name = names[i] = table_new(&c->shared->samplers), .min_filter = GL_NEAREST_MIPMAP_LINEAR, .mag_filter = GL_LINEAR,
                          .wrap_s = GL_REPEAT, .wrap_t = GL_REPEAT, .wrap_r = GL_REPEAT, .compare_func = GL_LEQUAL, .min_lod = -1000, .max_lod = 1000, .aniso = 1 };
        table_set(&c->shared->samplers, s->name, s);
    }
}
void glDeleteSamplers(GLsizei n, const GLuint* names) {
    CTX;
    for (int i = 0; i < n; i++) {
        sampler_t* s = names[i] ? table_get(&c->shared->samplers, names[i]) : NULL;
        if (!s) continue;
        for (int u = 0; u < UNITS; u++) if (c->sampler[u] == s) c->sampler[u] = NULL;
        table_set(&c->shared->samplers, names[i], NULL);
        free(s);
    }
}
GLboolean glIsSampler(GLuint name) { CTX0; return name && table_get(&c->shared->samplers, name); }
void glBindSampler(GLuint unit, GLuint name) {
    CTX;
    if (unit >= UNITS) ERR(GL_INVALID_VALUE, "glBindSampler");
    c->sampler[unit] = name ? table_get(&c->shared->samplers, name) : NULL;
}
void glSamplerParameterf(GLuint name, GLenum what, GLfloat v) {
    CTX;
    sampler_t* s = table_get(&c->shared->samplers, name);
    if (!s) ERR(GL_INVALID_OPERATION, "sampler %u", name);
    GLint i = (GLint)v;
    switch (what) {
        case GL_TEXTURE_MIN_FILTER: s->min_filter = i; break;
        case GL_TEXTURE_MAG_FILTER: s->mag_filter = i; break;
        case GL_TEXTURE_WRAP_S: s->wrap_s = i; break;
        case GL_TEXTURE_WRAP_T: s->wrap_t = i; break;
        case GL_TEXTURE_WRAP_R: s->wrap_r = i; break;
        case GL_TEXTURE_MIN_LOD: s->min_lod = v; break;
        case GL_TEXTURE_MAX_LOD: s->max_lod = v; break;
        case GL_TEXTURE_LOD_BIAS: s->lod_bias = v; break;
        case GL_TEXTURE_COMPARE_MODE: s->compare_mode = i; break;
        case GL_TEXTURE_COMPARE_FUNC: s->compare_func = i; break;
        case GL_TEXTURE_MAX_ANISOTROPY_EXT: s->aniso = v; break;
        default: ERR(GL_INVALID_ENUM, "glSamplerParameter 0x%x", what);
    }
}
void glSamplerParameteri(GLuint name, GLenum what, GLint v) { glSamplerParameterf(name, what, (GLfloat)v); }
void glSamplerParameterfv(GLuint name, GLenum what, const GLfloat* v) { if (what != GL_TEXTURE_BORDER_COLOR) glSamplerParameterf(name, what, v[0]); }
void glSamplerParameteriv(GLuint name, GLenum what, const GLint* v) { if (what != GL_TEXTURE_BORDER_COLOR) glSamplerParameterf(name, what, (GLfloat)v[0]); }

/* ---- renderbuffers ---- */

void glGenRenderbuffers(GLsizei n, GLuint* names) {
    CTX;
    for (int i = 0; i < n; i++) {
        texture_t* t = calloc(1, sizeof(*t));
        if (!t) ERR(GL_OUT_OF_MEMORY, "glGenRenderbuffers");
        gl_texture_defaults(t, names[i] = table_new(&c->shared->renderbuffers), GL_RENDERBUFFER);
        t->renderbuffer = true;
        table_set(&c->shared->renderbuffers, t->name, t);
    }
}
void glBindRenderbuffer(GLenum target, GLuint name) {
    CTX;
    (void)target;
    c->renderbuffer = name ? table_get(&c->shared->renderbuffers, name) : NULL;
    if (name && !c->renderbuffer) {
        texture_t* t = calloc(1, sizeof(*t));
        if (!t) ERR(GL_OUT_OF_MEMORY, "glBindRenderbuffer");
        gl_texture_defaults(t, name, GL_RENDERBUFFER);
        t->renderbuffer = true;
        table_set(&c->shared->renderbuffers, name, t);
        c->renderbuffer = t;
    }
}
void glDeleteRenderbuffers(GLsizei n, const GLuint* names) {
    CTX;
    for (int i = 0; i < n; i++) {
        texture_t* t = names[i] ? table_get(&c->shared->renderbuffers, names[i]) : NULL;
        if (!t) continue;
        if (c->renderbuffer == t) c->renderbuffer = NULL;
        detach(c, t);
        gl_surface_drop(c, t);
        table_set(&c->shared->renderbuffers, names[i], NULL);
        free(t);
    }
}
GLboolean glIsRenderbuffer(GLuint name) { CTX0; return name && table_get(&c->shared->renderbuffers, name); }
void glRenderbufferStorage(GLenum target, GLenum internal, GLsizei w, GLsizei h) {
    CTX;
    (void)target;
    if (!c->renderbuffer) ERR(GL_INVALID_OPERATION, "no renderbuffer bound");
    if (w < 1 || h < 1 || w > MAX_SIZE || h > MAX_SIZE) ERR(GL_INVALID_VALUE, "renderbuffer of %dx%d", w, h);
    gl_surface_drop(c, c->renderbuffer);
    set_format(c->renderbuffer, internal);
    gl_surface_make(c, c->renderbuffer, w, h, false);
    c->renderbuffer->levels = 1;
}
void glRenderbufferStorageMultisample(GLenum target, GLsizei samples, GLenum internal, GLsizei w, GLsizei h) { (void)samples; glRenderbufferStorage(target, internal, w, h); }
void glGetRenderbufferParameteriv(GLenum target, GLenum what, GLint* out) {
    CTX;
    (void)target;
    const texture_t* t = c->renderbuffer;
    *out = 0;
    if (!t) ERR(GL_INVALID_OPERATION, "no renderbuffer bound");
    switch (what) {
        case GL_RENDERBUFFER_WIDTH: *out = t->w; break;
        case GL_RENDERBUFFER_HEIGHT: *out = t->h; break;
        case GL_RENDERBUFFER_INTERNAL_FORMAT: *out = (GLint)t->format; break;
        case GL_RENDERBUFFER_RED_SIZE: case GL_RENDERBUFFER_GREEN_SIZE: case GL_RENDERBUFFER_BLUE_SIZE: *out = t->depth ? 0 : 8; break;
        case GL_RENDERBUFFER_ALPHA_SIZE: *out = t->depth || !t->alpha ? 0 : 8; break;
        case GL_RENDERBUFFER_DEPTH_SIZE: *out = t->depth ? 24 : 0; break;
        case GL_RENDERBUFFER_STENCIL_SIZE: *out = t->stencil ? 8 : 0; break;
    }
}

/* ---- framebuffers ---- */

void glGenFramebuffers(GLsizei n, GLuint* names) {
    CTX;
    for (int i = 0; i < n; i++) {
        framebuffer_t* f = calloc(1, sizeof(*f));
        if (!f) ERR(GL_OUT_OF_MEMORY, "glGenFramebuffers");
        f->name = names[i] = table_new(&c->framebuffers);
        f->draw[0] = f->read = GL_COLOR_ATTACHMENT0;
        table_set(&c->framebuffers, f->name, f);
    }
}
void glBindFramebuffer(GLenum target, GLuint name) {
    CTX;
    framebuffer_t* f = name ? table_get(&c->framebuffers, name) : &c->fb0;
    if (!f) {
        f = calloc(1, sizeof(*f));
        if (!f) ERR(GL_OUT_OF_MEMORY, "glBindFramebuffer");
        f->name = name;
        f->draw[0] = f->read = GL_COLOR_ATTACHMENT0;
        table_set(&c->framebuffers, name, f);
    }
    if (target != GL_READ_FRAMEBUFFER) c->draw_fb = f;
    if (target != GL_DRAW_FRAMEBUFFER) c->read_fb = f;
}
void glDeleteFramebuffers(GLsizei n, const GLuint* names) {
    CTX;
    for (int i = 0; i < n; i++) {
        framebuffer_t* f = names[i] ? table_get(&c->framebuffers, names[i]) : NULL;
        if (!f) continue;
        if (c->draw_fb == f) c->draw_fb = &c->fb0;
        if (c->read_fb == f) c->read_fb = &c->fb0;
        table_set(&c->framebuffers, names[i], NULL);
        free(f);
    }
}
GLboolean glIsFramebuffer(GLuint name) { CTX0; return name && table_get(&c->framebuffers, name); }

static void attach(context_t* c, GLenum target, GLenum where, texture_t* t, GLint level, GLenum textarget) {
    framebuffer_t* f = target == GL_READ_FRAMEBUFFER ? c->read_fb : c->draw_fb;
    if (f == &c->fb0) ERR(GL_INVALID_OPERATION, "the window has no attachments");
    if (t && !t->target_use) { gl_texture_own(c, t); t->target_use = true; }
    attach_t a = { t, level, textarget };
    if (where >= GL_COLOR_ATTACHMENT0 && where < GL_COLOR_ATTACHMENT0 + 8) f->color[where - GL_COLOR_ATTACHMENT0] = a;
    else if (where == GL_DEPTH_ATTACHMENT) f->depth = a;
    else if (where == GL_STENCIL_ATTACHMENT) f->stencil = a;
    else if (where == GL_DEPTH_STENCIL_ATTACHMENT) f->depth = f->stencil = a;
    else ERR(GL_INVALID_ENUM, "attachment 0x%x", where);
}
void glFramebufferTexture2D(GLenum target, GLenum where, GLenum textarget, GLuint name, GLint level) {
    CTX;
    texture_t* t = name ? table_get(&c->shared->textures, name) : NULL;
    if (name && !t) ERR(GL_INVALID_OPERATION, "texture %u", name);
    attach(c, target, where, t, level, textarget);
}
void glFramebufferTexture1D(GLenum target, GLenum where, GLenum tt, GLuint name, GLint level) { glFramebufferTexture2D(target, where, tt, name, level); }
void glFramebufferTexture(GLenum target, GLenum where, GLuint name, GLint level) { glFramebufferTexture2D(target, where, GL_TEXTURE_2D, name, level); }
void glFramebufferRenderbuffer(GLenum target, GLenum where, GLenum rt, GLuint name) {
    CTX;
    (void)rt;
    texture_t* t = name ? table_get(&c->shared->renderbuffers, name) : NULL;
    if (name && !t) ERR(GL_INVALID_OPERATION, "renderbuffer %u", name);
    attach(c, target, where, t, 0, 0);
}

bool gl_fb_targets(context_t* c, framebuffer_t* f, texture_t** color, texture_t** depth) {
    *color = *depth = NULL;
    if (f == &c->fb0) {
        if (f->draw[0] != GL_NONE) *color = &c->back;
        *depth = &c->back_depth;
        return c->back.surface != 0;
    }
    for (int i = 0; i < 8 && !*color; i++)      // the first one that is drawn to
        if (f->draw[i] >= GL_COLOR_ATTACHMENT0 && f->draw[i] < GL_COLOR_ATTACHMENT0 + 8) *color = f->color[f->draw[i] - GL_COLOR_ATTACHMENT0].t;
    *depth = f->depth.t ? f->depth.t : f->stencil.t;
    if (*color && !(*color)->surface) *color = NULL;
    if (*depth && !(*depth)->surface) *depth = NULL;
    return *color || *depth;
}

GLenum gl_fb_status(context_t* c, framebuffer_t* f) {
    if (f == &c->fb0) return GL_FRAMEBUFFER_COMPLETE;
    int n = 0;
    for (int i = 0; i < 10; i++) {
        const attach_t* a = i < 8 ? &f->color[i] : i == 8 ? &f->depth : &f->stencil;
        if (!a->t) continue;
        n++;
        if (!a->t->surface || a->t->depth != (i >= 8)) return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
        if (a->level) return GL_FRAMEBUFFER_UNSUPPORTED;
    }
    if (!n) return GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT;
    texture_t *color, *depth;
    gl_fb_targets(c, f, &color, &depth);
    if (color && depth && (depth->w < color->w || depth->h < color->h)) return GL_FRAMEBUFFER_UNSUPPORTED;
    return GL_FRAMEBUFFER_COMPLETE;
}
GLenum glCheckFramebufferStatus(GLenum target) { CTX0; return gl_fb_status(c, target == GL_READ_FRAMEBUFFER ? c->read_fb : c->draw_fb); }

void glGetFramebufferAttachmentParameteriv(GLenum target, GLenum where, GLenum what, GLint* out) {
    CTX;
    framebuffer_t* f = target == GL_READ_FRAMEBUFFER ? c->read_fb : c->draw_fb;
    const attach_t* a = NULL;
    texture_t* t = NULL;
    if (f == &c->fb0) t = where == GL_DEPTH || where == GL_STENCIL || where == GL_DEPTH_ATTACHMENT || where == GL_STENCIL_ATTACHMENT ? &c->back_depth : &c->back;
    else {
        a = where == GL_DEPTH_ATTACHMENT || where == GL_DEPTH_STENCIL_ATTACHMENT ? &f->depth : where == GL_STENCIL_ATTACHMENT ? &f->stencil
          : where - GL_COLOR_ATTACHMENT0 < 8 ? &f->color[where - GL_COLOR_ATTACHMENT0] : NULL;
        t = a ? a->t : NULL;
    }
    *out = 0;
    switch (what) {
        case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE: *out = !t ? GL_NONE : !a ? GL_FRAMEBUFFER_DEFAULT : t->renderbuffer ? GL_RENDERBUFFER : GL_TEXTURE; break;
        case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME: *out = t ? (GLint)t->name : 0; break;
        case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL: *out = a ? a->level : 0; break;
        case GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE: case GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE: case GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE: *out = t && !t->depth ? 8 : 0; break;
        case GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE: *out = t && !t->depth && t->alpha ? 8 : 0; break;
        case GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE: *out = t && t->depth ? 24 : 0; break;
        case GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE: *out = t && t->stencil ? 8 : 0; break;
        case GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE: *out = GL_UNSIGNED_NORMALIZED; break;
        case GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING: *out = GL_LINEAR; break;
    }
}

void glDrawBuffer(GLenum b) { CTX; memset(c->draw_fb->draw, 0, sizeof(c->draw_fb->draw)); c->draw_fb->draw[0] = b; }
void glDrawBuffers(GLsizei n, const GLenum* b) {
    CTX;
    if (n < 0 || n > 8) ERR(GL_INVALID_VALUE, "glDrawBuffers");
    memset(c->draw_fb->draw, 0, sizeof(c->draw_fb->draw));
    int used = 0;
    for (int i = 0; i < n; i++) { c->draw_fb->draw[i] = b[i]; if (b[i]) used++; }
    if (used > 1) gl_note("only the first of %d draw buffers is drawn to", used);
}
void glReadBuffer(GLenum b) { CTX; c->read_fb->read = b; }

// A rectangle of s, enlarged or made smaller, on d, which the draw framebuffer draws to.
// r: place and size on d (-1 to 1), q: the same on s (0 to 1).
static void scaled_copy(context_t* c, texture_t* s, texture_t* d, const float r[4], const float q[4], GLenum filter) {
    program_t* p = c->blit;
    if (!p) p = c->blit = gl_internal_program(c,
        "#version 120\nattribute vec4 v; uniform vec4 r, s; varying vec2 t; void main() { gl_Position = vec4(r.xy + r.zw * v.xy, 0.0, 1.0); t = s.xy + s.zw * v.xy; }",
        "#version 120\nuniform sampler2D i; varying vec2 t; void main() { gl_FragColor = texture2D(i, t); }");
    if (!p) return;
    // The state of the draw, and back.
    static const float quad[8] = { 0, 0, 1, 0, 0, 1, 1, 1 };
    enables_t on = c->on;
    int vp[4], unit = c->active;
    memcpy(vp, c->vp, sizeof(vp));
    program_t* prog = c->program;
    vao_t* vao = c->vao;
    sampler_t* smp = c->sampler[0];
    texture_t* tex = c->tex[0];
    buffer_t* ab = c->array_buffer;
    GLboolean cm[4];
    memcpy(cm, c->color_mask, 4);
    GLenum poly = c->polygon_mode;
    texture_t view = *s;
    view.min_filter = view.mag_filter = (GLint)filter;
    view.wrap_s = view.wrap_t = GL_CLAMP_TO_EDGE;
    view.levels = 1;
    vao_t tmp = { 0 };
    memset(&c->on, 0, sizeof(c->on));
    c->on.scissor = on.scissor;
    c->polygon_mode = GL_FILL;
    memset(c->color_mask, 1, 4);
    c->vp[0] = c->vp[1] = 0; c->vp[2] = d->w; c->vp[3] = d->h;
    c->program = p;
    c->vao = &tmp;
    c->sampler[0] = NULL;
    c->tex[0] = &view;
    c->array_buffer = NULL;
    array(0, 2, GL_FLOAT, 0, false, 0, quad);
    tmp.a[0].on = true;
    for (int u = 0; u < p->p.uniform_count; u++) {
        if (!strcmp(p->p.uniforms[u].name, "r")) gl_reg_set(p, p->p.uniforms[u].reg, r, 4);
        if (!strcmp(p->p.uniforms[u].name, "s")) gl_reg_set(p, p->p.uniforms[u].reg, q, 4);
    }
    gl_draw(c, GL_TRIANGLE_STRIP, 0, 4, 0, NULL, 0, 1, 0);
    s->serial = c->serial;
    c->on = on;
    memcpy(c->vp, vp, sizeof(vp));
    memcpy(c->color_mask, cm, 4);
    c->polygon_mode = poly;
    c->program = prog;
    c->vao = vao;
    c->sampler[0] = smp;
    c->tex[0] = tex;
    c->array_buffer = ab;
    c->active = unit;
}

// The back buffer, as large as fits in the middle of a w x h image: that image.
texture_t* gl_enlarged_back(context_t* c, int w, int h) {
    texture_t* d = &c->front;
    bool fresh = !d->surface || d->w != w || d->h != h;
    if (fresh) gl_surface_make(c, d, w, h, false);
    if (!d->surface) return NULL;
    framebuffer_t f = { .draw = { GL_COLOR_ATTACHMENT0 }, .color = { { .t = d } } }, *before = c->draw_fb;
    GLboolean cm[4];
    memcpy(cm, c->color_mask, 4);
    bool cut = c->on.scissor;
    c->draw_fb = &f;
    c->on.scissor = false;
    memset(c->color_mask, 1, 4);
    if (fresh) { static const GLfloat black[4] = { 0, 0, 0, 1 }; glClearBufferfv(GL_COLOR, 0, black); }
    float x = 1, y = 1, wide = (float)w * (float)c->back.h, high = (float)h * (float)c->back.w;
    if (wide > high) x = high / wide; else y = wide / high;
    // Row 0 is the top one in both images.
    const float r[4] = { -x, -y, 2 * x, 2 * y }, q[4] = { 0, 0, 1, 1 };
    scaled_copy(c, &c->back, d, r, q, GL_LINEAR);
    c->draw_fb = before;
    c->on.scissor = cut;
    memcpy(c->color_mask, cm, 4);
    return d;
}

void glBlitFramebuffer(GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx0, GLint dy0, GLint dx1, GLint dy1, GLbitfield mask, GLenum filter) {
    CTX;
    texture_t *dc, *dd;
    gl_sync_target(c, c->draw_fb);
    if (!gl_fb_targets(c, c->draw_fb, &dc, &dd)) return;
    bool dst_bottom = c->draw_fb != &c->fb0;
    for (int pass = 0; pass < 2; pass++) {
        if (!(mask & (pass ? (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT) : GL_COLOR_BUFFER_BIT))) continue;
        texture_t* d = pass ? dd : dc;
        int sw, sh;
        bool src_bottom;
        texture_t* s = read_source(c, pass, &sw, &sh, &src_bottom);
        if (!s || !d) continue;
        bool plain = sx1 - sx0 == dx1 - dx0 && sy1 - sy0 == dy1 - dy0 && sx1 > sx0 && sy1 > sy0 && !c->on.scissor;
        if (plain) {
            int x0 = sx0, y0 = sy0, x1 = sx1, y1 = sy1, ox = dx0 - sx0, oy = dy0 - sy0;
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > sw) x1 = sw;
            if (y1 > sh) y1 = sh;
            if (x0 + ox < 0) x0 = -ox;
            if (y0 + oy < 0) y0 = -oy;
            if (x1 + ox > d->w) x1 = d->w - ox;
            if (y1 + oy > d->h) y1 = d->h - oy;
            int w = x1 - x0, h = y1 - y0;
            if (w > 0 && h > 0)
                copy_cmd(c, s, 0, x0, src_bottom ? y0 : sh - y0 - h, w, h, d, 0, x0 + ox, dst_bottom ? y0 + oy : d->h - (y0 + oy) - h, src_bottom != dst_bottom);
            continue;
        }
        if (pass) { gl_note("scaled depth blits are not supported"); continue; }
        float dw = (float)d->w, dh = (float)d->h;
        float r[4] = { 2.0f * (float)dx0 / dw - 1.0f, 2.0f * (float)dy0 / dh - 1.0f, 2.0f * (float)(dx1 - dx0) / dw, 2.0f * (float)(dy1 - dy0) / dh };
        float q[4] = { (float)sx0 / (float)sw, (float)sy0 / (float)sh, (float)(sx1 - sx0) / (float)sw, (float)(sy1 - sy0) / (float)sh };
        if (!src_bottom) { q[1] = 1.0f - q[1]; q[3] = -q[3]; }
        scaled_copy(c, s, d, r, q, filter);
    }
}
