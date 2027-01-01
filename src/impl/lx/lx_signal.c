// src/impl/lx/lx_signal.c - signals for Linux programs, and how they and
// their threads end (see lx.h)
#include "lx_int.h"
#include "x86_64/cpu_simd.h"

#define SIGKILL 9
#define SIGSTOP 19
#define UNBLOCKABLE (LX_SIG(SIGKILL) | LX_SIG(SIGSTOP))

#define SA_SIGINFO 4ull
#define SA_ONSTACK 0x08000000ull
#define SA_RESTART 0x10000000ull
#define SA_NODEFER 0x40000000ull
#define SA_RESETHAND 0x80000000ull

#define SS_ONSTACK 1u
#define SS_DISABLE 2u

// RIP and RSP go back to the CPU with iretq, which faults in the kernel on an
// address outside the lower half.
#define USER_TOP 0x0000800000000000ull
// What a program may change of its flags: CF PF AF ZF SF TF DF OF AC ID.
#define USER_FLAGS 0x240DD5ull

typedef struct __attribute__((packed)) {
    uint64_t pretcode;
    // struct ucontext
    uint64_t uc_flags, uc_link;
    uint64_t ss_sp;
    uint32_t ss_flags, pad0;
    uint64_t ss_size;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, eflags;
    uint16_t cs, gs, fs, ss;
    uint64_t err, trapno, oldmask, cr2;
    uint64_t fpstate, reserved[8];
    uint64_t sigmask;
    // siginfo_t
    int32_t si_signo, si_errno, si_code, pad1;
    union { uint64_t addr; struct { uint32_t pid, uid; } from; } si;
    uint64_t si_value;
    uint8_t rest[128 - 32];
} rt_frame_t;

_Static_assert(offsetof(rt_frame_t, r8) == 8 + 40, "ucontext");
_Static_assert(offsetof(rt_frame_t, sigmask) == 8 + 296, "ucontext");
_Static_assert(sizeof(rt_frame_t) == 8 + 304 + 128, "rt_sigframe");

// The saved SIMD state as a signal handler sees it: Linux puts these at the
// end of the fxsave area and after the xsave area.
#define FP_SW_OFFSET 464
#define FP_MAGIC1 0x46505853u
#define FP_MAGIC2 0x46505845u
typedef struct {
    uint32_t magic1, extended_size;
    uint64_t xfeatures;
    uint32_t xstate_size, pad[7];
} fp_sw_t;

/* ================================================================= sending */

static bool ignored_by_default(int sig) {
    // CHLD CONT STOP TSTP TTIN TTOU URG WINCH: nothing stops programs here.
    return (sig >= 17 && sig <= 23) || sig == 28;
}

bool lx_has_signal(lx_thread_t* t) {
    return ((t->pending.set | t->prog->pending.set) & ~t->mask) != 0;
}

bool lx_interrupted(void) {
    process_t* self = current_process;
    if (!self || !self->lxt) return false;
    lx_thread_t* t = (lx_thread_t*)self->lxt;
    return t->prog->exiting || lx_has_signal(t);
}

// Makes a thread look at its signals: out of a wait, or out of its program.
void lx_wake_thread(process_t* p) {
    lx_thread_t* t = (lx_thread_t*)p->lxt;
    if (!t) return;
    waitq_poke(p, t->wait_space, t->wait_key);
    if (p != current_process) scheduler_kick(p);
}

static void wake_all(lx_proc_t* prog) {
    uint64_t flags = scheduler_lock();
    for (process_t* p = proc_list_head; p; p = p->next)
        if (p->lxt && ((lx_thread_t*)p->lxt)->prog == prog &&
            p->state != PROCESS_ZOMBIE && p->state != PROCESS_TERMINATED) lx_wake_thread(p);
    scheduler_unlock(flags);
}

static void add_pending(lx_proc_t* prog, lx_pending_t* to, int sig, int code, uint32_t pid, uint64_t value) {
    uint64_t flags = spinlock_acquire(&prog->lock);
    if (!(to->set & LX_SIG(sig))) {
        to->info[sig].code = code;
        to->info[sig].pid = pid;
        to->info[sig].value = value;
        to->set |= LX_SIG(sig);
    }
    spinlock_release(&prog->lock, flags);
}

