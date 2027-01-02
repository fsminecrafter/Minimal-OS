#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "x86_64/fgpu_shader.h"

/*
 * FGPU shader IR: the first half of a compiler from FGPU bytecode to GPU
 * machine code (SASS on NVIDIA cards).
 *
 * GPU shader cores are scalar per thread: a warp runs 32 threads in step,
 * and each thread works on 32-bit registers, not vec4s. So the vec4
 * bytecode is lowered here into scalar operations that map one to one onto
 * hardware instructions (comments show the Turing SASS each one becomes).
 *
 *  - Scalarizing: every component of every vec4 instruction becomes its
 *    own operation. DP3 becomes MUL + FMA + FMA, MIX becomes ADD + FMA,
 *    and so on; atan2, smoothstep, mod and sign become short sequences.
 *  - The edge cases FGPU defines (x / 0 = 0, sqrt and rsq of x <= 0 = 0,
 *    log2(x <= 0) = -126, pow(x <= 0, y)) are made explicit with selects,
 *    so GPU and CPU agree.
 *  - Control flow is if-converted: since FGPU jumps only go forward, each
 *    thread keeps the instruction it resumes at ("wait"), exactly as the
 *    CPU interpreter does per lane, and writes inside a jumped-over range
 *    become selects. The result is straight-line code with no branches.
 *    A later pass can turn long skipped ranges back into real branches
 *    (BRA with BSSY/BSYNC reconvergence on Volta and later).
 *  - Values are in SSA form (each operation defines one value), so
 *    constant folding, common subexpression elimination and dead code
 *    elimination are simple passes, and registers are allocated with a
 *    linear scan.
 *
 * No kernel or libc dependencies, so it also builds on the host
 * (tests/host/fgpu_ir_tests.c checks it against the CPU interpreter).
 */

typedef enum {
    FGPU_IR_IMM = 0,    // imm                              (MOV32I / immediate operand)
    FGPU_IR_INPUT,      // attribute or varying aux        (ALD in VS, IPA in FS)
    FGPU_IR_SPECIAL,    // fragment special aux            (S2R / IPA)
    FGPU_IR_UNIFORM,    // uniform aux                     (c[0x0][aux * 4] operand)
    FGPU_IR_ADD,        // a + b                           FADD
    FGPU_IR_MUL,        // a * b                           FMUL
    FGPU_IR_FMA,        // a * b + c                       FFMA
    FGPU_IR_MIN,        // a < b ? a : b                   FMNMX
    FGPU_IR_MAX,        // a > b ? a : b                   FMNMX
    FGPU_IR_FLOOR,      //                                 FRND.FLOOR
    FGPU_IR_RCP,        // 1 / a                           MUFU.RCP
    FGPU_IR_RSQ,        // 1 / sqrt(a)                     MUFU.RSQ
    FGPU_IR_SQRT,       //                                 MUFU.SQRT
    FGPU_IR_EX2,        // 2 ^ a                           MUFU.EX2
    FGPU_IR_LG2,        // log2(a)                         MUFU.LG2
    FGPU_IR_SIN,        // radians                         FMUL by 1/2pi + MUFU.SIN
    FGPU_IR_COS,        // radians                         FMUL by 1/2pi + MUFU.COS
    FGPU_IR_SLT,        // a <  b ? 1.0 : 0.0              FSET.BF.LT
    FGPU_IR_SLE,        // a <= b ? 1.0 : 0.0              FSET.BF.LE
    FGPU_IR_SEQ,        // a == b ? 1.0 : 0.0              FSET.BF.EQ
    FGPU_IR_SNE,        // a != b ? 1.0 : 0.0              FSET.BF.NEU
    FGPU_IR_SEL,        // a != 0 ? b : c                  FSETP + FSEL
    FGPU_IR_TEX,        // sample unit aux at (a, b): red   TEX (writes up to 4 registers)
    FGPU_IR_TEXC,       // component aux (1-3) of the TEX in a: no code of its own
    FGPU_IR_BUFFER_LOAD,// scalar component aux%4 of vec4 index src[0] from buffer aux/4
    FGPU_IR_OUTPUT,     // output aux = a (no value)       AST in VS, output registers in FS
    FGPU_IR_DISCARD,    // discard the fragment if a != 0  KIL
    // Only produced with FGPU_IR_EXACT (the CPU JIT; see below):
    FGPU_IR_SUB,        // a - b (IEEE subtraction, not a + -b)
    FGPU_IR_DIV,        // a / b (IEEE division, no zero special case)
    FGPU_IR_DDX,        // version-2 programs: see FGPU_SOP_DDX
    FGPU_IR_DDY,
    // Only produced by fgpu_ir_lower_block():
    FGPU_IR_HOME,       // the value kept in memory slot aux (FGPU_IR_HOME_*)
    FGPU_IR_STORE,      // memory slot aux = a (no value)
    FGPU_IR_OP_COUNT
} fgpu_ir_op_t;

// aux of FGPU_IR_TEX: the unit for FGPU_SOP_TEX; version-2 programs also use
// FGPU_IR_FETCH(op, x) with three sources (u, v, level): x is the unit for
// FGPU_SOP_TEXL/B/F/S and the packed range (first | count << 12) for UNIFORM_LOAD.
#define FGPU_IR_FETCH(op, x) (((uint32_t)(op) << 24) | (uint32_t)(x))

// aux for INPUT / SPECIAL / UNIFORM / OUTPUT: register * 4 + component.
#define FGPU_IR_SLOT(reg, comp) ((uint32_t)(reg) * 4u + (uint32_t)(comp))

