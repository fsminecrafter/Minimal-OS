#ifndef LX_INT_H
#define LX_INT_H

// What the files of src/impl/lx share.

#include "x86_64/lx.h"
#include "x86_64/proc.h"
#include "x86_64/scheduler.h"
#include "x86_64/spinlock.h"
#include "x86_64/waitq.h"
#include "x86_64/allocator.h"
#include "x86_64/minimafs.h"
#include "x86_64/uvm.h"
#include "x86_64/clock.h"
#include "string.h"
#include "serial.h"
#include "time.h"
#include "graphics.h"
#include "x86_64/spawn.h"

// ---- Linux's numbers
#define LX_EPERM 1
#define LX_ENOENT 2
#define LX_ESRCH 3
#define LX_EINTR 4
#define LX_EIO 5
#define LX_ENOEXEC 8
#define LX_EBADF 9
#define LX_ECHILD 10
#define LX_EAGAIN 11
#define LX_ENOMEM 12
#define LX_EACCES 13
#define LX_EFAULT 14
#define LX_EBUSY 16
#define LX_EEXIST 17
#define LX_EXDEV 18
#define LX_ENODEV 19
#define LX_ENOTDIR 20
#define LX_EISDIR 21
#define LX_EINVAL 22
#define LX_EMFILE 24
#define LX_ENOTTY 25
#define LX_EFBIG 27
#define LX_ENOSPC 28
#define LX_ESPIPE 29
#define LX_EROFS 30
#define LX_EPIPE 32
#define LX_ERANGE 34
#define LX_ENAMETOOLONG 36
#define LX_ENOSYS 38
#define LX_ENOTEMPTY 39
#define LX_ENODATA 61
#define LX_ENOTSOCK 88
#define LX_EOPNOTSUPP 95
#define LX_EAFNOSUPPORT 97
#define LX_ETIMEDOUT 110
// Never seen by a program: the call is run again, or answers EINTR, depending
// on the signal that interrupted it.
#define LX_ERESTART 512

#define LX_O_ACCMODE 3
#define LX_O_WRONLY 1
#define LX_O_RDWR 2
#define LX_O_CREAT 0100
#define LX_O_EXCL 0200
#define LX_O_TRUNC 01000
#define LX_O_APPEND 02000
#define LX_O_NONBLOCK 04000
#define LX_O_DIRECTORY 0200000
#define LX_O_CLOEXEC 02000000
#define LX_O_PATH 010000000

#define LX_POLLIN 1
#define LX_POLLOUT 4
#define LX_POLLERR 8
#define LX_POLLHUP 16
#define LX_POLLNVAL 32

#define LX_PATH 1024
#define LX_MAX_FDS 1024
#define LX_IO_CHUNK (64u * 1024u)
// How much of a small transfer goes through the stack instead of the heap.
#define LX_STACK_BUF 1024u

// ---- files
typedef enum {
    LX_FILE, LX_DIR,
    LX_MEM,                         // contents in memory: /proc files, files deleted while open
    LX_NULL, LX_ZERO, LX_RANDOM,
    LX_STDIN, LX_STDOUT,
    LX_PIPE,                        // one end of a pipe, or of a socketpair
    LX_EVENT, LX_EPOLL,
} lx_kind_t;

typedef struct lx_pipe {
    spinlock_t lock;
    uint8_t* ring;
    uint32_t head, used;
    volatile int readers, writers;
} lx_pipe_t;

typedef struct lx_epoll_item {
    struct lx_epoll_item* next;
    struct lx_file* file;
    int fd;
    uint32_t events;
    uint64_t data;
    bool disabled;                  // EPOLLONESHOT has fired
} lx_epoll_item_t;

