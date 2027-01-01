// libGL: shaders, programs, uniforms.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gl_int.h"

#define ERR(code, ...) do { gl_fail(c, code, __VA_ARGS__); return; } while (0)
#define ERR0(code, ...) do { gl_fail(c, code, __VA_ARGS__); return 0; } while (0)

static bool is_shader(const context_t* c, GLuint n) { return n < c->shared->is_shader_cap && c->shared->is_shader[n]; }
static shader_t* shader(context_t* c, GLuint n) {
    shader_t* s = is_shader(c, n) ? table_get(&c->shared->programs, n) : NULL;
    if (!s) gl_fail(c, GL_INVALID_VALUE, "shader %u", n);
    return s;
}
static program_t* program(context_t* c, GLuint n) {
    program_t* p = is_shader(c, n) ? NULL : table_get(&c->shared->programs, n);
    if (!p) gl_fail(c, n && is_shader(c, n) ? GL_INVALID_OPERATION : GL_INVALID_VALUE, "program %u", n);
    return p;
}
static void mark(context_t* c, GLuint n, bool shader) {
    shared_t* s = c->shared;
    if (n >= s->is_shader_cap) {
        if (!shader) return;
        GLuint cap = n + 256;
        uint8_t* p = realloc(s->is_shader, cap);
        if (!p) abort();
        memset(p + s->is_shader_cap, 0, cap - s->is_shader_cap);
        s->is_shader = p;
        s->is_shader_cap = cap;
    }
    s->is_shader[n] = shader;
}

GLuint glCreateShader(GLenum type) {
    CTX0;
    if (type != GL_VERTEX_SHADER && type != GL_FRAGMENT_SHADER) ERR0(GL_INVALID_ENUM, "shader type 0x%x is not supported", type);
    shader_t* s = calloc(1, sizeof(*s));
    if (!s) ERR0(GL_OUT_OF_MEMORY, "glCreateShader");
    s->name = table_new(&c->shared->programs);
    s->type = type;
    table_set(&c->shared->programs, s->name, s);
    mark(c, s->name, true);
    return s->name;
}
static void shader_drop(context_t* c, shader_t* s) {
    if (!s->deleted || s->refs) return;
    mark(c, s->name, false);
    table_set(&c->shared->programs, s->name, NULL);
    if (s->unit) glsl_unit_free(s->unit);
    free(s->source);
    free(s->log);
    free(s);
}
void glDeleteShader(GLuint n) { CTX; if (!n) return; shader_t* s = shader(c, n); if (s) { s->deleted = true; shader_drop(c, s); } }
GLboolean glIsShader(GLuint n) { CTX0; return is_shader(c, n); }

void glShaderSource(GLuint n, GLsizei count, const GLchar* const* text, const GLint* len) {
    CTX;
    shader_t* s = shader(c, n);
    if (!s) return;
    size_t total = 1;
    for (int i = 0; i < count; i++) total += len && len[i] >= 0 ? (size_t)len[i] : strlen(text[i]);
    char* p = malloc(total);
    if (!p) ERR(GL_OUT_OF_MEMORY, "glShaderSource");
    size_t at = 0;
    for (int i = 0; i < count; i++) { size_t l = len && len[i] >= 0 ? (size_t)len[i] : strlen(text[i]); memcpy(p + at, text[i], l); at += l; }
    p[at] = 0;
    free(s->source);
    s->source = p;
}
void glCompileShader(GLuint n) {
    CTX;
    shader_t* s = shader(c, n);
    if (!s) return;
    if (s->unit) glsl_unit_free(s->unit);
    free(s->log);
    s->log = NULL;
    s->unit = glsl_parse(s->type == GL_FRAGMENT_SHADER, s->source ? s->source : "", &s->log);
    if (!s->unit) gl_note("shader %u does not compile: %s", n, s->log ? s->log : "");
}
static void text_out(const char* s, GLsizei n, GLsizei* len, GLchar* out) {
    size_t l = s ? strlen(s) : 0;
    if (n <= 0 || !out) { if (len) *len = 0; return; }
    if (l > (size_t)n - 1) l = (size_t)n - 1;
    if (l) memcpy(out, s, l);
    out[l] = 0;
    if (len) *len = (GLsizei)l;
}
static GLint text_len(const char* s) { return s && *s ? (GLint)strlen(s) + 1 : 0; }
void glGetShaderiv(GLuint n, GLenum what, GLint* out) {
    CTX;
    shader_t* s = shader(c, n);
    if (!s) return;
    switch (what) {
        case GL_SHADER_TYPE: *out = (GLint)s->type; break;
        case GL_DELETE_STATUS: *out = s->deleted; break;
        case GL_COMPILE_STATUS: *out = s->unit != NULL; break;
        case GL_INFO_LOG_LENGTH: *out = text_len(s->log); break;
        case GL_SHADER_SOURCE_LENGTH: *out = text_len(s->source); break;
        default: ERR(GL_INVALID_ENUM, "glGetShaderiv 0x%x", what);
    }
}
void glGetShaderInfoLog(GLuint n, GLsizei size, GLsizei* len, GLchar* out) { CTX; shader_t* s = shader(c, n); if (s) text_out(s->log, size, len, out); }
void glGetShaderSource(GLuint n, GLsizei size, GLsizei* len, GLchar* out) { CTX; shader_t* s = shader(c, n); if (s) text_out(s->source, size, len, out); }
void glReleaseShaderCompiler(void) {}
void glGetShaderPrecisionFormat(GLenum a, GLenum b, GLint* range, GLint* precision) { (void)a; (void)b; range[0] = range[1] = 127; *precision = 23; }

