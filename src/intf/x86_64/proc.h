// src/intf/x86_64/proc.h
#ifndef PROC_H
#define PROC_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define MAX_PROCESS_NAME_LEN 128
#define STACK_SIZE 0x4000   // 16 KB
// Kernel stack of a process. Every kernel entry (syscall, IRQ, exception)
// saves the SIMD state on it; with AVX-512 that is ~2.7 KiB per level and
// levels nest (syscall, then a timer IRQ while it sleeps, then a page fault
// in the kernel), so 16 KiB would leave only ~7 KiB for the C code. 32 KiB.
#define KERNEL_STACK_SIZE 0x8000

// Process states
typedef enum {
    PROCESS_READY = 0,      // Ready to run
    PROCESS_RUNNING,        // Currently executing
    PROCESS_WAITING,        // Waiting (sleeping or blocked)
    PROCESS_PAUSED,         // Paused (won't be scheduled)
    PROCESS_ZOMBIE,         // Finished but not cleaned up
    PROCESS_TERMINATED      // Fully terminated
} process_state_t;

// ===========================================
// PROCESS PRIVILEGE / USER LEVEL
// ===========================================
//
// Classification of *who* a process belongs to - the kernel itself
// (drivers, the terminal, the scheduler's own housekeeping processes)
// versus a user-loaded .run program (see elfloader.c / runcommand.c).
//
// User processes enter through CPL3 with a private PML4 root, user GDT
// segments, a TSS kernel stack, and an iretq transition. Their ELF image
// and stack use process-owned physical pages and are reclaimed on exit.
//
// This classification gives the scheduler, process listings, and syscall
// policy a stable place to ask "is this a program someone ran, or part of the
// kernel itself" - e.g. to eventually restrict which syscalls a user
// process may issue - without guessing from the process name string.
typedef enum {
    PROC_PRIVILEGE_KERNEL = 0,   // Kernel-owned process (drivers, terminal, etc)
    PROC_PRIVILEGE_USER   = 1,   // A loaded .run program (see runcommand.c)
} process_privilege_t;

struct user_heap_allocation;