// What an open file leads to. Every open of the same path shares one.
typedef struct lx_node {
    lx_kind_t kind;
    volatile int refs;
    spinlock_t lock;                // contents; held without ever sleeping
    bool listed;                    // in the list of open paths
    struct lx_node* next;
    char* kpath;                    // "0:/dir/file", or NULL
    char* lpath;                    // "/dir/file", or what /proc/self/fd shows
    // LX_FILE: opened when it is first used, and for writing when it is
    // first written (MinimaFS then keeps it in memory until it is closed).
    minimafs_file_handle_t* handle;
    bool handle_writes;
    // LX_MEM
    uint8_t* mem;
    uint64_t mem_size, mem_room;
    // the others
    lx_pipe_t *in, *out;            // LX_PIPE: what it reads from and writes to
    uint64_t count;                 // LX_EVENT; LX_STDOUT: 1 or 2
    bool semaphore;
    lx_epoll_item_t* items;
} lx_node_t;

// An open file: what open() makes, and dup() and threads share.
typedef struct lx_file {
    volatile int refs;
    lx_node_t* node;
    volatile uint32_t flags;        // O_*
    uint64_t pos;
    minimafs_dir_entry_t* dir;      // a folder being listed: taken at the first look
    uint32_t dir_count;
} lx_file_t;

// ---- signals
#define LX_NSIG 64
#define LX_SIG(n) (1ull << ((n) - 1))
typedef struct {
    uint64_t handler, flags, restorer, mask;
} lx_sigaction_t;
typedef struct {
    int32_t code;
    uint32_t pid;
    uint64_t value;
} lx_siginfo_small_t;
typedef struct {
    volatile uint64_t set;
    lx_siginfo_small_t info[LX_NSIG + 1];
} lx_pending_t;

// ---- programs and threads
typedef struct lx_proc {
    process_t* owner;
    spinlock_t lock;                // fds, actions, pending, brk
    lx_file_t* fds[LX_MAX_FDS];
    uint8_t cloexec[LX_MAX_FDS];
    lx_sigaction_t actions[LX_NSIG + 1];
    lx_pending_t pending;           // for any thread
    volatile uint32_t exiting;
    int exit_code;
    uint64_t brk_start, brk_end;
    uint32_t umask;
    bool trace;                     // LX_TRACE=1: every system call to the kernel log
    char exe[LX_PATH];              // as the program sees it
    char* cmdline;
    uint32_t cmdline_len;
    char* environ;
    uint32_t environ_len;
    uint64_t stack_start;
    volatile int live;              // threads besides the first
    uint8_t* auxv;
    uint32_t auxv_len;
    struct lx_proc* next_orphan;
} lx_proc_t;

typedef struct lx_thread {
    process_t* proc;
    lx_proc_t* prog;
    bool first;                     // the program's process itself
    uint64_t start[20];             // first registers: syscall_regs_t, then the CPU's frame
    uint64_t mask;                  // blocked signals
    uint64_t saved_mask;            // sigsuspend: the mask to go back to
    bool restore_mask;
    lx_pending_t pending;
    uint64_t alt_sp, alt_size;
    uint32_t alt_flags;
    // What it sleeps on, for whoever has to wake it early.
    const void* wait_space;
    uint64_t wait_key;
    int64_t restart_nr;             // the call to run again, or -1
    char name[16];
    uint64_t parent_tid;            // where clone() wants the number, or 0
    uint64_t child_tid;
} lx_thread_t;

static inline lx_thread_t* lx_self(void) { return (lx_thread_t*)current_process->lxt; }
static inline lx_proc_t* lx_prog(void) { return lx_self()->prog; }

// ---- the program's memory. Kernel code here never touches it directly.
static inline bool lx_get(void* dst, uint64_t user, size_t len) {
    return !len || uvm_user_read(current_process, user, dst, len);
}
static inline bool lx_put(uint64_t user, const void* src, size_t len) {
    return !len || uvm_user_write(current_process, user, src, len);
}
// A string of less than `max` bytes. 0, -EFAULT or -ENAMETOOLONG.
int lx_get_str(char* dst, uint64_t user, size_t max);