GLuint glCreateProgram(void) {
    CTX0;
    program_t* p = calloc(1, sizeof(*p));
    if (!p) ERR0(GL_OUT_OF_MEMORY, "glCreateProgram");
    p->name = table_new(&c->shared->programs);
    table_set(&c->shared->programs, p->name, p);
    return p->name;
}

static void unlink_program(context_t* c, program_t* p) {
    if (p->gpu) {
        gl_submit(c);
        syscall_gpu_request_t r = { .op = SYS_GPU_DESTROY_PROGRAM, .handle = p->gpu };
        gl_gpu(&r);
        p->gpu = 0;
    }
    if (p->linked || p->p.log) glsl_program_free(&p->p);
    memset(&p->p, 0, sizeof(p->p));
    p->linked = false;
    free(p->locations); free(p->first_location); free(p->regs); free(p->builtin); free(p->log);
    p->locations = NULL; p->first_location = NULL; p->regs = NULL; p->builtin = NULL; p->log = NULL;
    p->nlocations = 0;
    c->sent.program = NULL;
}
void gl_program_free(context_t* c, program_t* p) {
    unlink_program(c, p);
    for (int i = 0; i < p->nshaders; i++) { p->shaders[i]->refs--; shader_drop(c, p->shaders[i]); }
    for (int i = 0; i < p->nbindings; i++) free((char*)p->bindings[i].name);
    free(p->bindings);
    free(p);
}
void gl_shader_free(context_t* c, void* shader) {
    shader_t* s = shader;
    s->deleted = true;
    s->refs = 0;
    shader_drop(c, s);
}
void glDeleteProgram(GLuint n) {
    CTX;
    if (!n) return;
    program_t* p = program(c, n);
    if (!p) return;
    p->deleted = true;
    if (c->program == p) return;
    table_set(&c->shared->programs, n, NULL);
    gl_program_free(c, p);
}
GLboolean glIsProgram(GLuint n) { CTX0; return !is_shader(c, n) && table_get(&c->shared->programs, n); }

void glAttachShader(GLuint pn, GLuint sn) {
    CTX;
    program_t* p = program(c, pn);
    shader_t* s = p ? shader(c, sn) : NULL;
    if (!s) return;
    for (int i = 0; i < p->nshaders; i++) if (p->shaders[i] == s) ERR(GL_INVALID_OPERATION, "the shader is attached already");
    if (p->nshaders == 16) ERR(GL_INVALID_OPERATION, "too many shaders");
    p->shaders[p->nshaders++] = s;
    s->refs++;
}
void glDetachShader(GLuint pn, GLuint sn) {
    CTX;
    program_t* p = program(c, pn);
    shader_t* s = p ? shader(c, sn) : NULL;
    if (!s) return;
    for (int i = 0; i < p->nshaders; i++) {
        if (p->shaders[i] != s) continue;
        memmove(&p->shaders[i], &p->shaders[i + 1], (size_t)(p->nshaders - i - 1) * sizeof(p->shaders[0]));
        p->nshaders--;
        s->refs--;
        shader_drop(c, s);
        return;
    }
    ERR(GL_INVALID_OPERATION, "the shader is not attached");
}
void glGetAttachedShaders(GLuint n, GLsizei max, GLsizei* count, GLuint* out) {
    CTX;
    program_t* p = program(c, n);
    if (!p) return;
    int k = p->nshaders < max ? p->nshaders : max;
    for (int i = 0; i < k; i++) out[i] = p->shaders[i]->name;
    if (count) *count = k;
}
void glBindAttribLocation(GLuint n, GLuint index, const GLchar* name) {
    CTX;
    program_t* p = program(c, n);
    if (!p) return;
    if (index >= ATTRIBS) ERR(GL_INVALID_VALUE, "glBindAttribLocation: %u", index);
    for (int i = 0; i < p->nbindings; i++) if (!strcmp(p->bindings[i].name, name)) { p->bindings[i].location = (int)index; return; }
    glsl_binding_t* b = realloc(p->bindings, (size_t)(p->nbindings + 1) * sizeof(*b));
    if (!b) ERR(GL_OUT_OF_MEMORY, "glBindAttribLocation");
    p->bindings = b;
    b[p->nbindings++] = (glsl_binding_t){ strdup(name), (int)index };
}
void glBindFragDataLocation(GLuint n, GLuint color, const GLchar* name) { (void)n; (void)color; (void)name; }
GLint glGetFragDataLocation(GLuint n, const GLchar* name) { (void)n; (void)name; return 0; }
void glBindFragDataLocationIndexed(GLuint n, GLuint color, GLuint index, const GLchar* name) { (void)n; (void)color; (void)index; (void)name; }
GLint glGetFragDataIndex(GLuint n, const GLchar* name) { (void)n; (void)name; return 0; }
void glProgramParameteri(GLuint n, GLenum what, GLint v) { (void)n; (void)what; (void)v; }