// Process control block
typedef struct process {
    uint64_t pid;                      // Process ID
    char name[MAX_PROCESS_NAME_LEN];   // Process name
    process_state_t state;             // Current state

    // Register state (for context switching)
    uint64_t regs[9];                  // RBX, RBP, R12-R15, RSP, RIP, RFLAGS

    // Memory management
    uint64_t pml4;                     // Per-process PML4 root (physical address)
    uint64_t* kernel_stack;            // Kernel stack pointer used for CPL0 context
    uint64_t* user_stack;              // User stack pointer for future ring3 entry path

    // Timing
    uint64_t wake_time_ms;             // When to wake if sleeping (0 = not sleeping)
    uint64_t cpu_time_ms;              // Total CPU time used
    uint64_t creation_time_ms;         // When process was created

    // Linked list
    struct process* next;              // Next process in list

    // Entry point used by the process trampoline. For user processes this
    // is the actual user image entry and is entered through iretq.
    //
    // IMPORTANT: this field is appended at the very END of the struct
    // on purpose. context_switch.asm indexes into this struct using
    // hard-coded byte offsets (regs at 0x90, pml4 at 0xD8, kernel_stack
    // at 0xE0). No field before `next` may ever move, grow, or shrink
    // without updating that assembly to match. Adding a field after
    // all of them is safe.
    void (*entry_point)();

    // ===========================================
    // PER-CPU MLFQ SCHEDULER FIELDS
    // ===========================================
    // Appended here for the same reason entry_point is last: nothing
    // above this line may move without touching context_switch.asm.
    // These are only ever read/written by scheduler.c (and its
    // dequeue/enqueue helpers called from proc.c / prochandler.c) -
    // see scheduler.h.
    uint32_t sched_level;        // MLFQ level: SCHED_LEVEL_INTERACTIVE..BACKGROUND
    uint32_t sched_cpu;          // Which per-CPU run queue this process belongs to
    uint32_t sched_ticks_used;   // Ticks consumed in the current dispatch, for demotion
    struct process* rq_next;     // Intrusive next pointer for the per-CPU ready queue.
                                  // Deliberately separate from `next` above, which
                                  // remains the global creation/cleanup list link.

    // Privilege classification - see process_privilege_t above. Safe
    // to append here for the same struct-layout reason as every other
    // field below `next`: context_switch.asm never touches anything
    // past kernel_stack, so this struct can keep growing after it
    // without any assembly changes.
    process_privilege_t privilege;

    // Set when the kernel stack came from the page pool instead of the
    // heap; the scheduler frees it accordingly.
    bool kernel_stack_page_backed;
    size_t kernel_stack_pages;
    // argv/argc for a user process's entry point, consumed by
    // proc_enter_ring3() via proc_trampoline(). Set by run_launch_file()
    // (runcommand.c) before the process is first scheduled. Safe to
    // append here for the same struct-layout reason as every other
    // field below `next` - context_switch.asm never touches anything
    // past kernel_stack, so this struct can keep growing without any
    // assembly changes.
    uint64_t user_argc;
    char** user_argv;

    // Cooperative cleanup requested by the terminal before forced kill.
    void (*cleanup_entry)();
    uint64_t cleanup_deadline_ms;
    bool cleanup_requested;
    bool cleanup_invoked;
    struct user_heap_allocation* user_heap_allocations;
    uint8_t exit_code;
    bool crashed;
    uint8_t crash_vector;
    uintptr_t user_image_address;
    size_t user_image_size;
    uintptr_t user_stack_address;
    size_t user_stack_size;
    uint64_t parent_pid;
    bool is_window_manager;
    // Set while this process's registers and kernel stack are live on a
    // CPU. context_switch() clears it only once it has saved them and left
    // the stack, so another core must not take the process before then.
    volatile uint32_t on_cpu;
    // User threads (SYS_THREAD). A thread is a process_t of its own that
    // runs in another user process's address space: mem_owner points at
    // that process (NULL for an ordinary process). Heap tracking and user
    // pointer checks always go to the owner (proc_mem_owner()), the page
    // tables are the owner's, and the owner counts its live threads in
    // thread_count. The threads of a group run on any CPU in parallel (TLB
    // shootdown IPIs keep the shared tables coherent, tlb.h) unless the
    // 'threads1cpu' boot flag pins them to the owner's CPU. A group lives
    // and dies together: the owner exiting, or any member crashing, ends
    // them all.
    struct process* mem_owner;
    volatile uint32_t thread_count;

    // ---- C library support (SYS_FUTEX, SYS_SPAWN, ...; see syscall.h) ----
    // FS base: the thread's TLS pointer, loaded when it is switched to
    // (scheduler.c). Only user processes have one.
    uint64_t fs_base;
    // A thread's exit futex (SYS_THREAD_CREATE_EX): the address of a
    // uint32_t in its owner's memory, set to 0 and woken once it ends.
    uint64_t exit_futex;
    // Its entry in a wait queue while it sleeps in waitq_wait().
    struct waitq_waiter* waitq;
    // Owner only (threads use their owner's): the working directory
    // ("N:/dir" on the kernel heap; NULL = the terminal's) and the
    // environment it started with (packed "A=1\0B=2\0", kernel heap).
    char* cwd;
    char* env;
    uint32_t env_len;
    // Owner only: where stdout and stderr go (spawn.c); NULL = terminal.
    struct stdio_sink* out_sink;
    struct stdio_sink* err_sink;
    struct stdio_sink* in_sink;     // what stdin reads from; NULL = nothing
    // envp for the entry point (RDX), next to user_argc/user_argv.
    char** user_envp;
    // Started by a program through SYS_SPAWN/SYS_EXEC: its parent may
    // SYS_WAIT for it, so its exit status is recorded when it is reaped.
    bool wait_record;
    // Ended by kill() rather than by exiting or crashing.
    bool killed;
    // Owner only: the address space above 4 GiB (uvm.h) - image, main
    // stack, SYS_VM mappings.
    struct uvm_space* uvm;
    // Nonzero while this process is inside a system call (syscall.c).
    volatile uint32_t in_syscall;

    // ---- multicore threads (OS-3) ----
    // CPU affinity mask (bit n = CPU n); 0 = any CPU. A thread only runs on
    // a CPU in its mask (scheduler.c).
    uint64_t affinity;
    // Best MLFQ level the process may sit at (SCHED_LEVEL_*): 0 = starts
    // at interactive (the default), 2 = background only.
    uint32_t sched_prio;
    // Owner only: set by whichever thread claims the program's exit or
    // crash; later ones just stop (process_exit_with_status).
    volatile uint32_t group_dying;
    // Owner only: guards user_heap_allocations and the SYS_HEAP page-table
    // entries (proc.c); a spinlock_t.
    volatile uint32_t heap_lock;
    // A Linux program's thread (lx.h); NULL for every other process.
    void* lxt;
} process_t;

