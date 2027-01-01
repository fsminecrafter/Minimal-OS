#include "x86_64/fgpu.h"
#include "x86_64/fgpu_raster.h"
#include "x86_64/fgpu_shader.h"
#include "x86_64/fgpu_jit_x64.h"     // OS-4: shader JIT
#include "x86_64/fgpu_backend.h"
#include "x86_64/gpucore.h"
#include "x86_64/gpu.h"
#include "x86_64/allocator.h"
#include "x86_64/syscall.h"
#include "x86_64/proc.h"
#include "x86_64/window_manager.h"
#include "graphics.h"
#include "prochandler.h"
#include "serial.h"
#include "string.h"
#include "x86_64/scheduler.h"
#include "x86_64/clock.h"
#include "x86_64/smp_par.h"

/*
 * FGPU command processor (SYS_GPU). Owns surfaces, buffers and shader
 * programs per process, runs submitted command buffers and presents
 * finished frames to the screen (copy or page flip) or to a window.
 *
 * Objects belong to a program (all its threads share them) and live in
 * per-type tables with per-program quotas; each program has a context
 * (its lock, its counts, the fences of its asynchronous submits). Drawing
 * and presenting share one render lock; a kernel worker process runs
 * asynchronous submits.
 *
 * Clears and draws are offered to the adapter's hardware backend first
 * (fgpu_backend.h); whatever it does not take runs on the CPU backend
 * (fgpu_raster.c, shaders in fgpu_shader.c). Before the CPU touches a
 * surface or buffer, queued GPU work is finished (hw_sync).
 */

typedef struct {
    uint32_t id;                // its handle
    uint64_t owner;             // the program (group owner) it belongs to
    uint32_t width, height, format, flags;
    uint32_t pitch;             // in pixels / floats
    uint32_t mip_count;         // levels of a FGPU_SURFACE_MIPMAPS chain, else 1
    void* mem;
    bool in_vram;
    uint64_t vram_offset;
    gpu_adapter_t* adapter;
    uint64_t stencil_at;        // byte offset in mem of the stencil plane (width bytes per row), 0 = none
    void* shadow;               // system-memory copy for CPU reads of slow VRAM, or NULL
} fgpu_surface_t;

typedef struct {
    uint32_t id;
    uint64_t owner;
    uint64_t size;
    void* mem;
    bool in_vram;
    uint64_t vram_offset;
    gpu_adapter_t* adapter;
} fgpu_buffer_t;

typedef struct {
    uint32_t id;
    uint64_t owner;
    uint32_t* blob;             // kernel copy; `program` points into it
    fgpu_program_t program;
    void* hw;                   // the hardware backend's compiled program, or NULL (shared: g_hwprog)
    uint32_t blob_bytes;
    bool hw_tried;              // hwprog_get was called (program_free gives it back)
} fgpu_shader_program_t;

static uint64_t g_flipped_owner;        // pid whose surface is on screen, 0 = none

/* Hardware backend, chosen once by fgpu_backend_select(). */
static const fgpu_backend_t* g_hw;
static const char* g_hw_why = "not chosen yet";
static bool g_hw_pending;               // GPU work queued since the last finish()
static fgpu_hw_counts_t g_hw_counts;

/* CPU draws are recorded in a pass and rendered at flush (fgpu_raster.h,
 * docs/gpu.md "Binned rasterizer"). Flush points, all under the render lock: the end of
 * every SUBMIT (so the reported triangle count is exact and nothing stays
 * pending between syscalls), before the hardware backend gets a clear or
 * draw (CPU draws recorded earlier must land first), and at the start of
 * every other SYS_GPU operation (readback, present, uploads, destroys,
 * program changes) and process exit, which read, write or free what pending
 * draws point at. A target switch inside a SUBMIT is a flush point inside
 * the rasterizer (a pass renders one target at a time). */
bool kernel_boot_fgpuold;
static fgpu_pass_t* g_pass;
static void hw_sync_for_cpu(void);

// Time the CPU spent drawing FarcadeGL work (the Task Manager shows it next to the card's engines).
static uint64_t g_cpu_render_ns;

// 'gpu perf': totals since boot; the command prints what changed since it last ran, per frame.
#define PERF_OPS 20u
typedef struct {
    uint64_t op_ns[PERF_OPS], op_count[PERF_OPS];   // whole syscalls, by SYS_GPU_* op
    uint64_t drain_ns[PERF_OPS];                    // of that: waiting for the program's queue and the card first
    uint64_t finish_ns, finishes;                   // full finish(): every target copy brought back
    uint64_t cpu_render_ns, mip_ns, upload_bytes;
    uint64_t engine_ns[4];
    fgpu_backend_perf_t hw;
    uint64_t at_ns;
} fgpu_perf_t;
static fgpu_perf_t g_perf;

// Renders the recorded CPU draws; returns the triangles drawn since the last flush.
static uint32_t pass_flush(void) {
    if (!g_pass) return 0;
    if (!fgpu_pass_pending(g_pass)) return fgpu_pass_flush(g_pass);
    hw_sync_for_cpu();
    uint64_t t0 = clock_monotonic_ns();
    uint32_t n = fgpu_pass_flush(g_pass);
    g_cpu_render_ns += clock_monotonic_ns() - t0;
    return n;
}

void fgpu_flush_pending(void) {
    pass_flush();
}

// The CPU backend draws on every core (smp_par.h).
_Static_assert(SMP_PAR_MAX_WORKERS <= FGPU_RASTER_MAX_WORKERS, "worker numbers must fit the rasterizer");
static const fgpu_parallel_t k_parallel = { smp_par_workers, smp_par_run };

void fgpu_backend_select(void) {
    fgpu_raster_set_parallel(&k_parallel);
    fgpu_raster_set_allocator(alloc_unzeroed, free_mem);
    fgpu_raster_set_mode(kernel_boot_fgpuold ? FGPU_RASTER_IMMEDIATE : FGPU_RASTER_BINNED);
    serial_write_str(kernel_boot_fgpuold ? "fgpu: CPU rasterizer: immediate (fgpuold)\n"
                                         : "fgpu: CPU rasterizer: binned\n");
    g_hw = NULL;
    gpu_adapter_t* a = gpu_primary_adapter();
    if (!a) { g_hw_why = "no GPU adapter"; return; }
    if (a->vendor != GPU_VENDOR_NVIDIA) { g_hw_why = "no hardware backend for this adapter"; return; }
    const char* why = "";
    if (fgpu_backend_nvidia.init(a, &why)) {
        g_hw = &fgpu_backend_nvidia;
        g_hw_why = "";
        serial_write_str("fgpu: hardware backend ");
        serial_write_str(g_hw->name);
        serial_write_str("\n");
    } else {
        g_hw_why = why;
        serial_write_str("fgpu: CPU backend: ");
        serial_write_str(why);
        serial_write_str("\n");
    }
}

static uint32_t g_hwprog_hits, g_hwprog_compiles;
void fgpu_hw_counts(fgpu_hw_counts_t* out) {
    *out = g_hw_counts;
    out->programs_compiled = g_hwprog_compiles;
    out->programs_reused = g_hwprog_hits;
}

const fgpu_backend_t* fgpu_hw_backend(const char** why) {
    if (why) *why = g_hw_why;
    return g_hw;
}

// The motion video codec's colour conversion on the GPU (SYS_MEDIA).
bool fgpu_video_convert(const uint8_t* y, const uint8_t* cb, const uint8_t* cr, uint32_t w, uint32_t h,
                        uint32_t cw, uint32_t ch, uint32_t* out, uint32_t width, uint32_t height) {
    const fgpu_backend_t* hw = g_hw;
    return hw && hw->video_convert && hw->video_convert(y, cb, cr, w, h, cw, ch, out, width, height);
}

// One H.264 picture on the card's video decoder (SYS_MEDIA).
bool fgpu_video_h264(const syscall_media_h264_t* pic, uint32_t* out, uint32_t width, uint32_t height) {
    const fgpu_backend_t* hw = g_hw;
    return hw && hw->h264_decode && hw->h264_decode(pic, out, width, height);
}

void fgpu_video_h264_mismatch(void) {
    const fgpu_backend_t* hw = g_hw;
    if (hw && hw->h264_mismatch) hw->h264_mismatch();
}

// Waits for queued GPU work before the CPU reads or writes GPU memory.
static void hw_sync(void) {
    if (g_hw && g_hw_pending) {
        uint64_t t0 = clock_monotonic_ns();
        g_hw->finish();
        g_hw_counts.syncs++;
        g_perf.finish_ns += clock_monotonic_ns() - t0;
        g_perf.finishes++;
    }
    g_hw_pending = false;
}

static void hw_sync_for_cpu(void) { hw_sync(); }

// Queued GPU work finished: enough before the CPU touches a buffer, or a surface it then hands to
// surface_sync(). Surfaces stay in the backend's copies (finish() would bring them all back).
static void hw_idle(void) {
    if (g_hw && g_hw_pending && g_hw->wait_idle && g_hw->cpu_access) g_hw->wait_idle();
    else hw_sync();
}

static fgpu_mem_t surface_mem(const fgpu_surface_t* s) {
    fgpu_mem_t m = { 0 };
    if (!s) return m;
    m.cpu = s->mem;
    m.in_vram = s->in_vram;
    m.vram_offset = s->vram_offset;
    m.bytes = (uint64_t)s->pitch * s->height * 4;
    return m;
}

// The CPU reads (or writes) `s` next: its pixels up to date in its memory.
static void surface_sync(const fgpu_surface_t* s, bool write) {
    if (g_hw && g_hw_pending && g_hw->wait_idle && g_hw->cpu_access) {
        fgpu_mem_t m = surface_mem(s);
        g_hw->cpu_access(&m, write);
    } else {
        hw_sync();
    }
}

static fgpu_mem_t buffer_mem(const fgpu_buffer_t* b) {
    fgpu_mem_t m = { 0 };
    if (!b) return m;
    m.cpu = b->mem;
    m.in_vram = b->in_vram;
    m.vram_offset = b->vram_offset;
    m.bytes = b->size;
    return m;
}

/*
 * Compiled hardware programs, shared by identical programs (same blob) and
 * kept for a while after the last one is gone: a renderer that drops and
 * makes the same shader again, or several programs and contexts using one,
 * compile it for the card once. Up to HWPROG_SLOTS; an unused entry is
 * destroyed when its slot is needed.
 */
#define HWPROG_SLOTS 96u
static struct {
    uint64_t hash;
    uint32_t bytes;
    uint32_t* blob;             // kernel copy, for the exact compare
    void* hw;                   // the backend's program (never NULL)
    uint32_t refs;
    uint64_t last;
} g_hwprog[HWPROG_SLOTS];
static uint64_t g_hwprog_clock;
static volatile uint32_t g_hwprog_lock;

static void hwprog_lock(void) { while (__sync_lock_test_and_set(&g_hwprog_lock, 1)) __asm__ volatile("pause"); }
static void hwprog_unlock(void) { __sync_lock_release(&g_hwprog_lock); }