// True when nothing would happen: then the signal is not even queued.
static bool no_effect(lx_proc_t* prog, int sig) {
    uint64_t h = prog->actions[sig].handler;
    return h == 1 || (h == 0 && ignored_by_default(sig));
}

static void send_to_program(lx_proc_t* prog, int sig, int code, uint32_t pid, uint64_t value) {
    if (no_effect(prog, sig)) return;
    add_pending(prog, &prog->pending, sig, code, pid, value);
    // One thread that does not block it is enough; when all block it, one
    // may be waiting for it in sigtimedwait.
    process_t* chosen = NULL;
    uint64_t flags = scheduler_lock();
    for (process_t* p = proc_list_head; p && !chosen; p = p->next) {
        lx_thread_t* t = (lx_thread_t*)p->lxt;
        if (t && t->prog == prog && !(t->mask & LX_SIG(sig)) &&
            p->state != PROCESS_ZOMBIE && p->state != PROCESS_TERMINATED) chosen = p;
    }
    if (chosen) lx_wake_thread(chosen);
    scheduler_unlock(flags);
    if (!chosen) wake_all(prog);
}

int64_t lx_kill(int64_t pid, int sig, int code, uint64_t value) {
    if (sig < 0 || sig > LX_NSIG) return -LX_EINVAL;
    lx_proc_t* prog = lx_prog();
    int64_t own = (int64_t)prog->owner->pid;
    // A program can only signal itself: the others are not its children.
    if (pid != own && pid != -own && pid != 0 && pid != -1) return -LX_ESRCH;
    if (sig) send_to_program(prog, sig, code, (uint32_t)own, value);
    return 0;
}

int64_t lx_tgkill(int64_t tgid, int64_t tid, int sig, int code, uint64_t value) {
    if (sig < 0 || sig > LX_NSIG || tid <= 0) return -LX_EINVAL;
    lx_proc_t* prog = lx_prog();
    if (tgid != -1 && tgid != (int64_t)prog->owner->pid) return -LX_ESRCH;
    int64_t result = -LX_ESRCH;
    uint64_t flags = scheduler_lock();
    for (process_t* p = proc_list_head; p; p = p->next) {
        lx_thread_t* t = (lx_thread_t*)p->lxt;
        if ((int64_t)p->pid != tid || !t || t->prog != prog) continue;
        if (p->state == PROCESS_ZOMBIE || p->state == PROCESS_TERMINATED) break;
        result = 0;
        if (!sig || no_effect(prog, sig)) break;
        add_pending(prog, &t->pending, sig, code, (uint32_t)prog->owner->pid, value);
        lx_wake_thread(p);
        break;
    }
    scheduler_unlock(flags);
    return result;
}

bool lx_ask_to_end(process_t* owner) {
    lx_thread_t* t = owner ? (lx_thread_t*)owner->lxt : NULL;
    if (!t) return false;
    send_to_program(t->prog, 2, 0x80, 0, 0);        // SIGINT, from the "terminal"
    return true;
}

/* =================================================================== ending */

static bool others_live(void* ctx) { return ((lx_proc_t*)ctx)->live > 0; }
static bool others_live_and_going_on(void* ctx) {
    lx_proc_t* p = (lx_proc_t*)ctx;
    return p->live > 0 && !p->exiting;
}

// The last step of a thread. The program's first thread is its process: it
// waits for the others, which have to let go of what they use first.
static void leave(void) __attribute__((__noreturn__));
static void leave(void) {
    process_t* self = current_process;
    lx_proc_t* p = lx_prog();
    if (self->mem_owner) {
        __atomic_sub_fetch(&p->live, 1, __ATOMIC_SEQ_CST);
        waitq_wake(p, 0, UINT32_MAX);
        process_exit();
    }
    uint64_t give_up = time_get_uptime_ms() + 3000;
    while (p->live > 0 && time_get_uptime_ms() < give_up) {
        wake_all(p);
        waitq_wait(p, 0, others_live, p, time_get_uptime_ms() + 20);
    }
    lx_release(self);
    process_exit_with_status((uint8_t)p->exit_code, false, 0);
}

