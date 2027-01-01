// GLSL parser: tokens to a syntax tree. Names are resolved here, types while generating code.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "glsl_int.h"

/* ---- types ---- */

static const struct { const char* name; type_t t; } k_types[] = {
#define T(n, b, r, c) { n, { .base = b, .rows = r, .cols = c } }
    T("void", B_VOID, 0, 0), T("bool", B_BOOL, 1, 1), T("int", B_INT, 1, 1), T("uint", B_UINT, 1, 1), T("float", B_FLOAT, 1, 1),
    T("double", B_FLOAT, 1, 1),
    T("vec2", B_FLOAT, 2, 1), T("vec3", B_FLOAT, 3, 1), T("vec4", B_FLOAT, 4, 1),
    T("bvec2", B_BOOL, 2, 1), T("bvec3", B_BOOL, 3, 1), T("bvec4", B_BOOL, 4, 1),
    T("ivec2", B_INT, 2, 1), T("ivec3", B_INT, 3, 1), T("ivec4", B_INT, 4, 1),
    T("uvec2", B_UINT, 2, 1), T("uvec3", B_UINT, 3, 1), T("uvec4", B_UINT, 4, 1),
    T("mat2", B_FLOAT, 2, 2), T("mat3", B_FLOAT, 3, 3), T("mat4", B_FLOAT, 4, 4),
    T("mat2x2", B_FLOAT, 2, 2), T("mat2x3", B_FLOAT, 3, 2), T("mat2x4", B_FLOAT, 4, 2),
    T("mat3x2", B_FLOAT, 2, 3), T("mat3x3", B_FLOAT, 3, 3), T("mat3x4", B_FLOAT, 4, 3),
    T("mat4x2", B_FLOAT, 2, 4), T("mat4x3", B_FLOAT, 3, 4), T("mat4x4", B_FLOAT, 4, 4),
#undef T
#define S(n, k) { n, { .base = B_SAMPLER, .rows = 1, .cols = 1, .sampler = k } }
    S("sampler1D", GLSL_SAMPLER_1D), S("sampler2D", GLSL_SAMPLER_2D), S("sampler2DShadow", GLSL_SAMPLER_2D_SHADOW),
    S("sampler2DRect", GLSL_SAMPLER_RECT), S("isampler2D", GLSL_SAMPLER_2D), S("usampler2D", GLSL_SAMPLER_2D),
#undef S
};

static const char* const k_no_type[] = {
    "sampler3D", "samplerCube", "samplerCubeShadow", "sampler1DShadow", "sampler1DArray", "sampler2DArray",
    "sampler1DArrayShadow", "sampler2DArrayShadow", "samplerBuffer", "sampler2DMS", "sampler2DMSArray",
    "sampler2DRectShadow", "isampler1D", "isampler3D", "isamplerBuffer", "usamplerBuffer", "isampler2DArray", "usampler2DArray"
};

const type_t* glsl_builtin_type(const char* name) {
    for (size_t i = 0; i < sizeof(k_types) / sizeof(k_types[0]); i++) if (!strcmp(name, k_types[i].name)) return &k_types[i].t;
    return NULL;
}

type_t* glsl_basic(arena_t* a, int base, int rows, int cols) {
    type_t* t = arena_get(a, sizeof(*t));
    t->base = base;
    t->rows = rows;
    t->cols = cols;
    return t;
}

type_t* glsl_array(arena_t* a, type_t* elem, int len) {
    type_t* t = arena_get(a, sizeof(*t));
    t->base = B_ARRAY;
    t->elem = elem;
    t->len = len;
    return t;
}

int glsl_regs(const type_t* t) {
    if (t->base == B_ARRAY) return t->len * glsl_regs(t->elem);
    if (t->base == B_STRUCT) {
        int n = 0;
        for (int i = 0; i < t->nfields; i++) n += glsl_regs(t->fields[i].type);
        return n;
    }
    return t->base == B_VOID ? 0 : t->cols;
}

bool glsl_same_type(const type_t* a, const type_t* b) {
    if (a->base != b->base) return false;
    if (a->base == B_ARRAY) return (a->len == b->len || !a->len || !b->len) && glsl_same_type(a->elem, b->elem);
    if (a->base == B_STRUCT) return a == b || (a->name && b->name && !strcmp(a->name, b->name));
    return a->rows == b->rows && a->cols == b->cols && a->sampler == b->sampler;
}

/* ---- parser ---- */

typedef struct sym { const char* name; var_t* var; type_t* type; int depth; struct sym* next; } sym_t;

typedef struct {
    arena_t* a;
    error_t* err;
    token_t* t;
    glsl_unit_t* u;
    sym_t* syms;
    int depth;
    bool prelude;               // reading k_prelude: gl_ names may be declared
    var_t** last_global;
    func_t** last_func;
} parser_t;

typedef struct {
    bool is_const, attribute, varying, uniform, in, out, inout, flat, std140, row_major;
    int location;
    bool any;
} quals_t;

