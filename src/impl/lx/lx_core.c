// src/impl/lx/lx_core.c - starting Linux programs, their threads and the
// system call table (see lx.h)
#include "lx_int.h"
#include "x86_64/gdt.h"
#include "x86_64/loader/elfloader.h"
#include "x86_64/cpu_simd.h"
#include "x86_64/pmm.h"
#include "x86_64/random.h"

#define PAGE UVM_PAGE_SIZE

bool lx_boot_trace;

/* ====================================================== entering and leaving */

extern void lx_syscall_stub(void);
extern void lx_enter_program(const uint64_t frame[20]) __attribute__((__noreturn__));
void isr_generic_handler(uint64_t vector, uint64_t error_code, uint64_t* iret,
                         syscall_regs_t* regs, void* simd);

static inline void wrmsr(uint32_t msr, uint64_t v) {
    __asm__ volatile("wrmsr" :: "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)) : "memory");
}
static inline uint64_t rdmsr(uint32_t msr) {
    uint32_t a, d;
    __asm__ volatile("rdmsr" : "=a"(a), "=d"(d) : "c"(msr));
    return ((uint64_t)d << 32) | a;
}

void lx_cpu_init(uint32_t cpu_id) {
    wrmsr(0xC0000081, 0x08ull << 32);                               // STAR: kernel CS 0x08, SS 0x10
    wrmsr(0xC0000082, (uint64_t)(uintptr_t)lx_syscall_stub);        // LSTAR
    wrmsr(0xC0000084, 0x47700);                                     // SFMASK: TF IF DF IOPL NT AC off
    wrmsr(0xC0000102, (uint64_t)(uintptr_t)gdt_get_tss(cpu_id));    // KERNEL_GS_BASE
    wrmsr(0xC0000080, rdmsr(0xC0000080) | 1);                       // EFER.SCE
}

void lx_enter(process_t* self) {
    lx_thread_t* t = (lx_thread_t*)self->lxt;
    uint64_t frame[20];
    memcpy(frame, t->start, sizeof(frame));
    __asm__ volatile("cli; mov %0, %%cr3" :: "r"(self->pml4) : "memory");
    lx_enter_program(frame);
}

/* =================================================================== waiting */

typedef struct { waitq_should_sleep_fn fn; void* ctx; lx_thread_t* t; } wait_ctx_t;

static bool wait_should_sleep(void* ctx) {
    wait_ctx_t* w = (wait_ctx_t*)ctx;
    return !w->t->prog->exiting && !lx_has_signal(w->t) && w->fn(w->ctx);
}

int lx_wait(const void* space, uint64_t key, waitq_should_sleep_fn fn, void* ctx, uint64_t deadline_ns) {
    lx_thread_t* t = lx_self();
    wait_ctx_t w = { fn, ctx, t };
    // Before the look at the signals (under the queue's lock): who sends one
    // does it the other way round (lx_wake_thread).
    __atomic_store_n(&t->wait_space, space, __ATOMIC_SEQ_CST);
    __atomic_store_n(&t->wait_key, key, __ATOMIC_SEQ_CST);
    for (;;) {
        uint64_t until = 0;
        if (deadline_ns) {
            uint64_t now = clock_monotonic_ns();
            if (now >= deadline_ns)
                return t->prog->exiting || lx_has_signal(t) ? -LX_EINTR : -LX_ETIMEDOUT;
            until = time_get_uptime_ms() + (deadline_ns - now + 999999) / 1000000;
        }
        switch (waitq_wait(space, key, wait_should_sleep, &w, until)) {
        case WAITQ_WOKEN: return 0;
        case WAITQ_TIMEOUT:
            if (current_process->state == PROCESS_ZOMBIE) return -LX_EINTR;     // killed
            break;                          // the two clocks may differ a little: look again
        default:
            return t->prog->exiting || lx_has_signal(t) ? -LX_EINTR : 0;
        }
    }
}

static volatile uint32_t g_poll_seq;
uint32_t lx_poll_seen(void) { return __atomic_load_n(&g_poll_seq, __ATOMIC_SEQ_CST); }
void lx_poll_wake(void) {
    __atomic_add_fetch(&g_poll_seq, 1, __ATOMIC_SEQ_CST);
    waitq_wake((const void*)&g_poll_seq, 0, UINT32_MAX);
}
static bool poll_unchanged(void* ctx) { return lx_poll_seen() == *(uint32_t*)ctx; }
int lx_poll_sleep(uint32_t seen, uint64_t deadline_ns) {
    return lx_wait((const void*)&g_poll_seq, 0, poll_unchanged, &seen, deadline_ns);
}

bool lx_get_time(uint64_t user, uint64_t* ns) {
    int64_t t[2];
    if (!lx_get(t, user, 16) || t[0] < 0 || t[1] < 0 || t[1] >= 1000000000) return false;
    uint64_t s = (uint64_t)t[0] > 9000000000ull ? 9000000000ull : (uint64_t)t[0];
    *ns = s * 1000000000ull + (uint64_t)t[1];
    return true;
}

static bool put_time(uint64_t user, uint64_t ns) {
    uint64_t t[2] = { ns / 1000000000ull, ns % 1000000000ull };
    return lx_put(user, t, 16);
}

static bool always(void* ctx) { (void)ctx; return true; }

// Sleeps to a moment of the monotonic clock. 0 or -EINTR.
static int sleep_until(uint64_t deadline) {
    lx_thread_t* t = lx_self();
    for (;;) {
        int r = lx_wait(t, 2, always, NULL, deadline ? deadline : 1);
        if (r == -LX_ETIMEDOUT) return 0;
        if (r == -LX_EINTR) return r;
    }
}

/* ===================================================================== futex */

typedef struct { uint64_t addr; uint32_t expected; bool bad; } futex_ctx_t;

static bool futex_unchanged(void* ctx) {
    futex_ctx_t* f = (futex_ctx_t*)ctx;
    uint32_t v;
    if (!uvm_user_load32(current_process, f->addr, &v)) { f->bad = true; return false; }
    return v == f->expected;
}

static int64_t sys_futex(uint64_t addr, int op, uint32_t val, uint64_t arg4, uint64_t addr2, uint32_t val3) {
    const void* space = proc_mem_owner(current_process);
    if (addr & 3) return -LX_EINVAL;
    switch (op & 127) {
    case 0: case 9: {                                       // WAIT, WAIT_BITSET
        futex_ctx_t c = { addr, val, false };
        uint64_t deadline = 0, ns;
        if (arg4) {
            if (!lx_get_time(arg4, &ns)) return -LX_EINVAL;
            uint64_t now = clock_monotonic_ns();
            if ((op & 127) == 0) deadline = now + ns;
            else if (op & 256) {                            // on the wall clock
                uint64_t wall = clock_realtime_ns();
                deadline = ns > wall ? now + (ns - wall) : 1;
            } else deadline = ns ? ns : 1;
        }
        // Whether it may sleep at all is decided with the queue locked; the
        // answer is a look of our own, as "changed" and "signal" differ.
        if (!futex_unchanged(&c)) return c.bad ? -LX_EFAULT : -LX_EAGAIN;
        int r = lx_wait(space, addr, futex_unchanged, &c, deadline);
        if (c.bad) return -LX_EFAULT;
        if (r == -LX_EINTR) return deadline ? -LX_EINTR : -LX_ERESTART;
        return r;                                           // 0 also when the word has changed
    }
    case 1: case 10: {                                      // WAKE, WAKE_BITSET
        if ((op & 127) == 10 && !val3) return -LX_EINVAL;
        // Waiters do not say which bits they wait for: with other than all
        // of them, everyone gets to look.
        uint32_t max = (op & 127) == 10 && val3 != UINT32_MAX ? UINT32_MAX : val;
        return waitq_wake(space, addr, (int32_t)max < 0 ? UINT32_MAX : max);
    }
    case 3: case 4: {                                       // REQUEUE, CMP_REQUEUE
        uint32_t v;
        (void)addr2;
        if ((op & 127) == 4) {
            if (!uvm_user_load32(current_process, addr, &v)) return -LX_EFAULT;
            if (v != val3) return -LX_EAGAIN;
        }
        return waitq_wake(space, addr, UINT32_MAX);         // they wait on the other word by themselves
    }
    default: return -LX_ENOSYS;
    }
}

/* =================================================================== threads */

#define CLONE_VM 0x100u
#define CLONE_SIGHAND 0x800u
#define CLONE_THREAD 0x10000u
#define CLONE_SETTLS 0x80000u
#define CLONE_PARENT_SETTID 0x100000u
#define CLONE_CHILD_CLEARTID 0x200000u
#define CLONE_CHILD_SETTID 0x1000000u

void lx_thread_born(process_t* owner, process_t* thread, void* lxt) {
    lx_thread_t* t = (lx_thread_t*)lxt;
    uint32_t tid = (uint32_t)thread->pid;
    t->proc = thread;
    thread->lxt = lxt;
    if (t->parent_tid) uvm_user_write(owner, t->parent_tid, &tid, 4);
    if (t->child_tid) uvm_user_write(owner, t->child_tid, &tid, 4);
}

static int64_t sys_clone(uint64_t flags, uint64_t sp, uint64_t ptid, uint64_t ctid, uint64_t tls,
                         const syscall_regs_t* r, const uint64_t* iret) {
    const uint64_t need = CLONE_VM | CLONE_SIGHAND | CLONE_THREAD;
    if ((flags & need) != need) return -LX_ENOSYS;          // fork: not yet
    if (!sp || sp >= 0x0000800000000000ull) return -LX_EINVAL;
    if ((flags & CLONE_SETTLS) && tls >= 0x0000800000000000ull) return -LX_EPERM;
    lx_thread_t* me = lx_self();
    lx_proc_t* prog = me->prog;
    lx_thread_t* t = (lx_thread_t*)alloc(sizeof(*t));
    if (!t) return -LX_EAGAIN;
    t->prog = prog;
    t->mask = me->mask;
    t->restart_nr = -1;
    memcpy(t->name, me->name, sizeof(t->name));
    memcpy(t->start, r, sizeof(*r));
    memcpy(t->start + 15, iret, 5 * sizeof(uint64_t));
    t->start[0] = 0;                                        // rax: 0 in the new thread
    t->start[18] = sp;
    t->parent_tid = flags & CLONE_PARENT_SETTID ? ptid : 0;
    t->child_tid = flags & CLONE_CHILD_SETTID ? ctid : 0;
    __atomic_add_fetch(&prog->live, 1, __ATOMIC_SEQ_CST);
    uint64_t tid = proc_create_lx_thread(prog->owner, flags & CLONE_SETTLS ? tls : current_process->fs_base,
                                         flags & CLONE_CHILD_CLEARTID ? ctid : 0, t);
    if (!tid) {
        // Freed with the process entry when there was one.
        __atomic_sub_fetch(&prog->live, 1, __ATOMIC_SEQ_CST);
        return -LX_EAGAIN;
    }
    return (int64_t)tid;
}

static int64_t sys_clone3(uint64_t args, uint64_t size, const syscall_regs_t* r, const uint64_t* iret) {
    uint64_t a[11];     // flags pidfd child_tid parent_tid exit_signal stack stack_size tls set_tid set_tid_size cgroup
    memset(a, 0, sizeof(a));
    if (size < 64) return -LX_EINVAL;
    if (!lx_get(a, args, size < sizeof(a) ? size : sizeof(a))) return -LX_EFAULT;
    if (a[8] || a[9]) return -LX_EINVAL;
    return sys_clone(a[0], a[5] ? a[5] + a[6] : 0, a[3], a[2], a[7], r, iret);
}

/* ======================================================== starting a program */

bool lx_is_linux_program(const void* header, const void* segments,
                         uint32_t (*read)(void* ctx, uint64_t off, void* buf, uint32_t len), void* ctx) {
    const Elf64_Ehdr* eh = (const Elf64_Ehdr*)header;
    const Elf64_Phdr* ph = (const Elf64_Phdr*)segments;
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == 3) return true;                 // PT_INTERP: needs Linux's loader
        if (ph[i].p_type != 4 || ph[i].p_filesz > 4096) continue;
        uint32_t note[32];                                  // PT_NOTE: "GNU", type 1, system 0 = Linux
        uint32_t n = ph[i].p_filesz < sizeof(note) ? (uint32_t)ph[i].p_filesz : sizeof(note);
        memset(note, 0, sizeof(note));
        if (read(ctx, ph[i].p_offset, note, n) != n) continue;
        for (uint32_t at = 0; at + 5 <= n / 4;) {
            if (note[at] == 4 && note[at + 2] == 1 && note[at + 3] == 0x00554E47) return note[at + 4] == 0;
            uint64_t next = at + 3 + ((uint64_t)note[at] + 3) / 4 + ((uint64_t)note[at + 1] + 3) / 4;
            if (next > n / 4) break;
            at = (uint32_t)next;
        }
    }
    return false;
}

