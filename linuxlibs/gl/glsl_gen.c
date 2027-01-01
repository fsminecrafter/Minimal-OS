// GLSL code generation: the syntax tree to FGPU instructions, and linking.
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "glsl_int.h"
#include "fgpu_abi.h"

enum { F_TEMP = FGPU_FILE_TEMP, F_INPUT = FGPU_FILE_INPUT, F_OUTPUT = FGPU_FILE_OUTPUT, F_UNIFORM = FGPU_FILE_UNIFORM,
       F_CONST = FGPU_FILE_CONST, F_SPECIAL = FGPU_FILE_SPECIAL, F_IMM = 14, F_SAMPLER = 15 };

typedef struct {
    uint8_t op, mask, dfile;
    bool dead;
    int dst;                    // register, or the label of a jump
    src_t a, b, c;
    uint32_t raw;               // b word of texture and uniform loads
} inst_t;

typedef struct { const char* name; int reg; bool flat; int slot; } varying_t;
typedef struct { var_t* v; const char* name; type_t* t; int first; int location; } attr_t;

typedef struct {                // both stages
    arena_t a;
    error_t err;
    glsl_program_t* out;
    int cap_uniforms;
    struct { const char* name; type_t* type; val_t val; const block_t* block; } *vars;    // uniforms with registers
    int nvars, cap_vars;
    varying_t* varyings;
    int nvaryings, cap_varyings;
    attr_t attrs[64];
    int nattrs, attr_regs;
    float consts[FGPU_GL_MAX_CONSTANTS][4];
    uint8_t const_used[FGPU_GL_MAX_CONSTANTS];
    int nconsts;
    uint32_t texture_mask;
} link_t;

typedef struct frame {          // the function being put in place
    func_t* f;
    val_t ret;
    int end;                    // label
    bool used;
    struct frame* up;
} frame_t;

typedef struct {
    link_t* L;
    arena_t* a;
    int stage;
    glsl_unit_t* const* units;
    int nunits;
    bool several;               // more than one shader of this stage
    inst_t* code;
    int n, cap;
    bool* isvar;                // vreg belongs to a variable (changes), not to an expression
    int nreg, cap_reg;
    int* labels;
    int nlabels, cap_labels;
    struct { int top, end; }* loops;
    int nloops, cap_loops;
    frame_t* frame;
    int brk, cont;              // labels, -1 = none
    bool dead;                  // after a jump: nothing runs
    int depth;
    uint32_t flags;
    bool point_size;
} gen_t;

#define FAIL(n, ...) glsl_fail(&g->L->err, (n) ? (n)->line : 0, __VA_ARGS__)
#define GROW(ptr, count, cap) do { if ((count) >= (cap)) { (cap) = (cap) ? (cap) * 2 : 64; \
    (ptr) = realloc((ptr), sizeof(*(ptr)) * (size_t)(cap)); if (!(ptr)) abort(); } } while (0)

static const type_t T_FLOAT1 = { .base = B_FLOAT, .rows = 1, .cols = 1 };
static const type_t T_INT1 = { .base = B_INT, .rows = 1, .cols = 1 };
static const type_t T_BOOL1 = { .base = B_BOOL, .rows = 1, .cols = 1 };
static const type_t T_VOID = { .base = B_VOID };

/* ---- operands ---- */

static src_t imm4(float x, float y, float z, float w) {
    return (src_t){ .file = F_IMM, .sw = { 0, 1, 2, 3 }, .v = { x, y, z, w } };
}
static src_t imm(float x) { return imm4(x, x, x, x); }
static src_t reg(int file, int idx) { return (src_t){ .file = (uint8_t)file, .sw = { 0, 1, 2, 3 }, .idx = idx }; }
static bool is_imm(src_t s) { return s.file == F_IMM; }

static src_t swz(src_t s, int x, int y, int z, int w) {
    src_t r = s;
    int i[4] = { x, y, z, w };
    for (int k = 0; k < 4; k++) {
        if (s.file == F_IMM) r.v[k] = s.v[i[k]];
        else r.sw[k] = s.sw[i[k]];
    }
    return r;
}
static src_t splat(src_t s, int c) { return swz(s, c, c, c, c); }
static src_t neg(src_t s) {
    if (s.file == F_IMM) for (int k = 0; k < 4; k++) s.v[k] = -s.v[k];
    else s.neg = !s.neg;
    return s;
}
static src_t absolute(src_t s) {
    if (s.file == F_IMM) { for (int k = 0; k < 4; k++) s.v[k] = fabsf(s.v[k]); }
    else { s.neg = 0; s.abs = 1; }
    return s;
}

static int vreg(gen_t* g, bool var) {
    GROW(g->isvar, g->nreg, g->cap_reg);
    g->isvar[g->nreg] = var;
    return g->nreg++;
}

static inst_t* put(gen_t* g, int op) {
    static inst_t nowhere;
    if (g->dead) return &nowhere;
    GROW(g->code, g->n, g->cap);
    if (g->n > 4 * (int)FGPU_GL_MAX_INSTRUCTIONS) glsl_fail(&g->L->err, 0, "the shader is too long");
    inst_t* i = &g->code[g->n++];
    memset(i, 0, sizeof(*i));
    i->op = (uint8_t)op;
    return i;
}

static int label(gen_t* g) {
    GROW(g->labels, g->nlabels, g->cap_labels);
    g->labels[g->nlabels] = -1;
    return g->nlabels++;
}
static void place(gen_t* g, int l) { g->labels[l] = g->n; g->dead = false; }
static void jump(gen_t* g, int l) { put(g, FGPU_SOP_JMP)->dst = l; }
static void jump_if_zero(gen_t* g, src_t c, int l) {
    inst_t* i = put(g, FGPU_SOP_JZ);
    i->dst = l;
    i->a = splat(c, 0);
}

static int as_int(float x) { return x >= 2147483648.0f ? (int)(unsigned)x : x > -2147483648.0f ? (int)x : 0; }

static bool fold1(int op, float a, float b, float c, float* r) {
    switch (op) {
        case FGPU_SOP_MOV: *r = a; break;
        case FGPU_SOP_ADD: *r = a + b; break;
        case FGPU_SOP_SUB: *r = a - b; break;
        case FGPU_SOP_MUL: *r = a * b; break;
        case FGPU_SOP_DIV: *r = b != 0.0f ? a / b : 0.0f; break;
        case FGPU_SOP_MAD: *r = a * b + c; break;
        case FGPU_SOP_MIN: *r = a < b ? a : b; break;
        case FGPU_SOP_MAX: *r = a > b ? a : b; break;
        case FGPU_SOP_FLOOR: *r = floorf(a); break;
        case FGPU_SOP_FRACT: *r = a - floorf(a); break;
        case FGPU_SOP_SQRT: *r = a > 0.0f ? sqrtf(a) : 0.0f; break;
        case FGPU_SOP_RSQ: *r = a > 0.0f ? 1.0f / sqrtf(a) : 0.0f; break;
        case FGPU_SOP_EXP2: *r = exp2f(a); break;
        case FGPU_SOP_LOG2: if (!(a > 0.0f)) return false; *r = log2f(a); break;
        case FGPU_SOP_POW: *r = a > 0.0f ? powf(a, b) : 0.0f; break;
        case FGPU_SOP_SIN: *r = sinf(a); break;
        case FGPU_SOP_COS: *r = cosf(a); break;
        case FGPU_SOP_MIX: *r = a + (b - a) * c; break;
        case FGPU_SOP_CLAMP: *r = a < b ? b : a; if (*r > c) *r = c; break;
        case FGPU_SOP_STEP: *r = b < a ? 0.0f : 1.0f; break;
        case FGPU_SOP_SLT: *r = a < b; break;
        case FGPU_SOP_SLE: *r = a <= b; break;
        case FGPU_SOP_SEQ: *r = a == b; break;
        case FGPU_SOP_SNE: *r = a != b; break;
        case FGPU_SOP_SEL: *r = a != 0.0f ? b : c; break;
        case FGPU_SOP_MOD: if (b == 0.0f) return false; *r = a - b * floorf(a / b); break;
        case FGPU_SOP_SIGN: *r = a > 0.0f ? 1.0f : a < 0.0f ? -1.0f : 0.0f; break;
        case FGPU_SOP_TRUNC: *r = truncf(a); break;
        case FGPU_SOP_AND: *r = (float)(as_int(a) & as_int(b)); break;
        case FGPU_SOP_OR: *r = (float)(as_int(a) | as_int(b)); break;
        case FGPU_SOP_XOR: *r = (float)(as_int(a) ^ as_int(b)); break;
        case FGPU_SOP_SHL: *r = (float)(int)((unsigned)as_int(a) << (as_int(b) & 31)); break;
        case FGPU_SOP_SHR: *r = (float)(as_int(a) >> (as_int(b) & 31)); break;
        default: return false;
    }
    return true;
}

static bool all_equal(src_t s, int n, float v) {
    if (!is_imm(s)) return false;
    for (int i = 0; i < n; i++) if (s.v[i] != v) return false;
    return true;
}

// The result of an instruction on n components, in a new register (or known now).
static src_t op3(gen_t* g, int op, int n, src_t a, src_t b, src_t c) {
    bool dot = op == FGPU_SOP_DP2 || op == FGPU_SOP_DP3 || op == FGPU_SOP_DP4;
    if (is_imm(a) && is_imm(b) && is_imm(c)) {
        src_t r = imm(0.0f);
        bool ok = true;
        if (dot) {
            float s = 0.0f;
            for (int i = 0; i < op - FGPU_SOP_DP2 + 2; i++) s += a.v[i] * b.v[i];
            return imm(s);
        }
        for (int i = 0; i < n && ok; i++) ok = fold1(op, a.v[i], b.v[i], c.v[i], &r.v[i]);
        for (int i = n; i < 4; i++) r.v[i] = r.v[n - 1];
        if (ok) return r;
    }
    if (op == FGPU_SOP_MUL) { if (all_equal(a, n, 1.0f)) return b; if (all_equal(b, n, 1.0f)) return a; }
    if (op == FGPU_SOP_ADD) { if (all_equal(a, n, 0.0f)) return b; if (all_equal(b, n, 0.0f)) return a; }
    if (op == FGPU_SOP_SUB && all_equal(b, n, 0.0f)) return a;
    if (op == FGPU_SOP_SEL && is_imm(a)) {
        bool one = true, zero = true;
        for (int i = 0; i < n; i++) { if (a.v[i] != 0.0f) zero = false; else one = false; }
        if (one) return b;
        if (zero) return c;
    }
    int d = vreg(g, false);
    inst_t* i = put(g, op);
    i->dfile = F_TEMP;
    i->dst = d;
    i->mask = (uint8_t)((1 << n) - 1);
    i->a = a;
    i->b = b;
    i->c = c;
    src_t r = reg(F_TEMP, d);
    for (int k = n; k < 4; k++) r.sw[k] = (uint8_t)(n - 1);
    return r;
}
static src_t op2(gen_t* g, int op, int n, src_t a, src_t b) { return op3(g, op, n, a, b, imm(0.0f)); }
static src_t op1(gen_t* g, int op, int n, src_t a) { return op3(g, op, n, a, imm(0.0f), imm(0.0f)); }
#define ADD(n, a, b) op2(g, FGPU_SOP_ADD, n, a, b)
#define SUB(n, a, b) op2(g, FGPU_SOP_SUB, n, a, b)
#define MUL(n, a, b) op2(g, FGPU_SOP_MUL, n, a, b)
#define DIV(n, a, b) op2(g, FGPU_SOP_DIV, n, a, b)
#define MAD(n, a, b, c) op3(g, FGPU_SOP_MAD, n, a, b, c)
#define SEL(n, a, b, c) op3(g, FGPU_SOP_SEL, n, a, b, c)

static void mov_to(gen_t* g, int file, int dst, int mask, src_t s) {
    inst_t* i = put(g, FGPU_SOP_MOV);
    i->dfile = (uint8_t)file;
    i->dst = dst;
    i->mask = (uint8_t)mask;
    i->a = s;
}

static src_t copy(gen_t* g, src_t s, int n) {
    if (s.file == F_SAMPLER || is_imm(s)) return s;
    int d = vreg(g, false);
    mov_to(g, F_TEMP, d, (1 << n) - 1, s);
    src_t r = reg(F_TEMP, d);
    for (int k = n; k < 4; k++) r.sw[k] = (uint8_t)(n - 1);
    return r;
}

/* ---- values ---- */

static bool basic(const type_t* t) { return t->base >= B_BOOL && t->base <= B_FLOAT; }
static bool scalar(const type_t* t) { return basic(t) && t->rows == 1 && t->cols == 1; }
static bool matrix(const type_t* t) { return basic(t) && t->cols > 1; }
static type_t* ty(gen_t* g, int base, int rows) { return glsl_basic(g->a, base, rows, 1); }