static bool is(const parser_t* p, int punct) { return p->t->kind == T_PUNCT && p->t->p == punct; }
static bool word(const parser_t* p, const char* w) { return p->t->kind == T_IDENT && !strcmp(p->t->s, w); }
static bool eat(parser_t* p, int punct) { if (!is(p, punct)) return false; p->t++; return true; }
static bool eat_word(parser_t* p, const char* w) { if (!word(p, w)) return false; p->t++; return true; }

static const char* token_text(const token_t* t, char* buf) {
    if (t->kind == T_END) return "the end of the shader";
    if (t->kind != T_PUNCT) return t->s ? t->s : "?";
    buf[0] = (char)t->p; buf[1] = (char)(t->p >> 8); buf[2] = (char)(t->p >> 16); buf[3] = 0;
    return buf;
}

static void expect(parser_t* p, int punct) {
    if (eat(p, punct)) return;
    char a[4] = { (char)punct, (char)(punct >> 8), (char)(punct >> 16), 0 }, b[4];
    glsl_fail(p->err, p->t->line, "'%s' expected before '%s'", a, token_text(p->t, b));
}

static const char* ident(parser_t* p) {
    char b[4];
    if (p->t->kind != T_IDENT) glsl_fail(p->err, p->t->line, "name expected before '%s'", token_text(p->t, b));
    return (p->t++)->s;
}

static node_t* mk(parser_t* p, int kind, int line) {
    node_t* n = arena_get(p->a, sizeof(*n));
    n->kind = kind;
    n->line = line;
    return n;
}

static sym_t* lookup(parser_t* p, const char* name) {
    for (sym_t* s = p->syms; s; s = s->next) if (!strcmp(s->name, name)) return s;
    return NULL;
}

static sym_t* add_sym(parser_t* p, const char* name) {
    sym_t* s = arena_get(p->a, sizeof(*s));
    s->name = name;
    s->depth = p->depth;
    s->next = p->syms;
    p->syms = s;
    return s;
}

static void scope_in(parser_t* p) { p->depth++; }
static void scope_out(parser_t* p) {
    while (p->syms && p->syms->depth == p->depth) p->syms = p->syms->next;
    p->depth--;
}

static type_t* named_type(parser_t* p, const char* name) {
    const type_t* b = glsl_builtin_type(name);
    if (b) return (type_t*)b;
    for (size_t i = 0; i < sizeof(k_no_type) / sizeof(k_no_type[0]); i++)
        if (!strcmp(name, k_no_type[i])) glsl_fail(p->err, p->t->line, "%s is not supported yet", name);
    sym_t* s = lookup(p, name);
    return s ? s->type : NULL;
}

static node_t* expression(parser_t* p);
static node_t* assignment(parser_t* p);
static type_t* type_spec(parser_t* p);

// A constant integer: numbers, constants and the usual operators.
static int const_int(parser_t* p, const node_t* n) {
    if (n->kind == N_NUM) return (int)n->f;
    if (n->kind == N_VAR && n->var && n->var->constant && n->var->init) return const_int(p, n->var->init);
    if (n->kind == N_UNARY && n->op == '-') return -const_int(p, n->a);
    if (n->kind == N_BIN) {
        int a = const_int(p, n->a), b = const_int(p, n->b);
        switch (n->op) {
            case '+': return a + b;
            case '-': return a - b;
            case '*': return a * b;
            case '/': if (b) return a / b; break;
            case '%': if (b) return a % b; break;
            case P2('<', '<'): return a << (b & 31);
            case P2('>', '>'): return a >> (b & 31);
        }
    }
    if (n->kind == N_CTOR && n->a && !n->a->next) return const_int(p, n->a);
    glsl_fail(p->err, n->line, "constant integer expected");
}

static type_t* array_suffix(parser_t* p, type_t* t) {
    while (eat(p, '[')) {
        int len = 0, line = p->t->line;
        if (!is(p, ']')) {
            len = const_int(p, expression(p));
            if (len < 1 || len > 65536) glsl_fail(p->err, line, "bad array size %d", len);
        }
        expect(p, ']');
        t = glsl_array(p->a, t, len);
    }
    return t;
}

// An assignment to (part of) a variable: it is no constant.
static void mark(node_t* n) {
    while (n && (n->kind == N_INDEX || n->kind == N_FIELD)) n = n->a;
    if (n && n->kind == N_VAR && n->var) n->var->nassign++;
}

static node_t* args(parser_t* p, node_t* call) {
    node_t** last = &call->a;
    if (word(p, "void") && p->t[1].kind == T_PUNCT && p->t[1].p == ')') p->t++;
    while (!is(p, ')')) {
        *last = assignment(p);
        last = &(*last)->next;
        if (!eat(p, ',')) break;
    }
    expect(p, ')');
    return call;
}