typedef struct { uint64_t base, entry, phdr, end; uint16_t phnum; char interp[256]; } image_t;

// Maps an ELF file: at `want`, or anywhere.
static bool map_image(process_t* proc, lx_node_t* n, uint64_t want, image_t* out) {
    Elf64_Ehdr eh;
    memset(out, 0, sizeof(*out));
    if (lx_node_read(n, 0, &eh, sizeof(eh)) != sizeof(eh) || memcmp(eh.e_ident, "\x7f" "ELF\2\1", 6) != 0 ||
        eh.e_machine != 62 || eh.e_phentsize != sizeof(Elf64_Phdr) || !eh.e_phnum || eh.e_phnum > 64) {
        serial_write_str("linux: not an x86-64 program\n");
        return false;
    }
    if (eh.e_type != ET_DYN) {
        serial_write_str("linux: linked for a fixed address (not PIE), which the kernel uses itself\n");
        return false;
    }
    Elf64_Phdr* ph = (Elf64_Phdr*)alloc_unzeroed(eh.e_phnum * sizeof(*ph));
    if (!ph) return false;
    bool ok = lx_node_read(n, eh.e_phoff, ph, eh.e_phnum * sizeof(*ph)) == eh.e_phnum * sizeof(*ph);
    uint64_t end = 0;
    for (int i = 0; ok && i < eh.e_phnum; i++) {
        if (ph[i].p_type == 3) {
            uint32_t len = ph[i].p_filesz < sizeof(out->interp) - 1 ? (uint32_t)ph[i].p_filesz : sizeof(out->interp) - 1;
            lx_node_read(n, ph[i].p_offset, out->interp, len);
        }
        if (ph[i].p_type != PT_LOAD) continue;
        if (ph[i].p_filesz > ph[i].p_memsz || ph[i].p_memsz > (1ull << 32) || ph[i].p_vaddr > (1ull << 32) ||
            ((ph[i].p_vaddr ^ ph[i].p_offset) & (PAGE - 1))) { ok = false; break; }
        if (ph[i].p_vaddr + ph[i].p_memsz > end) end = ph[i].p_vaddr + ph[i].p_memsz;
    }
    end = (end + PAGE - 1) & ~(PAGE - 1);
    uint64_t base = 0;
    if (ok && end) {
        base = uvm_map(proc, want, end, UVM_PROT_NONE, want ? UVM_MAP_FIXED : 0);
        ok = (int64_t)base > 0;
    } else ok = false;
    for (int i = 0; ok && i < eh.e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD || !ph[i].p_memsz) continue;
        uint32_t prot = UVM_PROT_READ | (ph[i].p_flags & PF_W ? UVM_PROT_WRITE : 0) |
                        (ph[i].p_flags & PF_X ? UVM_PROT_EXEC : 0);
        uint64_t start = base + (ph[i].p_vaddr & ~(PAGE - 1));
        uint64_t file_end = base + ph[i].p_vaddr + ph[i].p_filesz;
        uint64_t file_pages = (file_end + PAGE - 1) & ~(PAGE - 1);
        uint64_t mem_pages = (base + ph[i].p_vaddr + ph[i].p_memsz + PAGE - 1) & ~(PAGE - 1);
        if (!ph[i].p_filesz) file_pages = start;
        const uint32_t how = UVM_MAP_FIXED | UVM_MAP_REPLACE;
        if (file_pages > start)
            ok = uvm_map_file(proc, start, file_pages - start, prot, how, n, ph[i].p_offset & ~(PAGE - 1)) == start;
        if (ok && mem_pages > file_pages)
            ok = uvm_map(proc, file_pages, mem_pages - file_pages, prot, how) == file_pages;
        if (ok && ph[i].p_memsz > ph[i].p_filesz && file_pages > file_end) {
            uint8_t zeros[256];
            memset(zeros, 0, sizeof(zeros));
            for (uint64_t at = file_end; ok && at < file_pages;) {
                size_t k = file_pages - at < sizeof(zeros) ? file_pages - at : sizeof(zeros);
                ok = uvm_copy_in(proc, at, zeros, k);
                at += k;
            }
        }
        if (eh.e_phoff >= ph[i].p_offset && eh.e_phoff < ph[i].p_offset + ph[i].p_filesz)
            out->phdr = base + ph[i].p_vaddr + (eh.e_phoff - ph[i].p_offset);
    }
    free_mem(ph);
    out->base = base;
    out->entry = base + eh.e_entry;
    out->phnum = eh.e_phnum;
    out->end = base + end;
    return ok;
}