static const char* type_name(gen_t* g, const type_t* t) {
    char s[64];
    if (t->base == B_VOID) return "void";
    if (t->base == B_STRUCT) return t->name;
    if (t->base == B_SAMPLER) return "sampler";
    if (t->base == B_ARRAY) snprintf(s, sizeof(s), "%s[%d]", type_name(g, t->elem), t->len);
    else if (t->cols > 1) snprintf(s, sizeof(s), "mat%dx%d", t->cols, t->rows);
    else {
        static const char* const one[] = { "", "bool", "int", "uint", "float" };
        static const char* const many[] = { "", "bvec", "ivec", "uvec", "vec" };
        if (t->rows == 1) snprintf(s, sizeof(s), "%s", one[t->base]);
        else snprintf(s, sizeof(s), "%s%d", many[t->base], t->rows);
    }
    return arena_str(g->a, s, strlen(s));
}

static val_t val(gen_t* g, const type_t* t, int n) {
    val_t v = { (type_t*)t, arena_get(g->a, sizeof(src_t) * (size_t)(n ? n : 1)), n };
    return v;
}
static val_t val1(gen_t* g, const type_t* t, src_t s) {
    val_t v = val(g, t, 1);
    v.r[0] = s;
    return v;
}

// The components of every register of a type, in order.
static void comps_of(const type_t* t, uint8_t* out, int* n) {
    if (t->base == B_ARRAY) for (int i = 0; i < t->len; i++) comps_of(t->elem, out, n);
    else if (t->base == B_STRUCT) for (int i = 0; i < t->nfields; i++) comps_of(t->fields[i].type, out, n);
    else for (int i = 0; i < t->cols; i++) out[(*n)++] = (uint8_t)t->rows;
}
static uint8_t* comps(gen_t* g, const type_t* t) {
    uint8_t* c = arena_get(g->a, (size_t)glsl_regs(t) + 1);
    int n = 0;
    comps_of(t, c, &n);
    return c;
}

static bool changes(gen_t* g, src_t s) { return s.file == F_TEMP && g->isvar[s.idx]; }

// A value that stays what it is when variables are assigned.
static val_t stable(gen_t* g, val_t v) {
    bool any = false;
    for (int i = 0; i < v.n; i++) if (changes(g, v.r[i])) any = true;
    if (!any) return v;
    val_t r = val(g, v.t, v.n);
    uint8_t* c = comps(g, v.t);
    for (int i = 0; i < v.n; i++) r.r[i] = changes(g, v.r[i]) ? copy(g, v.r[i], c[i]) : v.r[i];
    return r;
}

static val_t storage(gen_t* g, type_t* t) {
    val_t v = val(g, t, glsl_regs(t));
    for (int i = 0; i < v.n; i++) v.r[i] = reg(F_TEMP, vreg(g, true));
    return v;
}

static void assign_all(gen_t* g, val_t to, val_t v) {
    uint8_t* c = comps(g, to.t);
    if (to.n > 1) v = stable(g, v);
    for (int i = 0; i < to.n; i++) mov_to(g, F_TEMP, to.r[i].idx, (1 << c[i]) - 1, v.r[i]);
}

static val_t zero(gen_t* g, type_t* t) {
    val_t v = val(g, t, glsl_regs(t));
    for (int i = 0; i < v.n; i++) v.r[i] = imm(0.0f);
    return v;
}

// Conversion of components: numbers are floats already.
static src_t convert(gen_t* g, src_t s, int from, int to, int n) {
    if (to == B_BOOL && from != B_BOOL) return op2(g, FGPU_SOP_SNE, n, s, imm(0.0f));
    if ((to == B_INT || to == B_UINT) && from == B_FLOAT) return op1(g, FGPU_SOP_TRUNC, n, s);
    return s;
}

// The implicit conversions: int, uint to float; int to uint.
static val_t coerce(gen_t* g, const node_t* n, val_t v, const type_t* t) {
    if (glsl_same_type(v.t, t)) { v.t = (type_t*)t; return v; }
    if (basic(v.t) && basic(t) && v.t->rows == t->rows && v.t->cols == t->cols &&
        (v.t->base == B_INT || v.t->base == B_UINT) && t->base != B_BOOL) { v.t = (type_t*)t; return v; }
    FAIL(n, "%s cannot become %s", type_name(g, v.t), type_name(g, t));
}

/* ---- uniforms ---- */

static int align_of(const type_t* t) {
    if (!basic(t) || t->cols > 1) return 16;
    return t->rows == 1 ? 4 : t->rows == 2 ? 8 : 16;
}
static int size_of(const type_t* t);
static int stride_of(const type_t* elem) { return (size_of(elem) + 15) & ~15; }
static int size_of(const type_t* t) {
    if (t->base == B_ARRAY) return stride_of(t->elem) * t->len;
    if (t->base == B_STRUCT) {
        int at = 0;
        for (int i = 0; i < t->nfields; i++) {
            int al = align_of(t->fields[i].type);
            at = ((at + al - 1) & ~(al - 1)) + size_of(t->fields[i].type);
        }
        return (at + 15) & ~15;
    }
    return t->cols > 1 ? t->cols * 16 : t->rows * 4;
}
static int field_at(const type_t* st, int k) {
    int at = 0;
    for (int i = 0;; i++) {
        int al = align_of(st->fields[i].type);
        at = (at + al - 1) & ~(al - 1);
        if (i == k) return at;
        at += size_of(st->fields[i].type);
    }
}

typedef struct { link_t* L; val_t v; int n; int base, block, slot; } place_t;

static glsl_uniform_t* new_uniform(link_t* L, const char* name, const type_t* t, int count, bool array) {
    glsl_program_t* o = L->out;
    GROW(o->uniforms, o->uniform_count, L->cap_uniforms);
    glsl_uniform_t* u = &o->uniforms[o->uniform_count++];
    memset(u, 0, sizeof(*u));
    u->name = strdup(name);
    u->base = t->base;
    u->rows = t->rows;
    u->cols = t->cols;
    u->sampler = t->sampler;
    u->count = count;
    u->is_array = array;
    u->block = -1;
    return u;
}

// Gives every register of a uniform its place. `at` < 0: one register per vector; else std140 bytes.
static void uniform_places(place_t* p, const type_t* t, const char* name, int at, bool list) {
    char s[512];
    if (t->base == B_STRUCT) {
        for (int i = 0; i < t->nfields; i++) {
            snprintf(s, sizeof(s), "%s%s%s", name, name[0] ? "." : "", t->fields[i].name);
            uniform_places(p, t->fields[i].type, s, at < 0 ? -1 : at + field_at(t, i), list);
        }
        return;
    }
    if (t->base == B_ARRAY) {
        bool plain = basic(t->elem) || t->elem->base == B_SAMPLER;
        for (int i = 0; i < t->len; i++) {
            int e = at < 0 ? -1 : at + i * stride_of(t->elem);
            if (plain && !i && list) {
                glsl_uniform_t* u = new_uniform(p->L, name, t->elem, t->len, true);
                u->reg = t->elem->base == B_SAMPLER ? p->slot : at < 0 ? p->base + p->n : p->base + at / 16;
                u->block = p->block;
                u->offset = at;
                u->stride = stride_of(t->elem);
            }
            snprintf(s, sizeof(s), "%s[%d]", name, i);
            uniform_places(p, t->elem, s, e, list && !plain);
        }
        return;
    }
    if (list) {
        glsl_uniform_t* u = new_uniform(p->L, name, t, 1, false);
        u->reg = t->base == B_SAMPLER ? p->slot : at < 0 ? p->base + p->n : p->base + at / 16;
        u->block = p->block;
        u->offset = at;
    }
    if (t->base == B_SAMPLER) {
        src_t r = reg(F_SAMPLER, p->slot++);
        r.sw[0] = (uint8_t)t->sampler;
        p->v.r[p->n++] = r;
        return;
    }
    for (int c = 0; c < t->cols; c++) {
        src_t r = reg(F_UNIFORM, at < 0 ? p->base + p->n : p->base + at / 16 + c);
        if (at >= 0) for (int k = 0; k < 4; k++) { int q = (at & 15) / 4 + k; r.sw[k] = (uint8_t)(q > 3 ? 3 : q); }
        p->v.r[p->n++] = r;
    }
}

static val_t gen_expr(gen_t* g, node_t* n);

static void uniform_init(gen_t* g, int first, val_t v) {
    glsl_program_t* o = g->L->out;
    if (first >= o->uniform_count) return;
    glsl_uniform_t* u = &o->uniforms[first];
    for (int c = 0; c < u->cols && c < v.n; c++)
        if (is_imm(v.r[c])) for (int k = 0; k < u->rows; k++) u->init[c * u->rows + k] = v.r[c].v[k];
}

static val_t uniform_value(gen_t* g, var_t* v) {
    link_t* L = g->L;
    type_t* whole = v->block ? v->block->type : v->type;
    const char* name = v->block ? v->block->name : v->name;
    int k = 0;
    for (; k < L->nvars; k++) if (!strcmp(L->vars[k].name, name) && !L->vars[k].block == !v->block) break;
    if (k == L->nvars) {
        GROW(L->vars, L->nvars, L->cap_vars);
        place_t p = { .L = L, .block = -1, .base = L->out->registers, .slot = L->out->samplers };
        p.v = val(g, whole, glsl_regs(whole));
        int first = L->out->uniform_count, size;
        if (v->block) {
            size = size_of(whole) / 16;
            glsl_program_t* o = L->out;
            o->blocks = realloc(o->blocks, sizeof(glsl_block_t) * (size_t)(o->block_count + 1));
            if (!o->blocks) abort();
            o->blocks[o->block_count] = (glsl_block_t){ strdup(name), size * 16, p.base };
            p.block = o->block_count++;
        } else size = p.v.n;
        if (L->out->registers + size > (int)FGPU_GL_MAX_UNIFORMS) glsl_fail(&L->err, 0, "too many uniforms ('%s')", name);
        L->out->registers += size;
        bool inst = v->block && v->offset < 0;
        uniform_places(&p, whole, v->block ? (inst ? name : "") : name, v->block ? 0 : -1, true);
        L->out->samplers = p.slot;
        if (p.slot > (int)FGPU_TEXTURE_UNITS) glsl_fail(&L->err, 0, "too many samplers");
        L->vars[L->nvars].name = name;
        L->vars[L->nvars].type = whole;
        L->vars[L->nvars].val = p.v;
        L->vars[L->nvars++].block = v->block;
        if (v->init && !v->block) uniform_init(g, first, gen_expr(g, v->init));
    } else if (!glsl_same_type(L->vars[k].type, whole) && !v->block) {
        glsl_fail(&L->err, 0, "uniform '%s' has two types", name);
    }
    val_t r = L->vars[k].val;
    if (v->block && v->offset >= 0) {
        int off = 0;
        for (int i = 0; i < v->offset; i++) off += glsl_regs(whole->fields[i].type);
        r.r += off;
        r.n = glsl_regs(v->type);
    }
    r.t = v->type;
    return r;
}

/* ---- variables ---- */

static val_t input_value(gen_t* g, var_t* v) {
    link_t* L = g->L;
    val_t r = val(g, v->type, glsl_regs(v->type));
    if (g->stage == GLSL_FRAGMENT) {
        int sp = !strcmp(v->name, "gl_FragCoord") ? 0 : !strcmp(v->name, "gl_FrontFacing") ? 1 : !strcmp(v->name, "gl_PointCoord") ? 2 : -1;
        if (sp >= 0) { r.r[0] = reg(F_SPECIAL, sp); return r; }
        const char* name = v->name;
        if (!strcmp(name, "gl_Color")) name = "gl_FrontColor";
        if (!strcmp(name, "gl_SecondaryColor")) name = "gl_FrontSecondaryColor";
        int first = 0;
        for (; first < L->nvaryings; first++) if (!strcmp(L->varyings[first].name, name)) break;
        if (first == L->nvaryings)
            for (int i = 0; i < r.n; i++) {
                GROW(L->varyings, L->nvaryings, L->cap_varyings);
                L->varyings[L->nvaryings++] = (varying_t){ name, i, v->flat, -1 };
            }
        for (int i = 0; i < r.n; i++) r.r[i] = reg(F_INPUT, first + i);
        return r;
    }
    if (!strcmp(v->name, "gl_VertexID")) { r.r[0] = reg(F_SPECIAL, 0); return r; }
    if (!strcmp(v->name, "gl_InstanceID")) { r.r[0] = splat(reg(F_SPECIAL, 0), 1); return r; }
    int k = 0;
    for (; k < L->nattrs; k++) if (!strcmp(L->attrs[k].name, v->name)) break;
    if (k == L->nattrs) {
        if (k == 64) glsl_fail(&L->err, 0, "too many attributes");
        L->attrs[L->nattrs++] = (attr_t){ v, v->name, v->type, L->attr_regs, -1 };
        L->attr_regs += r.n;
    }
    for (int i = 0; i < r.n; i++) r.r[i] = reg(F_INPUT, L->attrs[k].first + i);
    return r;
}