void lx_exit_group(int code) {
    lx_proc_t* p = lx_prog();
    uint64_t flags = spinlock_acquire(&p->lock);
    if (!p->exiting) {
        p->exit_code = code;
        p->exiting = 1;
    }
    spinlock_release(&p->lock, flags);
    wake_all(p);
    leave();
}

void lx_thread_exit(int code) {
    process_t* self = current_process;
    lx_proc_t* p = lx_prog();
    if (self->mem_owner) leave();
    // The first thread ends and the others go on: the process stays for them.
    if (self->exit_futex) {
        uint32_t zero = 0;
        uint64_t at = self->exit_futex;
        self->exit_futex = 0;
        if (lx_put(at, &zero, 4)) futex_wake_for(self, at, UINT32_MAX);
    }
    while (others_live_and_going_on(p))
        waitq_wait(p, 0, others_live_and_going_on, p, time_get_uptime_ms() + 250);
    lx_exit_group(code);
}

/* =============================================================== delivering */

static uint64_t fp_user_size(void) {
    return simd_use_xsave ? simd_save_size + 4 : 512;
}

// Changes the registers so that the program continues in its handler, with
// everything to come back from it on its stack. False when that stack is
// not usable.
static bool start_handler(lx_thread_t* t, int sig, const lx_sigaction_t* act,
                          const lx_siginfo_small_t* info, uint64_t vector, uint64_t error,
                          uint64_t address, bool is_fault,
                          syscall_regs_t* r, uint64_t* iret, void* simd) {
    if (!(act->flags & 0x04000000ull) || act->handler >= USER_TOP) return false;     // SA_RESTORER
    uint64_t sp = iret[3] - 128;            // below it, code may keep data (the "red zone")
    bool on_alt = t->alt_size && iret[3] > t->alt_sp && iret[3] <= t->alt_sp + t->alt_size;
    if ((act->flags & SA_ONSTACK) && t->alt_size && !on_alt) sp = t->alt_sp + t->alt_size;
    uint64_t fp = (sp - fp_user_size()) & ~63ull;
    uint64_t at = ((fp - sizeof(rt_frame_t)) & ~15ull) - 8;
    if (at >= USER_TOP || at < UVM_MIN) return false;

    rt_frame_t f;
    memset(&f, 0, sizeof(f));
    f.pretcode = act->restorer;
    f.uc_flags = (simd_use_xsave ? 1 : 0) | 6;
    f.ss_sp = t->alt_sp;
    f.ss_size = t->alt_size;
    f.ss_flags = !t->alt_size ? SS_DISABLE : on_alt ? SS_ONSTACK : 0;
    f.r8 = r->r8; f.r9 = r->r9; f.r10 = r->r10; f.r11 = r->r11;
    f.r12 = r->r12; f.r13 = r->r13; f.r14 = r->r14; f.r15 = r->r15;
    f.rdi = r->rdi; f.rsi = r->rsi; f.rbp = r->rbp; f.rbx = r->rbx;
    f.rdx = r->rdx; f.rax = r->rax; f.rcx = r->rcx;
    f.rip = iret[0]; f.eflags = iret[2]; f.rsp = iret[3];
    f.cs = 0x33; f.ss = 0x2B;               // the numbers Linux uses
    f.sigmask = f.oldmask = t->restore_mask ? t->saved_mask : t->mask;
    f.fpstate = fp;
    f.si_signo = sig;
    f.si_code = info->code;
    if (is_fault) {
        f.err = error;
        f.trapno = vector;
        f.cr2 = address;
        f.si.addr = vector == 14 ? address : vector == 13 ? 0 : iret[0];
    } else {
        f.si.from.pid = info->pid;
        f.si_value = info->value;
    }

    // The SIMD state, with Linux's marks in the bytes the CPU leaves free.
    fp_sw_t sw;
    memset(&sw, 0, sizeof(sw));
    if (simd_use_xsave) {
        sw.magic1 = FP_MAGIC1;
        sw.extended_size = (uint32_t)fp_user_size();
        sw.xfeatures = simd_xcr0;
        sw.xstate_size = (uint32_t)simd_save_size;
        uint32_t magic2 = FP_MAGIC2;
        if (!lx_put(fp + simd_save_size, &magic2, 4)) return false;
    }
    memcpy((uint8_t*)simd + FP_SW_OFFSET, &sw, sizeof(sw));
    if (!lx_put(fp, simd, simd_save_size) || !lx_put(at, &f, sizeof(f))) return false;

    // The handler starts with a fresh SIMD state.
    memset(simd, 0, simd_use_xsave ? 576 : 512);
    *(uint16_t*)simd = 0x37F;
    *(uint32_t*)((uint8_t*)simd + 24) = 0x1F80;

    t->restore_mask = false;
    t->mask |= act->mask & ~UNBLOCKABLE;
    if (!(act->flags & SA_NODEFER)) t->mask |= LX_SIG(sig);
    r->rdi = (uint64_t)sig;
    r->rsi = at + offsetof(rt_frame_t, si_signo);
    r->rdx = at + offsetof(rt_frame_t, uc_flags);
    r->rax = 0;
    iret[0] = act->handler;
    iret[2] &= ~0x10500ull;                 // RF, DF, TF
    iret[3] = at;
    return true;
}