// The strings a program starts with, packed.
typedef struct { char* data; uint32_t len, room, count; } strings_t;

static bool add_string(strings_t* s, const char* text, size_t n) {
    if (s->len + n + 1 > s->room) {
        uint32_t room = (uint32_t)(s->room * 2 + n + 256);
        char* d = (char*)alloc_unzeroed(room);
        if (!d) return false;
        if (s->data) { memcpy(d, s->data, s->len); free_mem(s->data); }
        s->data = d;
        s->room = room;
    }
    memcpy(s->data + s->len, text, n);
    s->data[s->len + n] = 0;
    s->len += (uint32_t)n + 1;
    s->count++;
    return true;
}

static bool add_with_path(strings_t* s, const char* name, size_t name_len, const char* value) {
    char buf[LX_PATH + 64], out[LX_PATH];
    const char* v = value;
    if (strlen(value) < LX_PATH) { lx_path_to_linux(value, out); v = out; }
    if (name_len + strlen(v) < sizeof(buf)) {
        memcpy(buf, name, name_len);
        strcpy(buf + name_len, v);
        return add_string(s, buf, name_len + strlen(v));
    }
    return add_string(s, name, strlen(name));       // too long for a path: as it is
}

static bool has_var(const strings_t* env, const char* name) {
    size_t n = strlen(name);
    for (uint32_t at = 0; at < env->len; at += (uint32_t)strlen(env->data + at) + 1)
        if (strncmp(env->data + at, name, n) == 0) return true;
    return false;
}