static void zero_fill(gen_t* g, val_t v) { assign_all(g, v, zero(g, v.t)); }

static val_t initial(gen_t* g, node_t* init, type_t* t);

static void bind_global(gen_t* g, var_t* v) {
    v->bound = true;
    v->fixed = false;
    if (v->type->base == B_ARRAY && !v->type->len) v->type = glsl_array(g->a, v->type->elem, 8);     // gl_TexCoord[]
    if (v->kind == V_UNIFORM) { v->val = uniform_value(g, v); v->fixed = true; return; }
    if (v->kind == V_IN) { v->val = input_value(g, v); v->fixed = true; return; }
    if (g->several)             // the same variable in another shader of this stage
        for (int u = 0; u < g->nunits; u++) {
            if (g->units[u]->stage != g->stage) continue;
            for (var_t* o = g->units[u]->globals; o; o = o->next)
                if (o != v && o->bound && o->kind == v->kind && !strcmp(o->name, v->name)) { v->val = o->val; v->fixed = o->fixed; return; }
        }
    if (v->init && !v->nassign && (v->constant || !g->several)) {
        v->val = stable(g, initial(g, v->init, v->type));
        v->fixed = true;
        return;
    }
    v->val = storage(g, v->type);
    if (v->init) assign_all(g, v->val, initial(g, v->init, v->type));
}

static val_t var_value(gen_t* g, const node_t* n, var_t* v) {
    if (!v->bound) {
        if (v->kind == V_LOCAL) FAIL(n, "'%s' is used before its declaration", v->name);
        bind_global(g, v);
    }
    return v->val;
}

/* ---- expressions ---- */

static bool effects(const node_t* n) {
    for (; n; n = n->next) {
        if (n->kind == N_ASSIGN || n->kind == N_PREINC || n->kind == N_POSTINC || (n->kind == N_CALL && n->op)) return true;
        if (effects(n->a) || effects(n->b) || effects(n->c) || effects(n->d)) return true;
    }
    return false;
}

static int dot_op(int n) { return n == 2 ? FGPU_SOP_DP2 : n == 3 ? FGPU_SOP_DP3 : FGPU_SOP_DP4; }
static src_t dot(gen_t* g, int n, src_t a, src_t b) {
    return n == 1 ? MUL(1, a, b) : splat(op2(g, dot_op(n), 1, a, b), 0);
}

static int swizzle(gen_t* g, const node_t* n, const char* s, int rows, uint8_t out[4]) {
    int k = 0;
    for (; s[k]; k++) {
        static const char sets[] = "xyzwrgbastpq";
        const char* f = strchr(sets, s[k]);
        if (k == 4 || !f || (int)((f - sets) & 3) >= rows) FAIL(n, "bad component '.%s'", s);
        out[k] = (uint8_t)((f - sets) & 3);
    }
    return k;
}

static val_t slice(val_t v, type_t* t, int off) {
    val_t r = { t, v.r + off, glsl_regs(t) };
    return r;
}

static val_t index_value(gen_t* g, const node_t* n, val_t v, val_t i) {
    if (!scalar(i.t) || i.t->base == B_FLOAT || i.t->base == B_BOOL) FAIL(n, "an index must be an integer");
    src_t ix = splat(i.r[0], 0);
    int count;
    type_t* et;
    if (v.t->base == B_ARRAY) { count = v.t->len; et = v.t->elem; }
    else if (matrix(v.t)) { count = v.t->cols; et = ty(g, v.t->base, v.t->rows); }
    else if (basic(v.t) && v.t->rows > 1) {
        count = v.t->rows;
        et = ty(g, v.t->base, 1);
        if (is_imm(ix)) {
            int k = (int)ix.v[0];
            if (k < 0 || k >= count) FAIL(n, "index %d is outside 0..%d", k, count - 1);
            return val1(g, et, splat(v.r[0], k));
        }
        src_t m = op2(g, FGPU_SOP_SEQ, count, ix, imm4(0, 1, 2, 3));
        return val1(g, et, dot(g, count, v.r[0], m));
    } else FAIL(n, "%s cannot be indexed", type_name(g, v.t));
    int stride = glsl_regs(et);
    if (is_imm(ix)) {
        int k = (int)ix.v[0];
        if (k < 0 || k >= count) FAIL(n, "index %d is outside 0..%d", k, count - 1);
        return slice(v, et, k * stride);
    }
    if (et->base == B_SAMPLER) FAIL(n, "samplers need a constant index");
    val_t r = val(g, et, stride);
    uint8_t* c = comps(g, et);
    src_t at = stride > 1 ? MUL(1, ix, imm((float)stride)) : ix;
    src_t* eq = NULL;
    for (int k = 0; k < stride; k++) {
        bool table = true;
        for (int e = 0; e < count && table; e++) {
            src_t s = v.r[e * stride + k], f = v.r[k];
            if (s.file != F_UNIFORM || s.idx != f.idx + e * (v.r[count > 1 ? stride + k : k].idx - f.idx) || memcmp(s.sw, f.sw, 4) || s.neg != f.neg || s.abs != f.abs) table = false;
        }
        if (table && count > 1) {
            int step = v.r[stride + k].idx - v.r[k].idx;
            src_t scaled = step != stride ? MUL(1, ix, imm((float)step)) : at;
            inst_t* in = put(g, FGPU_SOP_UNIFORM_LOAD);
            int d = vreg(g, false);
            in->dfile = F_TEMP;
            in->dst = d;
            in->mask = 15;
            in->a = splat(scaled, 0);
            in->raw = (uint32_t)v.r[k].idx | (uint32_t)((count - 1) * step + 1) << 16;
            r.r[k] = v.r[k];
            r.r[k].file = F_TEMP;
            r.r[k].idx = d;
            continue;
        }
        if (!eq) {
            eq = arena_get(g->a, sizeof(src_t) * (size_t)count);
            for (int e = 1; e < count; e++) eq[e] = splat(op2(g, FGPU_SOP_SEQ, 1, ix, imm((float)e)), 0);
        }
        src_t acc = v.r[k];
        for (int e = 1; e < count; e++) acc = SEL(c[k], eq[e], v.r[e * stride + k], acc);
        r.r[k] = acc;
    }
    return r;
}

static val_t field_value(gen_t* g, const node_t* n, val_t v) {
    if (v.t->base == B_STRUCT) {
        int off = 0;
        for (int i = 0; i < v.t->nfields; i++) {
            if (!strcmp(v.t->fields[i].name, n->name)) return slice(v, v.t->fields[i].type, off);
            off += glsl_regs(v.t->fields[i].type);
        }
        FAIL(n, "no field '%s' in %s", n->name, v.t->name);
    }
    if (!basic(v.t) || v.t->cols > 1) FAIL(n, "%s has no fields", type_name(g, v.t));
    uint8_t s[4];
    int k = swizzle(g, n, n->name, v.t->rows, s);
    for (int i = k; i < 4; i++) s[i] = s[k - 1];
    return val1(g, ty(g, v.t->base, k), swz(v.r[0], s[0], s[1], s[2], s[3]));
}

// The place an assignment goes to.
typedef struct {
    type_t* t;
    src_t* r;                   // count * stride registers of a variable
    int count, stride, off;
    bool dyn, comp;             // element di, component ci
    src_t di, ci;
    uint8_t sw[4];
    bool swizzled;
} lval_t;

static lval_t gen_lval(gen_t* g, node_t* n) {
    lval_t l = { 0 };
    if (n->kind == N_VAR) {
        val_t v = var_value(g, n, n->var);
        if (n->var->fixed) FAIL(n, "'%s' cannot be assigned", n->name);
        l.t = v.t;
        l.r = v.r;
        l.count = 1;
        l.stride = v.n;
        for (int i = 0; i < 4; i++) l.sw[i] = (uint8_t)i;
        return l;
    }
    if (n->kind != N_INDEX && n->kind != N_FIELD) FAIL(n, "this cannot be assigned");
    l = gen_lval(g, n->a);
    if (n->kind == N_FIELD) {
        if (l.t->base == B_STRUCT) {
            for (int i = 0; i < l.t->nfields; i++) {
                if (!strcmp(l.t->fields[i].name, n->name)) { l.t = l.t->fields[i].type; return l; }
                l.off += glsl_regs(l.t->fields[i].type);
            }
            FAIL(n, "no field '%s'", n->name);
        }
        if (!basic(l.t) || l.t->cols > 1 || l.comp) FAIL(n, "bad field '%s'", n->name);
        uint8_t s[4], m[4];
        int k = swizzle(g, n, n->name, l.t->rows, s);
        for (int i = 0; i < k; i++) m[i] = l.sw[s[i]];
        memcpy(l.sw, m, (size_t)k);
        l.swizzled = true;
        l.t = ty(g, l.t->base, k);
        return l;
    }
    val_t i = gen_expr(g, n->b);
    if (!scalar(i.t) || i.t->base == B_FLOAT || i.t->base == B_BOOL) FAIL(n, "an index must be an integer");
    src_t ix = splat(i.r[0], 0);
    int count;
    type_t* et;
    if (l.t->base == B_ARRAY) { count = l.t->len; et = l.t->elem; }
    else if (matrix(l.t)) { count = l.t->cols; et = ty(g, l.t->base, l.t->rows); }
    else if (basic(l.t) && l.t->rows > 1) {
        if (is_imm(ix)) {
            int k = (int)ix.v[0];
            if (k < 0 || k >= l.t->rows) FAIL(n, "index %d is outside 0..%d", k, l.t->rows - 1);
            l.sw[0] = l.sw[k];
            l.swizzled = true;
        } else {
            if (l.swizzled) FAIL(n, "a variable index into a swizzle is not supported");
            l.comp = true;
            l.ci = stable(g, val1(g, i.t, ix)).r[0];
        }
        l.t = ty(g, l.t->base, 1);
        return l;
    } else FAIL(n, "%s cannot be indexed", type_name(g, l.t));
    int stride = glsl_regs(et);
    l.t = et;
    if (is_imm(ix)) {
        int k = (int)ix.v[0];
        if (k < 0 || k >= count) FAIL(n, "index %d is outside 0..%d", k, count - 1);
        l.off += k * stride;
        return l;
    }
    if (l.dyn) FAIL(n, "two variable indices in one assignment are not supported");
    l.dyn = true;
    l.di = stable(g, val1(g, i.t, ix)).r[0];
    l.r += l.off;
    l.off = 0;
    l.count = count;
    l.stride = stride;
    return l;
}

static void store(gen_t* g, const lval_t* l, val_t v) {
    uint8_t* c = comps(g, l->t);
    int n = glsl_regs(l->t);
    if (n > 1) v = stable(g, v);
    for (int k = 0; k < n; k++) {
        src_t s = v.r[k];
        int mask = (1 << c[k]) - 1;
        src_t cond = imm(1.0f);
        if (l->comp) {
            s = splat(s, 0);
            mask = 15;
            cond = op2(g, FGPU_SOP_SEQ, 4, l->ci, imm4(0, 1, 2, 3));
        } else if (l->swizzled) {
            int w[4] = { 0, 0, 0, 0 };
            mask = 0;
            for (int i = 0; i < l->t->rows; i++) { mask |= 1 << l->sw[i]; w[l->sw[i]] = i; }
            s = swz(s, w[0], w[1], w[2], w[3]);
        }
        for (int e = 0; e < l->count; e++) {
            src_t to = l->r[e * l->stride + l->off + k];
            if (!l->dyn && !l->comp) { mov_to(g, F_TEMP, to.idx, mask, s); continue; }
            src_t is = cond;
            if (l->dyn) {
                src_t eq = splat(op2(g, FGPU_SOP_SEQ, 1, l->di, imm((float)e)), 0);
                is = l->comp ? MUL(4, eq, cond) : eq;
            }
            inst_t* i = put(g, FGPU_SOP_SEL);
            i->dfile = F_TEMP;
            i->dst = to.idx;
            i->mask = (uint8_t)mask;
            i->a = is;
            i->b = s;
            i->c = reg(F_TEMP, to.idx);
        }
    }
}

