// src/impl/lx/lx_file.c - paths, open files, pipes, poll and epoll for Linux
// programs (see lx.h)
#include "lx_int.h"
#include "fspaths.h"
#include "timeconv.h"
#include "x86_64/random.h"
#include "x86_64/spawn.h"

/* ================================================================ nodes */

// Lock order: a space's lock (uvm.c), then g_nodes_lock. A node's own lock
// is taken without either, and nothing is waited for while it is held.
static spinlock_t g_nodes_lock = SPINLOCK_INIT;
static lx_node_t* g_nodes;              // by path, so that two opens share one
static lx_node_t* g_orphan_nodes;       // let go where no disk may be used

static char* dup_str(const char* s) {
    size_t n = strlen(s) + 1;
    char* d = (char*)alloc_unzeroed(n);
    if (d) memcpy(d, s, n);
    return d;
}

lx_node_t* lx_node_new(lx_kind_t kind, const char* name) {
    lx_node_t* n = (lx_node_t*)alloc(sizeof(*n));
    if (!n) return NULL;
    n->kind = kind;
    n->refs = 1;
    n->lpath = name ? dup_str(name) : NULL;
    return n;
}

// The node of a file on the disk, which exists.
lx_node_t* lx_node_open(const char* kpath, const char* lpath) {
    uint64_t flags = spinlock_acquire(&g_nodes_lock);
    for (lx_node_t* n = g_nodes; n; n = n->next) {
        if (strcmp(n->kpath, kpath) == 0) {
            n->refs++;
            spinlock_release(&g_nodes_lock, flags);
            return n;
        }
    }
    spinlock_release(&g_nodes_lock, flags);

    lx_node_t* n = lx_node_new(LX_FILE, lpath);
    if (!n) return NULL;
    n->kpath = dup_str(kpath);
    if (!n->kpath || !n->lpath) { lx_node_put(n); return NULL; }
    flags = spinlock_acquire(&g_nodes_lock);
    for (lx_node_t* o = g_nodes; o; o = o->next) {
        if (strcmp(o->kpath, kpath) == 0) {     // another thread was faster
            o->refs++;
            spinlock_release(&g_nodes_lock, flags);
            lx_node_put(n);
            return o;
        }
    }
    n->listed = true;
    n->next = g_nodes;
    g_nodes = n;
    spinlock_release(&g_nodes_lock, flags);
    return n;
}

static void unlist_locked(lx_node_t* n) {
    if (!n->listed) return;
    for (lx_node_t** link = &g_nodes; *link; link = &(*link)->next)
        if (*link == n) { *link = n->next; break; }
    n->listed = false;
    n->next = NULL;
}

// Ends the node's reading or writing side.
static void pipe_close(lx_node_t* n, bool writing) {
    lx_pipe_t* p = writing ? n->out : n->in;
    if (!p) return;
    uint64_t flags = spinlock_acquire(&p->lock);
    if (writing) { p->writers = 0; n->out = NULL; }
    else { p->readers = 0; n->in = NULL; }
    bool last = !p->readers && !p->writers;
    spinlock_release(&p->lock, flags);
    if (last) {
        free_mem(p->ring);
        free_mem(p);
    } else {
        waitq_wake(p, writing ? 0 : 1, UINT32_MAX);
        lx_poll_wake();
    }
}

static void node_free(lx_node_t* n) {
    if (n->handle) minimafs_close(n->handle);
    if (n->mem) free_mem(n->mem);
    if (n->kpath) free_mem(n->kpath);
    if (n->lpath) free_mem(n->lpath);
    while (n->items) {
        lx_epoll_item_t* next = n->items->next;
        free_mem(n->items);
        n->items = next;
    }
    pipe_close(n, false);
    pipe_close(n, true);
    free_mem(n);
}

void lx_node_get(lx_node_t* n) { __atomic_add_fetch(&n->refs, 1, __ATOMIC_SEQ_CST); }

static bool node_drop(lx_node_t* n) {
    uint64_t flags = spinlock_acquire(&g_nodes_lock);
    bool last = __atomic_sub_fetch(&n->refs, 1, __ATOMIC_SEQ_CST) == 0;
    if (last) unlist_locked(n);
    spinlock_release(&g_nodes_lock, flags);
    return last;
}

void lx_node_put(lx_node_t* n) { if (n && node_drop(n)) node_free(n); }

void lx_node_put_noio(lx_node_t* n) {
    if (!n || !node_drop(n)) return;
    uint64_t flags = spinlock_acquire(&g_nodes_lock);
    n->next = g_orphan_nodes;
    g_orphan_nodes = n;
    spinlock_release(&g_nodes_lock, flags);
}

static void flush_orphan_nodes(void) {
    uint64_t flags = spinlock_acquire(&g_nodes_lock);
    lx_node_t* n = g_orphan_nodes;
    g_orphan_nodes = NULL;
    spinlock_release(&g_nodes_lock, flags);
    while (n) {
        lx_node_t* next = n->next;
        node_free(n);
        n = next;
    }
}

// The caller holds the node's lock.
static minimafs_file_handle_t* node_handle(lx_node_t* n, bool write) {
    if (n->handle && (!write || n->handle_writes)) return n->handle;
    if (n->handle) { minimafs_close(n->handle); n->handle = NULL; }
    n->handle = minimafs_open(n->kpath, !write);
    n->handle_writes = write;
    return n->handle;
}

static bool mem_reserve(lx_node_t* n, uint64_t size) {
    if (size <= n->mem_room) return true;
    uint64_t room = n->mem_room + n->mem_room / 2;
    if (room < size) room = size;
    if (room < 256) room = 256;
    uint8_t* bigger = (uint8_t*)alloc_unzeroed(room);
    if (!bigger) return false;
    if (n->mem) { memcpy(bigger, n->mem, n->mem_size); free_mem(n->mem); }
    n->mem = bigger;
    n->mem_room = room;
    return true;
}

uint32_t lx_node_read(lx_node_t* n, uint64_t off, void* buf, uint32_t len) {
    uint32_t got = 0;
    uint64_t flags = spinlock_acquire(&n->lock);
    if (n->kind == LX_MEM) {
        if (off < n->mem_size) {
            got = n->mem_size - off < len ? (uint32_t)(n->mem_size - off) : len;
            memcpy(buf, n->mem + off, got);
        }
    } else if (n->kind == LX_FILE) {
        minimafs_file_handle_t* h = node_handle(n, false);
        if (h && off < minimafs_size(h) && minimafs_seek(h, (uint32_t)off))
            got = minimafs_read(h, buf, len);
    }
    spinlock_release(&n->lock, flags);
    return got;
}

uint64_t lx_node_size(lx_node_t* n) {
    uint64_t size = 0;
    uint64_t flags = spinlock_acquire(&n->lock);
    if (n->kind == LX_MEM) size = n->mem_size;
    else if (n->kind == LX_FILE) {
        minimafs_file_handle_t* h = node_handle(n, false);
        if (h) size = minimafs_size(h);
    }
    spinlock_release(&n->lock, flags);
    return size;
}

// The caller holds the node's lock.
static int resize_locked(lx_node_t* n, uint64_t size) {
    if (size > 0xFFFF0000u) return -LX_EFBIG;
    if (n->kind == LX_MEM) {
        if (!mem_reserve(n, size)) return -LX_ENOSPC;
        if (size > n->mem_size) memset(n->mem + n->mem_size, 0, size - n->mem_size);
        n->mem_size = size;
        return 0;
    }
    if (n->kind != LX_FILE) return -LX_EINVAL;
    minimafs_file_handle_t* h = node_handle(n, true);
    if (!h) return -LX_EIO;
    return minimafs_truncate(h, (uint32_t)size) ? 0 : -LX_ENOSPC;
}

static int node_resize(lx_node_t* n, uint64_t size) {
    uint64_t flags = spinlock_acquire(&n->lock);
    int r = resize_locked(n, size);
    spinlock_release(&n->lock, flags);
    return r;
}

// off == UINT64_MAX: at the end (O_APPEND). Returns the bytes written.
int64_t lx_node_write(lx_node_t* n, uint64_t off, const void* buf, uint32_t len) {
    int64_t result;
    uint64_t flags = spinlock_acquire(&n->lock);
    if (n->kind == LX_MEM) {
        if (off == UINT64_MAX) off = n->mem_size;
        result = off + len > n->mem_size ? resize_locked(n, off + len) : 0;
        if (!result) { memcpy(n->mem + off, buf, len); result = len; }
    } else {
        minimafs_file_handle_t* h = node_handle(n, true);
        result = -LX_EIO;
        if (h) {
            if (off == UINT64_MAX) off = minimafs_size(h);
            result = off > minimafs_size(h) ? resize_locked(n, off) : 0;
            if (!result) {
                minimafs_seek(h, (uint32_t)off);
                uint32_t done = minimafs_write(h, buf, len);
                result = done == len ? (int64_t)len : -LX_ENOSPC;
            }
        }
    }
    spinlock_release(&n->lock, flags);
    return result;
}

// Stores what was written; the file stays open.
static int node_sync(lx_node_t* n) {
    int r = 0;
    uint64_t flags = spinlock_acquire(&n->lock);
    if (n->kind == LX_FILE && n->handle && n->handle_writes) {
        if (!minimafs_close(n->handle)) r = -LX_EIO;
        n->handle = NULL;
    }
    spinlock_release(&n->lock, flags);
    return r;
}

