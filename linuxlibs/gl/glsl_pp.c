// GLSL preprocessor and the helpers the other parts share.
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "glsl_int.h"

void* arena_get(arena_t* a, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!a->head || a->head->size - a->head->used < n) {
        size_t size = n > 65536 ? n : 65536;
        arena_block_t* b = calloc(1, sizeof(*b) + size);
        if (!b) abort();
        b->size = size;
        b->next = a->head;
        a->head = b;
    }
    void* p = a->head->data + a->head->used;
    a->head->used += n;
    return p;
}

char* arena_str(arena_t* a, const char* s, size_t n) {
    char* p = arena_get(a, n + 1);
    memcpy(p, s, n);
    return p;
}

void arena_free(arena_t* a) {
    while (a->head) {
        arena_block_t* n = a->head->next;
        free(a->head);
        a->head = n;
    }
}

void glsl_fail(error_t* e, int line, const char* fmt, ...) {
    int n = snprintf(e->text, sizeof(e->text), "0:%d: error: ", line);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->text + n, sizeof(e->text) - (size_t)n, fmt, ap);
    va_end(ap);
    longjmp(e->jump, 1);
}

typedef struct macro {
    const char* name;
    bool function, active, gone;
    const char** params;
    int nparams;
    token_t* body;
    int nbody;
    struct macro* next;
} macro_t;

typedef struct { token_t* t; int n, cap; } list_t;
typedef struct { arena_t* a; error_t* err; macro_t* macros; int line; } pp_t;

static void push(list_t* l, token_t t) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->t = realloc(l->t, sizeof(token_t) * (size_t)l->cap);
        if (!l->t) abort();
    }
    l->t[l->n++] = t;
}

// A list in the arena (errors jump out: nothing else may own memory for long).
static token_t* keep(pp_t* p, list_t* l, int* n) {
    token_t* t = arena_get(p->a, sizeof(token_t) * (size_t)(l->n + 1));
    if (l->n) memcpy(t, l->t, sizeof(token_t) * (size_t)l->n);
    *n = l->n;
    free(l->t);
    memset(l, 0, sizeof(*l));
    return t;
}

// The tokens of one line (comments are gone).
static const char* lex(pp_t* p, const char* s, const char* end, list_t* out) {
    bool space = false;
    while (s < end) {
        if (isspace((unsigned char)*s)) { s++; space = true; continue; }
        token_t t = { .line = p->line, .space = space };
        space = false;
        const char* b = s;
        if (isalpha((unsigned char)*s) || *s == '_') {
            while (s < end && (isalnum((unsigned char)*s) || *s == '_')) s++;
            t.kind = T_IDENT;
            t.s = arena_str(p->a, b, (size_t)(s - b));
        } else if (isdigit((unsigned char)*s) || (*s == '.' && s + 1 < end && isdigit((unsigned char)s[1]))) {
            bool hex = s + 1 < end && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
            bool real = false;
            if (hex) {
                s += 2;
                while (s < end && isxdigit((unsigned char)*s)) s++;
            } else {
                while (s < end) {
                    if (isdigit((unsigned char)*s)) s++;
                    else if (*s == '.') { real = true; s++; }
                    else if ((*s == 'e' || *s == 'E') && s + 1 < end &&
                             (isdigit((unsigned char)s[1]) || ((s[1] == '+' || s[1] == '-') && s + 2 < end && isdigit((unsigned char)s[2])))) {
                        real = true;
                        s += 2;
                    } else break;
                }
            }
            char* text = arena_str(p->a, b, (size_t)(s - b));
            t.s = text;
            t.kind = T_INT;
            if (real) { t.kind = T_FLOAT; t.f = strtod(text, NULL); }
            else t.f = (double)strtoull(text, NULL, 0);
            if (s < end && (*s == 'f' || *s == 'F')) { s++; t.kind = T_FLOAT; if (!real) t.f = strtod(text, NULL); }
            else if (s + 1 < end && (s[0] == 'l' || s[0] == 'L') && (s[1] == 'f' || s[1] == 'F')) { s += 2; t.kind = T_FLOAT; }
            else if (s < end && (*s == 'u' || *s == 'U')) { s++; t.kind = T_UINT; }
        } else {
            static const int three[] = { P3('<', '<', '='), P3('>', '>', '=') };
            static const int two[] = {
                P2('+', '+'), P2('-', '-'), P2('<', '='), P2('>', '='), P2('=', '='), P2('!', '='), P2('&', '&'), P2('|', '|'),
                P2('^', '^'), P2('<', '<'), P2('>', '>'), P2('+', '='), P2('-', '='), P2('*', '='), P2('/', '='), P2('%', '='),
                P2('&', '='), P2('|', '='), P2('^', '='), P2('#', '#')
            };
            int c = (unsigned char)s[0];
            int c2 = s + 1 < end ? P2(c, (unsigned char)s[1]) : 0;
            int c3 = s + 2 < end ? c2 | (unsigned char)s[2] << 16 : 0;
            t.kind = T_PUNCT;
            t.p = c;
            int len = 1;
            for (size_t i = 0; i < sizeof(two) / sizeof(two[0]); i++) if (c2 == two[i]) { t.p = c2; len = 2; }
            for (size_t i = 0; i < 2; i++) if (c3 == three[i]) { t.p = c3; len = 3; }
            if (!strchr("+-*/%<>=!&|^~?:;,.(){}[]#", c)) glsl_fail(p->err, p->line, "unexpected character '%c'", c);
            s += len;
        }
        push(out, t);
    }
    return s;
}