void gl_reg_set(program_t* p, int reg, const float* v, int comps) {
    if (reg < 0 || reg >= p->p.registers) return;
    if (!memcmp(p->regs[reg], v, (size_t)comps * 4)) return;
    memcpy(p->regs[reg], v, (size_t)comps * 4);
    if (reg < p->dirty_lo) p->dirty_lo = reg;
    if (reg > p->dirty_hi) p->dirty_hi = reg;
}

static bool finish_link(program_t* p, glsl_unit_t* const* units, int count) {
    bool ok = glsl_link(units, count, p->bindings, p->nbindings, &p->p);
    p->log = strdup(p->p.log ? p->p.log : "");
    if (!ok) { gl_note("program %u does not link: %s", p->name, p->log); return false; }
    syscall_gpu_request_t r = { .op = SYS_GPU_CREATE_PROGRAM, .data = p->p.blob, .bytes = p->p.bytes };
    if (gl_gpu(&r)) {
        free(p->log);
        p->log = strdup("the kernel refused the program (too large?)");
        gl_note("program %u: %s", p->name, p->log);
        glsl_program_free(&p->p);
        memset(&p->p, 0, sizeof(p->p));
        return false;
    }
    p->gpu = r.handle;
    int n = 0;
    const glsl_program_t* g = &p->p;
    for (int i = 0; i < g->uniform_count; i++) n += g->uniforms[i].count;
    p->locations = calloc((size_t)n + 1, sizeof(location_t));
    p->first_location = calloc((size_t)g->uniform_count + 1, sizeof(int));
    p->builtin = calloc((size_t)g->uniform_count + 1, sizeof(int));
    p->regs = calloc((size_t)g->registers + 1, 16);
    if (!p->locations || !p->first_location || !p->builtin || !p->regs) abort();
    p->any_builtin = false;
    memset(p->units, 0, sizeof(p->units));
    memset(p->kinds, 0, sizeof(p->kinds));
    memset(p->block_seen, 0, sizeof(p->block_seen));
    for (int i = 0; i < 32; i++) p->block_binding[i] = 0;
    for (int i = 0; i < g->uniform_count; i++) {
        const glsl_uniform_t* u = &g->uniforms[i];
        p->first_location[i] = -1;
        if (!strncmp(u->name, "gl_", 3)) { p->builtin[i] = gl_builtin_code(u->name); p->any_builtin = true; continue; }
        if (u->block >= 0) continue;
        p->first_location[i] = p->nlocations;
        for (int k = 0; k < u->count; k++) p->locations[p->nlocations++] = (location_t){ i, k };
        if (u->base == GLSL_SAMPLER) { for (int k = 0; k < u->count; k++) if (u->reg + k < (int)FGPU_TEXTURE_UNITS) p->kinds[u->reg + k] = 1 + u->sampler; }
        else for (int k = 0; k < u->cols; k++) memcpy(p->regs[u->reg + k], u->init + k * u->rows, (size_t)u->rows * 4);
    }
    p->dirty_lo = 0;
    p->dirty_hi = g->registers - 1;
    p->linked = true;
    return true;
}