static node_t* primary(parser_t* p) {
    const token_t* t = p->t;
    int line = t->line;
    if (t->kind == T_INT || t->kind == T_UINT || t->kind == T_FLOAT) {
        p->t++;
        node_t* n = mk(p, N_NUM, line);
        n->f = (float)t->f;
        n->type = (type_t*)glsl_builtin_type(t->kind == T_INT ? "int" : t->kind == T_UINT ? "uint" : "float");
        return n;
    }
    if (eat(p, '(')) {
        node_t* n = expression(p);
        expect(p, ')');
        return n;
    }
    const char* name = ident(p);
    if (!strcmp(name, "true") || !strcmp(name, "false")) {
        node_t* n = mk(p, N_NUM, line);
        n->f = name[0] == 't';
        n->type = (type_t*)glsl_builtin_type("bool");
        return n;
    }
    sym_t* s = lookup(p, name);
    if (s && s->var) {
        node_t* n = mk(p, N_VAR, line);
        n->var = s->var;
        n->name = name;
        return n;
    }
    type_t* ty = named_type(p, name);
    if (ty) {
        if (is(p, '[')) ty = array_suffix(p, ty);
        expect(p, '(');
        node_t* n = mk(p, N_CTOR, line);
        n->type = ty;
        return args(p, n);
    }
    if (eat(p, '(')) {
        node_t* n = mk(p, N_CALL, line);
        n->name = name;
        args(p, n);
        for (func_t* f = p->u->funcs; f; f = f->next) {
            if (strcmp(f->name, name)) continue;
            n->op = 1;                  // one of the shader's own functions: it may change variables
            var_t* v = f->params;
            for (node_t* a = n->a; a && v; a = a->next, v = v->next) if (v->dir != Q_IN) mark(a);
        }
        if (!strcmp(name, "modf") && n->a) { mark(n->a->next); n->op = 1; }
        return n;
    }
    glsl_fail(p->err, line, "'%s' is not declared", name);
}

static node_t* postfix(parser_t* p) {
    node_t* n = primary(p);
    for (;;) {
        int line = p->t->line;
        if (eat(p, '[')) {
            node_t* i = mk(p, N_INDEX, line);
            i->a = n;
            i->b = expression(p);
            expect(p, ']');
            n = i;
        } else if (eat(p, '.')) {
            const char* name = ident(p);
            if (!strcmp(name, "length") && is(p, '(')) {
                p->t++;
                expect(p, ')');
                node_t* l = mk(p, N_LENGTH, line);
                l->a = n;
                n = l;
                continue;
            }
            node_t* f = mk(p, N_FIELD, line);
            f->a = n;
            f->name = name;
            n = f;
        } else if (is(p, P2('+', '+')) || is(p, P2('-', '-'))) {
            node_t* i = mk(p, N_POSTINC, line);
            i->op = (p->t++)->p & 0xFF;
            i->a = n;
            mark(n);
            n = i;
        } else return n;
    }
}

static node_t* unary(parser_t* p) {
    int line = p->t->line;
    if (is(p, P2('+', '+')) || is(p, P2('-', '-'))) {
        node_t* n = mk(p, N_PREINC, line);
        n->op = (p->t++)->p & 0xFF;
        n->a = unary(p);
        mark(n->a);
        return n;
    }
    if (is(p, '-') || is(p, '+') || is(p, '!') || is(p, '~')) {
        int op = (p->t++)->p;
        node_t* a = unary(p);
        if (op == '+') return a;
        node_t* n = mk(p, N_UNARY, line);
        n->op = op;
        n->a = a;
        return n;
    }
    return postfix(p);
}

static int precedence(const token_t* t) {
    if (t->kind != T_PUNCT) return 0;
    switch (t->p) {
        case P2('|', '|'): return 1;
        case P2('^', '^'): return 2;
        case P2('&', '&'): return 3;
        case '|': return 4;
        case '^': return 5;
        case '&': return 6;
        case P2('=', '='): case P2('!', '='): return 7;
        case '<': case '>': case P2('<', '='): case P2('>', '='): return 8;
        case P2('<', '<'): case P2('>', '>'): return 9;
        case '+': case '-': return 10;
        case '*': case '/': case '%': return 11;
        default: return 0;
    }
}

static node_t* binary(parser_t* p, int min) {
    node_t* a = unary(p);
    for (;;) {
        int pr = precedence(p->t);
        if (!pr || pr <= min) return a;
        node_t* n = mk(p, N_BIN, p->t->line);
        n->op = (p->t++)->p;
        n->a = a;
        n->b = binary(p, pr);
        a = n;
    }
}

static node_t* assignment(parser_t* p) {
    node_t* a = binary(p, 0);
    int line = p->t->line;
    if (eat(p, '?')) {
        node_t* n = mk(p, N_COND, line);
        n->a = a;
        n->b = expression(p);
        expect(p, ':');
        n->c = assignment(p);
        return n;
    }
    if (p->t->kind != T_PUNCT) return a;
    int op = -1;
    switch (p->t->p) {
        case '=': op = 0; break;
        case P2('+', '='): case P2('-', '='): case P2('*', '='): case P2('/', '='): case P2('%', '='):
        case P2('&', '='): case P2('|', '='): case P2('^', '='): op = p->t->p & 0xFF; break;
        case P3('<', '<', '='): case P3('>', '>', '='): op = p->t->p & 0xFFFF; break;
    }
    if (op < 0) return a;
    p->t++;
    node_t* n = mk(p, N_ASSIGN, line);
    n->op = op;
    n->a = a;
    mark(a);
    n->b = assignment(p);
    return n;
}