static void put_u64(uint8_t* page, uint64_t base, uint64_t at, uint64_t v) {
    memcpy(page + (at - base), &v, 8);
}

// The start of the stack as the System V ABI wants it. Returns rsp, or 0.
static uint64_t build_stack(process_t* proc, lx_proc_t* p, const lx_start_t* s, const strings_t* args,
                            const strings_t* env, const image_t* image, const image_t* loader) {
    uint64_t text = (uint64_t)args->len + env->len + strlen(p->exe) + 1 + 7 + 16 + 64;
    uint64_t size = (text + 15 + (args->count + env->count + 4) * 8ull + 24 * 16 + 31 + PAGE) & ~(PAGE - 1);
    if (size > 1024 * 1024 || size + 64 * 1024 > s->stack_top - s->stack_base) return 0;
    uint64_t base = s->stack_top - size;
    uint8_t* b = (uint8_t*)alloc(size);
    if (!b) return 0;

    uint64_t at = s->stack_top - 8;
    at -= strlen(p->exe) + 1;
    uint64_t execfn = at;
    strcpy((char*)b + (at - base), p->exe);
    at -= env->len;
    uint64_t env_at = at;
    memcpy(b + (at - base), env->data, env->len);
    at -= args->len;
    uint64_t args_at = at;
    memcpy(b + (at - base), args->data, args->len);
    at -= 7;
    uint64_t platform = at;
    memcpy(b + (at - base), "x86_64", 7);
    at = (at - 16) & ~15ull;
    uint64_t random = at;
    random_bytes(b + (at - base), 16);

    uint32_t eax = 1, ebx, ecx = 0, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    const uint64_t aux[][2] = {
        { 3, image->phdr }, { 4, sizeof(Elf64_Phdr) }, { 5, image->phnum }, { 6, PAGE },
        { 7, loader ? loader->base : 0 }, { 8, 0 }, { 9, image->entry },
        { 11, 0 }, { 12, 0 }, { 13, 0 }, { 14, 0 }, { 15, platform }, { 16, edx }, { 17, 100 },
        { 23, 0 }, { 25, random }, { 26, 0 }, { 31, execfn }, { 51, simd_save_size + 1024 }, { 0, 0 },
    };
    uint64_t words = 1 + args->count + 1 + env->count + 1 + sizeof(aux) / 8;
    at = (at - words * 8) & ~15ull;
    uint64_t sp = at;
    put_u64(b, base, at, args->count);
    at += 8;
    for (uint32_t i = 0, o = 0; i < args->count; i++, at += 8) {
        put_u64(b, base, at, args_at + o);
        o += (uint32_t)strlen(args->data + o) + 1;
    }
    at += 8;
    for (uint32_t i = 0, o = 0; i < env->count; i++, at += 8) {
        put_u64(b, base, at, env_at + o);
        o += (uint32_t)strlen(env->data + o) + 1;
    }
    at += 8;
    memcpy(b + (at - base), aux, sizeof(aux));
    p->auxv = (uint8_t*)alloc_unzeroed(sizeof(aux));
    if (p->auxv) { memcpy(p->auxv, aux, sizeof(aux)); p->auxv_len = sizeof(aux); }
    bool ok = uvm_copy_in(proc, base, b, size);
    free_mem(b);
    return ok ? sp : 0;
}

