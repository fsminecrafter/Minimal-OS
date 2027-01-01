// Inside the GLSL compiler: types, syntax tree.
#ifndef MOS_GLSL_INT_H
#define MOS_GLSL_INT_H

#include <setjmp.h>
#include <stddef.h>
#include "glsl.h"

enum { B_VOID = 0, B_BOOL = GLSL_BOOL, B_INT = GLSL_INT, B_UINT = GLSL_UINT, B_FLOAT = GLSL_FLOAT,
       B_SAMPLER = GLSL_SAMPLER, B_ARRAY, B_STRUCT };

typedef struct type type_t;
typedef struct { const char* name; type_t* type; } field_t;
struct type {
    int base;
    int rows, cols;
    int sampler;
    type_t* elem;               // arrays; len 0: no size yet
    int len;
    field_t* fields;
    int nfields;
    const char* name;
};

typedef struct arena_block { struct arena_block* next; size_t used, size; _Alignas(16) char data[]; } arena_block_t;
typedef struct { arena_block_t* head; } arena_t;
void* arena_get(arena_t* a, size_t n);      // zeroed
char* arena_str(arena_t* a, const char* s, size_t n);
void arena_free(arena_t* a);

typedef struct { jmp_buf jump; char text[512]; } error_t;
_Noreturn void glsl_fail(error_t* e, int line, const char* fmt, ...) __attribute__((format(printf, 3, 4)));

// Operators and punctuation are their characters: "+=" is '+' | '=' << 8.
#define P2(a, b) ((a) | ((b) << 8))
#define P3(a, b, c) ((a) | ((b) << 8) | ((c) << 16))
enum { T_END = 0, T_IDENT, T_INT, T_UINT, T_FLOAT, T_PUNCT };
typedef struct {
    uint8_t kind;
    bool space;                 // white space before it (macro definitions)
    int line;
    int p;                      // T_PUNCT
    const char* s;
    double f;                   // numbers
} token_t;

// Comments, macros and directives are done; ends with T_END.
token_t* glsl_preprocess(arena_t* a, error_t* err, const char* src, int* version);

enum { V_LOCAL = 0, V_GLOBAL, V_UNIFORM, V_IN, V_OUT };
enum { Q_IN = 0, Q_OUT, Q_INOUT };

typedef struct { uint8_t file, neg, abs; uint8_t sw[4]; int idx; float v[4]; } src_t;
typedef struct { type_t* t; src_t* r; int n; } val_t;

typedef struct var {
    const char* name;
    type_t* type;
    int kind;
    int dir;                    // parameters
    bool constant, flat;
    int nassign;
    int location;               // layout(location = n), -1
    struct node* init;
    struct block* block;        // uniform blocks: a member (or the named block itself)
    int offset;                 //   its std140 offset
    struct var* next;
    // While generating code: what the variable is right now
    bool bound;
    bool fixed;                 // `val` may not be assigned (or only in the head of an unrolled loop)
    val_t val;
} var_t;

typedef struct block { const char* name; type_t* type; struct block* next; } block_t;

enum {
    N_NUM, N_VAR, N_CALL, N_CTOR, N_INDEX, N_FIELD, N_UNARY, N_PREINC, N_POSTINC, N_BIN, N_ASSIGN, N_COND, N_COMMA,
    N_LIST, N_LENGTH,
    N_BLOCK, N_DECL, N_EXPR, N_IF, N_FOR, N_WHILE, N_DO, N_RETURN, N_BREAK, N_CONTINUE, N_DISCARD, N_SWITCH, N_CASE
};
typedef struct node {
    int kind, line;
    int op;
    struct node *a, *b, *c, *d;
    struct node* next;          // lists: arguments, statements
    type_t* type;
    const char* name;
    var_t* var;
    float f;
} node_t;

typedef struct func {
    const char* name;
    type_t* ret;
    var_t* params;
    int nparams;
    node_t* body;               // NULL: a prototype
    struct func* next;
} func_t;

struct glsl_unit {
    arena_t arena;
    int stage, version;
    var_t* globals;             // in order of declaration
    func_t* funcs;
};

const type_t* glsl_builtin_type(const char* name);
type_t* glsl_basic(arena_t* a, int base, int rows, int cols);
type_t* glsl_array(arena_t* a, type_t* elem, int len);
int glsl_regs(const type_t* t);             // vec4 registers of a value
bool glsl_same_type(const type_t* a, const type_t* b);

#endif