// Scalars and vectors from components of other values.
typedef struct { src_t s; int c; } comp_t;
static src_t gather(gen_t* g, const comp_t* c, int n) {
    bool same = true, all_imm = true;
    for (int i = 0; i < n; i++) {
        if (c[i].s.file != F_IMM) all_imm = false;
        if (c[i].s.file == F_IMM || c[i].s.file != c[0].s.file || c[i].s.idx != c[0].s.idx || c[i].s.neg != c[0].s.neg || c[i].s.abs != c[0].s.abs) same = false;
    }
    if (all_imm) {
        src_t r = imm(c[n - 1].s.v[c[n - 1].c]);
        for (int i = 0; i < n; i++) r.v[i] = c[i].s.v[c[i].c];
        return r;
    }
    if (same) {
        src_t r = c[0].s;
        for (int i = 0; i < 4; i++) r.sw[i] = c[i < n ? i : n - 1].s.sw[c[i < n ? i : n - 1].c];
        return r;
    }
    int d = vreg(g, false);
    int done = 0;
    for (int i = 0; i < n; i++) {
        if (done >> i & 1) continue;
        src_t r = c[i].s;
        int mask = 0;
        for (int k = i; k < n; k++) {
            const src_t* s = &c[k].s;
            if (s->file != r.file || (r.file != F_IMM && (s->idx != r.idx || s->neg != r.neg || s->abs != r.abs))) continue;
            mask |= 1 << k;
            if (r.file == F_IMM) { float f = s->v[c[k].c]; if (k == i) r = imm(f); else r.v[k] = f; }
            else r.sw[k] = s->sw[c[k].c];
        }
        mov_to(g, F_TEMP, d, mask, r);
        done |= mask;
    }
    src_t r = reg(F_TEMP, d);
    for (int i = n; i < 4; i++) r.sw[i] = (uint8_t)(n - 1);
    return r;
}

static val_t construct(gen_t* g, const node_t* n, type_t* t, val_t* args, int na) {
    if (t->base == B_ARRAY) {
        if (!t->len) t = glsl_array(g->a, t->elem, na);
        if (na != t->len) FAIL(n, "%s needs %d values", type_name(g, t), t->len);
        val_t r = val(g, t, glsl_regs(t));
        int at = 0;
        for (int i = 0; i < na; i++) {
            val_t v = coerce(g, n, args[i], t->elem);
            for (int k = 0; k < v.n; k++) r.r[at++] = v.r[k];
        }
        return r;
    }
    if (t->base == B_STRUCT) {
        if (na != t->nfields) FAIL(n, "%s needs %d values", t->name, t->nfields);
        val_t r = val(g, t, glsl_regs(t));
        int at = 0;
        for (int i = 0; i < na; i++) {
            val_t v = coerce(g, n, args[i], t->fields[i].type);
            for (int k = 0; k < v.n; k++) r.r[at++] = v.r[k];
        }
        return r;
    }
    if (!basic(t)) FAIL(n, "%s has no constructor", type_name(g, t));
    for (int i = 0; i < na; i++) if (!basic(args[i].t)) FAIL(n, "bad value in a %s constructor", type_name(g, t));
    val_t r = val(g, t, t->cols);
    if (na == 1 && scalar(args[0].t)) {
        src_t s = convert(g, splat(args[0].r[0], 0), args[0].t->base, t->base, 1);
        s = splat(s, 0);
        if (t->cols == 1) { r.r[0] = s; return r; }
        for (int c = 0; c < t->cols; c++) {             // the diagonal
            comp_t k[4];
            for (int i = 0; i < t->rows; i++) k[i] = (comp_t){ i == c ? s : imm(0.0f), 0 };
            r.r[c] = gather(g, k, t->rows);
        }
        return r;
    }
    if (na == 1 && matrix(args[0].t) && t->cols > 1) {
        for (int c = 0; c < t->cols; c++) {
            comp_t k[4];
            for (int i = 0; i < t->rows; i++)
                k[i] = c < args[0].t->cols && i < args[0].t->rows ? (comp_t){ args[0].r[c], i } : (comp_t){ imm(i == c), 0 };
            r.r[c] = gather(g, k, t->rows);
        }
        return r;
    }
    comp_t k[16];
    int need = t->rows * t->cols, have = 0;
    for (int i = 0; i < na && have < need; i++) {
        for (int c = 0; c < args[i].t->cols && have < need; c++) {
            int rows = args[i].t->rows;
            src_t s = convert(g, args[i].r[c], args[i].t->base, t->base, rows);
            for (int q = 0; q < rows && have < need; q++) k[have++] = (comp_t){ s, q };
        }
    }
    if (have < need) FAIL(n, "too few values for %s", type_name(g, t));
    for (int c = 0; c < t->cols; c++) r.r[c] = gather(g, &k[c * t->rows], t->rows);
    return r;
}

static val_t initial(gen_t* g, node_t* init, type_t* t) {
    if (init->kind != N_LIST) return coerce(g, init, gen_expr(g, init), t);
    val_t args[256];
    int n = 0;
    for (node_t* a = init->a; a; a = a->next) {
        if (n == 256) FAIL(init, "the list is too long");
        type_t* et = t->base == B_ARRAY ? t->elem : t->base == B_STRUCT && n < t->nfields ? t->fields[n].type
                   : matrix(t) ? ty(g, t->base, t->rows) : ty(g, t->base, 1);
        args[n++] = stable(g, initial(g, a, et));
    }
    return construct(g, init, t, args, n);
}

static src_t int_divide(gen_t* g, int n, src_t a, src_t b) { return op1(g, FGPU_SOP_TRUNC, n, DIV(n, a, b)); }

static src_t bits(gen_t* g, int op, int n, src_t a, src_t b) {
    // Shifts and masks by constants as arithmetic: the JIT has no integers.
    if (is_imm(b)) {
        bool same = true;
        for (int i = 1; i < n; i++) if (b.v[i] != b.v[0]) same = false;
        int k = (int)b.v[0];
        if (same && op == FGPU_SOP_SHL && k >= 0 && k < 24) return MUL(n, a, imm((float)(1 << k)));
        if (same && op == FGPU_SOP_SHR && k >= 0 && k < 31) return op1(g, FGPU_SOP_FLOOR, n, MUL(n, a, imm(1.0f / (float)(1u << k))));
        if (same && op == FGPU_SOP_AND && k > 0 && k < (1 << 24) && !(k & (k + 1))) {
            float m = (float)(k + 1);
            return MAD(n, op1(g, FGPU_SOP_FLOOR, n, MUL(n, a, imm(1.0f / m))), imm(-m), a);
        }
    }
    return op2(g, op, n, a, b);
}

static val_t mat_mul(gen_t* g, const node_t* n, val_t a, val_t b) {
    if (a.t->cols == 1) {               // row vector * matrix
        if (a.t->rows != b.t->rows) FAIL(n, "the sizes do not match");
        comp_t k[4];
        for (int c = 0; c < b.t->cols; c++) k[c] = (comp_t){ dot(g, a.t->rows, a.r[0], b.r[c]), 0 };
        return val1(g, ty(g, B_FLOAT, b.t->cols), gather(g, k, b.t->cols));
    }
    if (a.t->cols != b.t->rows) FAIL(n, "the sizes do not match");
    val_t r = val(g, glsl_basic(g->a, B_FLOAT, a.t->rows, b.t->cols), b.t->cols);
    for (int c = 0; c < b.t->cols; c++) {
        src_t s = MUL(a.t->rows, a.r[0], splat(b.r[c], 0));
        for (int k = 1; k < a.t->cols; k++) s = MAD(a.t->rows, a.r[k], splat(b.r[c], k), s);
        r.r[c] = s;
    }
    return r;
}

static src_t equal(gen_t* g, val_t a, val_t b) {
    uint8_t* c = comps(g, a.t);
    src_t ne = imm(0.0f);
    for (int i = 0; i < a.n; i++) {
        src_t d = op2(g, FGPU_SOP_SNE, c[i], a.r[i], b.r[i]);
        ne = ADD(1, ne, c[i] == 1 ? d : dot(g, c[i], d, d));
    }
    return splat(op2(g, FGPU_SOP_SEQ, 1, ne, imm(0.0f)), 0);
}

static val_t binary(gen_t* g, const node_t* n, int op, val_t a, val_t b) {
    if (op == P2('=', '=') || op == P2('!', '=')) {
        if (!glsl_same_type(a.t, b.t)) {
            if (a.t->base == B_INT || a.t->base == B_UINT) a = coerce(g, n, a, b.t); else b = coerce(g, n, b, a.t);
        }
        src_t e;
        if (scalar(a.t)) e = splat(op2(g, op == P2('=', '=') ? FGPU_SOP_SEQ : FGPU_SOP_SNE, 1, a.r[0], b.r[0]), 0);
        else {
            e = equal(g, a, b);
            if (op == P2('!', '=')) e = SUB(1, imm(1.0f), e);
        }
        return val1(g, &T_BOOL1, splat(e, 0));
    }
    if (!basic(a.t) || !basic(b.t)) FAIL(n, "%s and %s cannot be combined", type_name(g, a.t), type_name(g, b.t));
    if (op == P2('&', '&') || op == P2('|', '|') || op == P2('^', '^')) {
        if (!scalar(a.t) || !scalar(b.t) || a.t->base != B_BOOL || b.t->base != B_BOOL) FAIL(n, "two bools expected");
        int o = op == P2('&', '&') ? FGPU_SOP_MUL : op == P2('|', '|') ? FGPU_SOP_MAX : FGPU_SOP_SNE;
        return val1(g, &T_BOOL1, splat(op2(g, o, 1, a.r[0], b.r[0]), 0));
    }
    if (a.t->base == B_BOOL || b.t->base == B_BOOL) FAIL(n, "no arithmetic with bool");
    int base = a.t->base == B_FLOAT || b.t->base == B_FLOAT ? B_FLOAT : a.t->base == B_UINT || b.t->base == B_UINT ? B_UINT : B_INT;
    if (op == '*' && ((matrix(a.t) && !scalar(b.t)) || (matrix(b.t) && !scalar(a.t)))) return mat_mul(g, n, a, b);
    type_t* t = scalar(a.t) ? b.t : a.t;
    if (!scalar(a.t) && !scalar(b.t) && (a.t->rows != b.t->rows || a.t->cols != b.t->cols))
        FAIL(n, "%s and %s cannot be combined", type_name(g, a.t), type_name(g, b.t));
    if (op == '<' || op == '>' || op == P2('<', '=') || op == P2('>', '=')) {
        if (!scalar(a.t) || !scalar(b.t)) FAIL(n, "two numbers expected");
        bool swap = (op & 0xFF) == '>';
        int o = op >> 8 ? FGPU_SOP_SLE : FGPU_SOP_SLT;
        return val1(g, &T_BOOL1, splat(op2(g, o, 1, swap ? b.r[0] : a.r[0], swap ? a.r[0] : b.r[0]), 0));
    }
    val_t r = val(g, glsl_basic(g->a, base, t->rows, t->cols), t->cols);
    for (int c = 0; c < t->cols; c++) {
        src_t x = scalar(a.t) ? splat(a.r[0], 0) : a.r[c], y = scalar(b.t) ? splat(b.r[0], 0) : b.r[c];
        int k = t->rows;
        bool fl = base == B_FLOAT;
        switch (op) {
            case '+': r.r[c] = ADD(k, x, y); break;
            case '-': r.r[c] = SUB(k, x, y); break;
            case '*': r.r[c] = MUL(k, x, y); break;
            case '/': r.r[c] = fl ? DIV(k, x, y) : int_divide(g, k, x, y); break;
            default:
                if (fl) FAIL(n, "integers expected");
                if (op == '%') r.r[c] = SUB(k, x, MUL(k, y, int_divide(g, k, x, y)));
                else r.r[c] = bits(g, op == '&' ? FGPU_SOP_AND : op == '|' ? FGPU_SOP_OR : op == '^' ? FGPU_SOP_XOR
                                     : op == P2('<', '<') ? FGPU_SOP_SHL : FGPU_SOP_SHR, k, x, y);
        }
        if (k == 1) r.r[c] = splat(r.r[c], 0);
    }
    return r;
}

static val_t call(gen_t* g, node_t* n);
static void gen_stmt(gen_t* g, node_t* n);

static void assign_node(gen_t* g, node_t* to, val_t v) {
    if (to->kind == N_VAR && to->var->bound && to->var->fixed && to->var->kind == V_LOCAL && v.n == 1 && is_imm(v.r[0])) {
        v = coerce(g, to, v, to->var->type);
        to->var->val = v;               // the counter of an unrolled loop
        return;
    }
    lval_t l = gen_lval(g, to);
    store(g, &l, coerce(g, to, v, l.t));
}