bool lx_setup(process_t* proc, const lx_start_t* s) {
    lx_flush_orphans();
    lx_proc_t* p = (lx_proc_t*)alloc(sizeof(*p));
    lx_thread_t* t = (lx_thread_t*)alloc(sizeof(*t));
    if (!p || !t) { if (p) free_mem(p); if (t) free_mem(t); return false; }
    p->owner = proc;
    p->umask = 022;
    p->trace = lx_boot_trace;
    t->prog = p;
    t->proc = proc;
    t->first = true;
    t->restart_nr = -1;
    proc->lxt = t;                  // from here lx_reap() frees both
    lx_path_to_linux(s->path, p->exe);
    const char* base_name = strrchr(p->exe, '/');
    snprintf(t->name, sizeof(t->name), "%s", base_name ? base_name + 1 : p->exe);
    lx_stdio_open(p);

    strings_t args = { 0 }, env = { 0 };
    image_t *image = (image_t*)alloc(2 * sizeof(image_t)), *loader = image ? image + 1 : NULL;
    lx_node_t* n = lx_node_open(s->path, p->exe);
    bool ok = image && n && map_image(proc, n, UVM_IMAGE_BASE, image);
    lx_node_put(n);
    bool with_loader = ok && image->interp[0];
    if (with_loader) {
        char k[LX_PATH];
        ok = lx_find(image->interp, k);
        if (!ok) {
            serial_write_str("linux: the program needs ");
            serial_write_str(image->interp);
            serial_write_str(", which is not installed\n");
            graphics_write_textr("This Linux program needs the Linux C library, which is not installed.\n");
        } else {
            n = lx_node_open(k, image->interp);
            ok = n && map_image(proc, n, 0, loader);
            lx_node_put(n);
        }
    }
    for (uint32_t i = 0; ok && i < s->argc; i++) ok = add_with_path(&args, "", 0, s->argv[i]);
    for (uint32_t at = 0; ok && at < s->env_len;) {
        const char* v = s->env + at;
        at += (uint32_t)strlen(v) + 1;
        const char* eq = strchr(v, '=');
        if (!eq) continue;
        if (strcmp(v, "LX_TRACE=1") == 0) p->trace = true;
        ok = add_with_path(&env, v, (size_t)(eq - v) + 1, eq + 1);
    }
    static const char* const defaults[] = { "PATH=/java/bin:/linux/bin:/linux/usr/bin", "HOME=/", "USER=root",
                                            "LANG=C.UTF-8", "TERM=dumb" };
    for (int i = 0; ok && i < 5; i++) {
        char name[16];
        const char* eq = strchr(defaults[i], '=');
        memcpy(name, defaults[i], (size_t)(eq - defaults[i]) + 1);
        name[eq - defaults[i] + 1] = 0;
        if (!has_var(&env, name)) ok = add_string(&env, defaults[i], strlen(defaults[i]));
    }
    uint64_t sp = ok ? build_stack(proc, p, s, &args, &env, image, with_loader ? loader : NULL) : 0;
    ok = ok && sp;
    if (ok) {
        p->stack_start = sp;
        p->brk_start = p->brk_end = image->end + 16 * PAGE;
        p->cmdline = args.data;
        p->cmdline_len = args.len;
        p->environ = env.data;
        p->environ_len = env.len;
        t->start[15] = with_loader ? loader->entry : image->entry;
        t->start[16] = GDT_SELECTOR_CS_USER;
        t->start[17] = 0x202;
        t->start[18] = sp;
        t->start[19] = GDT_SELECTOR_DS_USER;
    } else {
        if (args.data) free_mem(args.data);
        if (env.data) free_mem(env.data);
    }
    if (image) free_mem(image);
    return ok;
}

/* ================================================================== the end */

static spinlock_t g_orphans_lock = SPINLOCK_INIT;
static lx_proc_t* g_orphans;

static void free_prog(lx_proc_t* p) {
    if (p->cmdline) free_mem(p->cmdline);
    if (p->environ) free_mem(p->environ);
    if (p->auxv) free_mem(p->auxv);
    free_mem(p);
}

void lx_release(process_t* owner) {
    lx_thread_t* t = owner && !owner->mem_owner ? (lx_thread_t*)owner->lxt : NULL;
    if (t) lx_close_all(t->prog);
}

void lx_reap(process_t* proc) {
    lx_thread_t* t = (lx_thread_t*)proc->lxt;
    if (!t) return;
    proc->lxt = NULL;
    lx_proc_t* p = t->prog;
    bool first = t->first;
    free_mem(t);
    if (!first) return;             // the program goes with its first thread
    bool open = false;
    for (int i = 0; i < LX_MAX_FDS && !open; i++) open = p->fds[i] != NULL;
    if (!open) { free_prog(p); return; }
    // Killed: its files are stored when somebody next may use the disk.
    uint64_t flags = spinlock_acquire(&g_orphans_lock);
    p->next_orphan = g_orphans;
    g_orphans = p;
    spinlock_release(&g_orphans_lock, flags);
}