// Takes the next signal the thread does not block. 0: none.
static int take_signal(lx_thread_t* t, lx_siginfo_small_t* info, lx_sigaction_t* act) {
    lx_proc_t* p = t->prog;
    int sig = 0;
    uint64_t flags = spinlock_acquire(&p->lock);
    lx_pending_t* from = t->pending.set & ~t->mask ? &t->pending : &p->pending;
    uint64_t ready = from->set & ~t->mask;
    if (ready) {
        sig = __builtin_ctzll(ready) + 1;
        from->set &= ~LX_SIG(sig);
        *info = from->info[sig];
        *act = p->actions[sig];
        if (act->handler > 1 && (act->flags & SA_RESETHAND)) p->actions[sig].handler = 0;
    }
    spinlock_release(&p->lock, flags);
    return sig;
}

void lx_deliver(syscall_regs_t* r, uint64_t* iret, void* simd) {
    lx_thread_t* t = lx_self();
    for (;;) {
        if (t->prog->exiting) leave();
        if (!lx_has_signal(t)) break;
        lx_siginfo_small_t info;
        lx_sigaction_t act;
        int sig = take_signal(t, &info, &act);
        if (!sig) break;
        if (act.handler == 1 || (act.handler == 0 && ignored_by_default(sig))) continue;
        if (act.handler == 0) lx_exit_group(128 + sig);
        if (t->restart_nr >= 0) {
            if (act.flags & SA_RESTART) { r->rax = (uint64_t)t->restart_nr; iret[0] -= 2; }
            else r->rax = (uint64_t)-LX_EINTR;
            t->restart_nr = -1;
        }
        if (!start_handler(t, sig, &act, &info, 0, 0, 0, false, r, iret, simd)) lx_exit_group(128 + 11);
        return;
    }
    if (t->restart_nr >= 0) {               // nothing to handle after all: the call again
        r->rax = (uint64_t)t->restart_nr;
        iret[0] -= 2;
        t->restart_nr = -1;
    }
    if (t->restore_mask) { t->mask = t->saved_mask; t->restore_mask = false; }
}

void lx_irq_return(syscall_regs_t* r, uint64_t* iret, void* simd) {
    process_t* self = current_process;
    if (!self || !self->lxt) return;
    lx_thread_t* t = (lx_thread_t*)self->lxt;
    if (t->prog->exiting || lx_has_signal(t)) { t->restart_nr = -1; lx_deliver(r, iret, simd); }
}