static node_t* expression(parser_t* p) {
    node_t* a = assignment(p);
    while (is(p, ',')) {
        node_t* n = mk(p, N_COMMA, (p->t++)->line);
        n->a = a;
        n->b = assignment(p);
        a = n;
    }
    return a;
}

static node_t* initializer(parser_t* p) {
    int line = p->t->line;
    if (!eat(p, '{')) return assignment(p);
    node_t* n = mk(p, N_LIST, line);
    node_t** last = &n->a;
    while (!is(p, '}')) {
        *last = initializer(p);
        last = &(*last)->next;
        if (!eat(p, ',')) break;
    }
    expect(p, '}');
    return n;
}

/* ---- declarations ---- */

static quals_t qualifiers(parser_t* p) {
    quals_t q = { .location = -1 };
    for (;; q.any = true) {
        if (eat_word(p, "const")) q.is_const = true;
        else if (eat_word(p, "attribute")) q.attribute = true;
        else if (eat_word(p, "varying")) q.varying = true;
        else if (eat_word(p, "uniform")) q.uniform = true;
        else if (eat_word(p, "in")) q.in = true;
        else if (eat_word(p, "out")) q.out = true;
        else if (eat_word(p, "inout")) q.inout = true;
        else if (eat_word(p, "flat")) q.flat = true;
        else if (eat_word(p, "smooth") || eat_word(p, "noperspective") || eat_word(p, "centroid") || eat_word(p, "invariant") ||
                 eat_word(p, "highp") || eat_word(p, "mediump") || eat_word(p, "lowp") || eat_word(p, "precise")) {}
        else if (eat_word(p, "layout")) {
            expect(p, '(');
            while (!is(p, ')')) {
                const char* name = ident(p);
                int value = 0;
                if (eat(p, '=')) value = const_int(p, binary(p, 0));
                if (!strcmp(name, "location")) q.location = value;
                else if (!strcmp(name, "std140")) q.std140 = true;
                else if (!strcmp(name, "row_major")) q.row_major = true;
                if (!eat(p, ',')) break;
            }
            expect(p, ')');
        } else return q;
    }
}

static void fields(parser_t* p, type_t* st) {
    expect(p, '{');
    int cap = 0;
    while (!eat(p, '}')) {
        quals_t q = qualifiers(p);
        if (q.row_major) glsl_fail(p->err, p->t->line, "row_major is not supported");
        type_t* t = type_spec(p);
        do {
            if (st->nfields == cap) {
                field_t* f = arena_get(p->a, sizeof(field_t) * (size_t)(cap = cap ? cap * 2 : 8));
                if (st->nfields) memcpy(f, st->fields, sizeof(field_t) * (size_t)st->nfields);
                st->fields = f;
            }
            const char* name = ident(p);
            st->fields[st->nfields].name = name;
            st->fields[st->nfields++].type = array_suffix(p, t);
        } while (eat(p, ','));
        expect(p, ';');
    }
}

static type_t* type_spec(parser_t* p) {
    if (eat_word(p, "struct")) {
        type_t* st = arena_get(p->a, sizeof(*st));
        st->base = B_STRUCT;
        st->name = "";
        if (p->t->kind == T_IDENT) {
            st->name = ident(p);
            add_sym(p, st->name)->type = st;
        }
        fields(p, st);
        return st;
    }
    int line = p->t->line;
    const char* name = ident(p);
    type_t* t = named_type(p, name);
    if (!t) glsl_fail(p->err, line, "unknown type '%s'", name);
    return array_suffix(p, t);
}

static bool starts_type(parser_t* p) {
    if (p->t->kind != T_IDENT) return false;
    if (word(p, "struct") || word(p, "const") || word(p, "highp") || word(p, "mediump") || word(p, "lowp") || word(p, "flat")) return true;
    const token_t* n = p->t + 1;
    if (n->kind != T_IDENT && !(n->kind == T_PUNCT && n->p == '[')) return false;   // a constructor
    sym_t* s = lookup(p, p->t->s);
    if (s && s->var) return false;
    if (!named_type(p, p->t->s)) return false;
    if (n->kind == T_IDENT) return true;
    while (!(n->kind == T_PUNCT && n->p == ']')) { if (n->kind == T_END) return false; n++; }   // float[3] x / float[3](...)
    return n[1].kind == T_IDENT;
}

static var_t* new_var(parser_t* p, const char* name, type_t* t, int kind) {
    var_t* v = arena_get(p->a, sizeof(*v));
    v->name = name;
    v->type = t;
    v->kind = kind;
    v->location = -1;
    add_sym(p, name)->var = v;
    return v;
}