void lx_flush_orphans(void) {
    uint64_t flags = spinlock_acquire(&g_orphans_lock);
    lx_proc_t* p = g_orphans;
    g_orphans = NULL;
    spinlock_release(&g_orphans_lock, flags);
    while (p) {
        lx_proc_t* next = p->next_orphan;
        lx_close_all(p);
        free_prog(p);
        p = next;
    }
}

/* ======================================================= small system calls */

static int64_t sys_arch_prctl(int code, uint64_t v) {
    switch (code) {
    case 0x1002:                                            // ARCH_SET_FS
        if (v >= 0x0000800000000000ull) return -LX_EPERM;
        scheduler_set_fs_base(current_process, v);
        return 0;
    case 0x1003: return lx_put(v, &current_process->fs_base, 8) ? 0 : -LX_EFAULT;
    default: return -LX_EINVAL;                             // GS is the kernel's; no shadow stacks
    }
}

static uint64_t cpu_ms(bool all) {
    if (!all) return current_process->cpu_time_ms;
    process_t* owner = proc_mem_owner(current_process);
    uint64_t sum = 0;
    uint64_t flags = scheduler_lock();
    for (process_t* p = proc_list_head; p; p = p->next)
        if (p == owner || p->mem_owner == owner) sum += p->cpu_time_ms;
    scheduler_unlock(flags);
    return sum;
}

static int64_t clock_now(int id, uint64_t* ns) {
    switch (id) {
    case 0: case 5: case 11: *ns = clock_realtime_ns(); return 0;
    case 1: case 4: case 6: case 7: *ns = clock_monotonic_ns(); return 0;
    case 2: *ns = cpu_ms(true) * 1000000ull; return 0;
    case 3: *ns = cpu_ms(false) * 1000000ull; return 0;
    default: break;
    }
    if (id >= 0) return -LX_EINVAL;
    // The CPU time of a thread (bit 2 set) or a program, by its number.
    uint64_t pid = (uint64_t)(uint32_t)~(id >> 3);
    if (!(id & 4)) { *ns = cpu_ms(true) * 1000000ull; return 0; }
    int64_t r = -LX_EINVAL;
    uint64_t flags = scheduler_lock();
    for (process_t* p = proc_list_head; p; p = p->next)
        if (p->pid == pid) { *ns = p->cpu_time_ms * 1000000ull; r = 0; break; }
    scheduler_unlock(flags);
    return r;
}

static int64_t sys_clock_nanosleep(int id, int flags, uint64_t req, uint64_t rem) {
    uint64_t ns, now = clock_monotonic_ns(), deadline;
    if (!lx_get_time(req, &ns)) return -LX_EINVAL;
    if (!(flags & 1)) deadline = now + ns;
    else if (id == 0) { uint64_t wall = clock_realtime_ns(); deadline = ns > wall ? now + (ns - wall) : now; }
    else deadline = ns;
    int r = sleep_until(deadline);
    if (r && rem && !(flags & 1)) {
        now = clock_monotonic_ns();
        put_time(rem, deadline > now ? deadline - now : 0);
    }
    return r;
}

static int64_t sys_prctl(int op, uint64_t a) {
    lx_thread_t* t = lx_self();
    switch (op) {
    case 15: {                                              // PR_SET_NAME
        char name[16];
        memset(name, 0, sizeof(name));
        int r = lx_get_str(name, a, 16);
        if (r == -LX_EFAULT) return r;
        name[15] = 0;
        memcpy(t->name, name, 16);
        return 0;
    }
    case 16: return lx_put(a, t->name, 16) ? 0 : -LX_EFAULT;
    case 3: case 4: case 36: case 38: case 39: return 0;    // dumpable, subreaper, no_new_privs
    case 0x53564d41: return 0;                              // names for memory
    default: return -LX_EINVAL;
    }
}

static int64_t sys_prlimit(int which, uint64_t out) {
    if (which < 0 || which > 15) return -LX_EINVAL;
    if (!out) return 0;
    uint64_t v[2] = { UINT64_MAX, UINT64_MAX };
    if (which == 3) v[0] = proc_mem_owner(current_process)->user_stack_size;
    if (which == 7) v[0] = v[1] = LX_MAX_FDS;
    if (which == 4) v[0] = 0;                               // no core files
    return lx_put(out, v, 16) ? 0 : -LX_EFAULT;
}

static int64_t sys_sysinfo(uint64_t out) {
    uint64_t s[14];
    memset(s, 0, sizeof(s));
    s[0] = time_get_uptime_ms() / 1000;
    s[4] = pmm_total_pages() * PAGE;
    s[5] = pmm_free_pages() * PAGE;
    s[10] = 1;                                              // procs
    *(uint32_t*)&s[13] = 1;                                 // mem_unit
    return lx_put(out, s, 112) ? 0 : -LX_EFAULT;
}

static int64_t sys_uname(uint64_t out) {
    char u[6][65];
    memset(u, 0, sizeof(u));
    strcpy(u[0], "Linux");
    strcpy(u[1], "minimal-os");
    strcpy(u[2], "6.1.0");
    strcpy(u[3], "#1 SMP Minimal-OS");
    strcpy(u[4], "x86_64");
    strcpy(u[5], "(none)");
    return lx_put(out, u, sizeof(u)) ? 0 : -LX_EFAULT;
}

static int64_t sys_getrusage(int who, uint64_t out) {
    uint64_t r[18];
    memset(r, 0, sizeof(r));
    uint64_t ms = who == -1 ? 0 : cpu_ms(who != 1);
    r[0] = ms / 1000;
    r[1] = ms % 1000 * 1000;
    r[4] = uvm_committed_bytes(proc_mem_owner(current_process)) / 1024;
    return lx_put(out, r, sizeof(r)) ? 0 : -LX_EFAULT;
}