static lx_node_t* node_find(const char* kpath) {
    uint64_t flags = spinlock_acquire(&g_nodes_lock);
    lx_node_t* n = g_nodes;
    while (n && strcmp(n->kpath, kpath) != 0) n = n->next;
    if (n) n->refs++;
    spinlock_release(&g_nodes_lock, flags);
    return n;
}

// The path goes away while programs have the file open: they keep its
// contents, in memory.
static void node_detach(const char* kpath) {
    lx_node_t* n = node_find(kpath);
    if (!n) return;
    uint64_t flags = spinlock_acquire(&n->lock);
    if (n->kind == LX_FILE) {
        minimafs_file_handle_t* h = node_handle(n, false);
        uint64_t size = h ? minimafs_size(h) : 0;
        if (h && mem_reserve(n, size)) {
            minimafs_seek(h, 0);
            n->mem_size = minimafs_read(h, n->mem, (uint32_t)size);
        }
        if (h) {
            h->modified = false;            // nothing goes back to the disk
            minimafs_close(h);
        }
        n->handle = NULL;
        n->kind = LX_MEM;
    }
    spinlock_release(&n->lock, flags);
    flags = spinlock_acquire(&g_nodes_lock);
    unlist_locked(n);
    spinlock_release(&g_nodes_lock, flags);
    lx_node_put(n);
}

/* ================================================================ paths */

typedef struct {
    bool virt;                      // under /proc, /sys or /dev, or /mnt itself
    char lpath[LX_PATH];            // "/dir/file"
    char kpath[LX_PATH];            // "0:/dir/file" (unless virt)
} lx_target_t;

int lx_get_str(char* dst, uint64_t user, size_t max) {
    size_t at = 0;
    while (at < max) {
        size_t n = UVM_PAGE_SIZE - ((user + at) & (UVM_PAGE_SIZE - 1));
        if (n > 64) n = 64;
        if (n > max - at) n = max - at;
        if (!lx_get(dst + at, user + at, n)) return -LX_EFAULT;
        for (size_t i = 0; i < n; i++) if (!dst[at + i]) return 0;
        at += n;
    }
    return -LX_ENAMETOOLONG;
}

static bool starts(const char* s, const char* with) {
    size_t n = strlen(with);
    return strncmp(s, with, n) == 0 && (s[n] == '/' || !s[n]);
}

// The number of a drive in "N:/..." or "N:", or -1; *rest is what follows the colon.
static int drive_prefix(const char* s, const char** rest) {
    int d = 0, n = 0;
    while (s[n] >= '0' && s[n] <= '9' && n < 3) d = d * 10 + (s[n++] - '0');
    if (!n || s[n] != ':' || (s[n + 1] && s[n + 1] != '/')) return -1;
    *rest = s + n + 1;
    return d;
}

// "0:/x" is "/x" for a Linux program, "1:/x" is "/mnt/1/x". Other text is
// copied as it is. `out` holds LX_PATH bytes.
void lx_path_to_linux(const char* kpath, char* out) {
    const char* rest;
    int d = drive_prefix(kpath, &rest);
    if (d < 0) snprintf(out, LX_PATH, "%s", kpath);
    else if (d == 0) snprintf(out, LX_PATH, "%s", *rest ? rest : "/");
    else snprintf(out, LX_PATH, "/mnt/%d%s", d, strcmp(rest, "/") == 0 ? "" : rest);
}

// The working directory as the program knows it: what is under 0:/linux is at
// the root for it (find_on_disk).
bool lx_cwd(char* out) {
    char* k = (char*)alloc_unzeroed(LX_PATH);
    bool ok = k && proc_resolve_path(current_process, ".", k);
    if (ok) lx_path_to_linux(strncmp(k, "0:/linux/", 9) == 0 ? k + 8 : k, out);
    if (k) free_mem(k);
    return ok;
}

// Appends the parts of `p` to the clean path in `out`. False: too long.
static bool add_parts(char* out, const char* p) {
    size_t len = strlen(out);
    while (*p) {
        while (*p == '/') p++;
        const char* s = p;
        while (*p && *p != '/') p++;
        size_t n = (size_t)(p - s);
        if (!n || (n == 1 && s[0] == '.')) continue;
        if (n == 2 && s[0] == '.' && s[1] == '.') {
            while (len > 1 && out[len - 1] != '/') len--;
            if (len > 1) len--;
            out[len] = 0;
            continue;
        }
        if (len + n + 2 > LX_PATH) return false;
        if (len > 1) out[len++] = '/';
        memcpy(out + len, s, n);
        len += n;
        out[len] = 0;
    }
    return true;
}

// Where a Linux path is on the disk. The files every Linux program expects
// (libc, /etc) are under 0:/linux; what is not there is looked for on the
// drive itself.
static void find_on_disk(lx_target_t* t) {
    if (starts(t->lpath, "/mnt") && t->lpath[4]) {
        const char* p = t->lpath + 5;
        int d = 0, n = 0;
        while (p[n] >= '0' && p[n] <= '9' && n < 3) d = d * 10 + (p[n++] - '0');
        if (n && (!p[n] || p[n] == '/')) {
            snprintf(t->kpath, sizeof(t->kpath), "%d:%s", d, p[n] ? p + n : "/");
            return;
        }
    }
    if (strcmp(t->lpath, "/") == 0) { strcpy(t->kpath, "0:/"); return; }
    if (starts(t->lpath, "/linux") ||
        snprintf(t->kpath, sizeof(t->kpath), "0:/linux%s", t->lpath) >= (int)sizeof(t->kpath) ||
        !minimafs_exists(t->kpath)) {
        // For something new: wherever its folder is, the drive first.
        if (snprintf(t->kpath, sizeof(t->kpath), "0:%s", t->lpath) >= (int)sizeof(t->kpath)) return;
        if (minimafs_exists(t->kpath)) return;
        char* slash = strrchr(t->kpath, '/');
        if (slash && slash - t->kpath > 2) {
            *slash = 0;
            bool there = minimafs_is_dir(t->kpath);
            *slash = '/';
            if (!there && strlen(t->lpath) + 9 <= sizeof(t->kpath)) {
                snprintf(t->kpath, sizeof(t->kpath), "0:/linux%s", t->lpath);
                slash = strrchr(t->kpath, '/');
                *slash = 0;
                there = minimafs_is_dir(t->kpath);
                *slash = '/';
                if (!there) snprintf(t->kpath, sizeof(t->kpath), "0:%s", t->lpath);
            }
        }
    }
}

bool lx_find(const char* lpath, char* kpath) {
    lx_target_t* t = (lx_target_t*)alloc_unzeroed(sizeof(*t));
    bool ok = t && strlen(lpath) < LX_PATH;
    if (ok) {
        strcpy(t->lpath, lpath);
        find_on_disk(t);
        ok = minimafs_exists(t->kpath);
        strcpy(kpath, t->kpath);
    }
    if (t) free_mem(t);
    return ok;
}

// The path a program passed, relative to `dirfd`. The caller frees *out.
static int resolve(int dirfd, uint64_t user, bool empty_ok, lx_target_t** out) {
    lx_target_t* t = (lx_target_t*)alloc_unzeroed(sizeof(*t));
    char* in = (char*)alloc_unzeroed(LX_PATH);
    int err = !t || !in ? -LX_ENOMEM : lx_get_str(in, user, LX_PATH);
    if (!err && !*in && !empty_ok) err = -LX_ENOENT;
    if (!err) {
        const char* rest;
        t->virt = false;
        strcpy(t->lpath, "/");
        if (drive_prefix(in, &rest) >= 0) {
            lx_path_to_linux(in, t->kpath);
            add_parts(t->lpath, t->kpath);
        } else {
            if (*in != '/') {
                if (dirfd == -100) {
                    if (lx_cwd(t->kpath)) add_parts(t->lpath, t->kpath);
                } else {
                    lx_file_t* f = lx_fd_get(dirfd);
                    if (!f) err = -LX_EBADF;
                    else if (f->node->kind != LX_DIR) err = -LX_ENOTDIR;
                    else add_parts(t->lpath, f->node->lpath);
                    if (f) lx_file_put(f);
                }
            }
            if (!err && !add_parts(t->lpath, in)) err = -LX_ENAMETOOLONG;
        }
    }
    if (!err) {
        // /proc/self/exe and the like lead to real files.
        int64_t n = starts(t->lpath, "/proc") ? lx_virt_readlink(t->lpath, in, LX_PATH) : -1;
        if (n > 0 && in[0] == '/') strcpy(t->lpath, in);
        t->virt = starts(t->lpath, "/proc") || starts(t->lpath, "/sys") || starts(t->lpath, "/dev") ||
                  strcmp(t->lpath, "/mnt") == 0;
        if (!t->virt) find_on_disk(t);
    }
    if (in) free_mem(in);
    if (err) { if (t) free_mem(t); return err; }
    *out = t;
    return 0;
}

static bool root_of_drive(const char* kpath) {
    const char* c = strchr(kpath, ':');
    return c && c[1] == '/' && !c[2];
}

static bool disk_is_dir(const char* kpath) { return root_of_drive(kpath) || minimafs_is_dir(kpath); }

/* ================================================= open files and their numbers */