static uint64_t blob_hash(const uint32_t* w, uint32_t bytes) {
    uint64_t h = 1469598103934665603ull;
    const uint8_t* b = (const uint8_t*)w;
    for (uint32_t i = 0; i < bytes; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

// The backend's program for `program` (made from `blob`): an existing one, or compiled now.
static void* hwprog_get(const fgpu_program_t* program, const uint32_t* blob, uint32_t bytes) {
    if (!g_hw || !g_hw->program_create || program->h.version != FGPU_SHADER_VERSION) return NULL;
    uint64_t h = blob_hash(blob, bytes);
    hwprog_lock();
    g_hwprog_clock++;
    for (uint32_t i = 0; i < HWPROG_SLOTS; i++) {
        if (g_hwprog[i].blob && g_hwprog[i].hw && g_hwprog[i].hash == h && g_hwprog[i].bytes == bytes &&
            memcmp(g_hwprog[i].blob, blob, bytes) == 0) {
            g_hwprog[i].refs++;
            g_hwprog[i].last = g_hwprog_clock;
            g_hwprog_hits++;
            void* hw = g_hwprog[i].hw;
            hwprog_unlock();
            return hw;
        }
    }
    hwprog_unlock();
    // Compiling may take long and allocate: outside the spinlock.
    void* hw = g_hw->program_create(program);
    // A program the card cannot run is not remembered: the 3D engine may only be getting ready.
    if (!hw) return NULL;
    uint32_t* copy = (uint32_t*)alloc_unzeroed(bytes);
    if (!copy) return hw;                   // not cached: program_free destroys it (hwprog_put finds nothing)
    memcpy(copy, blob, bytes);
    void* evict = NULL;
    uint32_t* evict_blob = NULL;
    hwprog_lock();
    g_hwprog_compiles++;
    uint32_t slot = HWPROG_SLOTS;
    for (uint32_t i = 0; i < HWPROG_SLOTS; i++) if (!g_hwprog[i].blob) { slot = i; break; }
    if (slot == HWPROG_SLOTS) {
        for (uint32_t i = 0; i < HWPROG_SLOTS; i++)
            if (!g_hwprog[i].refs && (slot == HWPROG_SLOTS || g_hwprog[i].last < g_hwprog[slot].last)) slot = i;
    }
    if (slot == HWPROG_SLOTS) {             // every entry in use: this one is not cached
        hwprog_unlock();
        free_mem(copy);
        return hw;
    }
    evict = g_hwprog[slot].hw;
    evict_blob = g_hwprog[slot].blob;
    g_hwprog[slot].hash = h;
    g_hwprog[slot].bytes = bytes;
    g_hwprog[slot].blob = copy;
    g_hwprog[slot].hw = hw;
    g_hwprog[slot].refs = 1;
    g_hwprog[slot].last = g_hwprog_clock;
    hwprog_unlock();
    if (evict_blob) {
        if (evict && g_hw->program_destroy) g_hw->program_destroy(evict);
        free_mem(evict_blob);
    }
    return hw;
}

// A program using `hw` is gone. False when `hw` is not in the cache (the caller destroys it).
static bool hwprog_put(void* hw, const uint32_t* blob, uint32_t bytes) {
    uint64_t h = blob_hash(blob, bytes);
    hwprog_lock();
    for (uint32_t i = 0; i < HWPROG_SLOTS; i++) {
        if (g_hwprog[i].blob && g_hwprog[i].hw == hw && g_hwprog[i].hash == h && g_hwprog[i].bytes == bytes) {
            if (g_hwprog[i].refs) g_hwprog[i].refs--;
            hwprog_unlock();
            return true;
        }
    }
    hwprog_unlock();
    return false;
}

static void program_free(fgpu_shader_program_t* sp) {
    if (sp->hw && !(sp->hw_tried && hwprog_put(sp->hw, sp->blob, sp->blob_bytes)) && g_hw && g_hw->program_destroy)
        g_hw->program_destroy(sp->hw);
    sp->hw = NULL;
    fgpu_program_release(&sp->program);     // OS-4: frees the compiled shader code
    free_mem(sp->blob);
    free_mem(sp);
}

#include "x86_64/user_ptr.h"
#include "x86_64/spinlock.h"
#include "x86_64/waitq.h"
#include "x86_64/clock.h"
#include "time.h"

// The calling thread.
static uint64_t caller(void) {
    return current_process ? current_process->pid : 0;
}

// The program GPU objects belong to: the group owner, so that all threads
// of a program share its surfaces, buffers and shaders, and a thread that
// ends frees nothing of them.
static uint64_t caller_group(void) {
    process_t* p = current_process;
    if (!p) return 0;
    process_t* o = proc_mem_owner(p);
    return o ? o->pid : p->pid;
}

/* -------------------------------------------------------------- locks
 *
 * Sleeping locks for code that runs with interrupts on and may take long
 * (rendering): a waiter spins briefly, then sleeps on a wait queue. A lock
 * whose holder died holding it (a thread killed in the middle of a GPU
 * call) is taken over by the next waiter, as the old global lock did.
 *
 * Order: context lock, then the render lock, then g_table_lock (a
 * spinlock, held only for table lookups and changes).
 */
typedef struct {
    volatile uint32_t locked;
    volatile uint64_t holder;   // pid of the holding thread
} fgpu_mutex_t;

static bool mutex_should_sleep(void* m) { return ((fgpu_mutex_t*)m)->locked != 0; }

static bool mutex_try(fgpu_mutex_t* m) {
    if (__sync_lock_test_and_set(&m->locked, 1)) return false;
    m->holder = caller();
    return true;
}

static void mutex_lock(fgpu_mutex_t* m) {
    for (uint32_t spins = 0;; spins++) {
        if (mutex_try(m)) return;
        uint64_t h = m->holder;
        if (h && !findProcessByPID(h) &&
            __sync_bool_compare_and_swap(&m->holder, h, caller())) return;
        if (spins < 64) { __asm__ volatile("pause"); continue; }
        // The deadline only bounds how long a dead holder goes unnoticed.
        waitq_wait(m, 0, mutex_should_sleep, m, time_get_uptime_ms() + 10);
    }
}

static void mutex_unlock(fgpu_mutex_t* m) {
    m->holder = 0;
    __sync_lock_release(&m->locked);
    waitq_wake(m, 0, 1);
}

// The CPU rasterizer (one pass, static per-worker batches), the hardware
// backend and the screen are shared by everyone: drawing and presenting
// hold this lock.
static fgpu_mutex_t g_render;

// Whether creating, writing, reading or freeing objects needs the render
// lock too: when queued hardware work may be using them (hw_sync) or VRAM
// is handed out. With the CPU backend alone, programs can upload, read
// back and create while another one renders.
static bool memops_need_render(void) {
    gpu_adapter_t* a = gpu_primary_adapter();
    return g_hw || (a && (a->caps & GPU_CAP_VRAM_HEAP));
}

/* ------------------------------------------------------ object tables
 *
 * One table per object type, shared by all programs, grown on demand up to
 * FGPU_TABLE_MAX slots. A handle is (generation << 20) | (type << 18) |
 * (slot + 1): looking one up is O(1), a stale handle (a freed and reused
 * slot) does not match, and handles stay positive as int32. Every object is
 * owned by one program and only found by it.
 */
enum { OBJ_SURFACE = 1, OBJ_BUFFER = 2, OBJ_PROGRAM = 3, OBJ_TYPES = 4 };

#define FGPU_TABLE_MAX (1u << 16)
// Per-program quotas, so that one program cannot use up the tables.
static const uint32_t k_quota[OBJ_TYPES] = { 0, 8192, 16384, 4096 };

typedef struct {
    void* obj;
    uint64_t owner;
    uint16_t gen;
} fgpu_slot_t;

typedef struct {
    fgpu_slot_t* slots;
    uint32_t cap, used, hint;
} fgpu_table_t;

static fgpu_table_t g_tables[OBJ_TYPES];
static spinlock_t g_table_lock = SPINLOCK_INIT;

static uint32_t table_insert(uint32_t type, void* obj, uint64_t owner) {
    fgpu_table_t* t = &g_tables[type];
    for (;;) {
        uint64_t f = spinlock_acquire(&g_table_lock);
        if (t->used < t->cap) {
            for (uint32_t n = 0; n < t->cap; n++) {
                uint32_t i = (t->hint + n) % t->cap;
                fgpu_slot_t* sl = &t->slots[i];
                if (sl->obj) continue;
                sl->obj = obj;
                sl->owner = owner;
                sl->gen = (uint16_t)((sl->gen + 1) & 0x7FF);
                if (!sl->gen) sl->gen = 1;
                t->used++;
                t->hint = i + 1;
                uint32_t h = ((uint32_t)sl->gen << 20) | (type << 18) | (i + 1);
                spinlock_release(&g_table_lock, f);
                return h;
            }
        }
        uint32_t cap = t->cap;
        spinlock_release(&g_table_lock, f);
        if (cap >= FGPU_TABLE_MAX) return 0;
        // Grow outside the spinlock (the heap may take a while), then swap.
        uint32_t ncap = cap ? cap * 2 : 64;
        fgpu_slot_t* ns = (fgpu_slot_t*)alloc_unzeroed((size_t)ncap * sizeof(*ns));
        if (!ns) return 0;
        memset(ns, 0, (size_t)ncap * sizeof(*ns));
        fgpu_slot_t* old = NULL;
        f = spinlock_acquire(&g_table_lock);
        if (t->cap == cap) {
            if (cap) memcpy(ns, t->slots, (size_t)cap * sizeof(*ns));
            old = t->slots;
            t->slots = ns;
            t->cap = ncap;
            ns = NULL;
        }
        spinlock_release(&g_table_lock, f);
        if (ns) free_mem(ns);
        if (old) free_mem(old);
    }
}

static bool handle_split(uint32_t type, uint32_t h, uint32_t* slot, uint16_t* gen) {
    if (!h || ((h >> 18) & 3u) != type || !(h & 0x3FFFFu)) return false;
    *slot = (h & 0x3FFFFu) - 1;
    *gen = (uint16_t)(h >> 20);
    return true;
}

static void* table_get(uint32_t type, uint32_t h, uint64_t owner) {
    uint32_t i;
    uint16_t gen;
    if (!handle_split(type, h, &i, &gen)) return NULL;
    void* obj = NULL;
    uint64_t f = spinlock_acquire(&g_table_lock);
    fgpu_table_t* t = &g_tables[type];
    if (i < t->cap && t->slots[i].obj && t->slots[i].gen == gen && t->slots[i].owner == owner)
        obj = t->slots[i].obj;
    spinlock_release(&g_table_lock, f);
    return obj;
}

static void table_remove(uint32_t type, uint32_t h) {
    uint32_t i;
    uint16_t gen;
    if (!handle_split(type, h, &i, &gen)) return;
    uint64_t f = spinlock_acquire(&g_table_lock);
    fgpu_table_t* t = &g_tables[type];
    if (i < t->cap && t->slots[i].obj && t->slots[i].gen == gen) {
        t->slots[i].obj = NULL;
        t->slots[i].owner = 0;
        t->used--;
    }
    spinlock_release(&g_table_lock, f);
}

// Takes one object of `owner` out of the table, or NULL when none is left.
static void* table_take_owned(uint32_t type, uint64_t owner) {
    void* obj = NULL;
    uint64_t f = spinlock_acquire(&g_table_lock);
    fgpu_table_t* t = &g_tables[type];
    for (uint32_t i = 0; i < t->cap; i++) {
        if (t->slots[i].obj && t->slots[i].owner == owner) {
            obj = t->slots[i].obj;
            t->slots[i].obj = NULL;
            t->slots[i].owner = 0;
            t->used--;
            break;
        }
    }
    spinlock_release(&g_table_lock, f);
    return obj;
}

static fgpu_surface_t* find_surface(uint32_t id, uint64_t owner) {
    return (fgpu_surface_t*)table_get(OBJ_SURFACE, id, owner);
}

static fgpu_shader_program_t* find_program(uint32_t id, uint64_t owner) {
    return (fgpu_shader_program_t*)table_get(OBJ_PROGRAM, id, owner);
}

static fgpu_buffer_t* find_buffer(uint32_t id, uint64_t owner) {
    return (fgpu_buffer_t*)table_get(OBJ_BUFFER, id, owner);
}

/* ------------------------------------------------------------ contexts
 *
 * One per program that uses SYS_GPU: its lock (the program's GPU calls and
 * its queued command buffers run one at a time, in order), its object
 * counts for the quotas, and the fences of asynchronous submits.
 */
typedef struct fgpu_ctx {
    struct fgpu_ctx* next;
    uint64_t owner;
    fgpu_mutex_t lock;
    uint32_t counts[OBJ_TYPES];
    volatile uint32_t fence_submitted;  // last fence handed out
    volatile uint32_t fence_done;       // last fence whose commands ran
    volatile uint32_t jobs;             // queued or running command buffers
    volatile uint32_t async_triangles;  // drawn by async submits since the last WAIT
    volatile bool async_failed;         // an async command buffer was rejected
    volatile bool dead;                 // the program ended
    volatile bool reap;                 // and its exit path is through with it: ctx_gc() frees it
    uint64_t pace_interval_ns;          // FGPU_PRESENT_PACED (0 = 60 Hz)
    uint64_t pace_last_ns;              // the last frame boundary
} fgpu_ctx_t;

static fgpu_ctx_t* g_ctxs;
static spinlock_t g_ctx_lock = SPINLOCK_INIT;
static volatile bool g_gc_pending;

static fgpu_ctx_t* ctx_find(uint64_t owner, bool create) {
    uint64_t f = spinlock_acquire(&g_ctx_lock);
    for (fgpu_ctx_t* c = g_ctxs; c; c = c->next) {
        if (c->owner == owner && !c->dead) {
            spinlock_release(&g_ctx_lock, f);
            return c;
        }
    }
    spinlock_release(&g_ctx_lock, f);
    if (!create) return NULL;
    fgpu_ctx_t* n = (fgpu_ctx_t*)alloc(sizeof(fgpu_ctx_t));
    if (!n) return NULL;
    memset(n, 0, sizeof(*n));
    n->owner = owner;
    f = spinlock_acquire(&g_ctx_lock);
    // Another thread of the same program may have made one meanwhile.
    for (fgpu_ctx_t* c = g_ctxs; c; c = c->next) {
        if (c->owner == owner && !c->dead) {
            spinlock_release(&g_ctx_lock, f);
            free_mem(n);
            return c;
        }
    }
    n->next = g_ctxs;
    g_ctxs = n;
    spinlock_release(&g_ctx_lock, f);
    return n;
}

// True when draws run on the graphics card itself: what it renders from
// and into then has to be in VRAM.
static bool hw_3d(void) { return g_hw && (g_hw->caps & FGPU_CAP_HW_3D); }

// VRAM if the adapter has room (and, for memory the CPU reads back, if
// reading VRAM is cheap or the GPU needs it there: `gpu_uses`); otherwise
// the kernel heap.
static void* place(uint64_t bytes, bool cpu_reads, bool allow_vram, bool gpu_uses, uint64_t owner,
                   bool* in_vram, uint64_t* offset, gpu_adapter_t** adapter) {
    *in_vram = false;
    *adapter = NULL;
    gpu_adapter_t* a = gpu_primary_adapter();
    if (allow_vram && a && (a->caps & GPU_CAP_VRAM_HEAP) &&
        (!cpu_reads || (a->caps & GPU_CAP_VRAM_FAST_READ) || (gpu_uses && hw_3d()))) {
        uint64_t off = gpu_vram_alloc(a, bytes, 4096, owner);
        if (off != GPU_VRAM_INVALID) {
            *in_vram = true;
            *offset = off;
            *adapter = a;
            void* p = gpu_vram_ptr(a, off);
            memset(p, 0, (size_t)bytes);
            return p;
        }
    }
    return alloc((size_t)bytes);
}

static void unplace(void* mem, bool in_vram, uint64_t offset, gpu_adapter_t* adapter) {
    if (in_vram) gpu_vram_free(adapter, offset);
    else if (mem) free_mem(mem);
}

// Before a surface's memory is freed.
static void surface_gone(fgpu_surface_t* s) {
    if (g_hw && g_hw->surface_destroy) {
        fgpu_mem_t m = surface_mem(s);
        g_hw->surface_destroy(&m);
    }
    if (s->shadow) free_mem(s->shadow);
    s->shadow = NULL;
}

// The surface's pixels where the CPU can read them quickly: the surface
// itself, or (VRAM behind a slow window) a copy the backend just made.
static void* surface_cpu_view(fgpu_surface_t* s) {
    surface_sync(s, false);
    if (!s->in_vram || !g_hw || !g_hw->read || !s->adapter ||
        (s->adapter->caps & GPU_CAP_VRAM_FAST_READ))
        return s->mem;
    size_t bytes = (size_t)s->pitch * s->height * 4;
    if (!s->shadow) s->shadow = alloc_unzeroed(bytes);
    if (!s->shadow) return s->mem;
    fgpu_mem_t m = surface_mem(s);
    if (!g_hw->read(&m, s->width * 4u, s->height, s->pitch * 4u, s->shadow, s->pitch * 4u))
        return s->mem;
    return s->shadow;
}

// Rows of `s` straight into `dst` (the copy engine to staging memory, then one CPU copy), without the
// shadow copy surface_cpu_view() makes. False: not possible here, the caller copies from the view.
static bool surface_read_into(fgpu_surface_t* s, uint32_t width, uint32_t height, void* dst, uint32_t dst_pitch) {
    if (!s->in_vram || !g_hw || !g_hw->read || !s->adapter || (s->adapter->caps & GPU_CAP_VRAM_FAST_READ))
        return false;
    surface_sync(s, false);
    fgpu_mem_t m = surface_mem(s);
    return g_hw->read(&m, width * 4u, height, s->pitch * 4u, dst, dst_pitch);
}

static void release_flip_locked(void) {
    if (!g_flipped_owner) return;
    gpu_adapter_t* a = gpu_primary_adapter();
    if (a && a->flip) a->flip(a, a->scanout_offset);
    g_flipped_owner = 0;
    graphics_terminal_redraw();
}

static void surface_free(fgpu_surface_t* s) {
    surface_gone(s);
    unplace(s->mem, s->in_vram, s->vram_offset, s->adapter);
    free_mem(s);
}

static void buffer_free(fgpu_buffer_t* b) {
    unplace(b->mem, b->in_vram, b->vram_offset, b->adapter);
    free_mem(b);
}

/* Asynchronous submits (FGPU_SUBMIT_ASYNC): command buffers queued here
 * are run in order by one kernel worker process (fgpu_worker), each under
 * its program's context lock and the render lock, like a synchronous
 * SUBMIT. */
typedef struct fgpu_job {
    struct fgpu_job* next;
    fgpu_ctx_t* ctx;
    uint32_t* cmd;
    uint32_t words;
    uint32_t fence;
} fgpu_job_t;

static fgpu_job_t* g_job_head;
static fgpu_job_t* g_job_tail;
static spinlock_t g_job_lock = SPINLOCK_INIT;
static volatile uint32_t g_worker_started;

static void wake_worker(void) { waitq_wake(&g_job_head, 0, 1); }

// Frees everything `c` owns. Needs c->lock and, when memops_need_render(),
// the render lock.
static void ctx_free_objects(fgpu_ctx_t* c) {
    void* o;
    while ((o = table_take_owned(OBJ_SURFACE, c->owner))) surface_free((fgpu_surface_t*)o);
    while ((o = table_take_owned(OBJ_BUFFER, c->owner))) buffer_free((fgpu_buffer_t*)o);
    while ((o = table_take_owned(OBJ_PROGRAM, c->owner))) program_free((fgpu_shader_program_t*)o);
    for (int t = 0; t < OBJ_TYPES; t++) c->counts[t] = 0;
}

// Frees `c` and what it owns if nobody holds its locks and nothing of it
// is queued; true when done. Never sleeps (exit paths may have interrupts
// off): lock attempts only.
// may_wait = false (exit paths, interrupts may be off): never waits for the card; false when that is needed.
static bool ctx_try_release(fgpu_ctx_t* c, bool may_wait) {
    if (!may_wait && g_hw && g_hw_pending) return false;
    if (__atomic_load_n(&c->jobs, __ATOMIC_SEQ_CST)) return false;
    if (!mutex_try(&c->lock)) return false;
    bool render = memops_need_render();
    if (render && !mutex_try(&g_render)) {
        mutex_unlock(&c->lock);
        return false;
    }
    if (render && g_hw && g_hw_pending) {
        if (!may_wait) {        // another CPU queued work meanwhile
            mutex_unlock(&g_render);
            mutex_unlock(&c->lock);
            return false;
        }
        hw_sync();
    }
    ctx_free_objects(c);
    if (render) mutex_unlock(&g_render);
    uint64_t f = spinlock_acquire(&g_ctx_lock);
    for (fgpu_ctx_t** pp = &g_ctxs; *pp; pp = &(*pp)->next) {
        if (*pp == c) { *pp = c->next; break; }
    }
    spinlock_release(&g_ctx_lock, f);
    // No one can find it any more; whoever waits on its lock is a thread of
    // the ended program.
    free_mem(c);
    return true;
}

// Frees contexts of ended programs that could not be freed at exit, and a
// page flip left by a program that is gone. Runs at the start of SYS_GPU
// calls and in the worker.
static fgpu_mutex_t g_gc;               // one at a time: two would free the same context
static void ctx_gc(void) {
    if (!g_gc_pending || !mutex_try(&g_gc)) return;
    g_gc_pending = false;
    for (;;) {
        fgpu_ctx_t* dead = NULL;
        uint64_t f = spinlock_acquire(&g_ctx_lock);
        for (fgpu_ctx_t* c = g_ctxs; c; c = c->next) if (c->reap) { dead = c; break; }
        spinlock_release(&g_ctx_lock, f);
        if (!dead) break;
        if (!ctx_try_release(dead, true)) { g_gc_pending = true; break; }
    }
    if (g_flipped_owner && !findProcessByPID(g_flipped_owner) && mutex_try(&g_render)) {
        release_flip_locked();
        mutex_unlock(&g_render);
    }
    mutex_unlock(&g_gc);
}

// A thread or a whole program ends. Called on exit paths that may run with
// interrupts off (the scheduler tick, a crash, SYS_EXIT): nothing here sleeps,
// and nothing here waits for the card. A wait on the boot CPU would stop the
// timer, and with it the system's clock: the hang watchdog panics after 5 s.
// Whatever needs the card to be done is left to the worker (ctx_gc).
void fgpu_process_exit(uint64_t pid) {
    if (!pid) return;
    if (g_gc.locked && g_gc.holder == pid) {
        g_gc_pending = true;
        mutex_unlock(&g_gc);
    }
    // A thread killed in the middle of a GPU call: its locks are released
    // and the draws it recorded are dropped, not drawn.
    if (g_render.locked && g_render.holder == pid) {
        if (g_pass) fgpu_pass_discard(g_pass);
        if (g_hw && g_hw->abandon) g_hw->abandon(pid, true);
        if (g_flipped_owner == pid) release_flip_locked();
        mutex_unlock(&g_render);
    } else if (g_flipped_owner == pid && mutex_try(&g_render)) {
        release_flip_locked();
        mutex_unlock(&g_render);
    } else if (g_flipped_owner == pid) {
        g_gc_pending = true;
    }
    uint64_t f = spinlock_acquire(&g_ctx_lock);
    for (fgpu_ctx_t* c = g_ctxs; c; c = c->next) {
        if (c->lock.locked && c->lock.holder == pid) mutex_unlock(&c->lock);
    }
    fgpu_ctx_t* mine = NULL;
    for (fgpu_ctx_t* c = g_ctxs; c; c = c->next) {
        if (c->owner == pid && !c->dead) { mine = c; break; }
    }
    if (mine) mine->dead = true;
    spinlock_release(&g_ctx_lock, f);
    if (!mine) return;          // a thread, or a program that never used the GPU

    // Its queued command buffers are dropped.
    fgpu_job_t* drop = NULL;
    f = spinlock_acquire(&g_job_lock);
    fgpu_job_t** pp = &g_job_head;
    g_job_tail = NULL;
    while (*pp) {
        fgpu_job_t* j = *pp;
        if (j->ctx == mine) {
            *pp = j->next;
            j->next = drop;
            drop = j;
        } else {
            g_job_tail = j;
            pp = &j->next;
        }
    }
    spinlock_release(&g_job_lock, f);
    while (drop) {
        fgpu_job_t* n = drop->next;
        free_mem(drop->cmd);
        free_mem(drop);
        __atomic_fetch_sub(&mine->jobs, 1, __ATOMIC_SEQ_CST);
        drop = n;
    }
    waitq_wake(mine, 1, 0xFFFFFFFFu);
    if (!ctx_try_release(mine, false)) {
        // Busy (the worker is running one of its buffers, or another CPU
        // holds the render lock) or the card still works on something: freed
        // by the worker or the next GPU call.
        mine->reap = true;      // not ours any more
        g_gc_pending = true;
        if (g_worker_started) wake_worker();
    }
}

/* ------------------------------------------------------------ commands */

// State of one SYS_GPU_SUBMIT. Allocated on the heap (it holds the
// shader constants), and reset for every command buffer.
typedef struct {
    fgpu_surface_t* color;
    fgpu_surface_t* depth;
    fgpu_pipeline_t pipe;
    fgpu_layout_t layout;
    float constants[FGPU_GL_MAX_UNIFORMS][4];
    fgpu_sources_t sources;     // FGPU_OP_SET_STREAMS
    void* hw_program;           // compiled form of pipe.shader, NULL if none
    fgpu_surface_t* textures[FGPU_TEXTURE_UNITS];
    fgpu_buffer_t* storage_buffers[FGPU_MAX_STORAGE_BUFFERS];
    uint64_t owner;
    uint32_t triangles;
} exec_state_t;

static void make_hw_target(exec_state_t* st, const fgpu_target_t* t, fgpu_hw_target_t* hw) {
    hw->cpu = *t;
    hw->color = surface_mem(st->color);
    hw->depth = surface_mem(st->depth);
    hw->scissor = st->pipe.scissor != 0;
    hw->sc_x = st->pipe.sc_x;
    hw->sc_y = st->pipe.sc_y;
    hw->sc_w = st->pipe.sc_w;
    hw->sc_h = st->pipe.sc_h;
}

static bool make_target(exec_state_t* st, fgpu_target_t* t) {
    memset(t, 0, sizeof(*t));
    if (!st->color && !st->depth) return false;
    uint32_t w = st->color ? st->color->width : st->depth->width;
    uint32_t h = st->color ? st->color->height : st->depth->height;
    if (st->depth && st->color &&
        (st->depth->width < w || st->depth->height < h)) return false;
    t->width = w;
    t->height = h;
    if (st->color) {
        t->color = (uint32_t*)st->color->mem;
        t->color_pitch = st->color->pitch;
        t->alpha = (st->color->flags & FGPU_SURFACE_ALPHA) != 0;
    }
    if (st->depth) {
        t->depth = (float*)st->depth->mem;
        t->depth_pitch = st->depth->pitch;
        if (st->depth->stencil_at) {
            t->stencil = (uint8_t*)st->depth->mem + st->depth->stencil_at;
            t->stencil_pitch = st->depth->width;
        }
    }
    return true;
}

/* ------------------------------------------------------------ gpu verify
 *
 * 'gpu verify': the card's draws of the next frames are drawn by the CPU
 * too, from the same starting pixels and depth, and the two results are
 * compared. The report groups them by shader (its sizes and texture units)
 * and says how far the card is off and in which direction (a darker card
 * shows as negative r g b). Slow: each draw waits for the card and copies
 * the target three times.
 */

#define VERIFY_KEYS 24u
#define MAP_W 64u
#define MAP_H 16u
struct verify_key {
    uint32_t key[6];            // vs, fs, uniforms, textures, buffers, state
    uint32_t draws, bad_draws;
    uint64_t pixels, bad_pixels, drawn_pixels;
    int64_t sum[3];             // card - CPU over the differing pixels, r g b
    int64_t all_sum[3];         // the same over every pixel either of them drew
    uint32_t worst;             // largest channel difference
    uint32_t wx, wy, w_gpu, w_cpu;
    // The draw with the most differing pixels: its size, where they are, a map of them.
    uint32_t map_bad, map_w, map_h, bx0, by0, bx1, by1;
    char map[MAP_H][MAP_W + 1];
};
static struct {
    uint32_t frames_left;       // presents to go; 0 = off
    uint32_t draws, bad_draws, skipped;
    bool frame_had_draw;
    struct verify_key k[VERIFY_KEYS];
    uint32_t keys;
} g_verify;

void fgpu_verify_start(uint32_t frames) {
    memset(&g_verify, 0, sizeof(g_verify));
    g_verify.frames_left = frames ? frames : 1;
}

// A present ends a frame.
static void verify_frame_end(void) {
    if (g_verify.frames_left && g_verify.frame_had_draw) {
        g_verify.frames_left--;
        g_verify.frame_had_draw = false;
    }
}

// The surface's current pixels (after hw_sync) into dst, `row` bytes a row.
static void verify_copy(fgpu_surface_t* s, uint32_t w, uint32_t h, void* dst) {
    uint32_t row = w * 4u;
    if (s->in_vram && g_hw && g_hw->read) {
        fgpu_mem_t m = surface_mem(s);
        if (g_hw->read(&m, row, h, s->pitch * 4u, dst, row)) return;
    }
    for (uint32_t y = 0; y < h; y++)
        memcpy((uint8_t*)dst + (size_t)y * row, (const uint8_t*)s->mem + (size_t)y * s->pitch * 4u, row);
}

static void verify_compare(const exec_state_t* st, const uint32_t* orig, const uint32_t* gpu, const uint32_t* cpu,
                           uint32_t w, uint32_t h) {
    const fgpu_pipeline_t* p = &st->pipe;
    uint32_t key[6] = { 0, 0, 0, 0, 0, p->state };
    if (p->shader) {
        key[0] = p->shader->h.vs_count; key[1] = p->shader->h.fs_count;
        key[2] = p->shader->h.uniform_count; key[3] = p->shader->h.texture_mask;
        key[4] = p->shader->h.storage_buffer_mask;
    } else {
        key[0] = 0xFFFF0000u | p->program;
    }
    uint32_t ki = 0;
    while (ki < g_verify.keys && memcmp(g_verify.k[ki].key, key, sizeof(key))) ki++;
    if (ki == g_verify.keys) {
        if (ki == VERIFY_KEYS) ki = VERIFY_KEYS - 1;       // full: the rest count with the last
        else { g_verify.keys++; memset(&g_verify.k[ki], 0, sizeof(g_verify.k[ki])); memcpy(g_verify.k[ki].key, key, sizeof(key)); }
    }
    struct verify_key* e = &g_verify.k[ki];
    // Per map cell: pixels either drew, card darker, card brighter.
    static uint32_t cell_drawn[MAP_H][MAP_W], cell_dark[MAP_H][MAP_W], cell_bright[MAP_H][MAP_W];
    memset(cell_drawn, 0, sizeof(cell_drawn));
    memset(cell_dark, 0, sizeof(cell_dark));
    memset(cell_bright, 0, sizeof(cell_bright));
    uint64_t bad = 0, drawn = 0;
    uint32_t bx0 = w, by0 = h, bx1 = 0, by1 = 0;
    for (uint32_t y = 0; y < h; y++) {
        uint32_t cy = y * MAP_H / h;
        for (uint32_t x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x;
            uint32_t a = gpu[i], b = cpu[i], o = orig[i];
            if (a == o && b == o) continue;             // neither drew here
            uint32_t cx = x * MAP_W / w;
            cell_drawn[cy][cx]++;
            drawn++;
            int d[3], worst = 0, total = 0;
            for (int c = 0; c < 3; c++) {
                d[c] = (int)((a >> (16 - 8 * c)) & 0xFF) - (int)((b >> (16 - 8 * c)) & 0xFF);
                e->all_sum[c] += d[c];
                total += d[c];
                int m = d[c] < 0 ? -d[c] : d[c];
                if (m > worst) worst = m;
            }
            if (worst <= 6) continue;           // rounding and filtering differences
            bad++;
            if (total < 0) cell_dark[cy][cx]++; else cell_bright[cy][cx]++;
            if (x < bx0) bx0 = x;
            if (y < by0) by0 = y;
            if (x > bx1) bx1 = x;
            if (y > by1) by1 = y;
            for (int c = 0; c < 3; c++) e->sum[c] += d[c];
            if ((uint32_t)worst > e->worst) {
                e->worst = (uint32_t)worst;
                e->wx = x; e->wy = y; e->w_gpu = a & 0xFFFFFFu; e->w_cpu = b & 0xFFFFFFu;
            }
        }
    }
    e->draws++;
    e->pixels += (uint64_t)w * h;
    e->bad_pixels += bad;
    e->drawn_pixels += drawn;
    g_verify.draws++;
    if (bad * 1000u > (uint64_t)w * h) {        // more than 0.1% of the target
        e->bad_draws++;
        g_verify.bad_draws++;
    }
    if (bad > e->map_bad) {
        // ' ' nothing drawn, '.' drawn and the same, '-' card darker, '+' card brighter, '#' both
        e->map_bad = (uint32_t)bad; e->map_w = w; e->map_h = h;
        e->bx0 = bx0; e->by0 = by0; e->bx1 = bx1; e->by1 = by1;
        for (uint32_t cy = 0; cy < MAP_H; cy++) {
            for (uint32_t cx = 0; cx < MAP_W; cx++) {
                uint32_t dk = cell_dark[cy][cx], br = cell_bright[cy][cx];
                char ch = ' ';
                if (dk && br) ch = (dk > 3u * br) ? '-' : (br > 3u * dk) ? '+' : '#';
                else if (dk) ch = '-';
                else if (br) ch = '+';
                else if (cell_drawn[cy][cx]) ch = '.';
                e->map[cy][cx] = ch;
            }
            e->map[cy][MAP_W] = 0;
        }
    }
}

// The draw on the card, then on the CPU from the same start, compared. False = the card did not take it
// (nothing was compared; the caller draws it on the CPU as usual).
static bool verify_draw(exec_state_t* st, fgpu_target_t* t, fgpu_hw_target_t* ht, fgpu_hw_draw_t* hd,
                        const fgpu_layout_t* layout, const float* verts, uint32_t avail, const uint32_t* idx,
                        uint32_t count, uint32_t* drawn) {
    if (!st->color) return g_hw->draw(hd, drawn);
    uint32_t w = t->width, h = t->height;
    size_t px = (size_t)w * h;
    uint32_t* orig = (uint32_t*)alloc_unzeroed(px * 4u);
    uint32_t* start = (uint32_t*)alloc_unzeroed(px * 4u);
    uint32_t* card = (uint32_t*)alloc_unzeroed(px * 4u);
    float* depth = t->depth ? (float*)alloc_unzeroed(px * 4u) : NULL;
    if (!orig || !start || !card || (t->depth && !depth)) {
        if (orig) free_mem(orig);
        if (start) free_mem(start);
        if (card) free_mem(card);
        if (depth) free_mem(depth);
        g_verify.skipped++;
        return g_hw->draw(hd, drawn);
    }
    // The depth the card holds back into the surface, everything finished, then the starting point.
    if (t->depth && g_hw->cpu_draw) g_hw->cpu_draw(ht);
    hw_sync();
    verify_copy(st->color, w, h, start);
    memcpy(orig, start, px * 4u);
    if (depth) verify_copy(st->depth, w, h, depth);
    bool ok = g_hw->draw(hd, drawn);
    if (ok) {
        g_hw_pending = true;
        hw_sync();
        verify_copy(st->color, w, h, card);
        fgpu_target_t vt = { start, w, depth, w, w, h };
        fgpu_raster_draw_layout(&vt, &st->pipe, layout, verts, avail, idx, count);
        verify_compare(st, orig, card, start, w, h);
        g_verify.frame_had_draw = true;
    }
    free_mem(orig);
    free_mem(start);
    free_mem(card);
    if (depth) free_mem(depth);
    return ok;
}

// v tenths as "-1.5" / "+0.3".
static const char* tenths(int v, char* buf) {
    unsigned m = (unsigned)(v < 0 ? -v : v);
    snprintf(buf, 16, "%c%u.%u", v < 0 ? '-' : '+', m / 10u, m % 10u);
    return buf;
}

static void perf_snapshot(fgpu_perf_t* p) {
    *p = g_perf;
    p->cpu_render_ns = g_cpu_render_ns;
    p->at_ns = clock_monotonic_ns();
    uint64_t jobs[4];
    if (g_hw && g_hw->engine_stats) g_hw->engine_stats(p->engine_ns, jobs);
    if (g_hw && g_hw->perf) g_hw->perf(&p->hw);
}

// "12.3" from nanoseconds per frame, in milliseconds.
static const char* perf_ms(uint64_t ns, uint64_t frames, char* buf) {
    uint64_t us = frames ? ns / frames / 1000u : 0;
    snprintf(buf, 24, "%u.%u", (unsigned)(us / 1000u), (unsigned)(us % 1000u / 100u));
    return buf;
}

void fgpu_perf_report(void (*print)(const char* text)) {
    static fgpu_perf_t last;
    static bool have_last;
    fgpu_perf_t now;
    perf_snapshot(&now);
    if (!have_last) {
        last = now;
        have_last = true;
        print("gpu perf: counting from now. Use the app for a few seconds, then run 'gpu perf' again.\n");
        return;
    }
    fgpu_perf_t d;
    memset(&d, 0, sizeof(d));
    for (uint32_t i = 0; i < PERF_OPS; i++) {
        d.op_ns[i] = now.op_ns[i] - last.op_ns[i];
        d.op_count[i] = now.op_count[i] - last.op_count[i];
        d.drain_ns[i] = now.drain_ns[i] - last.drain_ns[i];
    }
    uint64_t frames = d.op_count[SYS_GPU_PRESENT] + d.op_count[SYS_GPU_READBACK];
    uint64_t span = now.at_ns - last.at_ns;
    char line[200], a[24], b[24], c2[24], e[24];
    snprintf(line, sizeof(line), "gpu perf: %u frames (presents + readbacks) in %s s; per frame, in ms:\n",
             (unsigned)frames, perf_ms(span, 1000u, a));
    print(line);
    if (!frames) { print("  no frames: draw something first.\n"); last = now; return; }
    static const char* const names[PERF_OPS] = {
        [SYS_GPU_CREATE_SURFACE] = "create surface", [SYS_GPU_DESTROY_SURFACE] = "destroy surface",
        [SYS_GPU_CREATE_BUFFER] = "create buffer", [SYS_GPU_UPLOAD_BUFFER] = "upload buffer",
        [SYS_GPU_DESTROY_BUFFER] = "destroy buffer", [SYS_GPU_SUBMIT] = "submit",
        [SYS_GPU_READBACK] = "readback", [SYS_GPU_PRESENT] = "present", [SYS_GPU_CREATE_PROGRAM] = "create program",
        [SYS_GPU_DESTROY_PROGRAM] = "destroy program", [SYS_GPU_WRITE_SURFACE] = "write surface",
    };
    snprintf(line, sizeof(line), "  frame time %s (wall clock / frames)\n", perf_ms(span, frames, a));
    print(line);
    print("  call             calls/frame  total   of it waiting first\n");
    for (uint32_t i = 0; i < PERF_OPS; i++) {
        if (!d.op_count[i]) continue;
        snprintf(line, sizeof(line), "  %-16s %5u.%u   %7s  %7s\n", names[i] ? names[i] : "other",
                 (unsigned)(d.op_count[i] / frames), (unsigned)(d.op_count[i] * 10u / frames % 10u),
                 perf_ms(d.op_ns[i], frames, a), perf_ms(d.drain_ns[i], frames, b));
        print(line);
    }
    snprintf(line, sizeof(line), "  card 3D busy %s, copy engine %s; CPU drawing %s, full finishes %u.%u/frame = %s\n",
             perf_ms(now.engine_ns[0] - last.engine_ns[0], frames, a), perf_ms(now.engine_ns[1] - last.engine_ns[1], frames, b),
             perf_ms(now.cpu_render_ns - last.cpu_render_ns, frames, c2),
             (unsigned)((now.finishes - last.finishes) / frames), (unsigned)((now.finishes - last.finishes) * 10u / frames % 10u),
             perf_ms(now.finish_ns - last.finish_ns, frames, e));
    print(line);
    snprintf(line, sizeof(line), "  CPU waiting for the card %s (%u waits), sync copies %s, CPU depth clears %s, mipmaps %s\n",
             perf_ms(now.hw.wait_ns - last.hw.wait_ns, frames, a), (unsigned)((now.hw.waits - last.hw.waits) / frames),
             perf_ms(now.hw.copy_ns - last.hw.copy_ns, frames, b),
             perf_ms(now.hw.depth_cpu_ns - last.hw.depth_cpu_ns, frames, c2), perf_ms(now.mip_ns - last.mip_ns, frames, e));
    print(line);
    snprintf(line, sizeof(line), "  per frame: %u draws, %u clears, %u batches, %u barriers, %u resolves, %u loads, depth %u in / %u out, %u KB uploaded\n",
             (unsigned)((now.hw.draws - last.hw.draws) / frames), (unsigned)((now.hw.clears - last.hw.clears) / frames),
             (unsigned)((now.hw.batches - last.hw.batches) / frames), (unsigned)((now.hw.barriers - last.hw.barriers) / frames),
             (unsigned)((now.hw.resolves - last.hw.resolves) / frames), (unsigned)((now.hw.uploads - last.hw.uploads) / frames),
             (unsigned)((now.hw.depth_loads - last.hw.depth_loads) / frames),
             (unsigned)((now.hw.depth_stores - last.hw.depth_stores) / frames),
             (unsigned)((now.upload_bytes - last.upload_bytes) / frames / 1024u));
    print(line);
    for (int r = 0; r < 8; r++) {
        uint32_t n = now.hw.refused[r] - last.hw.refused[r];
        if (!n || !now.hw.refused_names[r]) continue;
        snprintf(line, sizeof(line), "  drawn on the CPU: %s, %u/frame\n", now.hw.refused_names[r], (unsigned)(n / frames));
        print(line);
    }
    if (now.hw.compile_failures) {
        snprintf(line, sizeof(line), "  shaders kept on the CPU: %u (last: %s)\n", (unsigned)now.hw.compile_failures,
                 now.hw.last_failure ? now.hw.last_failure : "?");
        print(line);
    }
    last = now;
}

void fgpu_verify_report(void (*print)(const char* text)) {
    char line[200];
    if (!g_verify.draws && !g_verify.frames_left) {
        print("gpu verify: nothing compared yet. Run 'gpu verify', then draw a frame on the card (open the app).\n");
        return;
    }
    snprintf(line, sizeof(line), "gpu verify: %u card draws compared with the CPU, %u differ%s (skipped %u)\n",
             (unsigned)g_verify.draws, (unsigned)g_verify.bad_draws,
             g_verify.frames_left ? ", still running" : "", (unsigned)g_verify.skipped);
    print(line);
    print("  vs  fs un tx bf st   draws differ  bad px  card-CPU: bad px   all drawn  worst (x,y) card/CPU\n");
    for (uint32_t i = 0; i < g_verify.keys; i++) {
        struct verify_key* e = &g_verify.k[i];
        int64_t bp = e->bad_pixels ? (int64_t)e->bad_pixels : 1;
        int64_t dp = e->drawn_pixels ? (int64_t)e->drawn_pixels : 1;
        uint32_t permille = e->pixels ? (uint32_t)(e->bad_pixels * 1000u / e->pixels) : 0;
        // Mean differences in tenths of a level (the kernel's snprintf has no %f).
        char t0[16], t1[16], t2[16];
        int a0 = (int)(e->all_sum[0] * 10 / dp), a1 = (int)(e->all_sum[1] * 10 / dp), a2 = (int)(e->all_sum[2] * 10 / dp);
        snprintf(line, sizeof(line),
                 " %3u %3u %2u %x %x %04x  %5u %5u  %3u.%u%%  %+d %+d %+d   %s %s %s  %u (%u,%u) %06x/%06x\n",
                 (unsigned)(e->key[0] & 0xFFFF), (unsigned)e->key[1], (unsigned)e->key[2], (unsigned)e->key[3],
                 (unsigned)e->key[4], (unsigned)(e->key[5] & 0xFFFF), (unsigned)e->draws, (unsigned)e->bad_draws,
                 permille / 10u, permille % 10u,
                 (int)(e->sum[0] / bp), (int)(e->sum[1] / bp), (int)(e->sum[2] / bp),
                 tenths(a0, t0), tenths(a1, t1), tenths(a2, t2),
                 (unsigned)e->worst, (unsigned)e->wx, (unsigned)e->wy, (unsigned)e->w_gpu, (unsigned)e->w_cpu);
        print(line);
    }
    // Where the differing pixels of the worst draw of each such shader are.
    for (uint32_t i = 0; i < g_verify.keys; i++) {
        struct verify_key* e = &g_verify.k[i];
        if (!e->bad_draws) continue;
        snprintf(line, sizeof(line),
                 "shader %u/%u: %u px differ in a %ux%u target, within (%u,%u)-(%u,%u).  - darker  + brighter  . same\n",
                 (unsigned)(e->key[0] & 0xFFFF), (unsigned)e->key[1], (unsigned)e->map_bad, (unsigned)e->map_w,
                 (unsigned)e->map_h, (unsigned)e->bx0, (unsigned)e->by0, (unsigned)e->bx1, (unsigned)e->by1);
        print(line);
        for (uint32_t y = 0; y < MAP_H; y++) {
            snprintf(line, sizeof(line), "  |%s|\n", e->map[y]);
            print(line);
        }
    }
}

static bool raster_state_valid(const fgpu_raster_state_t* r) {
    uint32_t a[2] = { r->blend_rgb, r->blend_alpha };
    for (int i = 0; i < 2; i++) {
        if ((a[i] & 0xFFu) >= FGPU_BLEND_FACTORS || ((a[i] >> 8) & 0xFFu) >= FGPU_BLEND_FACTORS ||
            (a[i] >> 16) >= FGPU_BLEND_EQUATIONS) return false;
        const fgpu_stencil_t* s = &r->stencil[i];
        if (s->func > FGPU_COMPARE_ALWAYS || s->sfail >= FGPU_STENCIL_OPS || s->zfail >= FGPU_STENCIL_OPS ||
            s->zpass >= FGPU_STENCIL_OPS) return false;
    }
    return r->depth_func <= FGPU_COMPARE_ALWAYS && r->alpha_func <= FGPU_COMPARE_ALWAYS &&
           r->depth_near >= 0.0f && r->depth_near <= 1.0f && r->depth_far >= 0.0f && r->depth_far <= 1.0f;
}

static uint64_t set_streams(exec_state_t* st, const uint32_t* arg, uint32_t n) {
    if (n < 1 || arg[0] > FGPU_GL_MAX_ATTRIBS || n - 1 < arg[0] * (sizeof(fgpu_stream_t) / 4)) return SYS_ERR_INVAL;
    memset(&st->sources, 0, sizeof(st->sources));
    for (uint32_t i = 0; i < arg[0]; i++) {
        fgpu_stream_t s;
        memcpy(&s, arg + 1 + i * (sizeof(s) / 4), sizeof(s));
        uint32_t type = s.format & 0xFFu, comps = (s.format >> 8) & 0xFFu;
        if (s.location >= FGPU_GL_MAX_ATTRIBS || type >= FGPU_TYPE_COUNT ||
            (s.format & ~(0xFFFFu | FGPU_STREAM_NORMALIZED | FGPU_STREAM_BGRA))) return SYS_ERR_INVAL;
        fgpu_attrib_source_t* a = &st->sources.a[s.location];
        memset(a, 0, sizeof(*a));
        for (int k = 0; k < 4; k++) a->value[k] = s.value[k];
        if (type == FGPU_TYPE_CONSTANT) continue;
        if (comps < 1 || comps > 4) return SYS_ERR_INVAL;
        fgpu_buffer_t* b = find_buffer(s.buffer, st->owner);
        if (!b) return SYS_ERR_NOTFOUND;
        a->data = (const uint8_t*)b->mem;
        a->size = b->size;
        a->offset = s.offset;
        a->stride = s.stride;
        a->format = s.format;
        a->divisor = s.divisor;
    }
    return SYS_SUCCESS;
}

static uint64_t draw_primitives(exec_state_t* st, const fgpu_primitives_t* d) {
    if (d->primitive >= FGPU_PRIM_COUNT || !d->instances || !st->pipe.shader ||
        st->pipe.shader->h.version != FGPU_SHADER_VERSION_GL) return SYS_ERR_INVAL;
    const uint8_t* indices = NULL;
    uint64_t avail = 0;
    if (d->index_buffer) {
        fgpu_buffer_t* ib = find_buffer(d->index_buffer, st->owner);
        if (!ib) return SYS_ERR_NOTFOUND;
        if ((d->index_bytes != 1 && d->index_bytes != 2 && d->index_bytes != 4) || d->index_offset > ib->size)
            return SYS_ERR_INVAL;
        indices = (const uint8_t*)ib->mem + d->index_offset;
        avail = ib->size - d->index_offset;
    }
    fgpu_target_t t;
    if (!make_target(st, &t)) return SYS_ERR_INVAL;
    if (!g_pass) return SYS_ERR_NOMEM;
    if (g_hw && g_hw->cpu_draw && t.depth && (st->pipe.state & (FGPU_STATE_DEPTH_TEST | FGPU_STATE_DEPTH_WRITE))) {
        fgpu_hw_target_t cht;
        make_hw_target(st, &t, &cht);
        g_hw->cpu_draw(&cht);
    }
    fgpu_pass_draw_primitives(g_pass, &t, &st->pipe, &st->sources, d, indices, avail);
    return SYS_SUCCESS;
}

// One plane of a mip level: where it starts, bytes per pixel and per row.
typedef struct {
    uint8_t* mem;
    uint32_t width, height, bpp;
    size_t pitch;
} plane_t;

static bool surface_plane(const fgpu_surface_t* s, uint32_t level, bool stencil, plane_t* p) {
    if (level >= s->mip_count || (stencil && !s->stencil_at)) return false;
    p->mem = (uint8_t*)s->mem;
    p->width = s->width;
    p->height = s->height;
    p->bpp = stencil ? 1u : 4u;
    p->pitch = stencil ? (size_t)s->width : (size_t)s->pitch * 4;
    if (stencil) p->mem += s->stencil_at;
    if (level) {
        uint32_t offsets[FGPU_MAX_MIP_LEVELS];
        fgpu_mip_layout(s->width, s->height, s->pitch, offsets, NULL);
        p->width = s->width >> level; if (!p->width) p->width = 1;
        p->height = s->height >> level; if (!p->height) p->height = 1;
        p->pitch = (size_t)p->width * 4;
        p->mem += (size_t)offsets[level] * 4;
    }
    return true;
}

static bool rect_inside(const plane_t* p, int32_t x, int32_t y, uint32_t w, uint32_t h) {
    return w && h && x >= 0 && y >= 0 && (uint32_t)x < p->width && (uint32_t)y < p->height &&
           w <= p->width - (uint32_t)x && h <= p->height - (uint32_t)y;
}

static uint64_t copy_rect(exec_state_t* st, const fgpu_copy_t* c) {
    fgpu_surface_t* s = find_surface(c->src, st->owner);
    fgpu_surface_t* d = find_surface(c->dst, st->owner);
    if (!s || !d) return SYS_ERR_NOTFOUND;
    plane_t a, b;
    if (s->format != d->format || !surface_plane(s, c->src_level, false, &a) ||
        !surface_plane(d, c->dst_level, false, &b) || !rect_inside(&a, c->sx, c->sy, c->width, c->height) ||
        !rect_inside(&b, c->dx, c->dy, c->width, c->height)) return SYS_ERR_INVAL;
    st->triangles += pass_flush();      // draws recorded so far come first
    hw_sync();
    bool opaque = s->format == FGPU_FORMAT_XRGB8888 && !(s->flags & FGPU_SURFACE_ALPHA);
    int planes = s->stencil_at && d->stencil_at && !c->src_level && !c->dst_level ? 2 : 1;
    for (int k = 0; k < planes; k++) {
        if (k) { surface_plane(s, 0, true, &a); surface_plane(d, 0, true, &b); }
        // Within one surface: the order that reads every row before it is overwritten.
        bool up = a.mem == b.mem && c->dy > c->sy;
        for (uint32_t i = 0; i < c->height; i++) {
            uint32_t row = up ? c->height - 1 - i : i;
            uint32_t from = (c->flags & FGPU_COPY_FLIP) ? c->height - 1 - row : row;
            uint8_t* to = b.mem + ((size_t)c->dy + row) * b.pitch + (size_t)c->dx * b.bpp;
            memmove(to, a.mem + ((size_t)c->sy + from) * a.pitch + (size_t)c->sx * a.bpp, (size_t)c->width * a.bpp);
            if (!k && opaque) for (uint32_t x = 0; x < c->width; x++) ((uint32_t*)to)[x] |= 0xFF000000u;
        }
    }
    return SYS_SUCCESS;
}

static uint64_t execute(exec_state_t* st, const uint32_t* cmd, uint32_t words) {
    uint32_t pos = 0;
    while (pos < words) {
        uint32_t header = cmd[pos];
        uint32_t op = header >> 16;
        uint32_t len = header & 0xFFFF;
        if (len == 0 || pos + len > words) return SYS_ERR_INVAL;
        const uint32_t* arg = cmd + pos + 1;
        uint32_t n = len - 1;
        switch (op) {
            case FGPU_OP_BIND_TARGET: {
                if (n < 2) return SYS_ERR_INVAL;
                fgpu_surface_t* c = arg[0] ? find_surface(arg[0], st->owner) : NULL;
                fgpu_surface_t* d = arg[1] ? find_surface(arg[1], st->owner) : NULL;
                if ((arg[0] && (!c || c->format != FGPU_FORMAT_XRGB8888)) ||
                    (arg[1] && (!d || d->format != FGPU_FORMAT_DEPTH32F)))
                    return SYS_ERR_NOTFOUND;
                st->color = c;
                st->depth = d;
                fgpu_surface_t* any = c ? c : d;
                if (any) {
                    st->pipe.vp_x = 0; st->pipe.vp_y = 0;
                    st->pipe.vp_w = (int32_t)any->width;
                    st->pipe.vp_h = (int32_t)any->height;
                }
                break;
            }
            case FGPU_OP_VIEWPORT:
                if (n < 4) return SYS_ERR_INVAL;
                st->pipe.vp_x = (int32_t)arg[0];
                st->pipe.vp_y = (int32_t)arg[1];
                st->pipe.vp_w = (int32_t)arg[2];
                st->pipe.vp_h = (int32_t)arg[3];
                if (st->pipe.vp_w < 0 || st->pipe.vp_h < 0 ||
                    st->pipe.vp_w > 8192 || st->pipe.vp_h > 8192) return SYS_ERR_INVAL;
                break;
            case FGPU_OP_CLEAR: {
                if (n < 3) return SYS_ERR_INVAL;
                fgpu_target_t t;
                if (!make_target(st, &t)) return SYS_ERR_INVAL;
                float depth;
                memcpy(&depth, &arg[2], sizeof(depth));
                fgpu_hw_target_t ht;
                make_hw_target(st, &t, &ht);
                if (g_hw) {
                    st->triangles += pass_flush();      // CPU draws recorded earlier come first
                    if (g_hw->clear(&ht, arg[0], arg[1], depth)) {
                        g_hw_pending = true;
                        break;
                    }
                    // The CPU clears depth the card may hold newer: the card hands it over and reloads
                    // it before it draws there again (a partial clear keeps the rest).
                    if (g_hw->cpu_draw && t.depth && (arg[0] & FGPU_CLEAR_DEPTH)) g_hw->cpu_draw(&ht);
                }
                if (st->pipe.scissor) {
                    // CPU draws recorded earlier land first (fgpu_pass_clear_rect flushes them).
                    hw_sync();
                    if (g_pass) fgpu_pass_clear_rect(g_pass, &t, arg[0], arg[1], depth, st->pipe.sc_x,
                                                     st->pipe.sc_y, st->pipe.sc_w, st->pipe.sc_h);
                    else fgpu_raster_clear_rect(&t, arg[0], arg[1], depth, st->pipe.sc_x, st->pipe.sc_y,
                                                st->pipe.sc_w, st->pipe.sc_h);
                    break;
                }
                if (g_pass) fgpu_pass_clear(g_pass, &t, arg[0], arg[1], depth);
                else { hw_sync(); fgpu_raster_clear(&t, arg[0], arg[1], depth); }
                break;
            }
            case FGPU_OP_CLEAR_MASKED: {
                if (n * 4 < sizeof(fgpu_clear_t)) return SYS_ERR_INVAL;
                fgpu_clear_t c;
                memcpy(&c, arg, sizeof(c));
                fgpu_target_t t;
                if (!make_target(st, &t)) return SYS_ERR_INVAL;
                if (!(c.depth >= 0.0f)) c.depth = 0.0f;
                if (c.depth > 1.0f) c.depth = 1.0f;
                if (g_hw && g_hw->cpu_draw && t.depth && (c.flags & FGPU_CLEAR_DEPTH)) {
                    fgpu_hw_target_t cht;
                    make_hw_target(st, &t, &cht);
                    g_hw->cpu_draw(&cht);
                }
                hw_sync();
                if (st->pipe.scissor)
                    fgpu_pass_clear_masked(g_pass, &t, &c, st->pipe.sc_x, st->pipe.sc_y, st->pipe.sc_w, st->pipe.sc_h);
                else
                    fgpu_pass_clear_masked(g_pass, &t, &c, 0, 0, (int32_t)t.width, (int32_t)t.height);
                break;
            }
            case FGPU_OP_SET_RASTER_STATE: {
                if (n * 4 < sizeof(fgpu_raster_state_t)) return SYS_ERR_INVAL;
                fgpu_raster_state_t rs;
                memcpy(&rs, arg, sizeof(rs));
                if (!raster_state_valid(&rs)) return SYS_ERR_INVAL;
                st->pipe.rs = rs;
                break;
            }
            case FGPU_OP_SET_STREAMS: {
                uint64_t res = set_streams(st, arg, n);
                if (res != SYS_SUCCESS) return res;
                break;
            }
            case FGPU_OP_DRAW_PRIMITIVES: {
                if (n * 4 < sizeof(fgpu_primitives_t)) return SYS_ERR_INVAL;
                fgpu_primitives_t d;
                memcpy(&d, arg, sizeof(d));
                uint64_t res = draw_primitives(st, &d);
                if (res != SYS_SUCCESS) return res;
                break;
            }
            case FGPU_OP_COPY_RECT: {
                if (n * 4 < sizeof(fgpu_copy_t)) return SYS_ERR_INVAL;
                fgpu_copy_t c;
                memcpy(&c, arg, sizeof(c));
                uint64_t res = copy_rect(st, &c);
                if (res != SYS_SUCCESS) return res;
                break;
            }
            case FGPU_OP_SET_STATE:
                if (n < 1) return SYS_ERR_INVAL;
                st->pipe.state = arg[0];
                break;
            case FGPU_OP_SET_PROGRAM:
                if (n < 1 || arg[0] < FGPU_PROGRAM_COLOR || arg[0] > FGPU_PROGRAM_PHONG)
                    return SYS_ERR_INVAL;
                st->pipe.program = arg[0];
                break;
            case FGPU_OP_SET_UNIFORMS:
                if (n * 4 < sizeof(fgpu_uniforms_t)) return SYS_ERR_INVAL;
                memcpy(&st->pipe.u, arg, sizeof(fgpu_uniforms_t));
                break;
            case FGPU_OP_SET_SHADER: {
                if (n < 1) return SYS_ERR_INVAL;
                if (!arg[0]) { st->pipe.shader = NULL; st->hw_program = NULL; break; }
                fgpu_shader_program_t* sp = find_program(arg[0], st->owner);
                if (!sp) return SYS_ERR_NOTFOUND;
                st->pipe.shader = &sp->program;
                st->hw_program = sp->hw;
                break;
            }
            case FGPU_OP_SET_CONSTANTS: {
                if (n < 2) return SYS_ERR_INVAL;
                uint32_t first = arg[0], count = arg[1];
                if (first > FGPU_GL_MAX_UNIFORMS || count > FGPU_GL_MAX_UNIFORMS - first ||
                    n - 2 < count * 4) return SYS_ERR_INVAL;
                memcpy(st->constants[first], arg + 2, (size_t)count * 16);
                break;
            }
            case FGPU_OP_SET_VERTEX_LAYOUT: {
                if (n < 2 || arg[1] > FGPU_MAX_ATTRIBS || n - 2 < arg[1]) return SYS_ERR_INVAL;
                fgpu_layout_t l;
                memset(&l, 0, sizeof(l));
                l.stride = arg[0];
                l.count = arg[1];
                for (uint32_t i = 0; i < l.count; i++) l.attrib[i] = arg[2 + i];
                if (!fgpu_layout_valid(&l)) return SYS_ERR_INVAL;
                st->layout = l;
                break;
            }
            case FGPU_OP_BIND_TEXTURE: {
                if (n < 3 || arg[0] >= FGPU_TEXTURE_UNITS) return SYS_ERR_INVAL;
                fgpu_texture_t* tex = &st->pipe.textures[arg[0]];
                memset(tex, 0, sizeof(*tex));
                st->textures[arg[0]] = NULL;
                if (!arg[1]) break;
                fgpu_surface_t* s = find_surface(arg[1], st->owner);
                if (!s) return SYS_ERR_NOTFOUND;
                st->textures[arg[0]] = s;
                tex->depth = s->format == FGPU_FORMAT_DEPTH32F;
                tex->pixels = (const uint32_t*)s->mem;
                tex->width = s->width;
                tex->height = s->height;
                tex->pitch = s->pitch;
                tex->flags = arg[2] & FGPU_TEXTURE_FLAGS_KNOWN;
                if (s->mip_count > 1) {
                    tex->mip_count = fgpu_mip_layout(s->width, s->height, s->pitch, tex->mip_offset, NULL);
                } else {
                    tex->flags &= ~(uint32_t)(FGPU_TEXTURE_MIP_NEAREST | FGPU_TEXTURE_MIP_LINEAR);
                }
                // Optional ABI 4 words: lod bias, min lod, max lod (floats).
                float extra[3] = { 0.0f, 0.0f, 0.0f };
                for (uint32_t i = 0; i < 3 && 3 + i < n; i++) memcpy(&extra[i], &arg[3 + i], sizeof(float));
                // Not-a-number and absurd values mean "none".
                if (!(extra[0] > -64.0f && extra[0] < 64.0f)) extra[0] = 0.0f;
                if (!(extra[1] > 0.0f && extra[1] < 64.0f)) extra[1] = 0.0f;
                if (!(extra[2] > 0.0f && extra[2] < 64.0f)) extra[2] = 0.0f;
                tex->lod_bias = extra[0];
                tex->min_lod = extra[1];
                tex->max_lod = extra[2];
                break;
            }
            case FGPU_OP_SCISSOR: {
                if (n < 5) return SYS_ERR_INVAL;
                int32_t sx = (int32_t)arg[1], sy = (int32_t)arg[2], sw = (int32_t)arg[3], sh = (int32_t)arg[4];
                if (sw < 0 || sh < 0) return SYS_ERR_INVAL;
                st->pipe.scissor = arg[0] ? 1u : 0u;
                st->pipe.sc_x = sx;
                st->pipe.sc_y = sy;
                st->pipe.sc_w = sw;
                st->pipe.sc_h = sh;
                break;
            }
            case FGPU_OP_GENERATE_MIPMAPS: {
                if (n < 1) return SYS_ERR_INVAL;
                fgpu_surface_t* s = find_surface(arg[0], st->owner);
                if (!s || s->format != FGPU_FORMAT_XRGB8888) return SYS_ERR_NOTFOUND;
                if (s->mip_count <= 1) return SYS_ERR_INVAL;
                // Draws recorded so far (maybe into this surface) must land first.
                st->triangles += pass_flush();
                hw_sync();
                uint64_t mt0 = clock_monotonic_ns();
                fgpu_mip_generate((uint32_t*)s->mem, s->width, s->height, s->pitch);
                g_perf.mip_ns += clock_monotonic_ns() - mt0;
                break;
            }
            case FGPU_OP_BIND_STORAGE_BUFFER: {
                if (n < 2 || arg[0] >= FGPU_MAX_STORAGE_BUFFERS) return SYS_ERR_INVAL;
                fgpu_storage_buffer_t* buffer = &st->pipe.storage_buffers[arg[0]];
                memset(buffer, 0, sizeof(*buffer));
                st->storage_buffers[arg[0]] = NULL;
                if (!arg[1]) break;
                fgpu_buffer_t* b = find_buffer(arg[1], st->owner);
                if (!b) return SYS_ERR_NOTFOUND;
                if ((b->size & 15u) || b->size / 16u > UINT32_MAX) return SYS_ERR_INVAL;
                st->storage_buffers[arg[0]] = b;
                buffer->data = (const float (*)[4])b->mem;
                buffer->vec4_count = (uint32_t)(b->size / 16u);
                break;
            }
            case FGPU_OP_DRAW: {
                if (n * 4 < sizeof(fgpu_draw_t)) return SYS_ERR_INVAL;
                fgpu_draw_t d;
                memcpy(&d, arg, sizeof(d));
                fgpu_layout_t def;
                const fgpu_layout_t* layout;
                if (d.vertex_format == FGPU_VERTEX_P3N3C4) {
                    fgpu_layout_default(&def);
                    layout = &def;
                } else if (d.vertex_format == FGPU_VERTEX_LAYOUT) {
                    layout = &st->layout;
                } else {
                    return SYS_ERR_INVAL;
                }
                if (st->pipe.shader && st->pipe.shader->h.version != FGPU_SHADER_VERSION) return SYS_ERR_INVAL;
                fgpu_buffer_t* vb = find_buffer(d.vertex_buffer, st->owner);
                if (!vb) return SYS_ERR_NOTFOUND;
                uint64_t stride = (uint64_t)layout->stride * sizeof(float);
                uint64_t total = vb->size / stride;
                if (d.first_vertex > total) return SYS_ERR_INVAL;
                const float* verts = (const float*)vb->mem + (uint64_t)d.first_vertex * layout->stride;
                uint32_t avail = (uint32_t)(total - d.first_vertex);
                fgpu_target_t t;
                if (!make_target(st, &t)) return SYS_ERR_INVAL;
                if (!st->pipe.program) st->pipe.program = FGPU_PROGRAM_COLOR;
                fgpu_buffer_t* ib = NULL;
                if (d.index_buffer) {
                    ib = find_buffer(d.index_buffer, st->owner);
                    if (!ib) return SYS_ERR_NOTFOUND;
                    uint64_t icount = ib->size / 4;
                    if (d.first_index > icount || d.index_count > icount - d.first_index)
                        return SYS_ERR_INVAL;
                }
                // A shader the backend could not compile runs on the CPU. So do draws that use
                // state it does not know (ABI 4): texture units >= FGPU_MAX_TEXTURE_UNITS (none
                // since it knows all 16). (Mipmapped textures are the backend's choice: the
                // NVIDIA one samples their level 0.)
                bool cpu_only = false;
                for (uint32_t u = FGPU_MAX_TEXTURE_UNITS; u < FGPU_TEXTURE_UNITS && !cpu_only; u++)
                    if (st->pipe.textures[u].pixels) cpu_only = true;
                // Texture state of ABI 5.
                for (uint32_t u = 0; u < FGPU_TEXTURE_UNITS && !cpu_only; u++)
                    if (st->pipe.textures[u].depth || (st->pipe.textures[u].flags & ~0xFu)) cpu_only = true;
                if (g_hw) {
                    if (cpu_only) g_hw_counts.texture_units++;
                    else if (st->pipe.shader && !st->hw_program) g_hw_counts.shader_on_cpu++;
                }
                if (g_hw && !cpu_only && (!st->pipe.shader || st->hw_program)) {
                    g_hw_counts.offered++;
                    st->triangles += pass_flush();      // CPU draws recorded earlier come first
                    fgpu_hw_target_t ht;
                    make_hw_target(st, &t, &ht);
                    fgpu_hw_draw_t hd = {
                        .target = &ht, .pipe = &st->pipe, .program = st->hw_program,
                        .layout = layout, .vertices = buffer_mem(vb),
                        .vertex_offset = (uint64_t)d.first_vertex * stride,
                        .vertex_count = avail, .indices = buffer_mem(ib),
                        .index_offset = (uint64_t)d.first_index * 4,
                        .count = ib ? d.index_count : (d.vertex_count < avail ? d.vertex_count : avail),
                    };
                    for (uint32_t u = 0; u < FGPU_MAX_TEXTURE_UNITS; u++)
                        hd.textures[u] = surface_mem(st->textures[u]);
                    for (uint32_t u = 0; u < FGPU_MAX_STORAGE_BUFFERS; u++) {
                        fgpu_buffer_t* buffer = st->storage_buffers[u];
                        hd.storage_buffers[u] = buffer_mem(buffer);
                    }
                    uint32_t drawn = 0;
                    bool on_card;
                    if (g_verify.frames_left) {
                        const uint32_t* vidx = ib ? (const uint32_t*)ib->mem + d.first_index : NULL;
                        on_card = verify_draw(st, &t, &ht, &hd, layout, verts, avail, vidx, hd.count, &drawn);
                    } else {
                        on_card = g_hw->draw(&hd, &drawn);
                    }
                    if (on_card) {
                        g_hw_pending = true;
                        st->triangles += drawn;
                        break;
                    }
                    g_hw_counts.refused++;
                }
                // Recorded now, drawn at the next flush (pipeline state, uniforms and
                // constants are snapshotted; buffers, textures and programs are
                // kept alive by the flush points above).
                const uint32_t* idx = ib ? (const uint32_t*)ib->mem + d.first_index : NULL;
                uint32_t count = ib ? d.index_count : (d.vertex_count < avail ? d.vertex_count : avail);
                // The hardware backend may hold the depth the GPU drew: it hands it over first.
                if (g_hw && g_hw->cpu_draw && t.depth && (st->pipe.state & (FGPU_STATE_DEPTH_TEST | FGPU_STATE_DEPTH_WRITE))) {
                    fgpu_hw_target_t cht;
                    make_hw_target(st, &t, &cht);
                    g_hw->cpu_draw(&cht);
                }
                if (g_pass) {
                    fgpu_pass_draw_layout(g_pass, &t, &st->pipe, layout, verts, avail, idx, count, 0);
                } else {
                    hw_sync();
                    uint64_t t0 = clock_monotonic_ns();
                    st->triangles += fgpu_raster_draw_layout(&t, &st->pipe, layout, verts, avail, idx, count);
                    g_cpu_render_ns += clock_monotonic_ns() - t0;
                }
                break;
            }
            default:
                return SYS_ERR_INVAL;
        }
        pos += len;
    }
    return SYS_SUCCESS;
}

/* ------------------------------------------------------------- syscalls */

static uint64_t op_info(syscall_gpu_request_t* r) {
    syscall_gpu_info_t* out = (syscall_gpu_info_t*)r->out;
    if (!out) return SYS_ERR_INVAL;
    // Programs built before ABI 4 pass the size without the limits block.
    uint32_t want = 0;
    if (syscall_user_range_ok(out, SYS_GPU_INFO_SIZE_BASE, true) &&
        (out->size == sizeof(syscall_gpu_info_t) || out->size == SYS_GPU_INFO_SIZE_BASE))
        want = out->size;
    if (!want || !syscall_user_range_ok(out, want, true)) return SYS_ERR_INVAL;
    syscall_gpu_info_t info;
    memset(&info, 0, sizeof(info));
    info.size = want;
    info.version = SYS_GPU_ABI_VERSION;
    if (g_hw) {
        strncpy(info.backend, g_hw->name, sizeof(info.backend) - 1);
    } else {
        strcpy(info.backend, "cpu (FGPU software, shaders)");
    }
    gpu_adapter_t* a = gpu_primary_adapter();
    if (a) {
        strncpy(info.name, a->name, sizeof(info.name) - 1);
        strncpy(info.family, a->family, sizeof(info.family) - 1);
        strncpy(info.driver, a->driver, sizeof(info.driver) - 1);
        info.vram_size = a->vram_size;
        info.vram_heap_size = a->heap_end - a->heap_start;
        info.vram_heap_used = gpu_vram_used(a);
        info.caps = a->caps;
    } else {
        strcpy(info.name, "no GPU");
    }
    // Scissor, mipmaps and 16 units are drawn by the CPU backend whatever the adapter is.
    info.caps |= FGPU_CAP_SHADERS | FGPU_CAP_ASYNC | FGPU_CAP_SCALED_PRESENT | FGPU_CAP_PACED_PRESENT |
                 FGPU_CAP_SCISSOR | FGPU_CAP_MIPMAPS | FGPU_CAP_TEXTURE_UNITS16 | FGPU_CAP_GL_STATE;
    if (g_hw) info.caps |= g_hw->caps;
    info.screen_width = graphics_get_width();
    info.screen_height = graphics_get_height();
    info.max_texture_units = FGPU_TEXTURE_UNITS;
    info.max_mip_levels = FGPU_MAX_MIP_LEVELS;
    info.max_varyings = FGPU_SHADER_MAX_VARYINGS;
    info.max_uniform_vec4 = FGPU_SHADER_MAX_UNIFORMS;
    info.max_storage_buffers = FGPU_MAX_STORAGE_BUFFERS;
    info.max_surface_size = FGPU_MAX_SURFACE_SIZE;
    info.max_buffer_bytes = FGPU_MAX_BUFFER_BYTES;
    if (!syscall_user_copy_out(out, &info, want)) return SYS_ERR_INVAL;
    return SYS_SUCCESS;
}

static uint64_t op_create_surface(syscall_gpu_request_t* r, uint64_t owner) {
    if (!r->width || !r->height || r->width > FGPU_MAX_SURFACE_SIZE ||
        r->height > FGPU_MAX_SURFACE_SIZE ||
        (r->format != FGPU_FORMAT_XRGB8888 && r->format != FGPU_FORMAT_DEPTH32F))
        return SYS_ERR_INVAL;
    bool scanout = (r->flags & FGPU_SURFACE_SCANOUT) != 0;
    gpu_adapter_t* a = gpu_primary_adapter();
    uint32_t pitch = r->width;
    bool color = r->format == FGPU_FORMAT_XRGB8888;
    // The 3D engine renders to pitches that are multiples of 128 bytes.
    if (color && hw_3d()) pitch = (r->width + 31u) & ~31u;
    if (scanout) {
        // Must match the screen so the display can show it directly.
        gpu_device_t* screen = getSystemGPU();
        if (!a || !a->flip || !screen || r->format != FGPU_FORMAT_XRGB8888 ||
            r->width != screen->width || r->height != screen->height) return SYS_ERR_INVAL;
        pitch = screen->pitch / 4;
    }
    fgpu_surface_t* s = (fgpu_surface_t*)alloc(sizeof(fgpu_surface_t));
    if (!s) return SYS_ERR_NOMEM;
    uint64_t bytes = (uint64_t)pitch * r->height * 4;
    // ABI 4: a mip chain after level 0. Such surfaces stay in system memory (the
    // hardware backends do not sample them).
    bool mips = r->version >= 4 && (r->flags & FGPU_SURFACE_MIPMAPS) != 0;
    uint32_t mip_count = 1;
    if (mips) {
        if (!color || scanout) return SYS_ERR_INVAL;
        uint64_t total;
        mip_count = fgpu_mip_layout(r->width, r->height, pitch, NULL, &total);
        bytes = total * 4;
    }
    // Depth buffers are read for every pixel by the CPU backend: keep them in system memory unless VRAM
    // reads are cheap, or the card draws (then the card's depth is copied in and out of the surface by
    // the copy engine, VRAM to VRAM, instead of through staging memory and the CPU). Scanout surfaces
    // must be in VRAM.
    bool cpu_reads = !scanout;
    bool allow_vram = !(r->flags & FGPU_SURFACE_SYSTEM_MEMORY) && !mips;
    uint64_t stencil_at = 0;
    if (!color && r->version >= 5 && (r->flags & FGPU_SURFACE_STENCIL)) {
        stencil_at = bytes;
        bytes += (uint64_t)r->width * r->height;
    }
    s->mem = place(bytes, cpu_reads, allow_vram || scanout, true, owner,
                   &s->in_vram, &s->vram_offset, &s->adapter);
    if (!s->mem) { free_mem(s); return SYS_ERR_NOMEM; }
    if (scanout && !s->in_vram) {
        unplace(s->mem, false, 0, NULL);
        free_mem(s);
        return SYS_ERR_NOMEM;
    }
    s->owner = owner;
    s->width = r->width;
    s->height = r->height;
    s->format = r->format;
    s->flags = r->version >= 5 ? r->flags : (r->flags & 7u);
    s->stencil_at = stencil_at;
    s->pitch = pitch;
    s->mip_count = mip_count;
    s->id = table_insert(OBJ_SURFACE, s, owner);
    if (!s->id) { surface_free(s); return SYS_ERR_NOMEM; }
    r->handle = s->id;
    return SYS_SUCCESS;
}

static uint64_t op_create_buffer(syscall_gpu_request_t* r, uint64_t owner) {
    if (!r->bytes || r->bytes > (r->version >= 5 ? FGPU_GL_MAX_BUFFER_BYTES : FGPU_MAX_BUFFER_BYTES))
        return SYS_ERR_INVAL;
    bool allow_vram = r->version < 5 || !(r->flags & FGPU_BUFFER_SYSTEM_MEMORY);
    fgpu_buffer_t* b = (fgpu_buffer_t*)alloc(sizeof(fgpu_buffer_t));
    if (!b) return SYS_ERR_NOMEM;
    b->mem = place(r->bytes, true, allow_vram, true, owner, &b->in_vram, &b->vram_offset, &b->adapter);
    if (!b->mem) { free_mem(b); return SYS_ERR_NOMEM; }
    b->owner = owner;
    b->size = r->bytes;
    b->id = table_insert(OBJ_BUFFER, b, owner);
    if (!b->id) { buffer_free(b); return SYS_ERR_NOMEM; }
    r->handle = b->id;
    return SYS_SUCCESS;
}

static uint64_t op_present_to(syscall_gpu_request_t* r, fgpu_surface_t* s, uint64_t owner,
                              uint32_t scale);

// ---- frame pacing (FGPU_PRESENT_PACED) ----
// Per program (its context): frame boundaries are pace_last_ns + n * interval
// on the monotonic clock. A present that arrives early sleeps to the next
// boundary (the scheduler sleeps in whole milliseconds, so the last stretch
// is a short spin with interrupts on). One that is late by less than a frame
// goes straight through and keeps the phase; later than that restarts the
// phase from now. It runs before the render lock is taken, so a paced
// program does not hold up anyone else's GPU calls.
#define FGPU_PACE_DEFAULT_NS 16666667ull

static uint64_t pace_wait(fgpu_ctx_t* c) {
    uint64_t iv = c->pace_interval_ns ? c->pace_interval_ns : FGPU_PACE_DEFAULT_NS;
    uint64_t now = clock_monotonic_ns();
    uint64_t target = c->pace_last_ns ? c->pace_last_ns + iv : now;
    if (now >= target + iv) target = now;
    for (;;) {
        now = clock_monotonic_ns();
        if (now >= target) break;
        uint64_t left = target - now;
        if (left >= 2000000ull) sleep(left / 1000000ull - 1);
        else __asm__ volatile("pause");
    }
    c->pace_last_ns = target;
    return clock_monotonic_ns();
}

static uint64_t op_set_pace(fgpu_ctx_t* c, syscall_gpu_request_t* r) {
    uint64_t ns = r->bytes ? r->bytes : FGPU_PACE_DEFAULT_NS;
    if (ns < FGPU_PACE_MIN_NS || ns > FGPU_PACE_MAX_NS) return SYS_ERR_INVAL;
    c->pace_interval_ns = ns;
    c->pace_last_ns = 0;
    return SYS_SUCCESS;
}

// `group` owns the surface; `owner` is the calling thread, which windows
// and the screen are checked against. `stamp`: the time a paced present
// was let through (pace_wait, already done by the caller).
static uint64_t op_present(syscall_gpu_request_t* r, uint64_t group, uint64_t owner, uint64_t stamp) {
    verify_frame_end();
    fgpu_surface_t* s = find_surface(r->handle, group);
    if (!s || s->format != FGPU_FORMAT_XRGB8888) return SYS_ERR_NOTFOUND;
    // Before ABI 3 only FLIP existed and other bits were ignored.
    if (r->version < 3) r->flags &= FGPU_PRESENT_FLIP;
    const uint32_t scale_bits = r->flags & (FGPU_PRESENT_SCALE2 | FGPU_PRESENT_SCALE3);
    if ((r->flags & ~FGPU_PRESENT_KNOWN) ||
        scale_bits == (FGPU_PRESENT_SCALE2 | FGPU_PRESENT_SCALE3) ||
        (scale_bits && (r->window_id || (r->flags & FGPU_PRESENT_FLIP))))
        return SYS_ERR_INVAL;
    const uint32_t scale = (r->flags & FGPU_PRESENT_SCALE3) ? 3u :
                           (r->flags & FGPU_PRESENT_SCALE2) ? 2u : 1u;
    const bool paced = (r->flags & FGPU_PRESENT_PACED) != 0;
    if (paced && r->out && !syscall_user_range_ok(r->out, sizeof(stamp), true))
        return SYS_ERR_INVAL;
    if (!r->window_id && (!graphics_has_screen_owner() || graphics_screen_owner_pid() != owner))
        return SYS_ERR_PERM;
    uint64_t res = op_present_to(r, s, owner, scale);
    if (res == SYS_SUCCESS && paced && r->out &&
        !syscall_user_copy_out(r->out, &stamp, sizeof(stamp)))
        return SYS_ERR_INVAL;
    return res;
}

static uint64_t op_present_to(syscall_gpu_request_t* r, fgpu_surface_t* s, uint64_t owner,
                              uint32_t scale) {

    if (r->window_id) {
        syscall_window_request_t w;
        memset(&w, 0, sizeof(w));
        w.size = sizeof(w);
        w.version = SYS_WINDOW_ABI_VERSION;
        w.op = SYS_WINDOW_GET_INFO;
        w.id = r->window_id;
        syscall_window_info_t info;
        w.info = &info;
        uint64_t res = window_manager_syscall(&w, owner, false);
        if (res != SYS_SUCCESS) return res;
        if (s->width < info.width || s->height < info.height) return SYS_ERR_INVAL;
        // Shared frames: render straight into the window's back buffer.
        window_present_target_t target;
        if (window_manager_present_target(r->window_id, owner, &target)) {
            if (s->width < target.width || s->height < target.height) {
                // The window grew since it was checked: abandon the target.
                window_manager_present_done(r->window_id, owner, &target, 0, 0, 0, 0);
                return SYS_ERR_INVAL;
            }
            if (surface_read_into(s, target.width, target.height, target.pixels, target.pitch_px * 4u))
                return window_manager_present_done(r->window_id, owner, &target,
                                                   0, 0, target.width, target.height);
            const uint32_t* src_px = (const uint32_t*)surface_cpu_view(s);
            for (uint32_t row = 0; row < target.height; row++)
                memcpy(target.pixels + (size_t)row * target.pitch_px,
                       src_px + (size_t)row * s->pitch,
                       (size_t)target.width * sizeof(uint32_t));
            return window_manager_present_done(r->window_id, owner, &target,
                                               0, 0, target.width, target.height);
        }
        memset(&w, 0, sizeof(w));
        w.size = sizeof(w);
        w.version = SYS_WINDOW_ABI_VERSION;
        w.op = SYS_WINDOW_PRESENT;
        w.id = r->window_id;
        w.pixels = (const uint32_t*)surface_cpu_view(s);
        w.pitch = s->pitch * 4;
        w.width = info.width;
        w.height = info.height;
        return window_manager_syscall(&w, owner, false);
    }

    // Screen (the owner check is in op_present).
    if ((r->flags & FGPU_PRESENT_FLIP) && (s->flags & FGPU_SURFACE_SCANOUT) &&
        s->in_vram && s->adapter && s->adapter->flip) {
        surface_sync(s, false);                 // scanned out from its memory
        if (!s->adapter->flip(s->adapter, s->vram_offset)) return SYS_ERR_INVAL;
        g_flipped_owner = owner;
        return SYS_SUCCESS;
    }
    if (g_flipped_owner == owner) release_flip_locked();
    // Straight from the surface into the framebuffer (scaled if asked), no
    // back buffer copy: see graphics_present_scaled().
    gfx_surface_t src = { (uint32_t*)surface_cpu_view(s), (size_t)s->pitch * s->height * 4,
                          s->width, s->height, s->pitch };
    return graphics_present_scaled(&src, scale, r->x, r->y) ? SYS_SUCCESS : SYS_ERR_INVAL;
}

static uint64_t op_create_program(syscall_gpu_request_t* r, uint64_t owner) {
    if (!r->data || r->bytes < sizeof(fgpu_shader_header_t) ||
        r->bytes > (r->version >= 5 ? FGPU_GL_MAX_PROGRAM_BYTES : FGPU_MAX_PROGRAM_BYTES) ||
        (r->bytes & 3) || !syscall_user_range_ok(r->data, (size_t)r->bytes, false))
        return SYS_ERR_INVAL;
    // Check the kernel's own copy, so the program cannot change afterwards.
    uint32_t* blob = (uint32_t*)alloc_unzeroed((size_t)r->bytes);
    if (!blob) return SYS_ERR_NOMEM;
    memcpy(blob, r->data, (size_t)r->bytes);
    fgpu_shader_program_t* sp = (fgpu_shader_program_t*)alloc(sizeof(fgpu_shader_program_t));
    if (!sp) { free_mem(blob); return SYS_ERR_NOMEM; }
    const char* why = "";
    if (!fgpu_program_check(blob, (uint32_t)r->bytes, &sp->program, &why)) {
        serial_write_str("fgpu: shader program rejected: ");
        serial_write_str(why);
        serial_write_str("\n");
        free_mem(blob);
        free_mem(sp);
        return SYS_ERR_INVAL;
    }
    fgpu_program_jit(&sp->program);         // OS-4: compile now (here we may allocate); falls back silently
    sp->owner = owner;
    sp->blob = blob;
    sp->blob_bytes = (uint32_t)r->bytes;
    sp->hw = hwprog_get(&sp->program, blob, sp->blob_bytes);
    sp->hw_tried = true;
    sp->id = table_insert(OBJ_PROGRAM, sp, owner);
    if (!sp->id) { program_free(sp); return SYS_ERR_NOMEM; }
    r->handle = sp->id;
    return SYS_SUCCESS;
}

static uint64_t op_write_surface(syscall_gpu_request_t* r, uint64_t owner) {
    fgpu_surface_t* s = find_surface(r->handle, owner);
    if (!s) return SYS_ERR_NOTFOUND;
    // ABI 4: `offset` is the mip level (0 = the surface itself).
    uint32_t level = 0;
    if (r->version >= 4) {
        if (r->offset >= s->mip_count) return SYS_ERR_INVAL;
        level = (uint32_t)r->offset;
    }
    uint32_t width = s->width, height = s->height, pitch = s->pitch;
    surface_sync(s, true);
    uint8_t* dst = (uint8_t*)s->mem;
    if (level) {
        uint32_t offsets[FGPU_MAX_MIP_LEVELS];
        fgpu_mip_layout(s->width, s->height, s->pitch, offsets, NULL);
        width = s->width >> level; if (!width) width = 1;
        height = s->height >> level; if (!height) height = 1;
        pitch = width;
        dst += (size_t)offsets[level] * 4;
    }
    uint64_t row = (uint64_t)width * 4;
    if (!r->data || r->pitch < row ||
        !syscall_user_range_ok(r->data, (size_t)r->pitch * (height - 1) + row, false))
        return SYS_ERR_INVAL;
    for (uint32_t y = 0; y < height; y++) {
        memcpy(dst + (size_t)y * pitch * 4,
               (const uint8_t*)r->data + (size_t)y * r->pitch, (size_t)row);
    }
    return SYS_SUCCESS;
}

// SYS_GPU_WRITE_RECT and SYS_GPU_READ_RECT.
static uint64_t op_rect(syscall_gpu_request_t* r, uint64_t owner, bool write) {
    fgpu_surface_t* s = find_surface(r->handle, owner);
    if (!s) return SYS_ERR_NOTFOUND;
    plane_t p;
    if (r->version < 5 || (r->format && r->format != FGPU_FORMAT_STENCIL8) || r->offset >= s->mip_count ||
        !surface_plane(s, (uint32_t)r->offset, r->format == FGPU_FORMAT_STENCIL8, &p) ||
        !rect_inside(&p, r->x, r->y, r->width, r->height)) return SYS_ERR_INVAL;
    size_t row = (size_t)r->width * p.bpp;
    const void* user = write ? r->data : r->out;
    if (!user || r->pitch < row ||
        !syscall_user_range_ok(user, (size_t)r->pitch * (r->height - 1) + row, !write)) return SYS_ERR_INVAL;
    surface_sync(s, write);
    for (uint32_t i = 0; i < r->height; i++) {
        uint8_t* m = p.mem + ((size_t)r->y + i) * p.pitch + (size_t)r->x * p.bpp;
        if (write) memcpy(m, (const uint8_t*)r->data + (size_t)i * r->pitch, row);
        else memcpy((uint8_t*)r->out + (size_t)i * r->pitch, m, row);
    }
    return SYS_SUCCESS;
}

static uint64_t fgpu_syscall_checked(syscall_gpu_request_t* r);

// The request is copied into the kernel first: sizes and pointers are
// validated and then used from the copy (the work below runs with
// interrupts on, so a second thread of the program could otherwise change
// `bytes` between a check and the memcpy). Only `handle` is written back.
// Nothing here keeps a program pointer past the call: data is copied (or
// copied out) before it returns, and the parallel workers only touch
// kernel memory.
uint64_t fgpu_syscall(syscall_gpu_request_t* user) {
    syscall_gpu_request_t req;
    if (!user || !syscall_user_range_ok(user, sizeof(req), true)) return SYS_ERR_INVAL;
    memcpy(&req, user, sizeof(req));
    uint32_t handle = req.handle;
    uint64_t result = fgpu_syscall_checked(&req);
    if (req.handle != handle) user->handle = req.handle;
    return result;
}

// Runs one command buffer (kernel copy) for `owner`: needs its context
// lock and the render lock. Returns the result; *triangles gets the count.
static uint64_t run_commands(uint64_t owner, const uint32_t* cmd, uint32_t words, uint32_t* triangles) {
    *triangles = 0;
    exec_state_t* st = (exec_state_t*)alloc(sizeof(exec_state_t));
    if (!st) return SYS_ERR_NOMEM;
    memset(st, 0, sizeof(*st));
    st->owner = owner;
    st->pipe.program = FGPU_PROGRAM_COLOR;
    st->pipe.constants = (const float (*)[4])st->constants;
    // Scissor off; the rectangle covers any target (ABI 4).
    st->pipe.sc_w = st->pipe.sc_h = 0x7FFFFFFF;
    fgpu_raster_state_t* rs = &st->pipe.rs;             // ABI 5: what OpenGL starts with
    rs->blend_rgb = rs->blend_alpha = FGPU_BLEND_FUNC(FGPU_BLEND_ONE, FGPU_BLEND_ZERO, FGPU_BLEND_ADD);
    rs->color_mask = 15;
    rs->depth_func = FGPU_COMPARE_LESS;
    rs->depth_far = 1.0f;
    rs->alpha_func = FGPU_COMPARE_ALWAYS;
    rs->line_width = rs->point_size = 1.0f;
    for (int i = 0; i < 2; i++) {
        rs->stencil[i].func = FGPU_COMPARE_ALWAYS;
        rs->stencil[i].read_mask = rs->stencil[i].write_mask = 255;
    }
    fgpu_layout_default(&st->layout);
    if (!g_pass) g_pass = fgpu_pass_create();     // NULL: draws run immediately
    uint64_t result = execute(st, cmd, words);
    st->triangles += pass_flush();      // also when the buffer failed half way
    if (g_hw && g_hw->kick && g_hw_pending) g_hw->kick();     // the card starts on it now
    *triangles = st->triangles;
    free_mem(st);
    return result;
}

/* ------------------------------------------------- async submit worker */

#define FGPU_MAX_QUEUED_PER_CTX 4u

static bool worker_should_sleep(void* unused) {
    (void)unused;
    return !g_job_head && !g_gc_pending;
}

static bool no_job(void* unused) {
    (void)unused;
    return !g_job_head;
}

static fgpu_job_t* job_pop(void) {
    uint64_t f = spinlock_acquire(&g_job_lock);
    fgpu_job_t* j = g_job_head;
    if (j) {
        g_job_head = j->next;
        if (!g_job_head) g_job_tail = NULL;
    }
    spinlock_release(&g_job_lock, f);
    return j;
}

// A kernel process: preemptible like any other, so long command buffers
// do not hold up the program that queued them or anyone else.
static void fgpu_worker(void) {
    __asm__ volatile("sti");
    for (;;) {
        ctx_gc();
        fgpu_job_t* j = job_pop();
        if (!j) {
            // Something could not be freed yet (another thread draws): tried again soon, not in a loop.
            if (g_gc_pending) waitq_wait(&g_job_head, 0, no_job, NULL, time_get_uptime_ms() + 5);
            else waitq_wait(&g_job_head, 0, worker_should_sleep, NULL, 0);
            continue;
        }
        fgpu_ctx_t* c = j->ctx;
        mutex_lock(&c->lock);
        if (!c->dead) {
            uint32_t tris = 0;
            mutex_lock(&g_render);
            uint64_t res = run_commands(c->owner, j->cmd, j->words, &tris);
            mutex_unlock(&g_render);
            __atomic_fetch_add(&c->async_triangles, tris, __ATOMIC_SEQ_CST);
            if (res != SYS_SUCCESS) c->async_failed = true;
        }
        __atomic_store_n(&c->fence_done, j->fence, __ATOMIC_SEQ_CST);
        mutex_unlock(&c->lock);
        free_mem(j->cmd);
        free_mem(j);
        // The context may be freed (ctx_gc) as soon as this reaches 0.
        __atomic_fetch_sub(&c->jobs, 1, __ATOMIC_SEQ_CST);
        waitq_wake(c, 1, 0xFFFFFFFFu);
    }
}

static bool start_worker(void) {
    if (__atomic_load_n(&g_worker_started, __ATOMIC_ACQUIRE) == 2) return true;
    uint32_t expect = 0;
    if (__atomic_compare_exchange_n(&g_worker_started, &expect, 1, false,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        if (!proc_create("fgpu-worker", fgpu_worker)) {
            __atomic_store_n(&g_worker_started, 0, __ATOMIC_RELEASE);
            return false;
        }
        __atomic_store_n(&g_worker_started, 2, __ATOMIC_RELEASE);
        return true;
    }
    // Another thread is starting it.
    while (__atomic_load_n(&g_worker_started, __ATOMIC_ACQUIRE) == 1) __asm__ volatile("pause");
    return __atomic_load_n(&g_worker_started, __ATOMIC_ACQUIRE) == 2;
}

typedef struct {
    fgpu_ctx_t* ctx;
    uint32_t fence;
    uint32_t backlog;           // wait until at most this many are queued (fence = 0)
} fence_wait_t;

static bool fence_pending(const fence_wait_t* w) {
    if (w->ctx->dead) return false;
    if (!w->fence) return __atomic_load_n(&w->ctx->jobs, __ATOMIC_SEQ_CST) > w->backlog;
    return (int32_t)(__atomic_load_n(&w->ctx->fence_done, __ATOMIC_SEQ_CST) - w->fence) < 0;
}

static bool fence_should_sleep(void* p) { return fence_pending((const fence_wait_t*)p); }

// Waits until `fence` has run (fence 0: until no more than `backlog`
// command buffers are queued). timeout_ns: 0 = just check, ~0 = forever.
static uint64_t fence_wait(fgpu_ctx_t* c, uint32_t fence, uint32_t backlog, uint64_t timeout_ns) {
    fence_wait_t w = { c, fence, backlog };
    uint64_t start = clock_monotonic_ns();
    for (;;) {
        if (!fence_pending(&w)) return SYS_SUCCESS;
        uint64_t now = clock_monotonic_ns();
        if (timeout_ns != ~0ull && now - start >= timeout_ns) return SYS_ERR_TIMEDOUT;
        uint64_t deadline = time_get_uptime_ms() + 10;
        if (timeout_ns != ~0ull) {
            uint64_t left_ms = (timeout_ns - (now - start)) / 1000000ull + 1;
            if (left_ms < 10) deadline = time_get_uptime_ms() + left_ms;
        }
        waitq_wait(c, 1, fence_should_sleep, &w, deadline);
    }
}

// Waits until every command buffer the program queued has run, so that
// what it does next sees their results.
static void ctx_drain(fgpu_ctx_t* c) {
    if (__atomic_load_n(&c->jobs, __ATOMIC_SEQ_CST)) fence_wait(c, 0, 0, ~0ull);
}

static uint64_t op_submit_async(fgpu_ctx_t* c, syscall_gpu_request_t* r, uint32_t* cmd) {
    if (!start_worker()) return SYS_ERR_NOMEM;
    // Back-pressure: a program that queues faster than the GPU draws waits.
    if (__atomic_load_n(&c->jobs, __ATOMIC_SEQ_CST) >= FGPU_MAX_QUEUED_PER_CTX)
        fence_wait(c, 0, FGPU_MAX_QUEUED_PER_CTX - 1, ~0ull);
    fgpu_job_t* j = (fgpu_job_t*)alloc(sizeof(fgpu_job_t));
    if (!j) return SYS_ERR_NOMEM;
    j->ctx = c;
    j->cmd = cmd;
    j->words = (uint32_t)(r->bytes / 4);
    __atomic_fetch_add(&c->jobs, 1, __ATOMIC_SEQ_CST);
    uint64_t f = spinlock_acquire(&g_job_lock);
    // Fences are handed out in queue order (under the queue lock), so the
    // worker completes them in increasing order.
    uint32_t fence = c->fence_submitted + 1;
    if (!fence) fence = 1;      // 0 means "all"
    c->fence_submitted = fence;
    j->fence = fence;
    j->next = NULL;
    if (g_job_tail) g_job_tail->next = j;
    else g_job_head = j;
    g_job_tail = j;
    spinlock_release(&g_job_lock, f);
    wake_worker();
    r->handle = fence;
    return SYS_SUCCESS;
}

static uint64_t op_wait(fgpu_ctx_t* c, syscall_gpu_request_t* r) {
    uint32_t fence = r->handle;
    uint64_t timeout = r->bytes;
    uint64_t res = fence ? fence_wait(c, fence, 0, timeout) : fence_wait(c, 0, 0, timeout);
    if (res != SYS_SUCCESS) return res;
    r->handle = __atomic_exchange_n(&c->async_triangles, 0, __ATOMIC_SEQ_CST);
    if (c->async_failed) {
        c->async_failed = false;
        return SYS_ERR_INVAL;
    }
    return SYS_SUCCESS;
}

static uint64_t fgpu_syscall_checked(syscall_gpu_request_t* r) {
    if (r->size != sizeof(*r) ||
        r->version < SYS_GPU_ABI_VERSION_MIN || r->version > SYS_GPU_ABI_VERSION)
        return SYS_ERR_INVAL;
    if (r->op == SYS_GPU_INFO) return op_info(r);
    uint64_t owner = proc_window_pid();         // whose windows and screen it may use
    uint64_t group = caller_group();

    // Rendering can take a while: let the timer and other processes run.
    // The syscall stub saved this process's SSE state.
    __asm__ volatile("sti");
    ctx_gc();
    uint64_t result = SYS_ERR_INVAL;
    // SUBMIT copies the command buffer before taking any lock.
    uint32_t* cmd = NULL;
    if (r->op == SYS_GPU_SUBMIT) {
        if (!r->data || r->bytes < 4 || r->bytes > FGPU_MAX_COMMAND_BYTES || (r->bytes & 3) ||
            !syscall_user_range_ok(r->data, (size_t)r->bytes, false)) goto out;
        cmd = (uint32_t*)alloc_unzeroed((size_t)r->bytes);
        if (!cmd) { result = SYS_ERR_NOMEM; goto out; }
        memcpy(cmd, r->data, (size_t)r->bytes);
    }
    fgpu_ctx_t* c = ctx_find(group, true);
    if (!c) { result = SYS_ERR_NOMEM; goto out; }
    // The worker frees what a program that ends leaves behind while the card is busy.
    if (g_hw) start_worker();

    if (r->op == SYS_GPU_WAIT) { result = op_wait(c, r); goto out; }
    bool async = r->op == SYS_GPU_SUBMIT && r->version >= 3 && (r->flags & FGPU_SUBMIT_ASYNC);
    if (async) {
        result = op_submit_async(c, r, cmd);
        if (result == SYS_SUCCESS) cmd = NULL;      // the worker frees it
        goto out;
    }
    // Everything else sees the results of the program's queued submits.
    uint64_t perf_t0 = clock_monotonic_ns();
    uint32_t perf_op = r->op < PERF_OPS ? r->op : 0;
    ctx_drain(c);
    mutex_lock(&c->lock);
    uint64_t stamp = 0;
    if (r->op == SYS_GPU_PRESENT && r->version >= 3 &&
        (r->flags & FGPU_PRESENT_PACED) && !(r->flags & ~FGPU_PRESENT_KNOWN))
        stamp = pace_wait(c);
    bool render = r->op == SYS_GPU_SUBMIT || r->op == SYS_GPU_PRESENT ||
                  r->op == SYS_GPU_RELEASE_DISPLAY || memops_need_render();
    if (render) {
        mutex_lock(&g_render);
        // Everything but SUBMIT has the CPU read or write GPU memory (or
        // free it). Nothing is pending between calls (SUBMIT flushes at its
        // end); this keeps that true if a later change defers work.
        // A backend that tracks its memory (mem_busy, cpu_access) waits only where needed: new objects
        // need nothing, a buffer upload waits if the card may read that buffer, and surfaces are synced
        // one by one where the CPU touches them (surface_sync).
        if (r->op != SYS_GPU_SUBMIT) {
            fgpu_flush_pending();
            bool lazy = g_hw && g_hw->wait_idle && g_hw->cpu_access && g_hw->mem_busy;
            bool skip = lazy && (r->op == SYS_GPU_CREATE_SURFACE || r->op == SYS_GPU_CREATE_BUFFER ||
                                 r->op == SYS_GPU_CREATE_PROGRAM || r->op == SYS_GPU_UPLOAD_BUFFER ||
                                 r->op == SYS_GPU_READBACK || r->op == SYS_GPU_PRESENT ||
                                 r->op == SYS_GPU_WRITE_SURFACE || r->op == SYS_GPU_WRITE_RECT ||
                                 r->op == SYS_GPU_READ_RECT);
            if (!skip) hw_idle();
        }
    }
    g_perf.drain_ns[perf_op] += clock_monotonic_ns() - perf_t0;
    if (r->op == SYS_GPU_UPLOAD_BUFFER) g_perf.upload_bytes += r->bytes;
    switch (r->op) {
        case SYS_GPU_CREATE_SURFACE:
            if (c->counts[OBJ_SURFACE] >= k_quota[OBJ_SURFACE]) { result = SYS_ERR_NOMEM; break; }
            result = op_create_surface(r, group);
            if (result == SYS_SUCCESS) c->counts[OBJ_SURFACE]++;
            break;
        case SYS_GPU_DESTROY_SURFACE: {
            fgpu_surface_t* s = find_surface(r->handle, group);
            if (!s) { result = SYS_ERR_NOTFOUND; break; }
            if (g_flipped_owner == owner) {
                if (!render) mutex_lock(&g_render);
                release_flip_locked();
                if (!render) mutex_unlock(&g_render);
            }
            table_remove(OBJ_SURFACE, s->id);
            surface_free(s);
            c->counts[OBJ_SURFACE]--;
            result = SYS_SUCCESS;
            break;
        }
        case SYS_GPU_CREATE_BUFFER:
            if (c->counts[OBJ_BUFFER] >= k_quota[OBJ_BUFFER]) { result = SYS_ERR_NOMEM; break; }
            result = op_create_buffer(r, group);
            if (result == SYS_SUCCESS) c->counts[OBJ_BUFFER]++;
            break;
        case SYS_GPU_UPLOAD_BUFFER: {
            fgpu_buffer_t* b = find_buffer(r->handle, group);
            if (!b) { result = SYS_ERR_NOTFOUND; break; }
            if (!r->data || r->offset > b->size || r->bytes > b->size - r->offset ||
                !syscall_user_range_ok(r->data, (size_t)r->bytes, false)) break;
            if (g_hw && g_hw->mem_busy && g_hw_pending) {
                fgpu_mem_t m = buffer_mem(b);
                if (g_hw->mem_busy(&m)) hw_idle();      // queued draws read it: they finish first
            }
            memcpy((uint8_t*)b->mem + r->offset, r->data, (size_t)r->bytes);
            result = SYS_SUCCESS;
            break;
        }
        case SYS_GPU_DESTROY_BUFFER: {
            fgpu_buffer_t* b = find_buffer(r->handle, group);
            if (!b) { result = SYS_ERR_NOTFOUND; break; }
            table_remove(OBJ_BUFFER, b->id);
            buffer_free(b);
            c->counts[OBJ_BUFFER]--;
            result = SYS_SUCCESS;
            break;
        }
        case SYS_GPU_SUBMIT: {
            uint32_t tris = 0;
            result = run_commands(group, cmd, (uint32_t)(r->bytes / 4), &tris);
            r->handle = tris;
            break;
        }
        case SYS_GPU_READBACK: {
            verify_frame_end();
            fgpu_surface_t* s = find_surface(r->handle, group);
            if (!s) { result = SYS_ERR_NOTFOUND; break; }
            uint64_t row = (uint64_t)s->width * 4;
            if (!r->out || r->pitch < row ||
                !syscall_user_range_ok(r->out, (size_t)r->pitch * (s->height - 1) + row, true)) break;
            if (surface_read_into(s, s->width, s->height, r->out, r->pitch)) { result = SYS_SUCCESS; break; }
            const uint8_t* view = (const uint8_t*)surface_cpu_view(s);
            for (uint32_t y = 0; y < s->height; y++) {
                memcpy((uint8_t*)r->out + (size_t)y * r->pitch,
                       view + (size_t)y * s->pitch * 4, (size_t)row);
            }
            result = SYS_SUCCESS;
            break;
        }
        case SYS_GPU_PRESENT:
            result = op_present(r, group, owner, stamp);
            break;
        case SYS_GPU_SET_PACE:
            result = op_set_pace(c, r);
            break;
        case SYS_GPU_RELEASE_DISPLAY:
            if (g_flipped_owner == owner) release_flip_locked();
            result = SYS_SUCCESS;
            break;
        case SYS_GPU_CREATE_PROGRAM:
            if (c->counts[OBJ_PROGRAM] >= k_quota[OBJ_PROGRAM]) { result = SYS_ERR_NOMEM; break; }
            result = op_create_program(r, group);
            if (result == SYS_SUCCESS) c->counts[OBJ_PROGRAM]++;
            break;
        case SYS_GPU_DESTROY_PROGRAM: {
            fgpu_shader_program_t* sp = find_program(r->handle, group);
            if (!sp) { result = SYS_ERR_NOTFOUND; break; }
            table_remove(OBJ_PROGRAM, sp->id);
            program_free(sp);
            c->counts[OBJ_PROGRAM]--;
            result = SYS_SUCCESS;
            break;
        }
        case SYS_GPU_WRITE_SURFACE:
            result = op_write_surface(r, group);
            break;
        case SYS_GPU_WRITE_RECT:
        case SYS_GPU_READ_RECT:
            result = op_rect(r, group, r->op == SYS_GPU_WRITE_RECT);
            break;
        default:
            break;
    }
    g_perf.op_ns[perf_op] += clock_monotonic_ns() - perf_t0;
    g_perf.op_count[perf_op]++;
    if (render) mutex_unlock(&g_render);
    mutex_unlock(&c->lock);
out:
    if (cmd) free_mem(cmd);
    __asm__ volatile("cli");
    return result;
}

// SYS_TASK_GPU: the adapter, its VRAM and how busy its engines were (totals since boot).
void fgpu_gpu_stats(syscall_gpu_stats_t* out) {
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    out->now_ns = clock_monotonic_ns();
    out->cpu_render_ns = g_cpu_render_ns;
    gpu_adapter_t* a = gpu_primary_adapter();
    if (a) {
        strncpy(out->name, a->name, sizeof(out->name) - 1);
        out->vram_total = a->vram_size;
        out->vram_used = gpu_vram_used(a);
    }
    const fgpu_backend_t* hw = g_hw;
    strncpy(out->renderer, hw ? hw->name : "CPU", sizeof(out->renderer) - 1);
    if (hw && (hw->caps & FGPU_CAP_HW_3D)) out->flags |= SYS_GPU_STATS_HW_3D;
    if (hw && hw->engine_stats) {
        hw->engine_stats(out->engine_busy_ns, out->engine_jobs);
        out->flags |= SYS_GPU_STATS_ENGINES;
    }
}