static int64_t sys_getrandom(uint64_t buf, uint64_t len) {
    uint8_t b[256];
    if (len > 0x1FFFFFF) len = 0x1FFFFFF;
    for (uint64_t done = 0; done < len;) {
        size_t n = len - done < sizeof(b) ? len - done : sizeof(b);
        random_bytes(b, n);
        if (!lx_put(buf + done, b, n)) return -LX_EFAULT;
        done += n;
    }
    return (int64_t)len;
}

static int64_t sys_getaffinity(uint64_t size, uint64_t out) {
    if (size < 8) return -LX_EINVAL;
    uint32_t n = lx_cpu_count();
    uint64_t mask = n == 64 ? UINT64_MAX : (1ull << n) - 1;
    return lx_put(out, &mask, 8) ? 8 : -LX_EFAULT;
}

/* ========================================================= the system calls */

static void say_missing(uint64_t nr) {
    // Each number once: programs try again and again.
    static uint32_t said[20];
    if (nr >= 640 || (__atomic_fetch_or(&said[nr / 32], 1u << (nr % 32), __ATOMIC_SEQ_CST) >> (nr % 32) & 1)) return;
    serial_write_str("linux: no system call ");
    serial_write_dec(nr);
    serial_write_str(" (");
    serial_write_str(lx_self()->name);
    serial_write_str(")\n");
}

static void trace(uint64_t nr, const uint64_t a[6], int64_t result) {
    serial_write_str("[lx ");
    serial_write_dec(current_process->pid);
    serial_write_str("] ");
    serial_write_dec(nr);
    // Trailing zeros say nothing.
    int n = 6;
    while (n > 1 && !a[n - 1]) n--;
    for (int i = 0; i < n; i++) { serial_write_str(i ? "," : "("); serial_write_hex(a[i]); }
    if (nr == 257 || nr == 262 || nr == 2 || nr == 4 || nr == 21 || nr == 89) {
        char path[128];
        if (!lx_get_str(path, a[nr > 200], sizeof(path))) { serial_write_str(" "); serial_write_str(path); }
    }
    serial_write_str(") = ");
    if (result < 0) { serial_write_str("-"); serial_write_dec((uint64_t)-result); }
    else serial_write_hex((uint64_t)result);
    serial_write_str("\n");
}