bool gl_link(context_t* c, program_t* p) {
    unlink_program(c, p);
    glsl_unit_t* units[18];
    glsl_unit_t* extra = NULL;
    int n = 0, stages = 0;
    for (int i = 0; i < p->nshaders; i++) {
        if (!p->shaders[i]->unit) { p->log = strdup("a shader has not been compiled"); return false; }
        units[n++] = p->shaders[i]->unit;
        stages |= p->shaders[i]->type == GL_FRAGMENT_SHADER ? 2 : 1;
    }
    if (!stages) { p->log = strdup("no shaders"); return false; }
    if (stages != 3) {          // the other half is the fixed pipeline
        int stage = stages == 1 ? GLSL_FRAGMENT : GLSL_VERTEX;
        char *log = NULL, *src = gl_fixed_source(c, stage);
        extra = units[n++] = glsl_parse(stage, src, &log);
        free(src);
        if (!extra) { p->log = log; return false; }
        free(log);
    }
    bool ok = finish_link(p, units, n);
    if (extra) glsl_unit_free(extra);
    return ok;
}
program_t* gl_internal_program(context_t* c, const char* vs, const char* fs) {
    program_t* p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    char *l0 = NULL, *l1 = NULL;
    glsl_binding_t v = { "v", 0 };
    glsl_unit_t* u[2] = { glsl_parse(GLSL_VERTEX, vs, &l0), glsl_parse(GLSL_FRAGMENT, fs, &l1) };
    p->bindings = &v;
    p->nbindings = 1;
    if (!u[0] || !u[1]) gl_note("internal shader: %s%s\n%s\n%s", l0 ? l0 : "", l1 ? l1 : "", vs, fs);
    bool ok = u[0] && u[1] && finish_link(p, u, 2);
    p->bindings = NULL;
    p->nbindings = 0;
    for (int i = 0; i < 2; i++) if (u[i]) glsl_unit_free(u[i]);
    free(l0);
    free(l1);
    if (!ok) { gl_program_free(c, p); return NULL; }
    return p;
}

void glLinkProgram(GLuint n) { CTX; program_t* p = program(c, n); if (p) gl_link(c, p); }
void glValidateProgram(GLuint n) { CTX; program_t* p = program(c, n); if (p) p->validated = true; }
void glUseProgram(GLuint n) {
    CTX;
    program_t* p = n ? program(c, n) : NULL;
    if (n && !p) return;
    if (p && !p->linked) ERR(GL_INVALID_OPERATION, "program %u is not linked", n);
    program_t* old = c->program;
    c->program = p;
    if (old && old != p && old->deleted) { table_set(&c->shared->programs, old->name, NULL); gl_program_free(c, old); }
}

static GLenum type_of(const glsl_uniform_t* u) {
    static const GLenum f[5] = { 0, GL_FLOAT, GL_FLOAT_VEC2, GL_FLOAT_VEC3, GL_FLOAT_VEC4 }, i[5] = { 0, GL_INT, GL_INT_VEC2, GL_INT_VEC3, GL_INT_VEC4 };
    static const GLenum b[5] = { 0, GL_BOOL, GL_BOOL_VEC2, GL_BOOL_VEC3, GL_BOOL_VEC4 }, n[5] = { 0, GL_UNSIGNED_INT, GL_UNSIGNED_INT_VEC2, GL_UNSIGNED_INT_VEC3, GL_UNSIGNED_INT_VEC4 };
    static const GLenum m[3][3] = { { GL_FLOAT_MAT2, GL_FLOAT_MAT2x3, GL_FLOAT_MAT2x4 }, { GL_FLOAT_MAT3x2, GL_FLOAT_MAT3, GL_FLOAT_MAT3x4 }, { GL_FLOAT_MAT4x2, GL_FLOAT_MAT4x3, GL_FLOAT_MAT4 } };
    if (u->base == GLSL_SAMPLER) return u->sampler == GLSL_SAMPLER_1D ? GL_SAMPLER_1D : u->sampler == GLSL_SAMPLER_2D_SHADOW ? GL_SAMPLER_2D_SHADOW : u->sampler == GLSL_SAMPLER_RECT ? GL_SAMPLER_2D_RECT : GL_SAMPLER_2D;
    if (u->cols > 1) return m[u->cols - 2][u->rows - 2];
    return u->base == GLSL_FLOAT ? f[u->rows] : u->base == GLSL_INT ? i[u->rows] : u->base == GLSL_UINT ? n[u->rows] : b[u->rows];
}
static const char* uniform_name(const glsl_uniform_t* u, char buf[256]) { snprintf(buf, 256, u->is_array ? "%s[0]" : "%s", u->name); return buf; }