static macro_t* find(pp_t* p, const char* name) {
    for (macro_t* m = p->macros; m; m = m->next) if (!m->gone && !strcmp(m->name, name)) return m;
    return NULL;
}

static bool is(const token_t* t, int punct) { return t->kind == T_PUNCT && t->p == punct; }

static void expand(pp_t* p, const token_t* t, int n, list_t* out) {
    for (int i = 0; i < n; i++) {
        macro_t* m = t[i].kind == T_IDENT ? find(p, t[i].s) : NULL;
        if (t[i].kind == T_IDENT && !strcmp(t[i].s, "__LINE__")) {
            token_t k = { .kind = T_INT, .line = t[i].line, .f = t[i].line, .s = "0" };
            push(out, k);
            continue;
        }
        if (!m || m->active || (m->function && !(i + 1 < n && is(&t[i + 1], '(')))) { push(out, t[i]); continue; }
        int line = t[i].line;
        list_t body = { 0 };
        if (m->function) {
            token_t* args[64];
            int len[64], na = 0, depth = 0, start = i + 2, k = i + 2;
            for (;; k++) {
                if (k >= n) glsl_fail(p->err, line, "macro %s: missing ')'", m->name);
                if (is(&t[k], '(')) depth++;
                bool close = is(&t[k], ')') && !depth;
                if (close || (is(&t[k], ',') && !depth)) {
                    if (na < 64 && !(close && !na && k == start && !m->nparams)) {
                        list_t a = { 0 };
                        expand(p, t + start, k - start, &a);
                        args[na] = keep(p, &a, &len[na]);
                        na++;
                    }
                    start = k + 1;
                }
                if (close) break;
                if (is(&t[k], ')')) depth--;
            }
            i = k;
            if (na != m->nparams) glsl_fail(p->err, line, "macro %s takes %d arguments", m->name, m->nparams);
            for (int b = 0; b < m->nbody; b++) {
                int a = -1;
                if (m->body[b].kind == T_IDENT)
                    for (int q = 0; q < m->nparams; q++) if (!strcmp(m->params[q], m->body[b].s)) a = q;
                if (a < 0) push(&body, m->body[b]);
                else for (int q = 0; q < len[a]; q++) push(&body, args[a][q]);
            }
        } else {
            for (int b = 0; b < m->nbody; b++) push(&body, m->body[b]);
        }
        // a ## b
        int w = 0;
        for (int b = 0; b < body.n; b++) {
            if (is(&body.t[b], P2('#', '#')) && w && b + 1 < body.n && body.t[w - 1].s && body.t[b + 1].s) {
                char text[256];
                int l = snprintf(text, sizeof(text), "%s%s", body.t[w - 1].s, body.t[b + 1].s);
                body.t[w - 1].s = arena_str(p->a, text, (size_t)(l < 255 ? l : 255));
                b++;
            } else body.t[w++] = body.t[b];
        }
        body.n = w;
        int nb;
        token_t* kept = keep(p, &body, &nb);
        for (int b = 0; b < nb; b++) kept[b].line = line;
        m->active = true;
        expand(p, kept, nb, out);
        m->active = false;
    }
}

/* #if */
typedef struct { pp_t* p; const token_t* t; int n, i; } cond_t;

static long long cond_binary(cond_t* c, int min);

static long long cond_unary(cond_t* c) {
    if (c->i >= c->n) glsl_fail(c->p->err, c->p->line, "#if: expression expected");
    const token_t* t = &c->t[c->i++];
    if (t->kind == T_INT || t->kind == T_UINT || t->kind == T_FLOAT) return (long long)t->f;
    if (t->kind == T_IDENT) return 0;
    if (t->p == '!') return !cond_unary(c);
    if (t->p == '-') return -cond_unary(c);
    if (t->p == '+') return cond_unary(c);
    if (t->p == '~') return ~cond_unary(c);
    if (t->p == '(') {
        long long v = cond_binary(c, 0);
        if (c->i >= c->n || !is(&c->t[c->i], ')')) glsl_fail(c->p->err, c->p->line, "#if: ')' expected");
        c->i++;
        return v;
    }
    glsl_fail(c->p->err, c->p->line, "#if: bad expression");
}