bool lx_fault(uint64_t vector, uint64_t error, uint64_t address,
              syscall_regs_t* r, uint64_t* iret, void* simd) {
    process_t* self = current_process;
    if (!self || !self->lxt) return false;
    lx_thread_t* t = (lx_thread_t*)self->lxt;
    int sig, code;
    switch (vector) {
    case 0: sig = 8; code = 1; break;
    case 1: sig = 5; code = 2; break;
    case 3: sig = 5; code = 0x80; break;
    case 6: sig = 4; code = 2; break;
    case 14: {
        // 1: nothing is there. 2: something is, but not for this access.
        uvm_area_info_t a;
        bool there = uvm_area_info(self, address, &a);
        if (there && a.file) lx_node_put(a.file);
        sig = 11;
        code = there && a.start <= address ? 2 : 1;
        break;
    }
    case 16: case 19: sig = 8; code = 7; break;
    case 17: sig = 7; code = 1; break;
    default: sig = 11; code = 0x80; break;
    }
    lx_sigaction_t act;
    uint64_t flags = spinlock_acquire(&t->prog->lock);
    act = t->prog->actions[sig];
    spinlock_release(&t->prog->lock, flags);
    if (act.handler <= 1 || (t->mask & LX_SIG(sig))) return false;
    lx_siginfo_small_t info = { code, 0, 0 };
    // Linux reports the bits of a page fault the way the CPU does.
    return start_handler(t, sig, &act, &info, vector, error, address, true, r, iret, simd);
}

int64_t lx_sigreturn(syscall_regs_t* r, uint64_t* iret, void* simd) {
    lx_thread_t* t = lx_self();
    rt_frame_t f;
    uint64_t at = iret[3] - 8;
    if (!lx_get(&f, at, sizeof(f)) || f.rip >= USER_TOP || f.rsp >= USER_TOP) goto bad;
    if (f.fpstate) {
        if (!lx_get(simd, f.fpstate, simd_save_size)) goto bad;
        uint8_t* s = (uint8_t*)simd;
        *(uint32_t*)(s + 24) &= 0xFFFF;     // xrstor faults on what the CPU does not know
        if (simd_use_xsave) {
            uint64_t* header = (uint64_t*)(s + 512);
            header[0] &= simd_xcr0;
            for (int i = 1; i < 8; i++) header[i] = 0;
        }
    }
    t->mask = f.sigmask & ~UNBLOCKABLE;
    r->r8 = f.r8; r->r9 = f.r9; r->r10 = f.r10; r->r11 = f.r11;
    r->r12 = f.r12; r->r13 = f.r13; r->r14 = f.r14; r->r15 = f.r15;
    r->rdi = f.rdi; r->rsi = f.rsi; r->rbp = f.rbp; r->rbx = f.rbx;
    r->rdx = f.rdx; r->rax = f.rax; r->rcx = f.rcx;
    iret[0] = f.rip;
    iret[2] = (iret[2] & ~USER_FLAGS) | (f.eflags & USER_FLAGS);
    iret[3] = f.rsp;
    return (int64_t)f.rax;
bad:
    // The state may be half loaded: a clean one, and the program ends.
    memset(simd, 0, simd_use_xsave ? 576 : 512);
    *(uint32_t*)((uint8_t*)simd + 24) = 0x1F80;
    lx_exit_group(128 + 11);
}

/* ============================================================= system calls */

int64_t lx_sigaction(int sig, uint64_t act, uint64_t old, uint64_t size) {
    if (size != 8 || sig < 1 || sig > LX_NSIG) return -LX_EINVAL;
    if (act && (sig == SIGKILL || sig == SIGSTOP)) return -LX_EINVAL;
    lx_proc_t* p = lx_prog();
    lx_sigaction_t now, before;
    if (act && !lx_get(&now, act, 32)) return -LX_EFAULT;
    uint64_t flags = spinlock_acquire(&p->lock);
    before = p->actions[sig];
    if (act) p->actions[sig] = now;
    spinlock_release(&p->lock, flags);
    return old && !lx_put(old, &before, 32) ? -LX_EFAULT : 0;
}

int64_t lx_sigprocmask(int how, uint64_t set, uint64_t old, uint64_t size) {
    if (size != 8) return -LX_EINVAL;
    lx_thread_t* t = lx_self();
    uint64_t before = t->mask, m;
    if (set) {
        if (!lx_get(&m, set, 8)) return -LX_EFAULT;
        if (how == 0) m |= before;
        else if (how == 1) m = before & ~m;
        else if (how != 2) return -LX_EINVAL;
        t->mask = m & ~UNBLOCKABLE;
    }
    return old && !lx_put(old, &before, 8) ? -LX_EFAULT : 0;
}