void lx_file_put(lx_file_t* f) {
    if (!f || __atomic_sub_fetch(&f->refs, 1, __ATOMIC_SEQ_CST) != 0) return;
    if (f->dir) free_mem(f->dir);
    lx_node_put(f->node);
    free_mem(f);
}

lx_file_t* lx_fd_get(int fd) {
    if (fd < 0 || fd >= LX_MAX_FDS) return NULL;
    lx_proc_t* p = lx_prog();
    uint64_t flags = spinlock_acquire(&p->lock);
    lx_file_t* f = p->fds[fd];
    if (f) __atomic_add_fetch(&f->refs, 1, __ATOMIC_SEQ_CST);
    spinlock_release(&p->lock, flags);
    return f;
}

// Takes over the caller's reference to the node, also on failure.
static lx_file_t* file_new(lx_node_t* n, uint32_t oflags) {
    if (!n) return NULL;
    lx_file_t* f = (lx_file_t*)alloc(sizeof(*f));
    if (!f) { lx_node_put(n); return NULL; }
    f->refs = 1;
    f->node = n;
    f->flags = oflags;
    return f;
}

// Gives the file the lowest free number from `from` on, and takes over the
// caller's reference.
static int fd_install(lx_file_t* f, int from, bool cloexec) {
    if (!f) return -LX_ENOMEM;
    lx_proc_t* p = lx_prog();
    uint64_t flags = spinlock_acquire(&p->lock);
    int fd = from;
    while (fd < LX_MAX_FDS && p->fds[fd]) fd++;
    if (fd < LX_MAX_FDS) { p->fds[fd] = f; p->cloexec[fd] = cloexec; }
    spinlock_release(&p->lock, flags);
    if (fd < LX_MAX_FDS) return fd;
    lx_file_put(f);
    return -LX_EMFILE;
}

// A closed file is no longer watched by this program's epolls.
static void epoll_forget(lx_proc_t* p, int fd, lx_file_t* f) {
    for (int i = 0; i < LX_MAX_FDS; i++) {
        uint64_t flags = spinlock_acquire(&p->lock);
        lx_node_t* n = p->fds[i] && p->fds[i]->node->kind == LX_EPOLL ? p->fds[i]->node : NULL;
        if (n) lx_node_get(n);
        spinlock_release(&p->lock, flags);
        if (!n) continue;
        lx_epoll_item_t* gone = NULL;
        flags = spinlock_acquire(&n->lock);
        for (lx_epoll_item_t** link = &n->items; *link; link = &(*link)->next)
            if ((*link)->fd == fd && (*link)->file == f) { gone = *link; *link = gone->next; break; }
        spinlock_release(&n->lock, flags);
        if (gone) free_mem(gone);
        lx_node_put(n);
    }
}

static int fd_close(int fd) {
    if (fd < 0 || fd >= LX_MAX_FDS) return -LX_EBADF;
    lx_proc_t* p = lx_prog();
    uint64_t flags = spinlock_acquire(&p->lock);
    lx_file_t* f = p->fds[fd];
    p->fds[fd] = NULL;
    spinlock_release(&p->lock, flags);
    if (!f) return -LX_EBADF;
    lx_kind_t k = f->node->kind;
    if (k >= LX_STDIN) epoll_forget(p, fd, f);
    lx_file_put(f);
    return 0;
}

void lx_close_all(lx_proc_t* p) {
    for (int fd = 0; fd < LX_MAX_FDS; fd++) {
        uint64_t flags = spinlock_acquire(&p->lock);
        lx_file_t* f = p->fds[fd];
        p->fds[fd] = NULL;
        spinlock_release(&p->lock, flags);
        if (!f) continue;
        // Memory may still hold on to it: stored now all the same.
        if (f->node->kind == LX_FILE) node_sync(f->node);
        lx_file_put(f);
    }
    flush_orphan_nodes();
}

void lx_stdio_open(lx_proc_t* p) {
    for (int fd = 0; fd < 3; fd++) {
        lx_node_t* n = lx_node_new(fd ? LX_STDOUT : LX_STDIN, "/dev/tty");
        if (n) n->count = (uint64_t)fd;
        p->fds[fd] = file_new(n, fd ? LX_O_WRONLY : 0);
    }
}

/* ======================================================== reading and writing */

typedef struct { lx_pipe_t* p; bool write; } pipe_ctx_t;

static bool pipe_should_wait(void* ctx) {
    pipe_ctx_t* c = (pipe_ctx_t*)ctx;
    return c->write ? c->p->used == LX_IO_CHUNK && c->p->readers : !c->p->used && c->p->writers;
}

static int64_t pipe_io(lx_file_t* f, uint8_t* buf, uint32_t len, bool write) {
    lx_pipe_t* p = write ? f->node->out : f->node->in;
    uint32_t done = 0;
    if (!p) return write ? -LX_EPIPE : 0;           // shut down
    if (!len) return 0;
    for (;;) {
        uint32_t n = 0;
        uint64_t flags = spinlock_acquire(&p->lock);
        bool other = write ? p->readers : p->writers;
        while (done + n < len && (write ? p->used < LX_IO_CHUNK && other : p->used > 0)) {
            uint32_t at = write ? (p->head + p->used) % LX_IO_CHUNK : p->head;
            uint32_t run = LX_IO_CHUNK - at;
            uint32_t most = write ? LX_IO_CHUNK - p->used : p->used;
            if (run > most) run = most;
            if (run > len - done - n) run = len - done - n;
            if (write) { memcpy(p->ring + at, buf + done + n, run); p->used += run; }
            else { memcpy(buf + done + n, p->ring + at, run); p->head = (at + run) % LX_IO_CHUNK; p->used -= run; }
            n += run;
        }
        spinlock_release(&p->lock, flags);
        done += n;
        if (n) { waitq_wake(p, write ? 0 : 1, UINT32_MAX); lx_poll_wake(); }
        if (write ? done == len : done > 0) return done;
        if (!other) {
            if (!write) return 0;
            lx_tgkill(-1, (int64_t)current_process->pid, 13, 0, 0);     // SIGPIPE
            return done ? (int64_t)done : -LX_EPIPE;
        }
        if (f->flags & LX_O_NONBLOCK) return done ? (int64_t)done : -LX_EAGAIN;
        pipe_ctx_t c = { p, write };
        // The timeout is for the other end being closed without a wake-up.
        int r = lx_wait(p, write ? 1 : 0, pipe_should_wait, &c, clock_monotonic_ns() + 250000000ull);
        if (r == -LX_EINTR) return done ? (int64_t)done : -LX_ERESTART;
    }
}

static bool event_should_wait(void* ctx) { return ((lx_node_t*)ctx)->count == 0; }

static int64_t event_io(lx_file_t* f, uint64_t* value, bool write) {
    lx_node_t* n = f->node;
    if (write) {
        if (*value == UINT64_MAX) return -LX_EINVAL;
        uint64_t flags = spinlock_acquire(&n->lock);
        bool full = n->count > UINT64_MAX - 1 - *value;
        if (!full) n->count += *value;
        spinlock_release(&n->lock, flags);
        if (full) return -LX_EAGAIN;
        waitq_wake(n, 0, UINT32_MAX);
        lx_poll_wake();
        return 8;
    }
    for (;;) {
        uint64_t flags = spinlock_acquire(&n->lock);
        uint64_t have = n->count;
        if (have) { *value = n->semaphore ? 1 : have; n->count -= *value; }
        spinlock_release(&n->lock, flags);
        if (have) return 8;
        if (f->flags & LX_O_NONBLOCK) return -LX_EAGAIN;
        if (lx_wait(n, 0, event_should_wait, n, 0) == -LX_EINTR) return -LX_ERESTART;
    }
}