static int precedence(int op) {
    switch (op) {
        case P2('|', '|'): return 1;
        case P2('&', '&'): return 2;
        case '|': return 3;
        case '^': return 4;
        case '&': return 5;
        case P2('=', '='): case P2('!', '='): return 6;
        case '<': case '>': case P2('<', '='): case P2('>', '='): return 7;
        case P2('<', '<'): case P2('>', '>'): return 8;
        case '+': case '-': return 9;
        case '*': case '/': case '%': return 10;
        default: return 0;
    }
}

static long long cond_binary(cond_t* c, int min) {
    long long a = cond_unary(c);
    while (c->i < c->n && c->t[c->i].kind == T_PUNCT) {
        int op = c->t[c->i].p, pr = precedence(op);
        if (!pr || pr <= min) break;
        c->i++;
        long long b = cond_binary(c, pr);
        switch (op) {
            case P2('|', '|'): a = a || b; break;
            case P2('&', '&'): a = a && b; break;
            case '|': a |= b; break;
            case '^': a ^= b; break;
            case '&': a &= b; break;
            case P2('=', '='): a = a == b; break;
            case P2('!', '='): a = a != b; break;
            case '<': a = a < b; break;
            case '>': a = a > b; break;
            case P2('<', '='): a = a <= b; break;
            case P2('>', '='): a = a >= b; break;
            case P2('<', '<'): a <<= b & 63; break;
            case P2('>', '>'): a >>= b & 63; break;
            case '+': a += b; break;
            case '-': a -= b; break;
            case '*': a *= b; break;
            case '/': a = b ? a / b : 0; break;
            default: a = b ? a % b : 0; break;
        }
    }
    return a;
}

static bool condition(pp_t* p, const token_t* t, int n) {
    list_t l = { 0 };
    for (int i = 0; i < n; i++) {           // defined X, defined(X): before macros are replaced
        if (t[i].kind == T_IDENT && !strcmp(t[i].s, "defined")) {
            bool paren = i + 1 < n && is(&t[i + 1], '(');
            int k = i + (paren ? 2 : 1);
            if (k >= n || t[k].kind != T_IDENT) glsl_fail(p->err, p->line, "bad 'defined'");
            token_t v = { .kind = T_INT, .line = p->line, .f = find(p, t[k].s) != NULL, .s = "0" };
            push(&l, v);
            i = k + (paren ? 1 : 0);
        } else push(&l, t[i]);
    }
    int kn;
    token_t* kept = keep(p, &l, &kn);
    expand(p, kept, kn, &l);
    kept = keep(p, &l, &kn);
    cond_t c = { p, kept, kn, 0 };
    return cond_binary(&c, 0) != 0;
}

static macro_t* define(pp_t* p, const char* name) {
    macro_t* m = arena_get(p->a, sizeof(*m));
    m->name = name;
    m->next = p->macros;
    p->macros = m;
    return m;
}

static void define_number(pp_t* p, const char* name, int v) {
    macro_t* m = define(p, name);
    m->body = arena_get(p->a, sizeof(token_t));
    m->body[0].kind = T_INT;
    m->body[0].f = v;
    m->body[0].s = "0";
    m->nbody = 1;
}

