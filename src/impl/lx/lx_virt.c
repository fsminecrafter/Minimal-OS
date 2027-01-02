// src/impl/lx/lx_virt.c - what /proc, /sys and /dev contain for Linux
// programs (see lx.h). Files are made when they are opened.
#include "lx_int.h"
#include "x86_64/pmm.h"
#include "x86_64/smp.h"

uint32_t lx_cpu_count(void) {
    uint32_t n = smp_online_cpu_count();
    return n < 1 ? 1 : n > 64 ? 64 : n;
}

/* ------------------------------------------------------- text that grows */

typedef struct { lx_node_t* n; bool full; } text_t;

static void put_bytes(text_t* t, const void* data, size_t len) {
    if (!t->full && len && lx_node_write(t->n, UINT64_MAX, data, (uint32_t)len) < 0) t->full = true;
}

static void putf(text_t* t, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void putf(text_t* t, const char* fmt, ...) {
    char line[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    put_bytes(t, line, strlen(line));
}

static void put_dec(text_t* t, uint64_t v) { char s[24]; uint_to_str(v, s); put_bytes(t, s, strlen(s)); }
static void put_hex(text_t* t, uint64_t v, int width) {
    char s[17];
    for (int i = width - 1; i >= 0; i--, v >>= 4) s[i] = "0123456789abcdef"[v & 15];
    put_bytes(t, s, (size_t)width);
}

/* --------------------------------------------------------------- contents */

static void make_maps(text_t* t) {
    uvm_area_info_t a;
    uint64_t at = 0;
    lx_proc_t* p = lx_prog();
    while (uvm_area_info(current_process, at, &a)) {
        int width = a.end >> 48 ? 16 : 12;
        put_hex(t, a.start, width);
        putf(t, "-");
        put_hex(t, a.end, width);
        putf(t, " %c%c%cp ", a.prot & UVM_PROT_READ ? 'r' : '-', a.prot & UVM_PROT_WRITE ? 'w' : '-',
             a.prot & UVM_PROT_EXEC ? 'x' : '-');
        put_hex(t, a.file_off, 8);
        putf(t, a.file ? " 00:01 1" : " 00:00 0");
        if (a.file && a.file->lpath) putf(t, "                          %s", a.file->lpath);
        else if (p->stack_start > a.start && p->stack_start <= a.end) putf(t, "                          [stack]");
        else if (a.start == p->brk_start) putf(t, "                          [heap]");
        putf(t, "\n");
        if (a.file) lx_node_put(a.file);
        at = a.end;
    }
}

static void make_cpuinfo(text_t* t) {
    for (uint32_t i = 0; i < lx_cpu_count(); i++)
        putf(t, "processor\t: %u\nvendor_id\t: unknown\nmodel name\t: x86-64\nphysical id\t: 0\n"
                "siblings\t: %u\ncore id\t\t: %u\ncpu cores\t: %u\nflags\t\t: fpu sse sse2\n\n",
             i, lx_cpu_count(), i, lx_cpu_count());
}

static void make_meminfo(text_t* t) {
    static const char* const names[] = { "MemTotal:       ", "MemFree:        ", "MemAvailable:   ",
        "Buffers:        ", "Cached:         ", "SwapCached:     ", "SwapTotal:      ", "SwapFree:       " };
    for (int i = 0; i < 8; i++) {
        putf(t, "%s", names[i]);
        put_dec(t, i == 0 ? pmm_total_pages() * 4 : i < 3 ? pmm_free_pages() * 4 : 0);
        putf(t, " kB\n");
    }
}

static void make_stat(text_t* t) {
    uint64_t up = time_get_uptime_ms() / 10;
    for (int i = -1; i < (int)lx_cpu_count(); i++) {
        if (i < 0) putf(t, "cpu  0 0 0 ");
        else putf(t, "cpu%d 0 0 0 ", i);
        put_dec(t, i < 0 ? up * lx_cpu_count() : up);
        putf(t, " 0 0 0 0 0 0\n");
    }
    putf(t, "intr 0\nctxt 0\nbtime ");
    put_dec(t, clock_realtime_ns() / 1000000000ull - time_get_uptime_ms() / 1000);
    putf(t, "\nprocesses 1\nprocs_running 1\nprocs_blocked 0\n");
}

static void make_self_stat(text_t* t) {
    process_t* o = proc_mem_owner(current_process);
    put_dec(t, o->pid);
    putf(t, " (%s) R 1 1 1 0 -1 4194304 0 0 0 0 ", lx_self()->name);
    put_dec(t, o->cpu_time_ms / 10);
    putf(t, " 0 0 0 20 0 %d 0 ", lx_prog()->live + 1);
    put_dec(t, o->creation_time_ms / 10);
    putf(t, " ");
    put_dec(t, uvm_mapped_bytes(o));
    putf(t, " ");
    put_dec(t, uvm_committed_bytes(o) / 4096);
    putf(t, " 18446744073709551615 0 0 ");
    put_dec(t, lx_prog()->stack_start);         // field 28: glibc and Java look for it
    putf(t, " 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
}

static void make_self_status(text_t* t) {
    process_t* o = proc_mem_owner(current_process);
    putf(t, "Name:\t%s\nUmask:\t0022\nState:\tR (running)\nTgid:\t", lx_self()->name);
    put_dec(t, o->pid);
    putf(t, "\nPid:\t");
    put_dec(t, o->pid);
    putf(t, "\nPPid:\t1\nTracerPid:\t0\nUid:\t0\t0\t0\t0\nGid:\t0\t0\t0\t0\nVmSize:\t");
    put_dec(t, uvm_mapped_bytes(o) / 1024);
    putf(t, " kB\nVmRSS:\t");
    put_dec(t, uvm_committed_bytes(o) / 1024);
    putf(t, " kB\nThreads:\t%d\nCpus_allowed_list:\t0-%u\n", lx_prog()->live + 1, lx_cpu_count() - 1);
}

static void make_statm(text_t* t) {
    process_t* o = proc_mem_owner(current_process);
    put_dec(t, uvm_mapped_bytes(o) / 4096);
    putf(t, " ");
    put_dec(t, uvm_committed_bytes(o) / 4096);
    putf(t, " 0 1 0 0 0\n");
}

static void make_cmdline(text_t* t) { put_bytes(t, lx_prog()->cmdline, lx_prog()->cmdline_len); }
static void make_environ(text_t* t) { put_bytes(t, lx_prog()->environ, lx_prog()->environ_len); }
static void make_auxv(text_t* t) { put_bytes(t, lx_prog()->auxv, lx_prog()->auxv_len); }
static void make_comm(text_t* t) { putf(t, "%s\n", lx_self()->name); }
static void make_uptime(text_t* t) {
    uint64_t ms = time_get_uptime_ms();
    put_dec(t, ms / 1000);
    putf(t, ".%02u 0.00\n", (uint32_t)(ms % 1000 / 10));
}
static void make_cpus(text_t* t) {
    if (lx_cpu_count() > 1) putf(t, "0-%u\n", lx_cpu_count() - 1);
    else putf(t, "0\n");
}
static void make_uuid(text_t* t) {
    for (int i = 0; i < 5; i++) {
        uint64_t v = (uint64_t)clock_monotonic_ns() * 0x9E3779B97F4A7C15ull;
        if (i) putf(t, "-");
        put_hex(t, v >> 16, i == 0 ? 8 : i == 4 ? 12 : 4);
    }
    putf(t, "\n");
}

typedef struct {
    const char* path;               // /proc/self stands for this program's number too
    lx_kind_t kind;
    void (*make)(text_t* t);
    const char* text;
} entry_t;

static const entry_t g_entries[] = {
    { "/dev/null", LX_NULL, NULL, NULL },
    { "/dev/zero", LX_ZERO, NULL, NULL },
    { "/dev/full", LX_ZERO, NULL, NULL },
    { "/dev/random", LX_RANDOM, NULL, NULL },
    { "/dev/urandom", LX_RANDOM, NULL, NULL },
    { "/dev/tty", LX_STDOUT, NULL, NULL },
    { "/dev/stdin", LX_STDIN, NULL, NULL },
    { "/dev/stdout", LX_STDOUT, NULL, NULL },
    { "/dev/stderr", LX_STDOUT, NULL, NULL },
    { "/proc/cpuinfo", LX_MEM, make_cpuinfo, NULL },
    { "/proc/meminfo", LX_MEM, make_meminfo, NULL },
    { "/proc/stat", LX_MEM, make_stat, NULL },
    { "/proc/uptime", LX_MEM, make_uptime, NULL },
    { "/proc/loadavg", LX_MEM, NULL, "0.00 0.00 0.00 1/1 1\n" },
    { "/proc/version", LX_MEM, NULL, "Linux version 6.1.0 (Minimal-OS)\n" },
    { "/proc/filesystems", LX_MEM, NULL, "nodev\tproc\n\text4\n" },
    { "/proc/mounts", LX_MEM, NULL, "/dev/disk0 / ext4 rw 0 0\nproc /proc proc rw 0 0\n" },
    { "/proc/self/maps", LX_MEM, make_maps, NULL },
    { "/proc/self/cmdline", LX_MEM, make_cmdline, NULL },
    { "/proc/self/environ", LX_MEM, make_environ, NULL },
    { "/proc/self/auxv", LX_MEM, make_auxv, NULL },
    { "/proc/self/comm", LX_MEM, make_comm, NULL },
    { "/proc/self/stat", LX_MEM, make_self_stat, NULL },
    { "/proc/self/statm", LX_MEM, make_statm, NULL },
    { "/proc/self/status", LX_MEM, make_self_status, NULL },
    { "/proc/self/cgroup", LX_MEM, NULL, "0::/\n" },
    { "/proc/self/coredump_filter", LX_MEM, NULL, "00000033\n" },
    { "/proc/self/mounts", LX_MEM, NULL, "/dev/disk0 / ext4 rw 0 0\nproc /proc proc rw 0 0\n" },
    { "/proc/self/mountinfo", LX_MEM, NULL,
      "1 0 0:1 / / rw - ext4 /dev/disk0 rw\n2 1 0:2 / /proc rw - proc proc rw\n" },
    { "/proc/sys/vm/overcommit_memory", LX_MEM, NULL, "1\n" },
    { "/proc/sys/vm/mmap_min_addr", LX_MEM, NULL, "65536\n" },
    { "/proc/sys/vm/max_map_count", LX_MEM, NULL, "1048576\n" },
    { "/proc/sys/kernel/pid_max", LX_MEM, NULL, "4194304\n" },
    { "/proc/sys/kernel/threads-max", LX_MEM, NULL, "32768\n" },
    { "/proc/sys/kernel/osrelease", LX_MEM, NULL, "6.1.0\n" },
    { "/proc/sys/kernel/ostype", LX_MEM, NULL, "Linux\n" },
    { "/proc/sys/kernel/hostname", LX_MEM, NULL, "minimal-os\n" },
    { "/proc/sys/kernel/random/uuid", LX_MEM, make_uuid, NULL },
    { "/proc/sys/kernel/random/boot_id", LX_MEM, make_uuid, NULL },
    { "/proc/sys/net/core/somaxconn", LX_MEM, NULL, "128\n" },
    { "/sys/devices/system/cpu/online", LX_MEM, make_cpus, NULL },
    { "/sys/devices/system/cpu/possible", LX_MEM, make_cpus, NULL },
    { "/sys/devices/system/cpu/present", LX_MEM, make_cpus, NULL },
    { "/sys/kernel/mm/transparent_hugepage/enabled", LX_MEM, NULL, "always madvise [never]\n" },
    { "/sys/kernel/mm/transparent_hugepage/defrag", LX_MEM, NULL, "always defer defer+madvise madvise [never]\n" },
};
#define ENTRIES (sizeof(g_entries) / sizeof(g_entries[0]))

/* ------------------------------------------------------------------ names */

// "/proc/<own number>/x", "/proc/thread-self/x" and "/proc/self/task/<n>/x"
// are all "/proc/self/x" here. Returns the clean path in `out`.
static void canonical(const char* in, char* out) {
    char me[24];
    uint_to_str(proc_mem_owner(current_process)->pid, me);
    const char* rest = NULL;
    size_t n = strlen(me);
    if (strncmp(in, "/proc/", 6) == 0) {
        if (strncmp(in + 6, me, n) == 0 && (in[6 + n] == '/' || !in[6 + n])) rest = in + 6 + n;
        else if (strncmp(in + 6, "thread-self", 11) == 0 && (in[17] == '/' || !in[17])) rest = in + 17;
        else if (strncmp(in + 6, "self", 4) == 0 && (in[10] == '/' || !in[10])) rest = in + 10;
    }
    if (!rest) { snprintf(out, LX_PATH, "%s", in); return; }
    if (strncmp(rest, "/task/", 6) == 0 && rest[6]) {
        rest += 6;
        while (*rest && *rest != '/') rest++;
    }
    snprintf(out, LX_PATH, "/proc/self%s", rest);
}

// The program's file number in "/proc/self/fd/N" or "/dev/fd/N", or -1.
static int fd_of(const char* c) {
    const char* s = strncmp(c, "/proc/self/fd/", 14) == 0 ? c + 14
                  : strncmp(c, "/dev/fd/", 8) == 0 ? c + 8 : NULL;
    if (!s || !*s) return -1;
    int fd = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || fd > LX_MAX_FDS) return -1;
        fd = fd * 10 + (*s - '0');
    }
    return fd;
}

static const entry_t* find(const char* c) {
    for (size_t i = 0; i < ENTRIES; i++) if (strcmp(g_entries[i].path, c) == 0) return &g_entries[i];
    return NULL;
}

static bool is_folder(const char* c) {
    if (strcmp(c, "/proc/self/fd") == 0 || strcmp(c, "/dev/fd") == 0 ||
        strcmp(c, "/proc/self/task") == 0 || strcmp(c, "/mnt") == 0) return true;
    size_t n = strlen(c);
    for (size_t i = 0; i < ENTRIES; i++)
        if (strncmp(g_entries[i].path, c, n) == 0 && g_entries[i].path[n] == '/') return true;
    return false;
}

static bool is_virtual_path(const char* p) {
    return strncmp(p, "/proc", 5) == 0 || strncmp(p, "/sys", 4) == 0 || strncmp(p, "/dev", 4) == 0 ||
           strcmp(p, "/mnt") == 0;
}

int lx_virt_kind(const char* lpath, bool* is_virtual) {
    char c[LX_PATH];
    *is_virtual = is_virtual_path(lpath);
    canonical(lpath, c);
    int fd = fd_of(c);
    if (fd >= 0) {
        lx_file_t* f = lx_fd_get(fd);
        if (!f) return -1;
        int kind = (int)f->node->kind;
        lx_file_put(f);
        return kind;
    }
    const entry_t* e = find(c);
    if (e) return (int)e->kind;
    return is_folder(c) ? LX_DIR : -1;
}

lx_node_t* lx_virt_open(const char* lpath, bool* is_virtual) {
    char c[LX_PATH];
    *is_virtual = is_virtual_path(lpath);
    canonical(lpath, c);
    int fd = fd_of(c);
    if (fd >= 0) {
        lx_file_t* f = lx_fd_get(fd);
        if (!f) return NULL;
        lx_node_t* n = f->node;
        lx_node_get(n);
        lx_file_put(f);
        return n;
    }
    const entry_t* e = find(c);
    if (!e) return is_folder(c) ? lx_node_new(LX_DIR, lpath) : NULL;
    lx_node_t* n = lx_node_new(e->kind, lpath);
    if (!n) return NULL;
    if (e->kind == LX_STDOUT) n->count = strcmp(c, "/dev/stderr") == 0 ? 2 : 1;
    if (e->kind == LX_MEM) {
        text_t t = { n, false };
        if (e->make) e->make(&t);
        else put_bytes(&t, e->text, strlen(e->text));
    }
    return n;
}

int64_t lx_virt_readlink(const char* lpath, char* out, size_t room) {
    char c[LX_PATH];
    canonical(lpath, c);
    if (strcmp(c, "/proc/self/exe") == 0) snprintf(out, room, "%s", lx_prog()->exe);
    else if (strcmp(c, "/proc/self/root") == 0) snprintf(out, room, "/");
    else if (strcmp(c, "/proc/self/cwd") == 0) {
        char l[LX_PATH];
        if (!lx_cwd(l)) return -1;
        snprintf(out, room, "%s", l);
    } else {
        int fd = fd_of(c);
        lx_file_t* f = fd >= 0 ? lx_fd_get(fd) : NULL;
        if (!f) return -1;
        snprintf(out, room, "%s", f->node->lpath ? f->node->lpath : "?");
        lx_file_put(f);
    }
    return (int64_t)strlen(out);
}

uint32_t lx_virt_list(const char* lpath, minimafs_dir_entry_t** out) {
    char c[LX_PATH];
    canonical(lpath, c);
    uint32_t n = 0;
    minimafs_dir_entry_t* list = (minimafs_dir_entry_t*)alloc(LX_MAX_FDS * sizeof(*list));
    *out = list;
    if (!list) return 0;
    if (strcmp(c, "/proc/self/fd") == 0 || strcmp(c, "/dev/fd") == 0) {
        lx_proc_t* p = lx_prog();
        for (int fd = 0; fd < LX_MAX_FDS; fd++) {
            if (!p->fds[fd]) continue;
            uint_to_str((uint64_t)fd, list[n].name);
            list[n++].type = MINIMAFS_TYPE_FILE;
        }
        return n;
    }
    if (strcmp(c, "/proc/self/task") == 0) {
        uint64_t flags = scheduler_lock();
        for (process_t* p = proc_list_head; p && n < LX_MAX_FDS; p = p->next) {
            if (!p->lxt || ((lx_thread_t*)p->lxt)->prog != lx_prog()) continue;
            uint_to_str(p->pid, list[n].name);
            list[n++].type = MINIMAFS_TYPE_DIR;
        }
        scheduler_unlock(flags);
        return n;
    }
    if (strcmp(c, "/mnt") == 0) {
        for (uint8_t d = 0; d < MINIMAFS_MAX_DRIVES; d++) {
            minimafs_drive_t* drive = get_drive(d);
            if (!drive || !drive->mounted) continue;
            uint_to_str(d, list[n].name);
            list[n++].type = MINIMAFS_TYPE_DIR;
        }
        return n;
    }
    size_t len = strlen(c);
    for (size_t i = 0; i < ENTRIES; i++) {
        const char* p = g_entries[i].path;
        if (strncmp(p, c, len) != 0 || p[len] != '/') continue;
        const char* name = p + len + 1;
        size_t m = 0;
        while (name[m] && name[m] != '/' && m < sizeof(list[n].name) - 1) m++;
        bool have = false;
        for (uint32_t k = 0; k < n && !have; k++)
            have = strlen(list[k].name) == m && strncmp(list[k].name, name, m) == 0;
        if (have) continue;
        memcpy(list[n].name, name, m);
        list[n].name[m] = 0;
        list[n++].type = name[m] == '/' ? MINIMAFS_TYPE_DIR : MINIMAFS_TYPE_FILE;
    }
    return n;
}