// One buffer of a program. `at` is a place in the file, or UINT64_MAX for the
// file's own position.
static int64_t file_io(lx_file_t* f, uint64_t user, uint64_t len, uint64_t at, bool write) {
    lx_node_t* n = f->node;
    uint32_t mode = f->flags & LX_O_ACCMODE;
    if ((f->flags & LX_O_PATH) || (write ? mode == 0 : mode == LX_O_WRONLY)) return -LX_EBADF;
    if (n->kind == LX_DIR) return -LX_EISDIR;
    if (len > 0x7FFFF000ull) len = 0x7FFFF000ull;
    bool seekable = n->kind == LX_FILE || n->kind == LX_MEM;
    if (at != UINT64_MAX && !seekable && n->kind != LX_ZERO && n->kind != LX_NULL) return -LX_ESPIPE;
    if (!len) return 0;

    switch (n->kind) {
    case LX_NULL: return write ? (int64_t)len : 0;
    case LX_STDIN:
        if (write) return -LX_EBADF;
        {
            uint64_t r = proc_stdin(SYS_STDIN_READ, user, len, 0);
            return (int64_t)r >= 0 ? (int64_t)r : lx_interrupted() ? -LX_ERESTART : -LX_EFAULT;
        }
    case LX_STDOUT: {
        if (!write) return 0;
        uint64_t r = syscall_write_stdio((int)n->count, (const char*)user, len);
        return (int64_t)r >= 0 ? (int64_t)r : -LX_EFAULT;
    }
    case LX_EVENT: {
        uint64_t v;
        if (len < 8) return -LX_EINVAL;
        if (write && !lx_get(&v, user, 8)) return -LX_EFAULT;
        int64_t r = event_io(f, &v, write);
        if (r > 0 && !write && !lx_put(user, &v, 8)) return -LX_EFAULT;
        return r;
    }
    case LX_EPOLL: return -LX_EINVAL;
    default: break;
    }

    uint8_t small[LX_STACK_BUF];
    uint32_t room = len <= sizeof(small) ? (uint32_t)sizeof(small) : len < LX_IO_CHUNK ? (uint32_t)len : LX_IO_CHUNK;
    uint8_t* buf = len <= sizeof(small) ? small : (uint8_t*)alloc_unzeroed(room);
    if (!buf) return -LX_ENOMEM;
    int64_t done = 0, err = 0;
    while ((uint64_t)done < len) {
        uint32_t want = len - done < room ? (uint32_t)(len - done) : room;
        int64_t r;
        if (write && !lx_get(buf, user + done, want)) { err = -LX_EFAULT; break; }
        if (n->kind == LX_PIPE) {
            r = pipe_io(f, buf, want, write);
        } else if (n->kind == LX_ZERO) {
            if (!write) memset(buf, 0, want);
            r = want;
        } else if (n->kind == LX_RANDOM) {
            if (!write) random_bytes(buf, want);
            r = want;
        } else {
            uint64_t pos = at != UINT64_MAX ? at + done : f->pos;
            if (write) {
                bool append = at == UINT64_MAX && (f->flags & LX_O_APPEND);
                r = lx_node_write(n, append ? UINT64_MAX : pos, buf, want);
                if (r > 0 && append) { f->pos = lx_node_size(n); pos = f->pos - r; }
            } else {
                r = lx_node_read(n, pos, buf, want);
            }
            if (r > 0 && at == UINT64_MAX) f->pos = pos + r;
        }
        if (r < 0) { err = r; break; }
        if (!write && r > 0 && !lx_put(user + done, buf, (size_t)r)) { err = -LX_EFAULT; break; }
        done += r;
        if (r < want || (n->kind == LX_PIPE && !write)) break;
    }
    if (buf != small) free_mem(buf);
    return done ? done : err;
}

static int64_t vector_io(lx_file_t* f, uint64_t iov, uint64_t count, uint64_t at, bool write) {
    if (count > 1024) return -LX_EINVAL;
    int64_t done = 0;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t v[2];
        if (!lx_get(v, iov + i * 16, 16)) return done ? done : -LX_EFAULT;
        if (!v[1]) continue;
        int64_t r = file_io(f, v[0], v[1], at == UINT64_MAX ? at : at + done, write);
        if (r < 0) return done ? done : r;
        done += r;
        if ((uint64_t)r < v[1]) break;
    }
    return done;
}

/* ========================================================== what a file is */

typedef struct {
    bool exists;
    uint32_t mode;
    uint64_t size, ino, time;
} lx_info_t;

static uint64_t hash_path(const char* s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 0x100000001b3ull;
    return h ? h : 1;
}

// MinimaFS keeps days: "12Nov2026".
static uint64_t time_from_date(const char* s) {
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    if (strlen(s) < 9) return 1767225600;       // 2026-01-01
    int day = (s[0] - '0') * 10 + (s[1] - '0');
    int year = 0, month = 1;
    for (int i = 5; i < 9; i++) year = year * 10 + (s[i] - '0');
    for (int m = 0; m < 12; m++) if (strncmp(s + 2, months + m * 3, 3) == 0) month = m + 1;
    if (day < 1 || day > 31 || year < 1970 || year > 9999) return 1767225600;
    int64_t t = timeconv_unix_from_civil(year, month, day, 0, 0, 0);
    return t > 0 ? (uint64_t)t : 1767225600;
}

static uint32_t mode_of_kind(lx_kind_t k) {
    switch (k) {
    case LX_DIR: return 0040755;
    case LX_MEM: return 0100644;
    case LX_FILE: return 0100755;
    case LX_PIPE: return 0010600;
    case LX_EVENT: case LX_EPOLL: return 0000600;
    default: return 0020666;
    }
}

static void info_disk(const char* kpath, lx_info_t* out) {
    memset(out, 0, sizeof(*out));
    minimafs_stat_t st;
    bool root = root_of_drive(kpath);
    if (!root && !minimafs_stat(kpath, &st)) return;
    out->exists = true;
    out->ino = hash_path(kpath);
    bool dir = root || st.is_dir;
    out->mode = mode_of_kind(dir ? LX_DIR : LX_FILE);
    out->time = time_from_date(root ? "" : st.last_changed);
    out->size = dir ? 4096 : st.size;
    if (dir) return;
    // Open and changed, but not stored yet.
    lx_node_t* n = node_find(kpath);
    if (n) { if (n->handle) out->size = lx_node_size(n); lx_node_put(n); }
}

static void info_node(lx_node_t* n, lx_info_t* out) {
    if (n->kind == LX_FILE || (n->kind == LX_DIR && n->kpath)) {
        info_disk(n->kpath, out);
        if (n->kind == LX_FILE) out->size = lx_node_size(n);
        if (out->exists) return;
    }
    memset(out, 0, sizeof(*out));
    out->exists = true;
    out->mode = mode_of_kind(n->kind);
    out->ino = n->lpath ? hash_path(n->lpath) : (uint64_t)(uintptr_t)n;
    out->time = clock_realtime_ns() / 1000000000ull;
    out->size = n->kind == LX_MEM ? n->mem_size : 0;
}

static int64_t put_stat(uint64_t user, const lx_info_t* i) {
    uint64_t st[18];
    memset(st, 0, sizeof(st));
    bool dev = (i->mode & 0170000) == 0020000;
    st[0] = dev ? 5 : 1;                                // st_dev
    st[1] = i->ino;
    st[2] = (i->mode & 0170000) == 0040000 ? 2 : 1;     // st_nlink
    st[3] = i->mode;                                    // st_mode, st_uid = 0
    st[5] = dev ? 0x500 : 0;                            // st_rdev
    st[6] = i->size;
    st[7] = 4096;
    st[8] = (i->size + 511) / 512;
    st[9] = st[11] = st[13] = i->time;
    return lx_put(user, st, sizeof(st)) ? 0 : -LX_EFAULT;
}

static int64_t put_statx(uint64_t user, const lx_info_t* i) {
    uint8_t x[256];
    memset(x, 0, sizeof(x));
    *(uint32_t*)(x + 0) = 0xFFF;                        // stx_mask: everything, birth time too
    *(uint32_t*)(x + 4) = 4096;
    *(uint32_t*)(x + 16) = (i->mode & 0170000) == 0040000 ? 2 : 1;
    *(uint16_t*)(x + 28) = (uint16_t)i->mode;
    *(uint64_t*)(x + 32) = i->ino;
    *(uint64_t*)(x + 40) = i->size;
    *(uint64_t*)(x + 48) = (i->size + 511) / 512;
    for (int t = 0; t < 4; t++) *(uint64_t*)(x + 64 + t * 16) = i->time;
    *(uint32_t*)(x + 140) = 1;                          // stx_dev_minor
    return lx_put(user, x, sizeof(x)) ? 0 : -LX_EFAULT;
}

static int target_info(lx_target_t* t, lx_info_t* out) {
    if (t->virt) {
        bool v;
        int kind = lx_virt_kind(t->lpath, &v);
        if (kind < 0) return -LX_ENOENT;
        memset(out, 0, sizeof(*out));
        out->exists = true;
        out->mode = mode_of_kind((lx_kind_t)kind);
        out->ino = hash_path(t->lpath);
        out->time = clock_realtime_ns() / 1000000000ull;
        return 0;
    }
    info_disk(t->kpath, out);
    return out->exists ? 0 : -LX_ENOENT;
}

#define AT_EMPTY_PATH 0x1000

static int64_t sys_stat(int dirfd, uint64_t path, uint64_t out, bool empty_ok, bool x) {
    lx_info_t info;
    if (empty_ok) {
        char c = 1;
        if (path && !lx_get(&c, path, 1)) return -LX_EFAULT;
        if ((!path || !c) && dirfd != -100) {
            lx_file_t* f = lx_fd_get(dirfd);
            if (!f) return -LX_EBADF;
            info_node(f->node, &info);
            lx_file_put(f);
            return x ? put_statx(out, &info) : put_stat(out, &info);
        }
    }
    lx_target_t* t;
    int err = resolve(dirfd, path, false, &t);
    if (err) return err;
    err = target_info(t, &info);
    free_mem(t);
    if (err) return err;
    return x ? put_statx(out, &info) : put_stat(out, &info);
}

/* ================================================================== opening */

// Games bring their own GLFW, the library that opens their window, and it only
// knows Linux's displays. When the loader opens one, it gets ours, which has the
// same functions. (The loader's opens say "close on exec"; a program that copies
// or unpacks the file does not, and gets what is there.)
static void own_glfw(lx_target_t* t, uint32_t flags) {
    static const char ours[] = "0:/linux/lib/x86_64-linux-gnu/libglfw.so.3";
    if ((flags & (LX_O_ACCMODE | LX_O_CLOEXEC | LX_O_CREAT)) != LX_O_CLOEXEC || t->virt) return;
    const char* name = t->kpath;
    for (const char* p = t->kpath; *p; p++) if (*p == '/') name = p + 1;
    if (strncmp(name, "libglfw", 7) != 0) return;
    bool library = false;
    for (const char* p = name; *p; p++) library |= strncmp(p, ".so", 3) == 0 && (!p[3] || p[3] == '.');
    if (!library || !strcmp(t->kpath, ours) || !minimafs_exists(t->kpath) || !minimafs_exists(ours)) return;
    strcpy(t->kpath, ours);
}