// An unsized array takes the size of its initializer.
static type_t* sized(parser_t* p, type_t* t, const node_t* init) {
    if (t->base != B_ARRAY || t->len || !init) return t;
    int n = 0;
    if (init->kind == N_LIST || init->kind == N_CTOR) for (node_t* a = init->a; a; a = a->next) n++;
    else if (init->kind == N_VAR && init->var->type->base == B_ARRAY) n = init->var->type->len;
    return n ? glsl_array(p->a, t->elem, n) : t;
}

// name [n] [= init], ... ; after the type. Locals become N_DECL nodes.
static node_t* declarators(parser_t* p, const quals_t* q, type_t* t, int kind) {
    node_t *first = NULL, **last = &first;
    do {
        int line = p->t->line;
        const char* name = ident(p);
        type_t* ty = array_suffix(p, t);
        node_t* init = eat(p, '=') ? initializer(p) : NULL;     // before the name is visible
        ty = sized(p, ty, init);
        if (ty->base == B_VOID) glsl_fail(p->err, line, "'%s' has the type void", name);
        bool builtin = !strncmp(name, "gl_", 3);
        sym_t* old = lookup(p, name);
        var_t* v;
        if (kind != V_LOCAL && old && old->var && old->depth == p->depth) {
            v = old->var;                       // declared again: the array gets its size
            if (ty->base == B_ARRAY && ty->len && v->type->base == B_ARRAY) v->type = ty;
            if (builtin || !v->type) continue;
        } else if (builtin && !p->prelude) {
            glsl_fail(p->err, line, "'%s' cannot be declared", name);
        } else {
            v = new_var(p, name, ty, kind);
            if (kind != V_LOCAL) { *p->last_global = v; p->last_global = &v->next; }
        }
        v->constant = q->is_const;
        v->flat = q->flat || ty->base == B_INT || ty->base == B_UINT;
        v->location = q->location;
        v->init = init;
        if (kind == V_LOCAL) {
            node_t* d = mk(p, N_DECL, line);
            d->var = v;
            d->a = init;
            *last = d;
            last = &d->next;
        }
    } while (eat(p, ','));
    return first;
}

static node_t* statement(parser_t* p);

static node_t* block(parser_t* p) {     // after '{'
    node_t* b = mk(p, N_BLOCK, p->t->line);
    node_t** last = &b->a;
    while (!eat(p, '}')) {
        if (p->t->kind == T_END) glsl_fail(p->err, p->t->line, "'}' expected before the end of the shader");
        *last = statement(p);
        while (*last) last = &(*last)->next;
    }
    return b;
}

static node_t* body(parser_t* p) {
    scope_in(p);
    node_t* b = mk(p, N_BLOCK, p->t->line);
    b->a = statement(p);
    scope_out(p);
    return b;
}

static node_t* statement(parser_t* p) {
    int line = p->t->line;
    if (eat(p, ';')) return mk(p, N_BLOCK, line);
    if (eat(p, '{')) {
        scope_in(p);
        node_t* b = block(p);
        scope_out(p);
        return b;
    }
    if (eat_word(p, "precision")) { while (!eat(p, ';')) p->t++; return mk(p, N_BLOCK, line); }
    if (starts_type(p)) {
        quals_t q = qualifiers(p);
        type_t* t = type_spec(p);
        node_t* n = is(p, ';') ? mk(p, N_BLOCK, line) : declarators(p, &q, t, V_LOCAL);
        expect(p, ';');
        return n;
    }
    if (eat_word(p, "if")) {
        node_t* n = mk(p, N_IF, line);
        expect(p, '(');
        n->a = expression(p);
        expect(p, ')');
        n->b = body(p);
        if (eat_word(p, "else")) n->c = body(p);
        return n;
    }
    if (eat_word(p, "for")) {
        node_t* n = mk(p, N_FOR, line);
        expect(p, '(');
        scope_in(p);
        n->a = statement(p);
        if (!is(p, ';')) n->b = expression(p);
        expect(p, ';');
        if (!is(p, ')')) n->c = expression(p);
        expect(p, ')');
        n->d = body(p);
        scope_out(p);
        return n;
    }
    if (eat_word(p, "while")) {
        node_t* n = mk(p, N_WHILE, line);
        expect(p, '(');
        n->b = expression(p);
        expect(p, ')');
        n->d = body(p);
        return n;
    }
    if (eat_word(p, "do")) {
        node_t* n = mk(p, N_DO, line);
        n->d = body(p);
        if (!eat_word(p, "while")) glsl_fail(p->err, p->t->line, "'while' expected");
        expect(p, '(');
        n->b = expression(p);
        expect(p, ')');
        expect(p, ';');
        return n;
    }
    if (eat_word(p, "switch")) {
        node_t* n = mk(p, N_SWITCH, line);
        expect(p, '(');
        n->a = expression(p);
        expect(p, ')');
        expect(p, '{');
        scope_in(p);
        n->b = block(p);
        scope_out(p);
        return n;
    }
    if (eat_word(p, "case")) {
        node_t* n = mk(p, N_CASE, line);
        n->a = expression(p);
        expect(p, ':');
        return n;
    }
    if (word(p, "default")) {
        p->t++;
        expect(p, ':');
        return mk(p, N_CASE, line);
    }
    node_t* n = NULL;
    if (eat_word(p, "return")) {
        n = mk(p, N_RETURN, line);
        if (!is(p, ';')) n->a = expression(p);
    } else if (eat_word(p, "break")) n = mk(p, N_BREAK, line);
    else if (eat_word(p, "continue")) n = mk(p, N_CONTINUE, line);
    else if (eat_word(p, "discard")) n = mk(p, N_DISCARD, line);
    else {
        n = mk(p, N_EXPR, line);
        n->a = expression(p);
    }
    expect(p, ';');
    return n;
}