static int64_t dispatch(uint64_t nr, const uint64_t a[6], syscall_regs_t* r, uint64_t* iret, void* simd) {
    bool mine;
    int64_t result = lx_file_call(nr, a, &mine);
    if (mine) return result;
    uint64_t ns;
    switch (nr) {
    case 9: return lx_mmap(a[0], a[1], a[2], a[3], (int)a[4], a[5]);
    case 10: return lx_mprotect(a[0], a[1], a[2]);
    case 11: return lx_munmap(a[0], a[1]);
    case 12: return lx_brk(a[0]);
    case 13: return lx_sigaction((int)a[0], a[1], a[2], a[3]);
    case 14: return lx_sigprocmask((int)a[0], a[1], a[2], a[3]);
    case 15: return lx_sigreturn(r, iret, simd);
    case 24: schedule(); return 0;                                                  // sched_yield
    case 25: return lx_mremap(a[0], a[1], a[2], a[3], a[4]);
    case 26: return 0;                                                              // msync
    case 27: return lx_mincore(a[0], a[1], a[2]);
    case 28: return lx_madvise(a[0], a[1], (int)a[2]);
    case 34: return lx_sigsuspend(0);                                               // pause
    case 35: return sys_clock_nanosleep(1, 0, a[0], a[1]);
    case 230: return sys_clock_nanosleep((int)a[0], (int)a[1], a[2], a[3]);
    case 37: return 0;                                                              // alarm
    case 39: return (int64_t)proc_mem_owner(current_process)->pid;                  // getpid
    case 41: return -LX_EAFNOSUPPORT;                                      // socket: not yet
    case 42: case 43: case 44: case 45: case 46: case 47: case 48: case 49: case 50:
    case 51: case 52: case 54: case 55: case 288: return -LX_ENOTSOCK;
    case 56: return sys_clone(a[0], a[1], a[2], a[3], a[4], r, iret);
    case 435: return sys_clone3(a[0], a[1], r, iret);
    case 60: if (lx_prog()->trace) trace(nr, a, 0);
        lx_thread_exit((int)(a[0] & 0xFF));
    case 231: if (lx_prog()->trace) trace(nr, a, 0);
        lx_exit_group((int)(a[0] & 0xFF));
    case 61: case 247: return -LX_ECHILD;                                           // wait4, waitid
    case 62: return lx_kill((int32_t)a[0], (int)a[1], 0, 0);
    case 200: return lx_tgkill(-1, (int32_t)a[0], (int)a[1], -6, 0);
    case 234: return lx_tgkill((int32_t)a[0], (int32_t)a[1], (int)a[2], -6, 0);
    case 129: case 297: {                                                           // rt_(tg)sigqueueinfo
        uint8_t si[32];
        if (!lx_get(si, a[nr == 129 ? 2 : 3], 32)) return -LX_EFAULT;
        int code = *(int32_t*)(si + 8);
        uint64_t value = *(uint64_t*)(si + 24);
        return nr == 129 ? lx_kill((int32_t)a[0], (int)a[1], code, value)
                         : lx_tgkill((int32_t)a[0], (int32_t)a[1], (int)a[2], code, value);
    }
    case 127: return lx_sigpending(a[0]);
    case 128: return lx_sigtimedwait(a[0], a[1], a[2]);
    case 130: return lx_sigsuspend(a[0]);
    case 131: return lx_sigaltstack(a[0], a[1], iret[3]);
    case 63: return sys_uname(a[0]);
    case 95: { uint32_t old = lx_prog()->umask; lx_prog()->umask = a[0] & 0777; return old; }
    case 96: {                                                                      // gettimeofday
        ns = clock_realtime_ns();
        uint64_t tv[2] = { ns / 1000000000ull, ns % 1000000000ull / 1000 };
        return !a[0] || lx_put(a[0], tv, 16) ? 0 : -LX_EFAULT;
    }
    case 201: {                                                                     // time
        uint64_t s = clock_realtime_ns() / 1000000000ull;
        return a[0] && !lx_put(a[0], &s, 8) ? -LX_EFAULT : (int64_t)s;
    }
    case 228:                                                                       // clock_gettime
        result = clock_now((int)a[0], &ns);
        return result ? result : put_time(a[1], ns) ? 0 : -LX_EFAULT;
    case 229:                                                                       // clock_getres
        result = clock_now((int)a[0], &ns);
        return result ? result : !a[1] || put_time(a[1], 1) ? 0 : -LX_EFAULT;
    case 97: return sys_prlimit((int)a[0], a[1]);
    case 302: return sys_prlimit((int)a[1], a[3]);
    case 98: return sys_getrusage((int)a[0], a[1]);
    case 99: return sys_sysinfo(a[0]);
    case 100: {                                                                     // times
        uint64_t t[4] = { cpu_ms(true) / 10, 0, 0, 0 };
        return a[0] && !lx_put(a[0], t, 32) ? -LX_EFAULT : (int64_t)(time_get_uptime_ms() / 10);
    }
    case 102: case 104: case 107: case 108: return 0;                               // get(e)uid, get(e)gid
    case 105: case 106: case 113: case 114: case 116: case 117: case 119: return 0; // set*id
    case 115: return 0;                                                             // getgroups
    case 118: case 120: {                                                           // getres(u|g)id
        uint32_t zero = 0;
        return lx_put(a[0], &zero, 4) && lx_put(a[1], &zero, 4) && lx_put(a[2], &zero, 4) ? 0 : -LX_EFAULT;
    }
    case 110: return 1;                                                             // getppid
    case 109: return 0;
    case 111: case 112: case 121: case 124: return (int64_t)proc_mem_owner(current_process)->pid;
    case 125: case 126: return -LX_EPERM;                                           // capget, capset
    case 135: return 0;                                                             // personality
    case 140: return 20;                                                            // getpriority
    case 141: case 142: case 144: case 145: case 203: return 0;                     // priorities, affinity
    case 143: { uint32_t zero = 0; return lx_put(a[1], &zero, 4) ? 0 : -LX_EFAULT; }
    case 146: return a[0] == 1 || a[0] == 2 ? 99 : 0;
    case 147: return a[0] == 1 || a[0] == 2 ? 1 : 0;
    case 204: return sys_getaffinity(a[1], a[2]);
    case 149: case 150: case 151: case 152: case 325: return 0;                     // mlock
    case 157: return sys_prctl((int)a[0], a[1]);
    case 158: return sys_arch_prctl((int)a[0], a[1]);
    case 186: return (int64_t)current_process->pid;                                 // gettid
    case 202: return sys_futex(a[0], (int)a[1], (uint32_t)a[2], a[3], a[4], (uint32_t)a[5]);
    case 218: current_process->exit_futex = a[0]; return (int64_t)current_process->pid;     // set_tid_address
    case 273: return 0;                                                             // set_robust_list
    case 309: {                                                                     // getcpu
        uint32_t cpu = smp_current_cpu_id(), node = 0;
        return (!a[0] || lx_put(a[0], &cpu, 4)) && (!a[1] || lx_put(a[1], &node, 4)) ? 0 : -LX_EFAULT;
    }
    case 318: return sys_getrandom(a[0], a[1]);
    case 324: return a[0] == 0 ? 0 : -LX_EINVAL;                                    // membarrier: none offered
    case 57: case 58: case 59: case 322: case 334: break;                           // fork, execve, rseq
    default: break;
    }
    say_missing(nr);
    return -LX_ENOSYS;
}

void lx_syscall_entry(syscall_regs_t* r, uint64_t* iret, void* simd) {
    process_t* self = current_process;
    if (!self || !self->lxt) {
        // Not a Linux program: `syscall` is no instruction for it.
        iret[0] -= 2;
        isr_generic_handler(6, 0, iret, r, simd);
        return;
    }
    lx_thread_t* t = lx_self();
    uint64_t nr = r->rax;
    const uint64_t a[6] = { r->rdi, r->rsi, r->rdx, r->r10, r->r8, r->r9 };
    t->restart_nr = -1;
    int64_t result = t->prog->exiting ? -LX_EINTR : dispatch(nr, a, r, iret, simd);
    if (t->prog->trace) trace(nr, a, result);
    if (result == -LX_ERESTART) t->restart_nr = (int64_t)nr;
    r->rax = (uint64_t)result;
    if (t->prog->exiting || t->restart_nr >= 0 || t->restore_mask || lx_has_signal(t)) lx_deliver(r, iret, simd);
}