int64_t lx_sigpending(uint64_t set) {
    lx_thread_t* t = lx_self();
    uint64_t v = (t->pending.set | t->prog->pending.set) & t->mask;
    return lx_put(set, &v, 8) ? 0 : -LX_EFAULT;
}

static bool yes(void* ctx) { (void)ctx; return true; }

int64_t lx_sigsuspend(uint64_t set) {
    lx_thread_t* t = lx_self();
    uint64_t m;
    if (set) {
        if (!lx_get(&m, set, 8)) return -LX_EFAULT;
        t->saved_mask = t->mask;
        t->restore_mask = true;
        t->mask = m & ~UNBLOCKABLE;
    }
    while (lx_wait(t, 1, yes, NULL, 0) != -LX_EINTR) { }
    return -LX_EINTR;
}

typedef struct { lx_thread_t* t; uint64_t set; } sigwait_ctx_t;
static bool sigwait_should_wait(void* ctx) {
    sigwait_ctx_t* c = (sigwait_ctx_t*)ctx;
    return !((c->t->pending.set | c->t->prog->pending.set) & c->set);
}

int64_t lx_sigtimedwait(uint64_t set, uint64_t info, uint64_t timeout) {
    sigwait_ctx_t c = { lx_self(), 0 };
    uint64_t ns = 0, deadline = 0;
    if (!lx_get(&c.set, set, 8)) return -LX_EFAULT;
    if (timeout) {
        if (!lx_get_time(timeout, &ns)) return -LX_EINVAL;
        deadline = clock_monotonic_ns() + ns;
    }
    for (;;) {
        lx_siginfo_small_t got = { 0, 0, 0 };
        int sig = 0;
        uint64_t flags = spinlock_acquire(&c.t->prog->lock);
        lx_pending_t* from = c.t->pending.set & c.set ? &c.t->pending : &c.t->prog->pending;
        if (from->set & c.set) {
            sig = __builtin_ctzll(from->set & c.set) + 1;
            from->set &= ~LX_SIG(sig);
            got = from->info[sig];
        }
        spinlock_release(&c.t->prog->lock, flags);
        if (sig) {
            uint8_t si[128];
            memset(si, 0, sizeof(si));
            *(int32_t*)si = sig;
            *(int32_t*)(si + 8) = got.code;
            *(uint32_t*)(si + 16) = got.pid;
            *(uint64_t*)(si + 24) = got.value;
            return info && !lx_put(info, si, sizeof(si)) ? -LX_EFAULT : sig;
        }
        int r = lx_wait(c.t, 1, sigwait_should_wait, &c, deadline);
        if (r == -LX_ETIMEDOUT) return -LX_EAGAIN;
        if (r == -LX_EINTR && sigwait_should_wait(&c)) return -LX_EINTR;
    }
}

int64_t lx_sigaltstack(uint64_t ss, uint64_t old, uint64_t rsp) {
    lx_thread_t* t = lx_self();
    struct { uint64_t sp; uint32_t flags, pad; uint64_t size; } s, now;
    bool on = t->alt_size && rsp > t->alt_sp && rsp <= t->alt_sp + t->alt_size;
    now.sp = t->alt_sp;
    now.flags = !t->alt_size ? SS_DISABLE : on ? SS_ONSTACK : 0;
    now.pad = 0;
    now.size = t->alt_size;
    if (ss) {
        if (!lx_get(&s, ss, sizeof(s))) return -LX_EFAULT;
        if (on) return -LX_EPERM;
        if (s.flags & SS_DISABLE) { t->alt_sp = 0; t->alt_size = 0; }
        else {
            if (s.size < 2048) return -LX_ENOMEM;
            t->alt_sp = s.sp;
            t->alt_size = s.size;
        }
    }
    return old && !lx_put(old, &now, sizeof(now)) ? -LX_EFAULT : 0;
}