void glGetProgramiv(GLuint n, GLenum what, GLint* out) {
    CTX;
    program_t* p = program(c, n);
    if (!p) return;
    const glsl_program_t* g = &p->p;
    GLint len = 0;
    switch (what) {
        case GL_DELETE_STATUS: *out = p->deleted; break;
        case GL_LINK_STATUS: *out = p->linked; break;
        case GL_VALIDATE_STATUS: *out = p->linked; break;
        case GL_INFO_LOG_LENGTH: *out = text_len(p->log); break;
        case GL_ATTACHED_SHADERS: *out = p->nshaders; break;
        case GL_ACTIVE_ATTRIBUTES: *out = g->attrib_count; break;
        case GL_ACTIVE_ATTRIBUTE_MAX_LENGTH: for (int i = 0; i < g->attrib_count; i++) { GLint l = (GLint)strlen(g->attribs[i].name) + 1; if (l > len) len = l; } *out = len; break;
        case GL_ACTIVE_UNIFORMS: *out = g->uniform_count; break;
        case GL_ACTIVE_UNIFORM_MAX_LENGTH: for (int i = 0; i < g->uniform_count; i++) { GLint l = (GLint)strlen(g->uniforms[i].name) + 4; if (l > len) len = l; } *out = len; break;
        case GL_ACTIVE_UNIFORM_BLOCKS: *out = g->block_count; break;
        case GL_ACTIVE_UNIFORM_BLOCK_MAX_NAME_LENGTH: for (int i = 0; i < g->block_count; i++) { GLint l = (GLint)strlen(g->blocks[i].name) + 1; if (l > len) len = l; } *out = len; break;
        case GL_PROGRAM_BINARY_LENGTH: case GL_TRANSFORM_FEEDBACK_VARYINGS: case GL_TRANSFORM_FEEDBACK_VARYING_MAX_LENGTH: case GL_GEOMETRY_VERTICES_OUT: *out = 0; break;
        default: ERR(GL_INVALID_ENUM, "glGetProgramiv 0x%x", what);
    }
}
void glGetProgramInfoLog(GLuint n, GLsizei size, GLsizei* len, GLchar* out) { CTX; program_t* p = program(c, n); if (p) text_out(p->log, size, len, out); }

GLint glGetAttribLocation(GLuint n, const GLchar* name) {
    CTX0;
    program_t* p = program(c, n);
    if (!p) return -1;
    if (!p->linked) { gl_fail(c, GL_INVALID_OPERATION, "the program is not linked"); return -1; }
    for (int i = 0; i < p->p.attrib_count; i++) if (!strcmp(p->p.attribs[i].name, name) && strncmp(name, "gl_", 3)) return p->p.attribs[i].location;
    return -1;
}
GLint glGetUniformLocation(GLuint n, const GLchar* name) {
    CTX0;
    program_t* p = program(c, n);
    if (!p) return -1;
    if (!p->linked) { gl_fail(c, GL_INVALID_OPERATION, "the program is not linked"); return -1; }
    size_t l = strlen(name);
    int element = 0;
    bool index = false;
    if (l > 3 && name[l - 1] == ']') {
        const char* b = strrchr(name, '[');
        if (!b) return -1;
        element = atoi(b + 1);
        l = (size_t)(b - name);
        index = true;
    }
    for (int i = 0; i < p->p.uniform_count; i++) {
        const glsl_uniform_t* u = &p->p.uniforms[i];
        if (strlen(u->name) != l || memcmp(u->name, name, l) || p->first_location[i] < 0) continue;
        if ((index && !u->is_array) || element < 0 || element >= u->count) return -1;
        return p->first_location[i] + element;
    }
    return -1;
}
void glGetActiveUniform(GLuint n, GLuint i, GLsizei size, GLsizei* len, GLint* count, GLenum* type, GLchar* name) {
    CTX;
    program_t* p = program(c, n);
    if (!p) return;
    if (i >= (GLuint)p->p.uniform_count) ERR(GL_INVALID_VALUE, "glGetActiveUniform %u", i);
    char buf[256];
    const glsl_uniform_t* u = &p->p.uniforms[i];
    text_out(uniform_name(u, buf), size, len, name);
    *count = u->count;
    *type = type_of(u);
}
void glGetActiveUniformName(GLuint n, GLuint i, GLsizei size, GLsizei* len, GLchar* name) { GLint a; GLenum t; glGetActiveUniform(n, i, size, len, &a, &t, name); }
void glGetActiveAttrib(GLuint n, GLuint i, GLsizei size, GLsizei* len, GLint* count, GLenum* type, GLchar* name) {
    CTX;
    program_t* p = program(c, n);
    if (!p) return;
    if (i >= (GLuint)p->p.attrib_count) ERR(GL_INVALID_VALUE, "glGetActiveAttrib %u", i);
    const glsl_attrib_t* a = &p->p.attribs[i];
    text_out(a->name, size, len, name);
    glsl_uniform_t u = { .base = a->base, .rows = a->rows, .cols = a->cols };
    *count = 1;
    *type = type_of(&u);
}

/* ---- uniforms ---- */

// Elements past the end of an array are dropped.
static GLsizei clip(const program_t* p, GLint loc, GLsizei count) {
    if (loc < 0 || loc >= p->nlocations) return count ? 1 : 0;
    int left = p->p.uniforms[p->locations[loc].uniform].count - p->locations[loc].element;
    return count > left && p->p.uniforms[p->locations[loc].uniform].is_array ? left : count;
}