static val_t gen_expr(gen_t* g, node_t* n) {
    switch (n->kind) {
        case N_NUM: return val1(g, n->type, imm(n->f));
        case N_VAR: return var_value(g, n, n->var);
        case N_CALL: return call(g, n);
        case N_CTOR: {
            val_t args[256];
            int na = 0;
            for (node_t* a = n->a; a; a = a->next) {
                if (na == 256) FAIL(n, "too many values");
                val_t v = gen_expr(g, a);
                args[na++] = effects(a->next) ? stable(g, v) : v;
            }
            return construct(g, n, n->type, args, na);
        }
        case N_INDEX: {
            val_t a = gen_expr(g, n->a);
            if (effects(n->b)) a = stable(g, a);
            return index_value(g, n, a, gen_expr(g, n->b));
        }
        case N_FIELD: return field_value(g, n, gen_expr(g, n->a));
        case N_LENGTH: {
            val_t a = gen_expr(g, n->a);
            return val1(g, &T_INT1, imm((float)(a.t->base == B_ARRAY ? a.t->len : a.t->cols > 1 ? a.t->cols : a.t->rows)));
        }
        case N_UNARY: {
            val_t a = gen_expr(g, n->a);
            if (!basic(a.t)) FAIL(n, "a number expected");
            val_t r = val(g, a.t, a.n);
            for (int i = 0; i < a.n; i++) {
                if (n->op == '-') r.r[i] = neg(a.r[i]);
                else if (n->op == '!') {
                    if (a.t->base != B_BOOL) FAIL(n, "'!' needs a bool");
                    r.r[i] = SUB(1, imm(1.0f), a.r[i]);
                } else r.r[i] = SUB(a.t->rows, imm(-1.0f), a.r[i]);      // ~x = -1 - x
            }
            return r;
        }
        case N_PREINC: case N_POSTINC: {
            val_t a = gen_expr(g, n->a);
            val_t old = n->kind == N_POSTINC ? stable(g, a) : a;
            val_t v = binary(g, n, n->op, a, val1(g, a.t->base == B_FLOAT ? &T_FLOAT1 : &T_INT1, imm(1.0f)));
            assign_node(g, n->a, v);
            return n->kind == N_POSTINC ? old : v;
        }
        case N_BIN: {
            bool logic = n->op == P2('&', '&') || n->op == P2('|', '|');
            val_t a = gen_expr(g, n->a);
            if (logic && scalar(a.t) && is_imm(a.r[0])) {
                bool v = a.r[0].v[0] != 0.0f;
                if (v == (n->op == P2('|', '|'))) return val1(g, &T_BOOL1, imm(v));
                return gen_expr(g, n->b);
            }
            if (effects(n->b)) {
                a = stable(g, a);
                if (logic) {
                    val_t r = storage(g, (type_t*)&T_BOOL1);
                    assign_all(g, r, coerce(g, n, a, &T_BOOL1));
                    int end = label(g);
                    jump_if_zero(g, n->op == P2('&', '&') ? r.r[0] : SUB(1, imm(1.0f), r.r[0]), end);
                    assign_all(g, r, coerce(g, n, gen_expr(g, n->b), &T_BOOL1));
                    place(g, end);
                    return stable(g, r);
                }
            }
            return binary(g, n, n->op, a, gen_expr(g, n->b));
        }
        case N_ASSIGN: {
            val_t v;
            if (n->op) {
                val_t b = gen_expr(g, n->b);
                v = binary(g, n, n->op, gen_expr(g, n->a), b);
            } else v = gen_expr(g, n->b);
            assign_node(g, n->a, v);
            return gen_expr(g, n->a);
        }
        case N_COND: {
            val_t c = gen_expr(g, n->a);
            if (!scalar(c.t) || c.t->base != B_BOOL) FAIL(n, "a bool expected before '?'");
            src_t s = splat(c.r[0], 0);
            if (is_imm(s)) return gen_expr(g, s.v[0] != 0.0f ? n->b : n->c);
            if (effects(n->b) || effects(n->c)) {
                int other = label(g), end = label(g);
                s = stable(g, c).r[0];
                jump_if_zero(g, s, other);
                val_t b = gen_expr(g, n->b);
                val_t r = storage(g, b.t);
                assign_all(g, r, b);
                jump(g, end);
                place(g, other);
                assign_all(g, r, coerce(g, n, gen_expr(g, n->c), b.t));
                place(g, end);
                return stable(g, r);
            }
            val_t b = gen_expr(g, n->b), d = gen_expr(g, n->c);
            if (!glsl_same_type(b.t, d.t)) {
                if (b.t->base == B_INT || b.t->base == B_UINT) b = coerce(g, n, b, d.t); else d = coerce(g, n, d, b.t);
            }
            val_t r = val(g, b.t, b.n);
            uint8_t* k = comps(g, b.t);
            for (int i = 0; i < b.n; i++) r.r[i] = SEL(k[i], s, b.r[i], d.r[i]);
            return r;
        }
        case N_COMMA: gen_expr(g, n->a); return gen_expr(g, n->b);
        default: FAIL(n, "expression expected");
    }
}

/* ---- calls ---- */

static func_t* find_func(gen_t* g, const char* name, val_t* args, int na, bool exact, bool* any) {
    func_t* proto = NULL;
    for (int u = 0; u < g->nunits; u++) {
        if (g->units[u]->stage != g->stage) continue;
        for (func_t* f = g->units[u]->funcs; f; f = f->next) {
            if (strcmp(f->name, name)) continue;
            *any = true;
            if (f->nparams != na) continue;
            bool ok = true;
            int i = 0;
            for (var_t* p = f->params; p && ok; p = p->next, i++) {
                if (glsl_same_type(p->type, args[i].t)) continue;
                ok = !exact && basic(p->type) && basic(args[i].t) && p->type->rows == args[i].t->rows && p->type->cols == args[i].t->cols &&
                     p->type->base != B_BOOL && (args[i].t->base == B_INT || args[i].t->base == B_UINT);
            }
            if (!ok) continue;
            if (f->body) return f;
            proto = f;
        }
    }
    return proto;
}

static val_t inline_call(gen_t* g, node_t* n, func_t* f, val_t* args) {
    if (!f->body) FAIL(n, "'%s' has no body", f->name);
    for (frame_t* up = g->frame; up; up = up->up) if (up->f == f) FAIL(n, "'%s' calls itself", f->name);
    frame_t fr = { .f = f, .up = g->frame };
    lval_t out[64];
    int i = 0;
    node_t* a = n->a;
    for (var_t* p = f->params; p; p = p->next, a = a->next, i++) {
        if (i == 64) FAIL(n, "too many arguments");
        if (p->dir != Q_IN) out[i] = gen_lval(g, a);
        args[i] = stable(g, p->dir == Q_OUT ? args[i] : coerce(g, n, args[i], p->type));
    }
    i = 0;
    for (var_t* p = f->params; p; p = p->next, i++) {
        p->bound = true;
        p->fixed = !p->nassign;
        if (p->fixed) { p->val = args[i]; continue; }
        p->val = storage(g, p->type);
        if (p->dir == Q_OUT) zero_fill(g, p->val);
        else assign_all(g, p->val, args[i]);
    }
    fr.end = label(g);
    if (f->ret->base != B_VOID) fr.ret = storage(g, f->ret);
    else fr.ret.t = (type_t*)&T_VOID;
    int brk = g->brk, cont = g->cont;
    bool dead = g->dead;
    g->brk = g->cont = -1;
    g->frame = &fr;
    // One return at the end: its value is the result, no jump.
    node_t* last = f->body->a;
    while (last && last->next) last = last->next;
    bool simple = last && last->kind == N_RETURN && last->a;
    if (simple) {
        for (node_t* s = f->body->a; s != last; s = s->next) gen_stmt(g, s);
        val_t v = coerce(g, last, gen_expr(g, last->a), f->ret);
        if (fr.used) { assign_all(g, fr.ret, v); }
        else fr.ret = stable(g, v);
    } else for (node_t* s = f->body->a; s; s = s->next) gen_stmt(g, s);
    if (fr.used) place(g, fr.end);
    g->dead = dead;
    g->frame = fr.up;
    g->brk = brk;
    g->cont = cont;
    i = 0;
    for (var_t* p = f->params; p; p = p->next, i++) if (p->dir != Q_IN) store(g, &out[i], coerce(g, n, p->val, out[i].t));
    return fr.ret.r ? stable(g, fr.ret) : fr.ret;
}

enum { K_GEN, K_SAME };         // results: as the first argument

static val_t texture_call(gen_t* g, node_t* n, val_t* a, int na, bool* known) {
    const char* s = n->name;
    bool shadow_fn = !strncmp(s, "shadow", 6), legacy = shadow_fn || !strncmp(s, "texture1D", 9) || !strncmp(s, "texture2D", 9);
    bool fetch = !strcmp(s, "texelFetch") || !strcmp(s, "texelFetch2D"), size = !strncmp(s, "textureSize", 11);
    if (!legacy && !fetch && strncmp(s, "texture", 7)) return val1(g, &T_VOID, imm(0));
    bool proj = strstr(s, "Proj") != NULL, lod = strstr(s, "Lod") != NULL, grad = strstr(s, "Grad") != NULL, offset = strstr(s, "Offset") != NULL;
    *known = true;
    if (na < 1 || a[0].t->base != B_SAMPLER) FAIL(n, "%s: a sampler expected", s);
    int slot = a[0].r[0].idx, kind = a[0].t->sampler;
    bool shadow = kind == GLSL_SAMPLER_2D_SHADOW;
    g->L->texture_mask |= 1u << slot;
    int d = vreg(g, false);
    src_t level = na > 1 && (size || fetch) ? splat(a[na - 1].r[0], 0) : imm(0.0f);
    if (fetch && na < 3) level = imm(0.0f);
    src_t dims = imm(0.0f);
    bool need_dims = size || grad || offset || kind == GLSL_SAMPLER_RECT;
    if (need_dims) {
        int t = vreg(g, false);
        inst_t* i = put(g, FGPU_SOP_TEXS);
        i->dfile = F_TEMP; i->dst = t; i->mask = 3; i->raw = (uint32_t)slot;
        i->a = imm(0.0f);
        i->c = size ? level : imm(0.0f);
        dims = reg(F_TEMP, t);
    }
    if (size) return val1(g, ty(g, B_INT, kind == GLSL_SAMPLER_1D ? 1 : 2), dims);
    if (na < 2) FAIL(n, "%s: coordinates expected", s);
    int rows = a[1].t->rows;
    src_t uv = a[1].r[0], ref = imm(0.0f);
    if (fetch) {
        inst_t* i = put(g, FGPU_SOP_TEXF);
        i->dfile = F_TEMP; i->dst = d; i->mask = 15; i->raw = (uint32_t)slot;
        i->a = kind == GLSL_SAMPLER_1D ? gather(g, (comp_t[]){ { uv, 0 }, { imm(0.0f), 0 } }, 2) : uv;
        i->c = level;
        return val1(g, ty(g, B_FLOAT, 4), reg(F_TEMP, d));
    }
    int want = kind == GLSL_SAMPLER_1D ? 1 : shadow ? 3 : 2;
    if (rows < want + (proj ? 1 : 0)) FAIL(n, "%s: too few coordinates", s);
    if (proj) uv = DIV(3, uv, splat(uv, rows - 1));
    if (shadow) ref = splat(uv, 2);
    if (offset) {
        val_t* o = &a[lod || grad ? (grad ? 4 : 3) : 2];
        if (o < a + na) uv = ADD(2, uv, DIV(2, o->r[0], dims));
    }
    if (kind == GLSL_SAMPLER_RECT) uv = DIV(2, uv, dims);
    if (kind == GLSL_SAMPLER_1D) uv = gather(g, (comp_t[]){ { uv, 0 }, { imm(0.5f), 0 } }, 2);
    int op = FGPU_SOP_TEX;
    src_t c = imm(0.0f);
    if (grad && na >= 4) {          // log2 of the longer step in texels
        src_t x = MUL(2, a[2].r[0], dims), y = MUL(2, a[3].r[0], dims);
        src_t m = op2(g, FGPU_SOP_MAX, 1, dot(g, 2, x, x), dot(g, 2, y, y));
        c = MUL(1, op1(g, FGPU_SOP_LOG2, 1, op2(g, FGPU_SOP_MAX, 1, m, imm(1e-8f))), imm(0.5f));
        op = FGPU_SOP_TEXL;
    } else if (lod && na >= 3) { op = FGPU_SOP_TEXL; c = splat(a[2].r[0], 0); }
    else if (na > (offset ? 3 : 2)) { op = FGPU_SOP_TEXB; c = splat(a[na - 1].r[0], 0); }
    inst_t* i = put(g, op);
    i->dfile = F_TEMP; i->dst = d; i->mask = 15; i->raw = (uint32_t)slot;
    i->a = uv;
    i->c = c;
    src_t r = reg(F_TEMP, d);
    if (!shadow) return val1(g, ty(g, B_FLOAT, 4), r);
    src_t lit = splat(op2(g, FGPU_SOP_SLE, 1, ref, splat(r, 0)), 0);
    if (shadow_fn) return val1(g, ty(g, B_FLOAT, 4), gather(g, (comp_t[]){ { lit, 0 }, { lit, 0 }, { lit, 0 }, { imm(1.0f), 0 } }, 4));
    return val1(g, &T_FLOAT1, lit);
}