// ---- waiting (lx_core.c)
// Sleeps on (space, key) while fn(ctx) holds. 0 after a wake-up or when fn
// says no, -ETIMEDOUT at `deadline_ns` (monotonic; 0 = never), -EINTR when a
// signal wants to be handled. Callers look at their condition again.
int lx_wait(const void* space, uint64_t key, waitq_should_sleep_fn fn, void* ctx, uint64_t deadline_ns);
// For everything poll() can wait for: wakes all who wait in one.
void lx_poll_wake(void);
int lx_poll_sleep(uint32_t seen, uint64_t deadline_ns);
uint32_t lx_poll_seen(void);
// A time of Linux (struct timespec) in ns. False: bad address or values.
bool lx_get_time(uint64_t user, uint64_t* ns);
void lx_wake_thread(process_t* thread);

// ---- lx_signal.c
bool lx_has_signal(lx_thread_t* t);
// Before going back to the program: ends it, or starts a signal handler.
void lx_deliver(syscall_regs_t* regs, uint64_t* iret, void* simd);
int64_t lx_sigreturn(syscall_regs_t* regs, uint64_t* iret, void* simd);
int64_t lx_sigaction(int sig, uint64_t act, uint64_t old, uint64_t size);
int64_t lx_sigprocmask(int how, uint64_t set, uint64_t old, uint64_t size);
int64_t lx_sigpending(uint64_t set);
int64_t lx_sigsuspend(uint64_t set);
int64_t lx_sigtimedwait(uint64_t set, uint64_t info, uint64_t timeout);
int64_t lx_sigaltstack(uint64_t ss, uint64_t old, uint64_t rsp);
int64_t lx_kill(int64_t pid, int sig, int code, uint64_t value);
int64_t lx_tgkill(int64_t tgid, int64_t tid, int sig, int code, uint64_t value);
void lx_exit_group(int code) __attribute__((__noreturn__));
void lx_thread_exit(int code) __attribute__((__noreturn__));

// ---- lx_mem.c
int64_t lx_mmap(uint64_t addr, uint64_t len, uint64_t prot, uint64_t flags, int fd, uint64_t off);
int64_t lx_munmap(uint64_t addr, uint64_t len);
int64_t lx_mprotect(uint64_t addr, uint64_t len, uint64_t prot);
int64_t lx_madvise(uint64_t addr, uint64_t len, int advice);
int64_t lx_mremap(uint64_t old, uint64_t old_len, uint64_t new_len, uint64_t flags, uint64_t addr);
int64_t lx_mincore(uint64_t addr, uint64_t len, uint64_t vec);
int64_t lx_brk(uint64_t addr);

// ---- lx_file.c
lx_node_t* lx_node_new(lx_kind_t kind, const char* name);
lx_node_t* lx_node_open(const char* kpath, const char* lpath);
int64_t lx_node_write(lx_node_t* n, uint64_t off, const void* buf, uint32_t len);
uint64_t lx_node_size(lx_node_t* n);
lx_file_t* lx_fd_get(int fd);       // with a reference
void lx_file_put(lx_file_t* f);
void lx_close_all(lx_proc_t* p);
void lx_stdio_open(lx_proc_t* p);
// Where a Linux path is on the disk ("0:/linux/lib64/..."). False: nowhere.
bool lx_find(const char* lpath, char* kpath);
bool lx_cwd(char* out);             // LX_PATH bytes
void lx_path_to_linux(const char* kpath, char* out);
int64_t lx_file_call(uint64_t nr, const uint64_t a[6], bool* mine);

// ---- lx_virt.c
// What a path under /proc, /sys or /dev is: a new node, or NULL.
lx_node_t* lx_virt_open(const char* lpath, bool* is_virtual);
// Its kind without opening it (stat): -1 when it does not exist.
int lx_virt_kind(const char* lpath, bool* is_virtual);
int64_t lx_virt_readlink(const char* lpath, char* out, size_t room);
// The names in a virtual folder; the caller frees the list.
uint32_t lx_virt_list(const char* lpath, minimafs_dir_entry_t** out);
uint32_t lx_cpu_count(void);

#endif // LX_INT_H