static void function(parser_t* p, type_t* ret, const char* name) {      // after '('
    func_t* f = arena_get(p->a, sizeof(*f));
    f->name = name;
    f->ret = ret;
    scope_in(p);
    var_t** last = &f->params;
    if (word(p, "void") && p->t[1].kind == T_PUNCT && p->t[1].p == ')') p->t++;
    while (!is(p, ')')) {
        quals_t q = qualifiers(p);
        type_t* t = type_spec(p);
        const char* pn = p->t->kind == T_IDENT ? ident(p) : "";
        t = array_suffix(p, t);
        var_t* v = new_var(p, pn, t, V_LOCAL);
        v->dir = q.inout ? Q_INOUT : q.out ? Q_OUT : Q_IN;
        if (v->dir != Q_IN) v->nassign++;
        *last = v;
        last = &v->next;
        f->nparams++;
        if (!eat(p, ',')) break;
    }
    expect(p, ')');
    *p->last_func = f;                  // visible inside (the compiler reports recursion)
    p->last_func = &f->next;
    if (!eat(p, ';')) {
        expect(p, '{');
        f->body = block(p);
    }
    scope_out(p);
}

static void uniform_block(parser_t* p, const char* name) {
    block_t* b = arena_get(p->a, sizeof(*b));
    type_t* st = arena_get(p->a, sizeof(*st));
    st->base = B_STRUCT;
    st->name = b->name = name;
    b->type = st;
    fields(p, st);
    if (p->t->kind == T_IDENT) {        // an instance: members are instance.member
        const char* inst = ident(p);
        if (is(p, '[')) glsl_fail(p->err, p->t->line, "arrays of uniform blocks are not supported");
        var_t* v = new_var(p, inst, st, V_UNIFORM);
        v->block = b;
        v->offset = -1;
        *p->last_global = v;
        p->last_global = &v->next;
    } else {
        for (int i = 0; i < st->nfields; i++) {
            var_t* v = new_var(p, st->fields[i].name, st->fields[i].type, V_UNIFORM);
            v->block = b;
            v->offset = i;
            *p->last_global = v;
            p->last_global = &v->next;
        }
    }
    expect(p, ';');
}

static void external(parser_t* p) {
    if (eat(p, ';')) return;
    if (eat_word(p, "precision")) { while (!eat(p, ';')) p->t++; return; }
    int line = p->t->line;
    quals_t q = qualifiers(p);
    if (q.any && eat(p, ';')) return;                       // layout(...) in;
    if (q.any && p->t->kind == T_IDENT && p->t[1].kind == T_PUNCT) {
        if (p->t[1].p == '{') {
            const char* name = ident(p);
            if (q.uniform) { uniform_block(p, name); return; }
            if (strcmp(name, "gl_PerVertex")) glsl_fail(p->err, line, "in and out blocks are not supported");
            while (!eat(p, '}')) { if (p->t->kind == T_END) glsl_fail(p->err, line, "'}' expected"); p->t++; }
            expect(p, ';');
            return;
        }
        if ((p->t[1].p == ';' || p->t[1].p == ',') && !named_type(p, p->t->s)) {    // invariant gl_Position;
            while (!eat(p, ';')) { if (p->t->kind == T_END) glsl_fail(p->err, line, "';' expected"); p->t++; }
            return;
        }
    }
    type_t* t = type_spec(p);
    if (eat(p, ';')) return;                                // struct X { ... };
    if (p->t->kind == T_IDENT && p->t[1].kind == T_PUNCT && p->t[1].p == '(') {
        const char* name = ident(p);
        p->t++;
        function(p, t, name);
        return;
    }
    bool vs = p->u->stage == GLSL_VERTEX;
    int kind = V_GLOBAL;
    if (q.uniform) kind = V_UNIFORM;
    else if (q.attribute) kind = V_IN;
    else if (q.varying) kind = vs ? V_OUT : V_IN;
    else if (q.in) kind = V_IN;
    else if (q.out) kind = V_OUT;
    declarators(p, &q, t, kind);
    expect(p, ';');
}

/* ---- what GLSL has built in, written in GLSL ---- */