static val_t call(gen_t* g, node_t* n) {
    val_t a[64];
    int na = 0;
    for (node_t* x = n->a; x; x = x->next) {
        if (na == 64) FAIL(n, "too many arguments");
        val_t v = gen_expr(g, x);
        a[na++] = effects(x->next) ? stable(g, v) : v;
    }
    bool any = false;
    func_t* f = find_func(g, n->name, a, na, true, &any);
    if (!f) f = find_func(g, n->name, a, na, false, &any);
    if (f) {
        if (++g->depth > 64) FAIL(n, "calls nested too deeply");
        val_t r = inline_call(g, n, f, a);
        g->depth--;
        return r;
    }
    bool known = false;
    val_t t = texture_call(g, n, a, na, &known);
    if (known) return t;

    const char* s = n->name;
#define IS(x) (!strcmp(s, x))
    if (na < 1 || !basic(a[0].t)) { if (any) goto mismatch; FAIL(n, "no function '%s'", s); }
    // Every vector argument has the same size; numbers are spread over it.
    int k = 1;
    for (int i = 0; i < na; i++) if (basic(a[i].t) && a[i].t->rows > k) k = a[i].t->rows;
    src_t v[4];
    for (int i = 0; i < 4; i++) v[i] = i < na ? (scalar(a[i].t) ? splat(a[i].r[0], 0) : a[i].r[0]) : imm(0.0f);
    src_t x = v[0], y = v[1], z = v[2];
    int base = B_FLOAT;
    for (int i = 0; i < na; i++) if (basic(a[i].t) && a[i].t->base != B_FLOAT && base == B_FLOAT && i == 0) base = a[i].t->base;
    for (int i = 0; i < na; i++) if (a[i].t->base == B_FLOAT) base = B_FLOAT;
    type_t* same = ty(g, base, k);
    type_t* fl = ty(g, B_FLOAT, k);
    type_t* bools = ty(g, B_BOOL, k);
    const float pi = 3.14159265358979f;
#define R(type, e) do { src_t r_ = (e); return val1(g, type, (type)->rows == 1 ? splat(r_, 0) : r_); } while (0)
#define ONE(op) R(fl, op1(g, op, k, x))
#define TWO(type, op, p, q) R(type, op2(g, op, k, p, q))
    if (na == 1) {
        if (IS("radians")) R(fl, MUL(k, x, imm(pi / 180.0f)));
        if (IS("degrees")) R(fl, MUL(k, x, imm(180.0f / pi)));
        if (IS("sin")) ONE(FGPU_SOP_SIN);
        if (IS("cos")) ONE(FGPU_SOP_COS);
        if (IS("tan")) R(fl, DIV(k, op1(g, FGPU_SOP_SIN, k, x), op1(g, FGPU_SOP_COS, k, x)));
        if (IS("asin") || IS("acos")) {
            src_t c = op1(g, FGPU_SOP_SQRT, k, op2(g, FGPU_SOP_MAX, k, imm(0.0f), SUB(k, imm(1.0f), MUL(k, x, x))));
            if (IS("asin")) TWO(fl, FGPU_SOP_ATAN2, x, c);
            TWO(fl, FGPU_SOP_ATAN2, c, x);
        }
        if (IS("atan")) TWO(fl, FGPU_SOP_ATAN2, x, imm(1.0f));
        if (IS("sinh") || IS("cosh") || IS("tanh")) {
            const float e = 1.44269504f;
            src_t p = op1(g, FGPU_SOP_EXP2, k, MUL(k, x, imm(e))), q = op1(g, FGPU_SOP_EXP2, k, MUL(k, x, imm(-e)));
            if (IS("sinh")) R(fl, MUL(k, SUB(k, p, q), imm(0.5f)));
            if (IS("cosh")) R(fl, MUL(k, ADD(k, p, q), imm(0.5f)));
            R(fl, DIV(k, SUB(k, p, q), ADD(k, p, q)));
        }
        if (IS("exp")) R(fl, op1(g, FGPU_SOP_EXP2, k, MUL(k, x, imm(1.44269504f))));
        if (IS("log")) R(fl, MUL(k, op1(g, FGPU_SOP_LOG2, k, x), imm(0.693147181f)));
        if (IS("exp2")) ONE(FGPU_SOP_EXP2);
        if (IS("log2")) ONE(FGPU_SOP_LOG2);
        if (IS("sqrt")) ONE(FGPU_SOP_SQRT);
        if (IS("inversesqrt")) ONE(FGPU_SOP_RSQ);
        if (IS("abs")) R(same, is_imm(x) ? absolute(x) : op1(g, FGPU_SOP_MOV, k, absolute(x)));
        if (IS("sign")) R(same, op1(g, FGPU_SOP_SIGN, k, x));
        if (IS("floor")) ONE(FGPU_SOP_FLOOR);
        if (IS("trunc")) ONE(FGPU_SOP_TRUNC);
        if (IS("fract")) ONE(FGPU_SOP_FRACT);
        if (IS("ceil")) R(fl, neg(op1(g, FGPU_SOP_FLOOR, k, neg(x))));
        if (IS("round")) R(fl, op1(g, FGPU_SOP_FLOOR, k, ADD(k, x, imm(0.5f))));
        if (IS("roundEven")) {
            src_t r = op1(g, FGPU_SOP_FLOOR, k, ADD(k, x, imm(0.5f)));
            // halfway and odd: one less
            src_t half = op2(g, FGPU_SOP_SEQ, k, op1(g, FGPU_SOP_FRACT, k, x), imm(0.5f));
            src_t odd = MUL(k, op1(g, FGPU_SOP_FRACT, k, MUL(k, r, imm(0.5f))), imm(2.0f));
            R(fl, SUB(k, r, MUL(k, half, odd)));
        }
        if (IS("isnan")) TWO(bools, FGPU_SOP_SNE, x, x);
        if (IS("isinf")) R(bools, op2(g, FGPU_SOP_SLT, k, imm(3.4e38f), op1(g, FGPU_SOP_MOV, k, absolute(x))));
        if (IS("length")) R(&T_FLOAT1, k == 1 ? op1(g, FGPU_SOP_MOV, 1, absolute(x)) : op1(g, FGPU_SOP_SQRT, 1, dot(g, k, x, x)));
        if (IS("normalize")) R(fl, k == 1 ? op1(g, FGPU_SOP_SIGN, 1, x) : MUL(k, x, splat(op1(g, FGPU_SOP_RSQ, 1, dot(g, k, x, x)), 0)));
        if (IS("any")) R(&T_BOOL1, splat(op2(g, FGPU_SOP_SNE, 1, dot(g, k, x, x), imm(0.0f)), 0));
        if (IS("all")) R(&T_BOOL1, splat(op2(g, FGPU_SOP_SEQ, 1, dot(g, k, x, x), imm((float)k)), 0));
        if (IS("not")) R(bools, SUB(k, imm(1.0f), x));
        if (IS("dFdx") || IS("dFdy") || IS("fwidth")) {
            if (g->stage != GLSL_FRAGMENT) FAIL(n, "%s needs a fragment shader", s);
            g->flags |= FGPU_SHADER_FLAG_QUADS;
            // dFdy counts upwards; the third special register knows which way the rows run.
            src_t up = splat(reg(F_SPECIAL, 2), 2);
            if (IS("dFdx")) ONE(FGPU_SOP_DDX);
            src_t dy = MUL(k, op1(g, FGPU_SOP_DDY, k, x), up);
            if (IS("dFdy")) R(fl, dy);
            R(fl, ADD(k, op1(g, FGPU_SOP_MOV, k, absolute(op1(g, FGPU_SOP_DDX, k, x))), op1(g, FGPU_SOP_MOV, k, absolute(dy))));
        }
        if (IS("transpose") && matrix(a[0].t)) {
            val_t r = val(g, glsl_basic(g->a, B_FLOAT, a[0].t->cols, a[0].t->rows), a[0].t->rows);
            for (int c = 0; c < r.n; c++) {
                comp_t q[4];
                for (int i = 0; i < a[0].n; i++) q[i] = (comp_t){ a[0].r[i], c };
                r.r[c] = gather(g, q, a[0].n);
            }
            return r;
        }
    }
    if (na == 2) {
        if (IS("atan")) TWO(fl, FGPU_SOP_ATAN2, x, y);
        if (IS("pow")) TWO(fl, FGPU_SOP_POW, x, y);
        if (IS("mod")) TWO(fl, FGPU_SOP_MOD, x, y);
        if (IS("min")) TWO(same, FGPU_SOP_MIN, x, y);
        if (IS("max")) TWO(same, FGPU_SOP_MAX, x, y);
        if (IS("step")) TWO(fl, FGPU_SOP_STEP, x, y);
        if (IS("dot")) R(&T_FLOAT1, dot(g, k, x, y));
        if (IS("distance")) {
            src_t d = SUB(k, x, y);
            R(&T_FLOAT1, k == 1 ? op1(g, FGPU_SOP_MOV, 1, absolute(d)) : op1(g, FGPU_SOP_SQRT, 1, dot(g, k, d, d)));
        }
        if (IS("cross")) {
            if (is_imm(x) && is_imm(y)) R(fl, imm4(x.v[1] * y.v[2] - x.v[2] * y.v[1], x.v[2] * y.v[0] - x.v[0] * y.v[2], x.v[0] * y.v[1] - x.v[1] * y.v[0], 0));
            TWO(fl, FGPU_SOP_CROSS, x, y);
        }
        if (IS("reflect")) R(fl, SUB(k, x, MUL(k, MUL(1, dot(g, k, x, y), imm(2.0f)), y)));
        if (IS("lessThan")) TWO(bools, FGPU_SOP_SLT, x, y);
        if (IS("lessThanEqual")) TWO(bools, FGPU_SOP_SLE, x, y);
        if (IS("greaterThan")) TWO(bools, FGPU_SOP_SLT, y, x);
        if (IS("greaterThanEqual")) TWO(bools, FGPU_SOP_SLE, y, x);
        if (IS("equal")) TWO(bools, FGPU_SOP_SEQ, x, y);
        if (IS("notEqual")) TWO(bools, FGPU_SOP_SNE, x, y);
        if (IS("matrixCompMult") && a[0].n == a[1].n) {
            val_t r = val(g, a[0].t, a[0].n);
            for (int c = 0; c < r.n; c++) r.r[c] = MUL(r.t->rows, a[0].r[c], a[1].r[c]);
            return r;
        }
        if (IS("modf")) {
            val_t i = val1(g, fl, op1(g, FGPU_SOP_TRUNC, k, x));
            val_t r = val1(g, fl, SUB(k, x, i.r[0]));
            assign_node(g, n->a->next, i);
            return r;
        }
    }
    if (na == 3) {
        if (IS("clamp")) R(same, op3(g, FGPU_SOP_CLAMP, k, x, y, z));
        if (IS("mix")) {
            if (a[2].t->base == B_BOOL) R(fl, SEL(k, z, y, x));
            R(fl, op3(g, FGPU_SOP_MIX, k, x, y, z));
        }
        if (IS("smoothstep")) R(fl, op3(g, FGPU_SOP_SSTEP, k, x, y, z));
        if (IS("fma")) R(fl, MAD(k, x, y, z));
    }
    if (!any) FAIL(n, "no function '%s' for these arguments", s);
mismatch:;
    char list[256] = "";
    for (int i = 0; i < na && strlen(list) < 200; i++) { if (i) strcat(list, ", "); strncat(list, type_name(g, a[i].t), 40); }
    FAIL(n, "no function '%s(%s)'", s, list);
#undef IS
#undef R
#undef ONE
#undef TWO
}

/* ---- statements ---- */

static void gen_list(gen_t* g, node_t* s) {
    for (; s; s = s->next) gen_stmt(g, s);
}

static src_t condition(gen_t* g, node_t* n) {
    val_t c = gen_expr(g, n);
    if (!scalar(c.t) || c.t->base != B_BOOL) FAIL(n, "a bool expected");
    return splat(c.r[0], 0);
}

// The counter of `for (int i = a; i < b; i += c)`, if nothing else changes it.
static var_t* counter(const node_t* n) {
    const node_t *init = n->a, *step = n->c;
    if (!n->b || !step || !init) return NULL;
    var_t* v = NULL;
    int allowed = 1;
    if (init->kind == N_DECL && !init->next && init->a) v = init->var;
    else if (init->kind == N_EXPR && init->a->kind == N_ASSIGN && !init->a->op && init->a->a->kind == N_VAR && init->a->a->var->kind == V_LOCAL) {
        v = init->a->a->var;
        allowed = 2;
    }
    if (!v || !scalar(v->type) || (step->kind != N_PREINC && step->kind != N_POSTINC && step->kind != N_ASSIGN)) return NULL;
    return step->a->kind == N_VAR && step->a->var == v && v->nassign == allowed ? v : NULL;
}

#define MAX_UNROLL 256