static int64_t sys_open(int dirfd, uint64_t path, uint32_t flags) {
    lx_target_t* t;
    int err = resolve(dirfd, path, false, &t);
    if (err) return err;
    own_glfw(t, flags);
    lx_node_t* n = NULL;
    bool write = (flags & LX_O_ACCMODE) != 0;
    if (t->virt) {
        bool v;
        n = lx_virt_open(t->lpath, &v);
        if (!n) err = -LX_ENOENT;
        else if ((flags & LX_O_DIRECTORY) && n->kind != LX_DIR) err = -LX_ENOTDIR;
        else if (write && n->kind == LX_DIR) err = -LX_EISDIR;
    } else if (disk_is_dir(t->kpath)) {
        if (write || ((flags & LX_O_CREAT) && !(flags & LX_O_DIRECTORY))) err = -LX_EISDIR;
        else {
            n = lx_node_new(LX_DIR, t->lpath);
            if (n) n->kpath = dup_str(t->kpath);
            if (!n || !n->kpath) err = -LX_ENOMEM;
        }
    } else {
        bool exists = minimafs_exists(t->kpath);
        if (exists && (flags & LX_O_DIRECTORY)) err = -LX_ENOTDIR;
        else if (exists && (flags & LX_O_CREAT) && (flags & LX_O_EXCL)) err = -LX_EEXIST;
        else if (!exists && !(flags & LX_O_CREAT)) err = -LX_ENOENT;
        else if (!exists && !minimafs_create_file(t->kpath, "binary", "bin"))
            // Another thread may have made it just now.
            err = !minimafs_exists(t->kpath) ? -LX_ENOENT : flags & LX_O_EXCL ? -LX_EEXIST : 0;
        if (!err) {
            n = lx_node_open(t->kpath, t->lpath);
            if (!n) err = -LX_ENOMEM;
            else if (exists && (flags & LX_O_TRUNC) && write) err = node_resize(n, 0);
        }
    }
    free_mem(t);
    if (err) { lx_node_put(n); return err; }
    return fd_install(file_new(n, flags & ~(LX_O_CREAT | LX_O_EXCL | LX_O_TRUNC | LX_O_CLOEXEC)), 0,
                      (flags & LX_O_CLOEXEC) != 0);
}

static int64_t sys_unlink(int dirfd, uint64_t path, bool dir) {
    lx_target_t* t;
    int err = resolve(dirfd, path, false, &t);
    if (err) return err;
    if (t->virt) err = -LX_EPERM;
    else if (!minimafs_exists(t->kpath)) err = -LX_ENOENT;
    else if (dir) {
        if (!disk_is_dir(t->kpath)) err = -LX_ENOTDIR;
        else if (!minimafs_rmdir(t->kpath)) err = -LX_ENOTEMPTY;
    } else if (disk_is_dir(t->kpath)) {
        err = -LX_EISDIR;
    } else {
        node_detach(t->kpath);
        if (!minimafs_delete_file(t->kpath)) err = -LX_EIO;
    }
    free_mem(t);
    return err;
}

static int64_t sys_mkdir(int dirfd, uint64_t path) {
    lx_target_t* t;
    int err = resolve(dirfd, path, false, &t);
    if (err) return err;
    bool v;
    if (t->virt) err = lx_virt_kind(t->lpath, &v) >= 0 ? -LX_EEXIST : -LX_EPERM;
    else if (root_of_drive(t->kpath) || minimafs_exists(t->kpath)) err = -LX_EEXIST;
    else if (!minimafs_mkdir(t->kpath)) err = -LX_ENOENT;
    free_mem(t);
    return err;
}

static int64_t sys_rename(int dir1, uint64_t from, int dir2, uint64_t to, uint32_t flags) {
    lx_target_t *a = NULL, *b = NULL;
    int err = resolve(dir1, from, false, &a);
    if (!err) err = resolve(dir2, to, false, &b);
    if (!err && (a->virt || b->virt)) err = -LX_EPERM;
    if (!err && !minimafs_exists(a->kpath)) err = -LX_ENOENT;
    if (!err && (flags & ~1u)) err = -LX_EINVAL;
    if (!err && (flags & 1) && minimafs_exists(b->kpath)) err = -LX_EEXIST;
    if (!err && a->kpath[0] != b->kpath[0]) err = -LX_EXDEV;
    if (!err && strcmp(a->kpath, b->kpath) != 0) {
        lx_node_t* n = node_find(a->kpath);
        if (n) {
            uint64_t irq = spinlock_acquire(&n->lock);
            if (n->handle) { minimafs_close(n->handle); n->handle = NULL; }
            spinlock_release(&n->lock, irq);
        }
        node_detach(b->kpath);
        if (!minimafs_rename(a->kpath, b->kpath)) err = disk_is_dir(b->kpath) ? -LX_ENOTEMPTY : -LX_EIO;
        else if (n) {
            char *k = dup_str(b->kpath), *l = dup_str(b->lpath);
            if (k && l) {
                uint64_t irq = spinlock_acquire(&n->lock);
                uint64_t irq2 = spinlock_acquire(&g_nodes_lock);
                char *ok = n->kpath, *ol = n->lpath;
                n->kpath = k;
                n->lpath = l;
                k = ok;
                l = ol;
                spinlock_release(&g_nodes_lock, irq2);
                spinlock_release(&n->lock, irq);
            }
            if (k) free_mem(k);
            if (l) free_mem(l);
        }
        lx_node_put(n);
    }
    if (a) free_mem(a);
    if (b) free_mem(b);
    return err;
}

static int64_t sys_access(int dirfd, uint64_t path) {
    lx_target_t* t;
    int err = resolve(dirfd, path, false, &t);
    if (err) return err;
    bool v;
    bool ok = t->virt ? lx_virt_kind(t->lpath, &v) >= 0
                      : root_of_drive(t->kpath) || minimafs_exists(t->kpath);
    free_mem(t);
    return ok ? 0 : -LX_ENOENT;
}

static int64_t sys_readlink(int dirfd, uint64_t path, uint64_t buf, uint64_t size) {
    // Only /proc has links; resolve() follows those, so look at the text here.
    char* in = (char*)alloc_unzeroed(LX_PATH);
    char* out = (char*)alloc_unzeroed(LX_PATH);
    int64_t r = in && out ? lx_get_str(in, path, LX_PATH) : -LX_ENOMEM;
    if (!r) {
        r = starts(in, "/proc") ? lx_virt_readlink(in, out, LX_PATH) : -1;
        if (r > 0) {
            if ((uint64_t)r > size) r = (int64_t)size;
            if (!lx_put(buf, out, (size_t)r)) r = -LX_EFAULT;
        } else {
            r = sys_access(dirfd, path);
            if (!r) r = -LX_EINVAL;             // there, and not a link
        }
    }
    if (in) free_mem(in);
    if (out) free_mem(out);
    return r;
}

static int64_t sys_chdir(uint64_t path, int fd, bool by_fd) {
    lx_target_t* t = NULL;
    lx_file_t* f = NULL;
    const char* k = NULL;
    int err = 0;
    if (by_fd) {
        f = lx_fd_get(fd);
        if (!f) return -LX_EBADF;
        if (f->node->kind != LX_DIR || !f->node->kpath) err = -LX_ENOTDIR;
        else k = f->node->kpath;
    } else {
        err = resolve(-100, path, false, &t);
        if (!err && t->virt) err = -LX_EACCES;
        if (!err) k = t->kpath;
    }
    if (!err && !disk_is_dir(k)) err = minimafs_exists(k) ? -LX_ENOTDIR : -LX_ENOENT;
    if (!err && !proc_set_cwd(current_process, k)) err = -LX_ENOMEM;
    if (t) free_mem(t);
    lx_file_put(f);
    return err;
}

static int64_t sys_getcwd(uint64_t buf, uint64_t size) {
    char* l = (char*)alloc_unzeroed(LX_PATH);
    if (!l) return -LX_ENOMEM;
    int64_t r = -LX_ENOENT;
    if (lx_cwd(l)) {
        uint64_t n = strlen(l) + 1;
        r = n > size ? -LX_ERANGE : lx_put(buf, l, n) ? (int64_t)n : -LX_EFAULT;
    }
    free_mem(l);
    return r;
}