// Writes `count` elements of comps x cols numbers given as floats.
static void set_floats(context_t* c, program_t* p, GLint loc, GLsizei count, const float* v, int comps, int cols) {
    if (loc < 0) return;
    if (loc >= p->nlocations) ERR(GL_INVALID_OPERATION, "uniform location %d", loc);
    location_t l = p->locations[loc];
    const glsl_uniform_t* u = &p->p.uniforms[l.uniform];
    if (u->base == GLSL_SAMPLER) {
        for (int i = 0; i < count && l.element + i < u->count; i++) {
            int s = u->reg + l.element + i;
            if (s < (int)FGPU_TEXTURE_UNITS && v[i] >= 0 && v[i] < UNITS) p->units[s] = (int)v[i];
        }
        return;
    }
    if (u->rows != comps || u->cols != cols) ERR(GL_INVALID_OPERATION, "uniform '%s' has another type", u->name);
    if (count > 1 && !u->is_array) ERR(GL_INVALID_OPERATION, "uniform '%s' is not an array", u->name);
    for (int i = 0; i < count && l.element + i < u->count; i++)
        for (int k = 0; k < cols; k++, v += comps) {
            float f[4] = { 0 };
            for (int j = 0; j < comps; j++) f[j] = u->base == GLSL_BOOL ? (v[j] != 0.0f) : v[j];
            gl_reg_set(p, u->reg + (l.element + i) * cols + k, f, comps);
        }
}
static program_t* used(context_t* c) { if (!c->program) gl_fail(c, GL_INVALID_OPERATION, "glUniform without a program"); return c->program; }
static void set_ints(context_t* c, program_t* p, GLint loc, GLsizei count, const GLint* v, int comps, bool is_unsigned) {
    float f[64];
    int n = 0;
    count = clip(p, loc, count);
    for (int i = 0; i < count; i += n) {
        n = count - i < 16 ? count - i : 16;
        for (int k = 0; k < n * comps; k++) f[k] = is_unsigned ? (float)(GLuint)v[i * comps + k] : (float)v[i * comps + k];
        if (loc < 0) return;
        set_floats(c, p, loc + i, n, f, comps, 1);
    }
}
#define U_F(n, args, ...) void glUniform##n##f args { CTX; if (!used(c)) return; const float v[] = { __VA_ARGS__ }; set_floats(c, c->program, loc, 1, v, n, 1); } 
#define U_I(n, args, ...) void glUniform##n##i args { CTX; if (!used(c)) return; const GLint v[] = { __VA_ARGS__ }; set_ints(c, c->program, loc, 1, v, n, false); }
#define U_U(n, args, ...) void glUniform##n##ui args { CTX; if (!used(c)) return; const GLint v[] = { __VA_ARGS__ }; set_ints(c, c->program, loc, 1, v, n, true); }
U_F(1, (GLint loc, GLfloat a), a)
U_F(2, (GLint loc, GLfloat a, GLfloat b), a, b)
U_F(3, (GLint loc, GLfloat a, GLfloat b, GLfloat d), a, b, d)
U_F(4, (GLint loc, GLfloat a, GLfloat b, GLfloat d, GLfloat e), a, b, d, e)
U_I(1, (GLint loc, GLint a), a)
U_I(2, (GLint loc, GLint a, GLint b), a, b)
U_I(3, (GLint loc, GLint a, GLint b, GLint d), a, b, d)
U_I(4, (GLint loc, GLint a, GLint b, GLint d, GLint e), a, b, d, e)
U_U(1, (GLint loc, GLuint a), (GLint)a)
U_U(2, (GLint loc, GLuint a, GLuint b), (GLint)a, (GLint)b)
U_U(3, (GLint loc, GLuint a, GLuint b, GLuint d), (GLint)a, (GLint)b, (GLint)d)
U_U(4, (GLint loc, GLuint a, GLuint b, GLuint d, GLuint e), (GLint)a, (GLint)b, (GLint)d, (GLint)e)
#define U_V(n) \
    void glUniform##n##fv(GLint loc, GLsizei count, const GLfloat* v) { CTX; if (used(c)) set_floats(c, c->program, loc, count, v, n, 1); } \
    void glUniform##n##iv(GLint loc, GLsizei count, const GLint* v) { CTX; if (used(c)) set_ints(c, c->program, loc, count, v, n, false); } \
    void glUniform##n##uiv(GLint loc, GLsizei count, const GLuint* v) { CTX; if (used(c)) set_ints(c, c->program, loc, count, (const GLint*)v, n, true); }
U_V(1) U_V(2) U_V(3) U_V(4)
static void matrices(GLint loc, GLsizei count, GLboolean transpose, const GLfloat* v, int cols, int rows) {
    CTX;
    if (!used(c)) return;
    if (!transpose) { set_floats(c, c->program, loc, count, v, rows, cols); return; }
    count = clip(c->program, loc, count);
    for (int i = 0; i < count && loc >= 0; i++) {
        float m[16];
        for (int a = 0; a < cols; a++) for (int b = 0; b < rows; b++) m[a * rows + b] = v[i * cols * rows + b * cols + a];
        set_floats(c, c->program, loc + i, 1, m, rows, cols);
    }
}
#define U_M(name, cols, rows) void glUniformMatrix##name##fv(GLint loc, GLsizei n, GLboolean t, const GLfloat* v) { matrices(loc, n, t, v, cols, rows); }
U_M(2, 2, 2) U_M(3, 3, 3) U_M(4, 4, 4) U_M(2x3, 2, 3) U_M(3x2, 3, 2) U_M(2x4, 2, 4) U_M(4x2, 4, 2) U_M(3x4, 3, 4) U_M(4x3, 4, 3)