static bool leaves(const node_t* n) {
    for (; n; n = n->next) {
        if (n->kind == N_BREAK || n->kind == N_RETURN) return true;
        if (leaves(n->a) || leaves(n->b) || leaves(n->c) || leaves(n->d)) return true;
    }
    return false;
}

static bool unroll(gen_t* g, node_t* n) {
    var_t* v = counter(n);
    if (!v) return false;
    val_t start = coerce(g, n, gen_expr(g, n->a->kind == N_DECL ? n->a->a : n->a->a->b), v->type);
    if (!is_imm(start.r[0])) return false;
    bool outside = n->a->kind != N_DECL;
    if (outside && leaves(n->d)) return false;      // its value after the loop would not be known
    int code = g->n, count = 0;
    bool was_bound = v->bound, was_fixed = v->fixed, ok = true;
    val_t was = v->val;
    v->bound = v->fixed = true;
    v->val = start;
    for (;; count++) {          // how often?
        src_t c = condition(g, n->b);
        if (!is_imm(c) || g->n != code || count > MAX_UNROLL) { ok = false; break; }
        if (c.v[0] == 0.0f) break;
        gen_expr(g, n->c);
        if (!is_imm(v->val.r[0]) || g->n != code) { ok = false; break; }
    }
    if (!ok) { g->n = code; v->bound = was_bound; v->fixed = was_fixed; v->val = was; return false; }
    v->val = start;
    int brk = g->brk, cont = g->cont, end = label(g);
    bool dead = g->dead;
    g->brk = end;
    for (int i = 0; i < count; i++) {
        g->cont = label(g);
        gen_stmt(g, n->d);
        place(g, g->cont);
        if (dead) g->dead = true;
        gen_expr(g, n->c);
    }
    place(g, end);
    g->dead = dead;
    g->brk = brk;
    g->cont = cont;
    if (outside && was_bound && !was_fixed) {       // declared before the loop: it keeps the last value
        val_t last = v->val;
        v->val = was;
        v->fixed = false;
        assign_all(g, v->val, last);
    }
    return true;
}

static void loop(gen_t* g, node_t* n) {
    if (g->dead) return;
    if (n->kind == N_FOR) {
        if (unroll(g, n)) return;
        gen_list(g, n->a);
    }
    int brk = g->brk, cont = g->cont, end = label(g), next = label(g), top = g->n;
    g->brk = end;
    g->cont = next;
    if (n->kind != N_DO && n->b) jump_if_zero(g, condition(g, n->b), end);
    gen_stmt(g, n->d);
    place(g, next);
    if (n->kind == N_FOR && n->c) gen_expr(g, n->c);
    if (n->kind == N_DO) jump_if_zero(g, condition(g, n->b), end);
    put(g, FGPU_SOP_LOOP)->dst = top;
    GROW(g->loops, g->nloops, g->cap_loops);
    g->loops[g->nloops].top = top;
    g->loops[g->nloops++].end = g->n - 1;
    place(g, end);
    g->brk = brk;
    g->cont = cont;
}

static void gen_switch(gen_t* g, node_t* n) {
    val_t v = stable(g, gen_expr(g, n->a));
    val_t on = storage(g, (type_t*)&T_BOOL1);
    zero_fill(g, on);
    int brk = g->brk, end = label(g), skip = -1;
    g->brk = end;
    for (node_t* s = n->b->a; s; s = s->next) {
        if (s->kind != N_CASE) { gen_stmt(g, s); continue; }
        if (skip >= 0) place(g, skip);
        if (s->a) assign_all(g, on, val1(g, &T_BOOL1, op2(g, FGPU_SOP_MAX, 1, on.r[0], binary(g, s, P2('=', '='), v, gen_expr(g, s->a)).r[0])));
        else assign_all(g, on, val1(g, &T_BOOL1, imm(1.0f)));
        skip = label(g);
        jump_if_zero(g, on.r[0], skip);
    }
    if (skip >= 0) place(g, skip);
    place(g, end);
    g->brk = brk;
}

static void gen_stmt(gen_t* g, node_t* n) {
    if (g->dead) return;
    switch (n->kind) {
        case N_BLOCK: gen_list(g, n->a); break;
        case N_DECL: {
            var_t* v = n->var;
            if (v->type->base == B_ARRAY && !v->type->len) FAIL(n, "'%s' needs a size", v->name);
            val_t init = { 0 };
            if (n->a) init = initial(g, n->a, v->type);
            v->bound = true;
            v->fixed = n->a && !v->nassign;
            if (v->fixed) { v->val = stable(g, init); break; }
            v->val = storage(g, v->type);
            if (n->a) assign_all(g, v->val, init);
            else zero_fill(g, v->val);
            break;
        }
        case N_EXPR: gen_expr(g, n->a); break;
        case N_IF: {
            src_t c = condition(g, n->a);
            if (is_imm(c)) { if (c.v[0] != 0.0f) gen_stmt(g, n->b); else if (n->c) gen_stmt(g, n->c); break; }
            int other = label(g), end = n->c ? label(g) : other;
            jump_if_zero(g, c, other);
            gen_stmt(g, n->b);
            if (n->c) {
                jump(g, end);
                place(g, other);
                gen_stmt(g, n->c);
            }
            place(g, end);
            break;
        }
        case N_FOR: case N_WHILE: case N_DO: loop(g, n); break;
        case N_SWITCH: gen_switch(g, n); break;
        case N_CASE: FAIL(n, "'case' outside of a switch");
        case N_RETURN:
            if (g->frame->ret.t->base != B_VOID) {
                if (!n->a) FAIL(n, "a value to return expected");
                assign_all(g, g->frame->ret, coerce(g, n, gen_expr(g, n->a), g->frame->ret.t));
            }
            jump(g, g->frame->end);
            g->frame->used = true;
            g->dead = true;
            break;
        case N_BREAK:
            if (g->brk < 0) FAIL(n, "'break' outside of a loop");
            jump(g, g->brk);
            g->dead = true;
            break;
        case N_CONTINUE:
            if (g->cont < 0) FAIL(n, "'continue' outside of a loop");
            jump(g, g->cont);
            g->dead = true;
            break;
        case N_DISCARD:
            if (g->stage != GLSL_FRAGMENT) FAIL(n, "'discard' needs a fragment shader");
            put(g, FGPU_SOP_KILL)->a = imm(1.0f);
            g->flags |= FGPU_SHADER_FLAG_DISCARD;
            break;
        default: FAIL(n, "statement expected");
    }
}

/* ---- from virtual registers to the program ---- */

static bool writes_reg(const inst_t* i) { return i->mask != 0; }

static int used_srcs(const inst_t* i, const src_t* out[3]) {
    out[0] = &i->a;
    out[1] = &i->b;
    out[2] = &i->c;
    return 3;
}

static void drop_dead(gen_t* g) {
    int* reads = calloc((size_t)g->nreg + 1, sizeof(int));
    if (!reads) abort();
    const src_t* s[3];
    for (int i = 0; i < g->n; i++)
        for (int k = used_srcs(&g->code[i], s) - 1; k >= 0; k--) if (s[k]->file == F_TEMP) reads[s[k]->idx]++;
    for (bool again = true; again;) {
        again = false;
        for (int i = g->n - 1; i >= 0; i--) {
            inst_t* in = &g->code[i];
            if (in->dead || !writes_reg(in) || in->dfile != F_TEMP) continue;
            int self = 0;
            for (int k = used_srcs(in, s) - 1; k >= 0; k--) if (s[k]->file == F_TEMP && s[k]->idx == in->dst) self++;
            if (reads[in->dst] > self) continue;
            in->dead = true;
            for (int k = used_srcs(in, s) - 1; k >= 0; k--) if (s[k]->file == F_TEMP) reads[s[k]->idx]--;
            again = true;
        }
    }
    free(reads);
    // Close the gaps.
    int* at = malloc(sizeof(int) * (size_t)(g->n + 1));
    if (!at) abort();
    int w = 0;
    for (int i = 0; i < g->n; i++) { at[i] = w; if (!g->code[i].dead) g->code[w++] = g->code[i]; }
    at[g->n] = w;
    for (int i = 0; i < w; i++) if (g->code[i].op == FGPU_SOP_LOOP) g->code[i].dst = at[g->code[i].dst];
    for (int i = 0; i < g->nlabels; i++) if (g->labels[i] >= 0) g->labels[i] = at[g->labels[i]];
    for (int i = 0; i < g->nloops; i++) { g->loops[i].top = at[g->loops[i].top]; g->loops[i].end = at[g->loops[i].end]; }
    g->n = w;
    free(at);
}

static int allocate(gen_t* g) {
    int *first = malloc(sizeof(int) * (size_t)(g->nreg + 1) * 3), *last = first + g->nreg + 1, *phys = last + g->nreg + 1;
    if (!first) abort();
    for (int i = 0; i <= g->nreg; i++) { first[i] = -1; last[i] = -1; phys[i] = -1; }
    for (int i = 0; i < g->n; i++) {
        inst_t* in = &g->code[i];
        const src_t* s[3];
        for (int k = used_srcs(in, s) - 1; k >= 0; k--)
            if (s[k]->file == F_TEMP) { int r = s[k]->idx; if (first[r] < 0) first[r] = i; last[r] = i; }
        if (writes_reg(in) && in->dfile == F_TEMP) { if (first[in->dst] < 0) first[in->dst] = i; last[in->dst] = i; }
    }
    // In a loop, what is alive on entry or after it stays alive all the way round.
    for (bool again = true; again;) {
        again = false;
        for (int l = 0; l < g->nloops; l++) {
            int top = g->loops[l].top, end = g->loops[l].end;
            for (int r = 0; r < g->nreg; r++) {
                if (first[r] < 0 || last[r] < top || first[r] > end || (first[r] >= top && last[r] <= end)) continue;
                if (first[r] > top) { first[r] = top; again = true; }
                if (last[r] < end) { last[r] = end; again = true; }
            }
        }
    }
    // Inside a loop, a variable that is read before this round wrote it also keeps its value: such a
    // register is first read, which the order above shows as a read at `first`.
    for (int l = 0; l < g->nloops; l++) {
        int top = g->loops[l].top, end = g->loops[l].end;
        for (int r = 0; r < g->nreg; r++) {
            if (first[r] < top || last[r] > end || !g->isvar[r]) continue;
            first[r] = top;
            last[r] = end;
        }
    }
    int active[FGPU_GL_MAX_TEMPS], used = 0;
    for (unsigned i = 0; i < FGPU_GL_MAX_TEMPS; i++) active[i] = -1;
    // Registers by start: one pass over the instructions.
    int* order = malloc(sizeof(int) * (size_t)(g->nreg + 1));
    int* head = malloc(sizeof(int) * (size_t)(g->n + 1));
    if (!order || !head) abort();
    for (int i = 0; i <= g->n; i++) head[i] = -1;
    for (int r = g->nreg - 1; r >= 0; r--) if (first[r] >= 0) { order[r] = head[first[r]]; head[first[r]] = r; }
    bool full = false;
    for (int i = 0; i < g->n && !full; i++) {
        inst_t* in = &g->code[i];
        for (int r = head[i]; r >= 0; r = order[r]) {
            bool defined = writes_reg(in) && in->dfile == F_TEMP && in->dst == r;
            int k = 0;
            for (; k < (int)FGPU_GL_MAX_TEMPS; k++) {
                int o = active[k];
                if (o < 0 || last[o] < i || (defined && last[o] == i && first[o] < i && in->op != FGPU_SOP_LOOP)) break;
            }
            if (k == (int)FGPU_GL_MAX_TEMPS) { full = true; break; }
            active[k] = r;
            phys[r] = k;
            if (k + 1 > used) used = k + 1;
        }
    }
    if (!full)
        for (int i = 0; i < g->n; i++) {
            inst_t* in = &g->code[i];
            src_t* s[3] = { &in->a, &in->b, &in->c };
            for (int k = 0; k < 3; k++) if (s[k]->file == F_TEMP) s[k]->idx = phys[s[k]->idx];
            if (writes_reg(in) && in->dfile == F_TEMP) in->dst = phys[in->dst];
        }
    free(first);
    free(order);
    free(head);
    if (full) glsl_fail(&g->L->err, 0, "the %s shader needs too many registers", g->stage ? "fragment" : "vertex");
    return used;
}