// The process whose address space `p` runs in: its owner for a thread.
static inline process_t* proc_mem_owner(process_t* p) {
    return (p && p->mem_owner) ? p->mem_owner : p;
}

// Whose windows and screen the caller uses. In a program made for Minimal-OS
// they belong to the thread that made them. In a Linux program they belong to
// the whole program: Java opens a window in one thread, draws in another and
// ends the first one when it likes.
uint64_t proc_window_pid(void);

// Global process list head (defined in proc.c)
extern process_t* proc_list_head;

// Process management functions

// Creates a new PROC_PRIVILEGE_KERNEL process. Equivalent to
// proc_create_ex(file_name, entry_point, PROC_PRIVILEGE_KERNEL) - kept
// as its own entry point so every existing caller (there are many)
// keeps compiling and behaving exactly as before.
process_t* proc_create(const char* file_name, void (*entry_point)());

// Full form of proc_create() that also lets the caller set the new
// process's privilege classification up front. See process_privilege_t
// above for what this does (and does not yet) mean.
process_t* proc_create_ex(const char* file_name, void (*entry_point)(),
                          process_privilege_t privilege);

// PROC_PRIVILEGE_USER processes are created parked (PROCESS_PAUSED, on
// no run queue) so their image and stack can be mapped first. Call this
// once the address space is complete to make the process schedulable.
void proc_start(process_t* proc);

void kill(process_t* proc);
uint64_t proc_heap_bytes(process_t* proc);     // SYS_HEAP bytes a program holds
process_t* get_proc_by_name(const char* name);
process_t** get_procs(size_t* count);

// Process ID management
uint64_t get_next_pid(void);

// Kernel page table
uint64_t get_kernel_pml4(void);

// Copy a user range to process-owned physical pages and map only those pages
// as user-accessible in the process's private page-table hierarchy.
int proc_map_user_heap_range(process_t* proc, void* address, size_t length);
int proc_unmap_user_heap_range(process_t* proc, void* address, size_t length);
int proc_user_heap_track(process_t* proc, void* address, size_t size);
int proc_user_heap_contains(process_t* proc, void* address);
int proc_user_heap_contains_range(process_t* proc, const void* address,
                                  size_t length);
int proc_user_range_contains(process_t* proc, const void* address,
                             size_t length);
// The same, and for `write` the range must be writable by the program.
int proc_user_range_ok(process_t* proc, const void* address,
		       size_t length, bool write);
int proc_user_heap_untrack(process_t* proc, void* address);
int proc_user_heap_resize(process_t* proc, void* old_address,
                          void* new_address, size_t new_size);
void proc_user_heap_cleanup(process_t* proc);
void proc_destroy_address_space(process_t* proc);

// A user thread in owner's address space, started at entry(arg) on the
// stack ending at stack_top (memory the owner already has, e.g. its heap).
// Returns the thread's pid, 0 when owner is not a user process or the
// arguments are invalid. (A pid, not a pointer: the thread may run, end and
// be freed on another CPU before the caller looks at it.)
uint64_t proc_create_thread(process_t* owner, uint64_t entry,
                            uint64_t stack_top, uint64_t arg);
// The same, with the thread's FS base (TLS pointer; canonical lower half)
// and an exit futex (0, or an aligned uint32_t in owner's memory that is
// set to 0 and woken when the thread ends). See SYS_THREAD_CREATE_EX.
uint64_t proc_create_thread_ex(process_t* owner, uint64_t entry,
                               uint64_t stack_top, uint64_t arg,
                               uint64_t fs_base, uint64_t exit_futex);
// A thread of a Linux program; its registers are in `lxt` (lx.h), which
// belongs to the thread from here on, also when this returns 0.
uint64_t proc_create_lx_thread(process_t* owner, uint64_t fs_base,
                               uint64_t exit_futex, void* lxt);
// Ends every thread of `owner` (not owner itself, not the caller).
void proc_kill_threads(process_t* owner);
// Waits until none of owner's threads is on a CPU (call after
// proc_kill_threads, before freeing the address space).
void proc_wait_threads_off_cpu(process_t* owner);
// Ends p's whole group: its owner and all the owner's threads.
void proc_kill_group(process_t* p);

// Helper functions (from string.h but needed here)
void hex_to_str(uint64_t value, char* out);
void uint_to_str(uint64_t value, char* out);

#endif // PROC_H