static int64_t sys_getdents(lx_file_t* f, uint64_t buf, uint64_t size) {
    if (f->node->kind != LX_DIR) return -LX_ENOTDIR;
    if (!f->dir) {
        uint32_t n = 0;
        minimafs_dir_entry_t* list = NULL;
        if (f->node->kpath) {
            list = minimafs_list_dir_all(f->node->kpath, &n);
            if (!list) return -LX_ENOMEM;
        } else {
            n = lx_virt_list(f->node->lpath, &list);
        }
        f->dir = list ? list : (minimafs_dir_entry_t*)alloc(sizeof(*list));
        f->dir_count = n;
    }
    uint64_t done = 0;
    while (f->pos < f->dir_count + 2u) {
        const char* name = f->pos == 0 ? "." : f->pos == 1 ? ".." : f->dir[f->pos - 2].name;
        bool dir = f->pos < 2 || f->dir[f->pos - 2].type == MINIMAFS_TYPE_DIR;
        uint8_t rec[19 + 256 + 8];
        size_t len = strlen(name);
        if (len > 255) len = 255;
        uint16_t reclen = (uint16_t)((19 + len + 1 + 7) & ~7u);
        if (done + reclen > size) return done ? (int64_t)done : -LX_EINVAL;
        memset(rec, 0, sizeof(rec));
        *(uint64_t*)rec = hash_path(name);
        *(uint64_t*)(rec + 8) = f->pos + 1;
        *(uint16_t*)(rec + 16) = reclen;
        rec[18] = dir ? 4 : 8;
        memcpy(rec + 19, name, len);
        if (!lx_put(buf + done, rec, reclen)) return -LX_EFAULT;
        done += reclen;
        f->pos++;
    }
    return (int64_t)done;
}

/* ============================================================== poll, epoll */

static uint32_t file_ready(lx_file_t* f) {
    lx_node_t* n = f->node;
    switch (n->kind) {
    case LX_PIPE: {
        uint32_t r = 0;
        bool pair = (f->flags & LX_O_ACCMODE) == LX_O_RDWR;
        if (n->in) r |= (n->in->used ? LX_POLLIN : 0) |
                        (n->in->writers ? 0 : pair ? LX_POLLIN | LX_POLLHUP : LX_POLLHUP);
        if (n->out) r |= n->out->readers ? (n->out->used < LX_IO_CHUNK ? LX_POLLOUT : 0) : LX_POLLERR;
        return r;
    }
    case LX_EVENT: return (n->count ? LX_POLLIN : 0) | LX_POLLOUT;
    case LX_STDIN: return proc_stdin_ready(current_process) ? LX_POLLIN : 0;
    case LX_STDOUT: return LX_POLLOUT;
    case LX_EPOLL: return 0;
    default: return LX_POLLIN | LX_POLLOUT;
    }
}

// poll: `fds` is struct pollfd { int fd; short events, revents; }[count].
static int64_t sys_poll(uint64_t fds, uint64_t count, uint64_t deadline, bool forever) {
    if (count > LX_MAX_FDS) return -LX_EINVAL;
    for (;;) {
        uint32_t seen = lx_poll_seen();
        int64_t ready = 0;
        bool watches_stdin = false;
        for (uint64_t i = 0; i < count; i++) {
            struct { int32_t fd; int16_t events, revents; } p;
            if (!lx_get(&p, fds + i * 8, 8)) return -LX_EFAULT;
            p.revents = 0;
            if (p.fd >= 0) {
                lx_file_t* f = lx_fd_get(p.fd);
                if (!f) p.revents = LX_POLLNVAL;
                else {
                    p.revents = (int16_t)(file_ready(f) & ((uint32_t)p.events | LX_POLLERR | LX_POLLHUP));
                    if (f->node->kind == LX_STDIN) watches_stdin = true;
                    lx_file_put(f);
                }
            }
            if (p.revents) ready++;
            if (!lx_put(fds + i * 8 + 6, &p.revents, 2)) return -LX_EFAULT;
        }
        uint64_t now = clock_monotonic_ns();
        if (ready || (!forever && now >= deadline)) return ready;
        uint64_t until = forever ? 0 : deadline;
        // Standard input does not wake us; look again now and then.
        if (watches_stdin && (!until || until > now + 20000000ull)) until = now + 20000000ull;
        if (lx_poll_sleep(seen, until) == -LX_EINTR) return -LX_EINTR;
    }
}

static int64_t sys_select(uint64_t count, const uint64_t sets[3], uint64_t deadline, bool forever) {
    if (count > LX_MAX_FDS) return -LX_EINVAL;
    uint64_t in[3][LX_MAX_FDS / 64], out[3][LX_MAX_FDS / 64];
    size_t bytes = ((count + 63) / 64) * 8;
    memset(in, 0, sizeof(in));
    for (int s = 0; s < 3; s++) if (sets[s] && !lx_get(in[s], sets[s], bytes)) return -LX_EFAULT;
    for (;;) {
        uint32_t seen = lx_poll_seen();
        int64_t ready = 0;
        memset(out, 0, sizeof(out));
        for (uint64_t fd = 0; fd < count; fd++) {
            uint64_t bit = 1ull << (fd & 63);
            uint64_t w = fd / 64;
            if (!((in[0][w] | in[1][w] | in[2][w]) & bit)) continue;
            lx_file_t* f = lx_fd_get((int)fd);
            if (!f) return -LX_EBADF;
            uint32_t r = file_ready(f);
            lx_file_put(f);
            if ((in[0][w] & bit) && (r & (LX_POLLIN | LX_POLLHUP | LX_POLLERR))) { out[0][w] |= bit; ready++; }
            if ((in[1][w] & bit) && (r & (LX_POLLOUT | LX_POLLERR))) { out[1][w] |= bit; ready++; }
        }
        uint64_t now = clock_monotonic_ns();
        if (ready || (!forever && now >= deadline)) {
            for (int s = 0; s < 3; s++) if (sets[s] && !lx_put(sets[s], out[s], bytes)) return -LX_EFAULT;
            return ready;
        }
        uint64_t until = now + 20000000ull;
        if (!forever && deadline < until) until = deadline;
        if (lx_poll_sleep(seen, until) == -LX_EINTR) return -LX_EINTR;
    }
}

#define EPOLLONESHOT (1u << 30)

static int64_t sys_epoll_ctl(int epfd, int op, int fd, uint64_t event) {
    struct __attribute__((packed)) { uint32_t events; uint64_t data; } ev = { 0, 0 };
    if (op != 2 && !lx_get(&ev, event, 12)) return -LX_EFAULT;
    lx_file_t* ep = lx_fd_get(epfd);
    lx_file_t* f = lx_fd_get(fd);
    lx_epoll_item_t* item = op == 1 ? (lx_epoll_item_t*)alloc(sizeof(*item)) : NULL;
    lx_epoll_item_t* drop = item;
    int64_t err = 0;
    if (!ep || !f) err = -LX_EBADF;
    else if (ep->node->kind != LX_EPOLL || ep == f) err = -LX_EINVAL;
    else if (f->node->kind == LX_FILE || f->node->kind == LX_DIR) err = -LX_EPERM;
    else if (op == 1 && !item) err = -LX_ENOMEM;
    else {
        uint64_t flags = spinlock_acquire(&ep->node->lock);
        lx_epoll_item_t** link = &ep->node->items;
        while (*link && !((*link)->fd == fd && (*link)->file == f)) link = &(*link)->next;
        lx_epoll_item_t* have = *link;
        if (op == 1) {
            if (have) err = -LX_EEXIST;
            else {
                item->file = f;             // no reference: closing the file removes it
                item->fd = fd;
                item->events = ev.events;
                item->data = ev.data;
                *link = item;
                drop = NULL;
            }
        } else if (!have) err = -LX_ENOENT;
        else if (op == 2) { *link = have->next; drop = have; }
        else if (op == 3) { have->events = ev.events; have->data = ev.data; have->disabled = false; }
        else err = -LX_EINVAL;
        spinlock_release(&ep->node->lock, flags);
    }
    if (drop) free_mem(drop);
    lx_file_put(ep);
    lx_file_put(f);
    if (!err) lx_poll_wake();               // for one who waits in it now
    return err;
}

static int64_t sys_epoll_wait(int epfd, uint64_t events, int max, uint64_t deadline, bool forever) {
    if (max <= 0) return -LX_EINVAL;
    lx_file_t* ep = lx_fd_get(epfd);
    if (!ep) return -LX_EBADF;
    int64_t result = -LX_EINVAL;
    while (ep->node->kind == LX_EPOLL) {
        uint32_t seen = lx_poll_seen();
        int n = 0;
        bool quick = false;
        struct __attribute__((packed)) { uint32_t events; uint64_t data; } found[32];
        uint64_t flags = spinlock_acquire(&ep->node->lock);
        for (lx_epoll_item_t* i = ep->node->items; i && n < max && n < 32; i = i->next) {
            if (i->disabled) continue;
            if (i->file->node->kind == LX_STDIN) quick = true;
            uint32_t r = file_ready(i->file) & (i->events | LX_POLLERR | LX_POLLHUP);
            if (!r) continue;
            found[n].events = r;
            found[n++].data = i->data;
            if (i->events & EPOLLONESHOT) i->disabled = true;
        }
        spinlock_release(&ep->node->lock, flags);
        uint64_t now = clock_monotonic_ns();
        if (n || (!forever && now >= deadline)) {
            result = lx_put(events, found, (size_t)n * 12) ? n : -LX_EFAULT;
            break;
        }
        uint64_t until = forever ? 0 : deadline;
        if (quick && (!until || until > now + 20000000ull)) until = now + 20000000ull;
        if (lx_poll_sleep(seen, until) == -LX_EINTR) { result = -LX_EINTR; break; }
    }
    lx_file_put(ep);
    return result;
}

/* ============================================================ everything else */

static lx_pipe_t* pipe_new(void) {
    lx_pipe_t* p = (lx_pipe_t*)alloc(sizeof(*p));
    if (!p) return NULL;
    p->ring = (uint8_t*)alloc_unzeroed(LX_IO_CHUNK);
    if (!p->ring) { free_mem(p); return NULL; }
    p->readers = p->writers = 1;
    return p;
}