static uint32_t encode_const(link_t* L, src_t s) {
    uint32_t w[4];
    for (int k = 0; k < 4; k++) memcpy(&w[k], &s.v[k], 4);
    for (int c = 0;; c++) {
        if (c == (int)FGPU_GL_MAX_CONSTANTS) glsl_fail(&L->err, 0, "too many constants");
        if (c == L->nconsts) L->nconsts++;
        uint8_t sw[4];
        float v[4];
        memcpy(v, L->consts[c], 16);
        int used = L->const_used[c];
        bool ok = true;
        for (int k = 0; k < 4 && ok; k++) {
            int i = 0;
            for (; i < used; i++) { uint32_t x; memcpy(&x, &v[i], 4); if (x == w[k]) break; }
            if (i == used) { if (used == 4) { ok = false; break; } memcpy(&v[used++], &w[k], 4); }
            sw[k] = (uint8_t)i;
        }
        if (!ok) continue;
        memcpy(L->consts[c], v, 16);
        L->const_used[c] = (uint8_t)used;
        return FGPU_SRC_EX(FGPU_FILE_CONST, (uint32_t)c, FGPU_SWIZZLE(sw[0], sw[1], sw[2], sw[3]));
    }
}

static uint32_t encode_src(link_t* L, const src_t* s) {
    if (s->file == F_IMM) return encode_const(L, *s);
    if (!s->file) return 0;
    return FGPU_SRC_EX(s->file, (uint32_t)s->idx, FGPU_SWIZZLE(s->sw[0], s->sw[1], s->sw[2], s->sw[3])) |
           (s->neg ? FGPU_SRC_NEGATE : 0) | (s->abs ? FGPU_SRC_ABS : 0);
}

static void encode(gen_t* g, uint32_t* w) {
    for (int i = 0; i < g->n; i++, w += 5) {
        const inst_t* in = &g->code[i];
        memset(w, 0, 20);
        w[0] = in->op;
        if (in->op == FGPU_SOP_JMP || in->op == FGPU_SOP_JZ) w[1] = (uint32_t)g->labels[in->dst];
        else if (in->op == FGPU_SOP_LOOP) w[1] = (uint32_t)in->dst;
        else if (writes_reg(in)) w[1] = FGPU_DST(in->dfile, (uint32_t)in->dst, in->mask);
        bool raw = in->op == FGPU_SOP_TEX || (in->op >= FGPU_SOP_TEXL && in->op <= FGPU_SOP_UNIFORM_LOAD);
        w[2] = encode_src(g->L, &in->a);
        w[3] = raw ? in->raw : encode_src(g->L, &in->b);
        w[4] = encode_src(g->L, &in->c);
    }
}

/* ---- linking ---- */

static void run_main(gen_t* g) {
    func_t* m = NULL;
    for (int u = 0; u < g->nunits; u++) {
        if (g->units[u]->stage != g->stage) continue;
        for (var_t* v = g->units[u]->globals; v; v = v->next) v->bound = false;
        for (func_t* f = g->units[u]->funcs; f; f = f->next) if (!strcmp(f->name, "main") && f->body) m = f;
    }
    if (!m) glsl_fail(&g->L->err, 0, "the %s shader has no main()", g->stage ? "fragment" : "vertex");
    for (int u = 0; u < g->nunits; u++) {
        if (g->units[u]->stage != g->stage) continue;
        for (var_t* v = g->units[u]->globals; v; v = v->next) {
            // They start here, outside of every branch.
            if (v->kind == V_OUT || v->kind == V_GLOBAL) {
                if (strncmp(v->name, "gl_", 3) || v->nassign || v->init) {
                    if (v->bound) continue;
                    bind_global(g, v);
                    if (!v->init && !v->fixed) zero_fill(g, v->val);
                }
            }
        }
    }
    node_t call_main = { .kind = N_CALL, .name = "main" };
    inline_call(g, &call_main, m, NULL);
}

static val_t* find_out(gen_t* g, const char* name) {
    for (int u = 0; u < g->nunits; u++) {
        if (g->units[u]->stage != g->stage) continue;
        for (var_t* v = g->units[u]->globals; v; v = v->next)
            if (v->kind == V_OUT && v->bound && !strcmp(v->name, name)) return &v->val;
    }
    return NULL;
}

static void fragment_outputs(gen_t* g) {
    val_t* c = find_out(g, "gl_FragColor");
    if (!c) c = find_out(g, "gl_FragData");
    if (!c) {
        var_t* best = NULL;
        for (int u = 0; u < g->nunits; u++) {
            if (g->units[u]->stage != g->stage) continue;
            for (var_t* v = g->units[u]->globals; v; v = v->next)
                if (v->kind == V_OUT && v->bound && strncmp(v->name, "gl_", 3) && v->location < 1 && (!best || v->location == 0)) best = v;
        }
        if (best) c = &best->val;
    }
    if (c) {
        int rows = c->t->base == B_ARRAY ? c->t->elem->rows : c->t->rows;
        mov_to(g, F_OUTPUT, 0, (1 << rows) - 1, c->r[0]);
    }
    val_t* d = find_out(g, "gl_FragDepth");
    if (d) {
        g->flags |= FGPU_SHADER_FLAG_DEPTH;
        mov_to(g, F_OUTPUT, 1, 1, d->r[0]);
    }
}

static int fixed_location(const char* name) {
    static const struct { const char* n; int l; } k[] = {
        { "gl_Vertex", 0 }, { "gl_Normal", 2 }, { "gl_Color", 3 }, { "gl_SecondaryColor", 4 }, { "gl_FogCoord", 5 },
    };
    for (size_t i = 0; i < 5; i++) if (!strcmp(name, k[i].n)) return k[i].l;
    if (!strncmp(name, "gl_MultiTexCoord", 16)) return 8 + name[16] - '0';
    return -1;
}

static uint32_t attributes(link_t* L, gen_t* g, const glsl_binding_t* b, int nb) {
    uint32_t used = 0, mask = 0;
    int map[256];
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < L->nattrs; i++) {
            attr_t* a = &L->attrs[i];
            int regs = glsl_regs(a->t);
            if (!pass) {
                a->location = fixed_location(a->name);
                if (a->location < 0) a->location = a->v->location;
                if (a->location < 0) for (int k = 0; k < nb; k++) if (!strcmp(b[k].name, a->name)) a->location = b[k].location;
            } else if (a->location < 0) {
                for (int l = 0; l + regs <= (int)FGPU_GL_MAX_ATTRIBS && a->location < 0; l++)
                    if (!((used >> l) & ((1u << regs) - 1))) a->location = l;
                if (a->location < 0) glsl_fail(&L->err, 0, "too many attributes");
            }
            if (a->location >= 0) {
                if (a->location + regs > (int)FGPU_GL_MAX_ATTRIBS) glsl_fail(&L->err, 0, "attribute '%s': bad location", a->name);
                used |= ((1u << regs) - 1) << a->location;
                for (int k = 0; k < regs && a->first + k < 256; k++) map[a->first + k] = a->location + k;
            }
        }
    for (int i = 0; i < g->n; i++) {
        src_t* s[3] = { &g->code[i].a, &g->code[i].b, &g->code[i].c };
        for (int k = 0; k < 3; k++) if (s[k]->file == F_INPUT) { s[k]->idx = map[s[k]->idx]; mask |= 1u << s[k]->idx; }
    }
    glsl_program_t* o = L->out;
    o->attribs = calloc((size_t)L->nattrs + 1, sizeof(glsl_attrib_t));
    if (!o->attribs) abort();
    for (int i = 0; i < L->nattrs; i++) {
        const attr_t* a = &L->attrs[i];
        o->attribs[o->attrib_count++] = (glsl_attrib_t){ strdup(a->name), a->t->base, a->t->rows, a->t->cols, a->location };
    }
    return mask;
}

bool glsl_link(glsl_unit_t* const* units, int count, const glsl_binding_t* bindings, int nb, glsl_program_t* out) {
    memset(out, 0, sizeof(*out));
    link_t* L = calloc(1, sizeof(*L));
    gen_t* gs = calloc(2, sizeof(gen_t));
    if (!L || !gs) abort();
    L->out = out;
    volatile bool ok = false;
    if (setjmp(L->err.jump)) {
        out->log = strdup(L->err.text);
        goto done;
    }
    for (int s = 0; s < 2; s++) {
        gs[s] = (gen_t){ .L = L, .a = &L->a, .stage = s, .units = units, .brk = -1, .cont = -1 };
        int own = 0;
        for (int i = 0; i < count; i++) if (units[i]->stage == s) own++;
        if (!own) glsl_fail(&L->err, 0, "no %s shader", s ? "fragment" : "vertex");
        gs[s].nunits = count;
        gs[s].several = own > 1;
    }
    // The fragment shader first: it decides which varyings there are.
    gen_t* f = &gs[1];
    run_main(f);
    fragment_outputs(f);
    drop_dead(f);
    int nvar = 0;
    uint32_t flat = 0;
    for (int i = 0; i < f->n; i++) {
        src_t* s[3] = { &f->code[i].a, &f->code[i].b, &f->code[i].c };
        for (int k = 0; k < 3; k++) {
            if (s[k]->file != F_INPUT) continue;
            varying_t* v = &L->varyings[s[k]->idx];
            if (v->slot < 0) {
                if (nvar == (int)FGPU_GL_MAX_VARYINGS) glsl_fail(&L->err, 0, "too many varyings");
                v->slot = nvar++;
                if (v->flat) flat |= 1u << v->slot;
            }
            s[k]->idx = v->slot;
        }
    }
    gen_t* v = &gs[0];
    run_main(v);
    val_t* pos = find_out(v, "gl_Position");
    if (pos) mov_to(v, F_OUTPUT, 0, 15, pos->r[0]);
    for (int i = 0; i < L->nvaryings; i++) {
        if (L->varyings[i].slot < 0) continue;
        val_t* o = find_out(v, L->varyings[i].name);
        if (!o && strncmp(L->varyings[i].name, "gl_", 3)) glsl_fail(&L->err, 0, "the vertex shader does not write '%s'", L->varyings[i].name);
        if (o && L->varyings[i].reg < o->n) mov_to(v, F_OUTPUT, 1 + L->varyings[i].slot, 15, o->r[L->varyings[i].reg]);
    }
    val_t* ps = find_out(v, "gl_PointSize");
    if (ps) { mov_to(v, F_OUTPUT, 1 + nvar, 1, ps->r[0]); v->flags |= FGPU_SHADER_FLAG_POINT_SIZE; out->point_size = true; }
    drop_dead(v);
    uint32_t attrib_mask = attributes(L, v, bindings, nb);
    int temps = 0;
    for (int s = 0; s < 2; s++) {
        int t = allocate(&gs[s]);
        if (t > temps) temps = t;
        // A label behind the last instruction is fine; the stage needs at least one.
        if (!gs[s].n) put(&gs[s], FGPU_SOP_NOP);
        if (gs[s].n > (int)FGPU_GL_MAX_INSTRUCTIONS) glsl_fail(&L->err, 0, "the %s shader is too long (%d instructions)", s ? "fragment" : "vertex", gs[s].n);
    }
    size_t code = (size_t)(gs[0].n + gs[1].n) * 5;
    uint32_t* w = calloc(sizeof(fgpu_shader_header_t) / 4 + code + FGPU_GL_MAX_CONSTANTS * 4, 4);
    if (!w) abort();
    out->blob = w;
    fgpu_shader_header_t h = {
        .magic = FGPU_SHADER_MAGIC, .version = FGPU_SHADER_VERSION_GL, .flags = gs[0].flags | gs[1].flags | flat << 16,
        .vs_offset = sizeof(h) / 4, .vs_count = (uint32_t)gs[0].n, .fs_count = (uint32_t)gs[1].n,
        .attrib_mask = attrib_mask, .varying_count = (uint32_t)nvar, .uniform_count = (uint32_t)out->registers,
        .texture_mask = L->texture_mask, .temp_count = (uint32_t)temps
    };
    h.fs_offset = h.vs_offset + h.vs_count * 5;
    h.const_offset = h.fs_offset + h.fs_count * 5;
    encode(&gs[0], w + h.vs_offset);
    encode(&gs[1], w + h.fs_offset);
    h.const_count = (uint32_t)L->nconsts;
    memcpy(w + h.const_offset, L->consts, (size_t)L->nconsts * 16);
    h.size = out->bytes = (h.const_offset + h.const_count * 4) * 4;
    memcpy(w, &h, sizeof(h));
    out->log = strdup("");
    ok = true;
done:
    for (int s = 0; s < 2; s++) { free(gs[s].code); free(gs[s].isvar); free(gs[s].labels); free(gs[s].loops); }
    free(gs);
    free(L->vars);
    free(L->varyings);
    arena_free(&L->a);
    free(L);
    if (!ok) { char* log = out->log; out->log = NULL; glsl_program_free(out); out->log = log; }
    return ok;
}

void glsl_program_free(glsl_program_t* p) {
    for (int i = 0; i < p->uniform_count; i++) free(p->uniforms[i].name);
    for (int i = 0; i < p->block_count; i++) free(p->blocks[i].name);
    for (int i = 0; i < p->attrib_count; i++) free(p->attribs[i].name);
    free(p->uniforms);
    free(p->blocks);
    free(p->attribs);
    free(p->blob);
    free(p->log);
    memset(p, 0, sizeof(*p));
}