static const struct { const char* when; int stage; const char* text; } k_prelude[] = {
    { "gl_ModelViewMatrix", -1, "uniform mat4 gl_ModelViewMatrix, gl_ModelViewMatrixInverse, gl_ModelViewMatrixTranspose, gl_ModelViewMatrixInverseTranspose;" },
    { "gl_ProjectionMatrix", -1, "uniform mat4 gl_ProjectionMatrix, gl_ProjectionMatrixInverse, gl_ProjectionMatrixTranspose, gl_ProjectionMatrixInverseTranspose;" },
    { "gl_ModelViewProjectionMatrix", -1, "uniform mat4 gl_ModelViewProjectionMatrix, gl_ModelViewProjectionMatrixInverse, gl_ModelViewProjectionMatrixTranspose, gl_ModelViewProjectionMatrixInverseTranspose;" },
    { "ftransform", -1, "uniform mat4 gl_ftransformMatrix;" },
    { "gl_NormalMatrix", -1, "uniform mat3 gl_NormalMatrix;" },
    { "gl_NormalScale", -1, "uniform float gl_NormalScale;" },
    { "gl_TextureMatrix", -1, "uniform mat4 gl_TextureMatrix[8], gl_TextureMatrixInverse[8], gl_TextureMatrixTranspose[8], gl_TextureMatrixInverseTranspose[8];" },
    { "gl_ClipPlane", -1, "uniform vec4 gl_ClipPlane[6];" },
    { "gl_DepthRange", -1, "struct gl_DepthRangeParameters { float near, far, diff; }; uniform gl_DepthRangeParameters gl_DepthRange;" },
    { "gl_Point", -1, "struct gl_PointParameters { float size, sizeMin, sizeMax, fadeThresholdSize, distanceConstantAttenuation, distanceLinearAttenuation, distanceQuadraticAttenuation; }; uniform gl_PointParameters gl_Point;" },
    { "Material", -1, "struct gl_MaterialParameters { vec4 emission, ambient, diffuse, specular; float shininess; }; uniform gl_MaterialParameters gl_FrontMaterial, gl_BackMaterial;" },
    { "gl_LightSource", -1, "struct gl_LightSourceParameters { vec4 ambient, diffuse, specular, position, halfVector; vec3 spotDirection; float spotExponent, spotCutoff, spotCosCutoff, constantAttenuation, linearAttenuation, quadraticAttenuation; }; uniform gl_LightSourceParameters gl_LightSource[8];" },
    { "gl_LightModel", -1, "struct gl_LightModelParameters { vec4 ambient; }; uniform gl_LightModelParameters gl_LightModel;" },
    { "LightModelProduct", -1, "struct gl_LightModelProducts { vec4 sceneColor; }; uniform gl_LightModelProducts gl_FrontLightModelProduct, gl_BackLightModelProduct;" },
    { "LightProduct", -1, "struct gl_LightProducts { vec4 ambient, diffuse, specular; }; uniform gl_LightProducts gl_FrontLightProduct[8], gl_BackLightProduct[8];" },
    { "gl_TextureEnvColor", -1, "uniform vec4 gl_TextureEnvColor[8];" },
    { "gl_Fog", -1, "struct gl_FogParameters { vec4 color; float density, start, end, scale; }; uniform gl_FogParameters gl_Fog;" },
    { "gl_Max", -1, "const int gl_MaxLights = 8, gl_MaxClipPlanes = 6, gl_MaxTextureUnits = 8, gl_MaxTextureCoords = 8, gl_MaxVertexAttribs = 16, "
                    "gl_MaxVertexUniformComponents = 4096, gl_MaxVaryingFloats = 64, gl_MaxVaryingComponents = 64, gl_MaxVertexTextureImageUnits = 16, "
                    "gl_MaxCombinedTextureImageUnits = 16, gl_MaxTextureImageUnits = 16, gl_MaxFragmentUniformComponents = 4096, gl_MaxDrawBuffers = 1;" },
    { "gl_", GLSL_VERTEX, "attribute vec4 gl_Vertex, gl_Color, gl_SecondaryColor; attribute vec3 gl_Normal; attribute float gl_FogCoord;"
        "attribute vec4 gl_MultiTexCoord0, gl_MultiTexCoord1, gl_MultiTexCoord2, gl_MultiTexCoord3, gl_MultiTexCoord4, gl_MultiTexCoord5, gl_MultiTexCoord6, gl_MultiTexCoord7;"
        "in int gl_VertexID, gl_InstanceID; out vec4 gl_Position; out float gl_PointSize; vec4 gl_ClipVertex; float gl_ClipDistance[8];"
        "varying vec4 gl_FrontColor, gl_BackColor, gl_FrontSecondaryColor, gl_BackSecondaryColor, gl_TexCoord[]; varying float gl_FogFragCoord;" },
    { "gl_", GLSL_FRAGMENT, "in vec4 gl_FragCoord; in bool gl_FrontFacing; in vec2 gl_PointCoord; out vec4 gl_FragColor; out vec4 gl_FragData[8]; out float gl_FragDepth;"
        "varying vec4 gl_Color, gl_SecondaryColor, gl_TexCoord[]; varying float gl_FogFragCoord;" },
    { "ftransform", GLSL_VERTEX, "attribute vec4 gl_Vertex; vec4 ftransform() { return gl_ftransformMatrix * gl_Vertex; }" },
    { "faceforward", -1, "float faceforward(float n, float i, float r) { return r * i < 0.0 ? n : -n; }"
        "vec2 faceforward(vec2 n, vec2 i, vec2 r) { return dot(r, i) < 0.0 ? n : -n; }"
        "vec3 faceforward(vec3 n, vec3 i, vec3 r) { return dot(r, i) < 0.0 ? n : -n; }"
        "vec4 faceforward(vec4 n, vec4 i, vec4 r) { return dot(r, i) < 0.0 ? n : -n; }" },
    { "refract", -1, "vec2 refract(vec2 i, vec2 n, float e) { float d = dot(n, i), k = 1.0 - e * e * (1.0 - d * d); return k < 0.0 ? vec2(0.0) : e * i - (e * d + sqrt(k)) * n; }"
        "vec3 refract(vec3 i, vec3 n, float e) { float d = dot(n, i), k = 1.0 - e * e * (1.0 - d * d); return k < 0.0 ? vec3(0.0) : e * i - (e * d + sqrt(k)) * n; }" },
    { "outerProduct", -1, "mat2 outerProduct(vec2 c, vec2 r) { return mat2(c * r.x, c * r.y); }"
        "mat3 outerProduct(vec3 c, vec3 r) { return mat3(c * r.x, c * r.y, c * r.z); }"
        "mat4 outerProduct(vec4 c, vec4 r) { return mat4(c * r.x, c * r.y, c * r.z, c * r.w); }" },
    { "determinant", -1, "float determinant(mat2 m) { return m[0].x * m[1].y - m[1].x * m[0].y; }"
        "float determinant(mat3 m) { return dot(m[0], cross(m[1], m[2])); }"
        "float determinant(mat4 m) { vec4 a = m[0], b = m[1], c = m[2], d = m[3];"
        " return a.x * dot(b.yzw, cross(c.yzw, d.yzw)) - b.x * dot(a.yzw, cross(c.yzw, d.yzw)) + c.x * dot(a.yzw, cross(b.yzw, d.yzw)) - d.x * dot(a.yzw, cross(b.yzw, c.yzw)); }" },
    { "inverse", -1, "mat2 inverse(mat2 m) { float d = 1.0 / (m[0].x * m[1].y - m[1].x * m[0].y); return mat2(m[1].y * d, -m[0].y * d, -m[1].x * d, m[0].x * d); }"
        "mat3 inverse(mat3 m) { vec3 a = cross(m[1], m[2]), b = cross(m[2], m[0]), c = cross(m[0], m[1]); return transpose(mat3(a, b, c)) * (1.0 / dot(m[0], a)); }"
        "mat4 inverse(mat4 m) { vec3 a = m[0].xyz, b = m[1].xyz, c = m[2].xyz, d = m[3].xyz; float x = m[0].w, y = m[1].w, z = m[2].w, w = m[3].w;"
        " vec3 s = cross(a, b), t = cross(c, d), u = a * y - b * x, v = c * w - d * z; float i = 1.0 / (dot(s, v) + dot(t, u)); s *= i; t *= i; u *= i; v *= i;"
        " vec3 r0 = cross(b, v) + t * y, r1 = cross(v, a) - t * x, r2 = cross(d, u) + s * w, r3 = cross(u, c) - s * z;"
        " return mat4(r0.x, r1.x, r2.x, r3.x, r0.y, r1.y, r2.y, r3.y, r0.z, r1.z, r2.z, r3.z, -dot(b, t), dot(a, t), -dot(d, s), dot(c, s)); }" },
    { "noise", -1, "float noise1(float x) { return 0.0; } float noise1(vec2 x) { return 0.0; } float noise1(vec3 x) { return 0.0; } vec2 noise2(vec2 x) { return vec2(0.0); } vec3 noise3(vec3 x) { return vec3(0.0); }" },
};