// Gives two files their numbers, and the program the two numbers.
static int64_t install_two(lx_node_t* a, uint32_t aflags, lx_node_t* b, uint32_t bflags, bool cloexec, uint64_t out) {
    int fds[2];
    fds[0] = fd_install(file_new(a, aflags), 0, cloexec);
    fds[1] = fd_install(file_new(b, bflags), 0, cloexec);
    int64_t r = fds[0] < 0 ? fds[0] : fds[1] < 0 ? fds[1] : lx_put(out, fds, 8) ? 0 : -LX_EFAULT;
    if (!r) return 0;
    if (fds[0] >= 0) fd_close(fds[0]);
    if (fds[1] >= 0) fd_close(fds[1]);
    return r;
}

static void pipe_drop(lx_pipe_t* p) { if (p) { free_mem(p->ring); free_mem(p); } }

static int64_t sys_pipe(uint64_t out, uint32_t oflags) {
    lx_pipe_t* p = pipe_new();
    lx_node_t* r = lx_node_new(LX_PIPE, "pipe:[1]");
    lx_node_t* w = lx_node_new(LX_PIPE, "pipe:[1]");
    if (!p || !r || !w) { pipe_drop(p); lx_node_put(r); lx_node_put(w); return -LX_ENOMEM; }
    r->in = w->out = p;
    uint32_t keep = oflags & LX_O_NONBLOCK;
    return install_two(r, keep, w, keep | LX_O_WRONLY, (oflags & LX_O_CLOEXEC) != 0, out);
}

// Two ends that both read and write: two pipes, one each way.
static int64_t sys_pair(uint64_t out, uint32_t type) {
    lx_pipe_t *p = pipe_new(), *q = pipe_new();
    lx_node_t* a = lx_node_new(LX_PIPE, "socket:[1]");
    lx_node_t* b = lx_node_new(LX_PIPE, "socket:[1]");
    if (!p || !q || !a || !b) { pipe_drop(p); pipe_drop(q); lx_node_put(a); lx_node_put(b); return -LX_ENOMEM; }
    a->in = b->out = p;
    b->in = a->out = q;
    uint32_t keep = LX_O_RDWR | (type & LX_O_NONBLOCK);
    return install_two(a, keep, b, keep, (type & LX_O_CLOEXEC) != 0, out);
}

static int64_t sys_dup(int from, int to, int how, bool cloexec) {      // how: 0 dup, 2 dup2, 3 dup3
    lx_file_t* f = lx_fd_get(from);
    if (!f) return -LX_EBADF;
    if (how == 0) return fd_install(f, to, cloexec);
    if (to < 0 || to >= LX_MAX_FDS) { lx_file_put(f); return -LX_EBADF; }
    if (to == from) { lx_file_put(f); return how == 2 ? to : -LX_EINVAL; }
    fd_close(to);
    lx_proc_t* p = lx_prog();
    uint64_t flags = spinlock_acquire(&p->lock);
    lx_file_t* old = p->fds[to];
    p->fds[to] = f;
    p->cloexec[to] = cloexec;
    spinlock_release(&p->lock, flags);
    lx_file_put(old);
    return to;
}

static int64_t sys_fcntl(int fd, int cmd, uint64_t arg) {
    lx_file_t* f = lx_fd_get(fd);
    if (!f) return -LX_EBADF;
    lx_proc_t* p = lx_prog();
    int64_t r = 0;
    switch (cmd) {
    case 0: case 1030: lx_file_put(f); return sys_dup(fd, (int)arg, 0, cmd != 0);
    case 1: r = p->cloexec[fd]; break;
    case 2: p->cloexec[fd] = arg & 1; break;
    case 3: r = f->flags; break;
    case 4: f->flags = (f->flags & ~(LX_O_NONBLOCK | LX_O_APPEND)) | (arg & (LX_O_NONBLOCK | LX_O_APPEND)); break;
    case 5: case 36: {                          // F_GETLK: nobody holds a lock
        int16_t unlocked = 2;
        if (!lx_put(arg, &unlocked, 2)) r = -LX_EFAULT;
        break;
    }
    case 6: case 7: case 37: case 38: break;    // locks always succeed
    default: r = -LX_EINVAL;
    }
    lx_file_put(f);
    return r;
}

static int64_t sys_ioctl(int fd, uint32_t cmd, uint64_t arg) {
    lx_file_t* f = lx_fd_get(fd);
    if (!f) return -LX_EBADF;
    bool tty = f->node->kind == LX_STDOUT && !proc_stdio_redirected(current_process, (int)f->node->count);
    int64_t r = -LX_ENOTTY;
    if (cmd == 0x5401 && tty) {                 // TCGETS
        uint32_t t[9] = { 0x500, 5, 0xBF, 0x8A3B, 0, 0, 0, 0, 0 };
        r = lx_put(arg, t, 36) ? 0 : -LX_EFAULT;
    } else if (cmd == 0x5413 && tty) {          // TIOCGWINSZ
        uint16_t w[4] = { 30, 100, 0, 0 };
        r = lx_put(arg, w, 8) ? 0 : -LX_EFAULT;
    } else if (cmd == 0x541B) {                 // FIONREAD
        int32_t n = 0;
        if (f->node->kind == LX_PIPE) n = f->node->in ? (int32_t)f->node->in->used : 0;
        else if (f->node->kind == LX_FILE || f->node->kind == LX_MEM) {
            uint64_t size = lx_node_size(f->node);
            n = size > f->pos ? (int32_t)(size - f->pos) : 0;
        } else if (f->node->kind != LX_STDIN) goto out;
        r = lx_put(arg, &n, 4) ? 0 : -LX_EFAULT;
    } else if (cmd == 0x5421) {                 // FIONBIO
        int32_t on;
        r = lx_get(&on, arg, 4) ? 0 : -LX_EFAULT;
        if (!r) f->flags = on ? f->flags | LX_O_NONBLOCK : f->flags & ~LX_O_NONBLOCK;
    }
out:
    lx_file_put(f);
    return r;
}

static int64_t sys_lseek(lx_file_t* f, int64_t off, int whence) {
    lx_kind_t k = f->node->kind;
    if (k == LX_ZERO || k == LX_NULL) return 0;
    if (k != LX_FILE && k != LX_MEM && k != LX_DIR) return -LX_ESPIPE;
    int64_t size = k == LX_DIR ? 0 : (int64_t)lx_node_size(f->node);
    int64_t to;
    switch (whence) {
    case 0: to = off; break;
    case 1: to = (int64_t)f->pos + off; break;
    case 2: to = size + off; break;
    case 3: if (off < 0 || off >= size) return -6; to = off; break;       // SEEK_DATA
    case 4: if (off < 0 || off >= size) return -6; to = size; break;      // SEEK_HOLE
    default: return -LX_EINVAL;
    }
    if (to < 0) return -LX_EINVAL;
    if (k == LX_DIR && to == 0 && f->dir) { free_mem(f->dir); f->dir = NULL; }
    f->pos = (uint64_t)to;
    return to;
}

static int64_t put_statfs(uint64_t user) {
    uint64_t s[15];
    memset(s, 0, sizeof(s));
    minimafs_drive_t* d = get_drive(0);
    s[0] = 0xEF53;                              // like ext4
    s[1] = s[10] = 4096;
    if (d && d->mounted) {
        s[2] = d->storage_desc.total_blocks;
        s[3] = s[4] = d->storage_desc.free_blocks;
    }
    s[5] = s[6] = 1u << 20;
    s[8] = MINIMAFS_MAX_ENTRY_NAME - 1;         // f_namelen
    return lx_put(user, s, 120) ? 0 : -LX_EFAULT;
}

// A timeout: struct timespec (ns) or struct timeval (us); NULL is for ever.
static int64_t get_deadline(uint64_t user, bool micro, uint64_t* deadline, bool* forever) {
    *forever = !user;
    *deadline = 0;
    if (!user) return 0;
    int64_t t[2];
    if (!lx_get(t, user, 16)) return -LX_EFAULT;
    if (t[0] < 0 || t[1] < 0) return -LX_EINVAL;
    uint64_t s = (uint64_t)t[0] > 1000000000ull ? 1000000000ull : (uint64_t)t[0];
    *deadline = clock_monotonic_ns() + s * 1000000000ull + (uint64_t)t[1] * (micro ? 1000 : 1);
    return 0;
}

static void ms_deadline(int64_t ms, uint64_t* deadline, bool* forever) {
    *forever = ms < 0;
    *deadline = *forever ? 0 : clock_monotonic_ns() + (uint64_t)ms * 1000000ull;
}