// aux of HOME / STORE: the shader's temporaries, its outputs and the state of a lane.
#define FGPU_IR_HOME_TEMP   0u
#define FGPU_IR_HOME_OUTPUT (FGPU_GL_MAX_TEMPS * 4u)
#define FGPU_IR_HOME_WAIT   (FGPU_IR_HOME_OUTPUT + FGPU_BATCH_OUTPUTS * 4u)
#define FGPU_IR_HOME_KILLED (FGPU_IR_HOME_WAIT + 1u)

#define FGPU_IR_NEG 1u      // source modifiers, applied abs first, then neg
#define FGPU_IR_ABS 2u

typedef struct {
    uint32_t value;     // index of the instruction that defines it
    uint32_t mods;      // FGPU_IR_NEG | FGPU_IR_ABS
} fgpu_ir_src_t;

typedef struct {
    uint8_t op;         // fgpu_ir_op_t
    uint8_t nsrc;       // sources used
    uint16_t reg;       // physical register after allocation (FGPU_IR_NO_REG if none)
    uint32_t aux;
    float imm;
    fgpu_ir_src_t src[3];
} fgpu_ir_inst_t;

#define FGPU_IR_NO_REG 0xFFFFu

typedef struct {
    fgpu_ir_inst_t* code;       // caller's storage
    uint32_t capacity;          // instructions code[] holds
    uint32_t count;
    bool fragment;
    // After fgpu_ir_allocate():
    uint32_t reg_count;         // 32-bit registers needed per thread
    // Statistics from fgpu_ir_lower(), for listings and tests.
    uint32_t selects_for_jumps; // SELs added by if-conversion
    // Lowering scratch: CSE hash table, 2 * capacity entries.
    uint32_t* hash;
    uint32_t flags;             // set by fgpu_ir_lower_ex()
} fgpu_ir_t;

/* Lowering flags. FGPU_IR_EXACT makes the IR evaluate bit for bit like the
 * CPU interpreter (fgpu_shader.c) instead of like GPU hardware: IEEE
 * division instead of multiplying by a reciprocal, true subtraction, no
 * algebraic simplifications that change signed zeros or NaNs, no
 * commuting of min/max operands. Transcendental ops (EX2, LG2, SIN, COS,
 * RSQ) then mean "the interpreter's polynomial/sequence", and FMA means
 * "multiply, round, add". The JIT (fgpu_jit_x64.c) needs this. */
#define FGPU_IR_EXACT 1u

// Words of scratch fgpu_ir_t.hash needs for `capacity` instructions.
#define FGPU_IR_HASH_WORDS(capacity) (2u * (capacity))

// Lowers one stage of a checked program (fgpu_program_check). code and
// hash must be set; returns false if the stage needs more than capacity
// instructions (`why` then says so).
bool fgpu_ir_lower(fgpu_ir_t* ir, const fgpu_program_t* p, bool fragment, const char** why);
bool fgpu_ir_lower_ex(fgpu_ir_t* ir, const fgpu_program_t* p, bool fragment, uint32_t flags,
                      const char** why);

// Assigns registers (linear scan over the straight-line code) and sets
// reg_count. Immediates get no register: they become instruction operands.
void fgpu_ir_allocate(fgpu_ir_t* ir);

// Writes a listing in SASS-style mnemonics, one line per call of `line`.
// It shows what the hardware would run; it is not encoded machine code.
void fgpu_ir_print(const fgpu_ir_t* ir, void (*line)(void* ctx, const char* text), void* ctx);

/*
 * Lowering block by block, for code with real jumps (the CPU JIT uses it for loops, for
 * shaders too large for one piece, and for shaders whose jumps skip a lot of work).
 *
 * A block is a run of instructions that only its first one is jumped to. Registers that
 * another block may read live in memory (HOME / STORE) between blocks. Every lane has the
 * number of the instruction it resumes at (HOME_WAIT): it runs a block if that number is
 * not past the block's start, as in the interpreter. A jump only changes that number, so
 * the code around the blocks has two jobs: skip a masked block that no lane runs, and go
 * back to the start of the loop after a block that ends with FGPU_SOP_LOOP.
 */
typedef struct {
    uint32_t start, end;    // instructions [start, end)
    bool masked;            // some lanes may not run it
    bool exact_writes;      // idle lanes keep their registers after every instruction, since
                            // a level of detail or a derivative looks at the neighbours
} fgpu_ir_block_t;

// FGPU_IR_HOME_WAIT of lanes that are finished (discarded or not asked for).
#define FGPU_IR_WAIT_NEVER 1e9f

// Words of the `shared` bit set below: one bit per component of a temporary.
#define FGPU_IR_SHARED_WORDS ((FGPU_GL_MAX_TEMPS * 4u + 31u) / 32u)

// Splits a stage into blocks of at most `longest` instructions. `blocks` needs room for
// FGPU_IR_MAX_BLOCKS(count); `shared` gets the components that some block reads before it
// writes them. Returns the number of blocks.
#define FGPU_IR_MAX_BLOCKS(instructions) ((instructions) + 1u)
uint32_t fgpu_ir_split(const fgpu_program_t* p, bool fragment, uint32_t longest,
                       fgpu_ir_block_t* blocks, uint32_t* shared);

// Lowers one block. ir->capacity, code and hash as for fgpu_ir_lower_ex().
bool fgpu_ir_lower_block(fgpu_ir_t* ir, const fgpu_program_t* p, bool fragment, uint32_t flags,
                         const fgpu_ir_block_t* block, const uint32_t* shared, const char** why);

// True if the jumps of a stage skip so much work that real jumps are worth it.
bool fgpu_ir_wants_blocks(const fgpu_program_t* p, bool fragment);