void glGetUniformfv(GLuint n, GLint loc, GLfloat* out) {
    CTX;
    program_t* p = program(c, n);
    if (!p) return;
    if (loc < 0 || loc >= p->nlocations) ERR(GL_INVALID_OPERATION, "uniform location %d", loc);
    location_t l = p->locations[loc];
    const glsl_uniform_t* u = &p->p.uniforms[l.uniform];
    if (u->base == GLSL_SAMPLER) { *out = (GLfloat)p->units[u->reg + l.element]; return; }
    for (int k = 0; k < u->cols; k++) memcpy(out + k * u->rows, p->regs[u->reg + l.element * u->cols + k], (size_t)u->rows * 4);
}
void glGetUniformiv(GLuint n, GLint loc, GLint* out) {
    CTX;
    program_t* p = program(c, n);
    if (!p || loc < 0 || loc >= p->nlocations) return;
    const glsl_uniform_t* u = &p->p.uniforms[p->locations[loc].uniform];
    float f[16] = { 0 };
    glGetUniformfv(n, loc, f);
    for (int i = 0; i < (u->base == GLSL_SAMPLER ? 1 : u->cols * u->rows); i++) out[i] = (GLint)f[i];
}
void glGetUniformuiv(GLuint n, GLint loc, GLuint* out) { glGetUniformiv(n, loc, (GLint*)out); }

/* ---- uniform blocks ---- */

GLuint glGetUniformBlockIndex(GLuint n, const GLchar* name) {
    CTX0;
    program_t* p = program(c, n);
    if (p) for (int i = 0; i < p->p.block_count; i++) if (!strcmp(p->p.blocks[i].name, name)) return (GLuint)i;
    return GL_INVALID_INDEX;
}
void glUniformBlockBinding(GLuint n, GLuint block, GLuint binding) {
    CTX;
    program_t* p = program(c, n);
    if (!p) return;
    if (block >= (GLuint)p->p.block_count || block >= 32 || binding >= 36) ERR(GL_INVALID_VALUE, "glUniformBlockBinding");
    p->block_binding[block] = (int)binding;
}
void glGetActiveUniformBlockName(GLuint n, GLuint b, GLsizei size, GLsizei* len, GLchar* out) { CTX; program_t* p = program(c, n); if (p && b < (GLuint)p->p.block_count) text_out(p->p.blocks[b].name, size, len, out); }
void glGetActiveUniformBlockiv(GLuint n, GLuint b, GLenum what, GLint* out) {
    CTX;
    program_t* p = program(c, n);
    if (!p) return;
    if (b >= (GLuint)p->p.block_count) ERR(GL_INVALID_VALUE, "uniform block %u", b);
    int k = 0;
    switch (what) {
        case GL_UNIFORM_BLOCK_BINDING: *out = p->block_binding[b]; break;
        case GL_UNIFORM_BLOCK_DATA_SIZE: *out = p->p.blocks[b].size; break;
        case GL_UNIFORM_BLOCK_NAME_LENGTH: *out = (GLint)strlen(p->p.blocks[b].name) + 1; break;
        case GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS: for (int i = 0; i < p->p.uniform_count; i++) if (p->p.uniforms[i].block == (int)b) k++; *out = k; break;
        case GL_UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES: for (int i = 0; i < p->p.uniform_count; i++) if (p->p.uniforms[i].block == (int)b) out[k++] = i; break;
        case GL_UNIFORM_BLOCK_REFERENCED_BY_VERTEX_SHADER: case GL_UNIFORM_BLOCK_REFERENCED_BY_FRAGMENT_SHADER: *out = 1; break;
        default: *out = 0;
    }
}
void glGetUniformIndices(GLuint n, GLsizei count, const GLchar* const* names, GLuint* out) {
    CTX;
    program_t* p = program(c, n);
    if (!p) return;
    for (int k = 0; k < count; k++) {
        out[k] = GL_INVALID_INDEX;
        size_t l = strlen(names[k]);
        if (l > 3 && !strcmp(names[k] + l - 3, "[0]")) l -= 3;
        for (int i = 0; i < p->p.uniform_count; i++) if (strlen(p->p.uniforms[i].name) == l && !memcmp(p->p.uniforms[i].name, names[k], l)) out[k] = (GLuint)i;
    }
}
void glGetActiveUniformsiv(GLuint n, GLsizei count, const GLuint* index, GLenum what, GLint* out) {
    CTX;
    program_t* p = program(c, n);
    if (!p) return;
    for (int k = 0; k < count; k++) {
        if (index[k] >= (GLuint)p->p.uniform_count) ERR(GL_INVALID_VALUE, "uniform %u", index[k]);
        const glsl_uniform_t* u = &p->p.uniforms[index[k]];
        switch (what) {
            case GL_UNIFORM_TYPE: out[k] = (GLint)type_of(u); break;
            case GL_UNIFORM_SIZE: out[k] = u->count; break;
            case GL_UNIFORM_NAME_LENGTH: out[k] = (GLint)strlen(u->name) + (u->is_array ? 4 : 1); break;
            case GL_UNIFORM_BLOCK_INDEX: out[k] = u->block; break;
            case GL_UNIFORM_OFFSET: out[k] = u->block < 0 ? -1 : u->offset; break;
            case GL_UNIFORM_ARRAY_STRIDE: out[k] = u->block < 0 ? -1 : u->is_array ? u->stride : 0; break;
            case GL_UNIFORM_MATRIX_STRIDE: out[k] = u->block < 0 ? -1 : u->cols > 1 ? 16 : 0; break;
            default: out[k] = 0;
        }
    }
}