// The calls that work on files. *mine is false for any other.
int64_t lx_file_call(uint64_t nr, const uint64_t a[6], bool* mine) {
    *mine = true;
    lx_file_t* f = NULL;
    int64_t r;
    uint64_t deadline;
    bool forever;
    // What starts with a file number, looked up in one place.
    switch (nr) {
    case 0: case 1: case 8: case 17: case 18: case 19: case 20: case 295: case 296:
    case 73: case 74: case 75: case 77: case 78: case 138: case 217: case 221: case 285:
        f = lx_fd_get((int)a[0]);
        if (!f) return -LX_EBADF;
        break;
    case 44: case 45: case 48:
        f = lx_fd_get((int)a[0]);
        if (!f) return -LX_EBADF;
        if (f->node->kind != LX_PIPE || (f->flags & LX_O_ACCMODE) != LX_O_RDWR) { lx_file_put(f); return -LX_ENOTSOCK; }
        break;
    default: break;
    }
    switch (nr) {
    case 0: r = file_io(f, a[1], a[2], UINT64_MAX, false); break;                   // read
    case 1: r = file_io(f, a[1], a[2], UINT64_MAX, true); break;                    // write
    case 17: r = (int64_t)a[3] < 0 ? -LX_EINVAL : file_io(f, a[1], a[2], a[3], false); break;   // pread64
    case 18: r = (int64_t)a[3] < 0 ? -LX_EINVAL : file_io(f, a[1], a[2], a[3], true); break;    // pwrite64
    case 19: r = vector_io(f, a[1], a[2], UINT64_MAX, false); break;                // readv
    case 20: r = vector_io(f, a[1], a[2], UINT64_MAX, true); break;                 // writev
    case 295: r = vector_io(f, a[1], a[2], a[3], false); break;                     // preadv
    case 296: r = vector_io(f, a[1], a[2], a[3], true); break;                      // pwritev
    case 8: r = sys_lseek(f, (int64_t)a[1], (int)a[2]); break;
    case 73: r = 0; break;                                                          // flock
    case 74: case 75: r = node_sync(f->node); break;                                // fsync, fdatasync
    case 77: r = !(f->flags & LX_O_ACCMODE) ? -LX_EINVAL : node_resize(f->node, a[1]); break;   // ftruncate
    case 78: r = -LX_ENOSYS; break;                                                 // getdents
    case 217: r = sys_getdents(f, a[1], a[2]); break;
    case 138: r = put_statfs(a[1]); break;                                          // fstatfs
    case 221: r = 0; break;                                                         // fadvise64
    case 285:                                                                       // fallocate
        r = a[1] ? -LX_EOPNOTSUPP
                 : lx_node_size(f->node) < a[2] + a[3] ? node_resize(f->node, a[2] + a[3]) : 0;
        break;

    case 2: r = sys_open(-100, a[0], (uint32_t)a[1]); break;
    case 85: r = sys_open(-100, a[0], LX_O_CREAT | LX_O_WRONLY | LX_O_TRUNC); break;
    case 257: r = sys_open((int)a[0], a[1], (uint32_t)a[2]); break;
    case 3: r = fd_close((int)a[0]); break;
    case 436:                                                                       // close_range
        for (uint64_t fd = a[0]; fd <= a[1] && fd < LX_MAX_FDS; fd++) {
            if (a[2] & 4) lx_prog()->cloexec[fd] = 1;
            else fd_close((int)fd);
        }
        r = 0;
        break;
    case 4: case 6: r = sys_stat(-100, a[0], a[1], false, false); break;            // stat, lstat
    case 5: r = sys_stat((int)a[0], 0, a[1], true, false); break;                   // fstat
    case 262: r = sys_stat((int)a[0], a[1], a[2], (a[3] & AT_EMPTY_PATH) != 0, false); break;
    case 332: r = sys_stat((int)a[0], a[1], a[4], (a[2] & AT_EMPTY_PATH) != 0, true); break;    // statx
    case 7:                                                                         // poll
        ms_deadline((int32_t)a[2], &deadline, &forever);
        r = sys_poll(a[0], a[1], deadline, forever);
        break;
    case 271:                                                                       // ppoll
        r = get_deadline(a[2], false, &deadline, &forever);
        if (!r) r = sys_poll(a[0], a[1], deadline, forever);
        break;
    case 23: case 270: {                                                            // select, pselect6
        uint64_t sets[3] = { a[1], a[2], a[3] };
        r = get_deadline(a[4], nr == 23, &deadline, &forever);
        if (!r) r = sys_select(a[0], sets, deadline, forever);
        break;
    }
    case 16: r = sys_ioctl((int)a[0], (uint32_t)a[1], a[2]); break;
    case 21: r = sys_access(-100, a[0]); break;
    case 269: case 439: r = sys_access((int)a[0], a[1]); break;                     // faccessat(2)
    case 22: r = sys_pipe(a[0], 0); break;
    case 293: r = sys_pipe(a[0], (uint32_t)a[1]); break;
    case 53:                                                                        // socketpair, AF_UNIX
        r = a[0] == 1 ? sys_pair(a[3], (uint32_t)a[1]) : -LX_EAFNOSUPPORT;
        break;
    case 44: r = file_io(f, a[1], a[2], UINT64_MAX, true); break;                   // sendto
    case 45: r = file_io(f, a[1], a[2], UINT64_MAX, false); break;                  // recvfrom
    case 48:                                                                        // shutdown
        if (a[1] != 1) pipe_close(f->node, false);
        if (a[1] != 0) pipe_close(f->node, true);
        r = 0;
        break;
    case 32: r = sys_dup((int)a[0], 0, 0, false); break;
    case 33: r = sys_dup((int)a[0], (int)a[1], 2, false); break;
    case 292: r = sys_dup((int)a[0], (int)a[1], 3, (a[2] & LX_O_CLOEXEC) != 0); break;
    case 72: r = sys_fcntl((int)a[0], (int)a[1], a[2]); break;
    case 40: case 326: r = -LX_EINVAL; break;                                       // sendfile, copy_file_range
    case 76: {                                                                      // truncate
        int64_t fd = sys_open(-100, a[0], LX_O_RDWR);
        if (fd < 0) { r = fd; break; }
        f = lx_fd_get((int)fd);
        r = f ? node_resize(f->node, a[1]) : -LX_EBADF;
        fd_close((int)fd);
        break;
    }
    case 79: r = sys_getcwd(a[0], a[1]); break;
    case 80: r = sys_chdir(a[0], 0, false); break;
    case 81: r = sys_chdir(0, (int)a[0], true); break;
    case 82: r = sys_rename(-100, a[0], -100, a[1], 0); break;
    case 264: r = sys_rename((int)a[0], a[1], (int)a[2], a[3], 0); break;
    case 316: r = sys_rename((int)a[0], a[1], (int)a[2], a[3], (uint32_t)a[4]); break;
    case 83: r = sys_mkdir(-100, a[0]); break;
    case 258: r = sys_mkdir((int)a[0], a[1]); break;
    case 84: r = sys_unlink(-100, a[0], true); break;
    case 87: r = sys_unlink(-100, a[0], false); break;
    case 263: r = sys_unlink((int)a[0], a[1], (a[2] & 0x200) != 0); break;
    case 86: case 88: case 265: case 266: r = -LX_EPERM; break;                     // links: MinimaFS has none
    case 89: r = sys_readlink(-100, a[0], a[1], a[2]); break;
    case 267: r = sys_readlink((int)a[0], a[1], a[2], a[3]); break;
    case 90: case 92: case 94: r = sys_access(-100, a[0]); break;                   // chmod, chown: no owners here
    case 91: case 93: r = 0; break;
    case 268: case 260: r = sys_access((int)a[0], a[1]); break;
    case 132: case 235: r = sys_access(-100, a[0]); break;                          // utime(s): days are kept by the disk
    case 280: r = a[1] ? sys_access((int)a[0], a[1]) : 0; break;                    // utimensat
    case 137: r = sys_access(-100, a[0]); if (!r) r = put_statfs(a[1]); break;      // statfs
    case 162: case 306: r = 0; break;                                               // sync
    case 191: case 192: case 193: r = -LX_ENODATA; break;                           // getxattr
    case 194: case 195: case 196: r = 0; break;                                     // listxattr
    case 188: case 189: case 190: r = -LX_EOPNOTSUPP; break;
    case 284: case 290: {                                                           // eventfd(2)
        lx_node_t* n = lx_node_new(LX_EVENT, "anon_inode:[eventfd]");
        uint32_t fl = nr == 290 ? (uint32_t)a[1] : 0;
        if (!n) { r = -LX_ENOMEM; break; }
        n->count = (uint32_t)a[0];
        n->semaphore = fl & 1;
        r = fd_install(file_new(n, LX_O_RDWR | (fl & LX_O_NONBLOCK)), 0, (fl & LX_O_CLOEXEC) != 0);
        break;
    }
    case 213: case 291:                                                             // epoll_create(1)
        r = fd_install(file_new(lx_node_new(LX_EPOLL, "anon_inode:[eventpoll]"), LX_O_RDWR), 0,
                       nr == 291 && (a[0] & LX_O_CLOEXEC));
        break;
    case 233: r = sys_epoll_ctl((int)a[0], (int)a[1], (int)a[2], a[3]); break;
    case 232: case 281:                                                             // epoll_(p)wait
        ms_deadline((int32_t)a[3], &deadline, &forever);
        r = sys_epoll_wait((int)a[0], a[1], (int)a[2], deadline, forever);
        break;
    case 441:                                                                       // epoll_pwait2
        r = get_deadline(a[3], false, &deadline, &forever);
        if (!r) r = sys_epoll_wait((int)a[0], a[1], (int)a[2], deadline, forever);
        break;
    case 319: {                                                                     // memfd_create
        r = fd_install(file_new(lx_node_new(LX_MEM, "/memfd:"), LX_O_RDWR), 0, a[1] & 1);
        break;
    }
    default: *mine = false; r = 0; break;
    }
    lx_file_put(f);
    return r;
}