glsl_unit_t* glsl_parse(int stage, const char* source, char** log) {
    glsl_unit_t* volatile unit = calloc(1, sizeof(*unit));
    if (!unit) return NULL;
    unit->stage = stage;
    error_t err;
    if (setjmp(err.jump)) {
        if (log) *log = strdup(err.text);
        glsl_unit_free(unit);
        return NULL;
    }
    glsl_unit_t* u = unit;
    parser_t p = { .a = &u->arena, .err = &err, .u = u, .last_global = &u->globals, .last_func = &u->funcs };
    for (size_t i = 0; i < sizeof(k_prelude) / sizeof(k_prelude[0]); i++) {
        if ((k_prelude[i].stage >= 0 && k_prelude[i].stage != stage) || !strstr(source, k_prelude[i].when)) continue;
        int v;
        p.prelude = true;
        p.t = glsl_preprocess(&u->arena, &err, k_prelude[i].text, &v);
        while (p.t->kind != T_END) external(&p);
    }
    p.prelude = false;
    p.t = glsl_preprocess(&u->arena, &err, source, &u->version);
    while (p.t->kind != T_END) external(&p);
    if (log) *log = strdup("");
    return u;
}

void glsl_unit_free(glsl_unit_t* u) {
    if (!u) return;
    arena_free(&u->arena);
    free(u);
}