// The bound buffers' bytes become registers.
void gl_program_blocks(context_t* c, program_t* p) {
    for (int b = 0; b < p->p.block_count && b < 32; b++) {
        int at = p->block_binding[b];
        buffer_t* buf = c->uniform_bind[at].b;
        size_t off = c->uniform_bind[at].offset;
        if (!buf || off >= buf->size) continue;
        if (p->block_seen[b].b == buf && p->block_seen[b].version == buf->version && p->block_seen[b].offset == off) continue;
        p->block_seen[b].b = buf;
        p->block_seen[b].version = buf->version;
        p->block_seen[b].offset = off;
        const glsl_block_t* k = &p->p.blocks[b];
        size_t size = buf->size - off;
        if (size > (size_t)k->size) size = (size_t)k->size;
        int regs = (k->size + 15) / 16;
        float (*tmp)[4] = calloc((size_t)regs + 1, 16);
        if (!tmp) return;
        memcpy(tmp, buf->data + off, size);
        for (int i = 0; i < p->p.uniform_count; i++) {          // whole numbers are floats in the registers
            const glsl_uniform_t* u = &p->p.uniforms[i];
            if (u->block != b || u->base == GLSL_FLOAT) continue;
            for (int e = 0; e < u->count; e++) {
                int32_t v[4];
                float f[4];
                uint8_t* q = (uint8_t*)tmp + u->offset + e * u->stride;
                if (u->offset + e * u->stride + u->rows * 4 > regs * 16) break;
                memcpy(v, q, (size_t)u->rows * 4);
                for (int j = 0; j < u->rows; j++) f[j] = u->base == GLSL_BOOL ? (v[j] != 0) : u->base == GLSL_UINT ? (float)(uint32_t)v[j] : (float)v[j];
                memcpy(q, f, (size_t)u->rows * 4);
            }
        }
        for (int i = 0; i < regs; i++) gl_reg_set(p, k->reg + i, tmp[i], 4);
        free(tmp);
    }
}

/* ---- the first shader extension's names that changed their meaning ---- */

void glDeleteObjectARB(GLhandleARB n) { CTX; if (is_shader(c, n)) glDeleteShader(n); else glDeleteProgram(n); }
GLhandleARB glGetHandleARB(GLenum what) { (void)what; CTX0; return c->program ? c->program->name : 0; }
void glGetObjectParameterivARB(GLhandleARB n, GLenum what, GLint* out) {
    CTX;
    if (what == GL_OBJECT_TYPE_ARB) *out = is_shader(c, n) ? GL_SHADER_OBJECT_ARB : GL_PROGRAM_OBJECT_ARB;
    else if (what == GL_OBJECT_SUBTYPE_ARB) glGetShaderiv(n, GL_SHADER_TYPE, out);
    else if (is_shader(c, n)) glGetShaderiv(n, what, out);
    else glGetProgramiv(n, what, out);
}
void glGetObjectParameterfvARB(GLhandleARB n, GLenum what, GLfloat* out) { GLint v = 0; glGetObjectParameterivARB(n, what, &v); *out = (GLfloat)v; }
void glGetInfoLogARB(GLhandleARB n, GLsizei size, GLsizei* len, GLcharARB* out) { CTX; if (is_shader(c, n)) glGetShaderInfoLog(n, size, len, out); else glGetProgramInfoLog(n, size, len, out); }
void glGetAttachedObjectsARB(GLhandleARB n, GLsizei max, GLsizei* count, GLhandleARB* out) { glGetAttachedShaders(n, max, count, out); }