token_t* glsl_preprocess(arena_t* a, error_t* err, const char* src, int* version) {
    pp_t pp = { a, err, NULL, 1 }, *p = &pp;
    // Comments out, continued lines joined (keeping the line count).
    size_t len = strlen(src);
    char* text = arena_get(a, len + 2);
    size_t w = 0;
    int joined = 0;
    for (size_t i = 0; i < len; i++) {
        if (src[i] == '/' && src[i + 1] == '/') {
            while (i < len && src[i] != '\n') i++;
            i--;
        } else if (src[i] == '/' && src[i + 1] == '*') {
            i += 2;
            while (i < len && !(src[i] == '*' && src[i + 1] == '/')) { if (src[i] == '\n') joined++; i++; }
            i++;
            text[w++] = ' ';
        } else if (src[i] == '\\' && (src[i + 1] == '\n' || (src[i + 1] == '\r' && src[i + 2] == '\n'))) {
            i += src[i + 1] == '\r' ? 2 : 1;
            joined++;
        } else if (src[i] == '\n') {
            text[w++] = '\n';
            // Lines that were joined come back as empty ones, so that numbers stay right.
            while (joined && w < len) { text[w++] = '\n'; joined--; }
            joined = 0;
        } else if (src[i] != '\r') text[w++] = src[i];
    }
    text[w] = 0;

    *version = 110;
    define_number(p, "__VERSION__", 110);
    define_number(p, "GL_ARB_shader_texture_lod", 1);
    define_number(p, "GL_ARB_explicit_attrib_location", 1);
    define_number(p, "GL_ARB_uniform_buffer_object", 1);
    define_number(p, "GL_ARB_texture_rectangle", 1);
    define_number(p, "GL_ARB_draw_instanced", 1);
    define_number(p, "GL_EXT_gpu_shader4", 1);
    struct { bool on, taken, outer; } cond[64];
    int depth = 0;
    bool on = true;
    list_t out = { 0 }, pending = { 0 };
    const char* s = text;
    for (; *s; p->line++) {
        const char* e = strchr(s, '\n');
        if (!e) e = s + strlen(s);
        const char* h = s;
        while (h < e && isspace((unsigned char)*h)) h++;
        if (h >= e || *h != '#') {
            if (on) lex(p, s, e, &pending);     // macro calls may span lines: expanded at the next directive
            s = *e ? e + 1 : e;
            continue;
        }
        expand(p, pending.t, pending.n, &out);
        pending.n = 0;
        list_t l = { 0 };
        h++;
        while (h < e && isspace((unsigned char)*h)) h++;
        const char* word = h;
        while (h < e && isalpha((unsigned char)*h)) h++;
        size_t wl = (size_t)(h - word);
#define WORD(x) (wl == sizeof(x) - 1 && !memcmp(word, x, sizeof(x) - 1))
        bool control = WORD("if") || WORD("ifdef") || WORD("ifndef") || WORD("elif") || WORD("else") || WORD("endif");
        if (on ? !WORD("error") && !WORD("pragma") && !WORD("extension") : (control && !WORD("else") && !WORD("endif"))) lex(p, h, e, &l);
        int n;
        token_t* t = keep(p, &l, &n);
        if (WORD("if") || WORD("ifdef") || WORD("ifndef")) {
            if (depth == 64) glsl_fail(err, p->line, "#if nested too deeply");
            cond[depth].outer = on;
            bool v = false;
            if (on) {
                if (WORD("if")) v = condition(p, t, n);
                else {
                    if (n < 1 || t[0].kind != T_IDENT) glsl_fail(err, p->line, "#ifdef: name expected");
                    v = (find(p, t[0].s) != NULL) == (wl == 5);
                }
            }
            cond[depth].taken = v;
            depth++;
            on = on && v;
        } else if (WORD("elif") || WORD("else")) {
            if (!depth) glsl_fail(err, p->line, "#else without #if");
            bool v = cond[depth - 1].outer && !cond[depth - 1].taken;
            if (v && WORD("elif")) v = condition(p, t, n);
            if (v) cond[depth - 1].taken = true;
            on = v;
        } else if (WORD("endif")) {
            if (!depth) glsl_fail(err, p->line, "#endif without #if");
            on = cond[--depth].outer;
        } else if (!on) {
            // skipped
        } else if (WORD("version")) {
            if (n < 1 || t[0].kind != T_INT) glsl_fail(err, p->line, "bad #version");
            *version = (int)t[0].f;
            if (*version > 330) glsl_fail(err, p->line, "GLSL version %d is not supported (3.30 is the newest)", *version);
            if (*version >= 150) define_number(p, "GL_core_profile", 1);
            else define_number(p, "GL_compatibility_profile", 1);
            define_number(p, "__VERSION__", *version);
        } else if (WORD("define")) {
            if (n < 1 || t[0].kind != T_IDENT) glsl_fail(err, p->line, "#define: name expected");
            macro_t* old = find(p, t[0].s);
            if (old) old->gone = true;
            macro_t* m = define(p, t[0].s);
            int i = 1;
            if (n > 1 && is(&t[1], '(') && !t[1].space) {
                m->function = true;
                m->params = arena_get(a, sizeof(char*) * (size_t)n);
                for (i = 2; i < n && !is(&t[i], ')'); i++)
                    if (t[i].kind == T_IDENT) m->params[m->nparams++] = t[i].s;
                i++;
            }
            m->body = t + i;
            m->nbody = n > i ? n - i : 0;
        } else if (WORD("undef")) {
            macro_t* m = n ? find(p, t[0].s ? t[0].s : "") : NULL;
            if (m) m->gone = true;
        } else if (WORD("error")) {
            glsl_fail(err, p->line, "#error%.*s", (int)(e - h), h);
        } else if (!(WORD("extension") || WORD("pragma") || WORD("line") || wl == 0)) {
            glsl_fail(err, p->line, "unknown directive #%.*s", (int)wl, word);
        }
#undef WORD
        s = *e ? e + 1 : e;
    }
    if (depth) glsl_fail(err, p->line, "#endif missing");
    expand(p, pending.t, pending.n, &out);
    free(pending.t);
    token_t end = { .kind = T_END, .line = p->line };
    push(&out, end);
    int n;
    return keep(p, &out, &n);
}
