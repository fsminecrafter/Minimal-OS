// tests/linux/lxtest.c - what Linux programs need from the kernel (src/impl/lx).
//
// An ordinary Linux program: it passes on Linux, and has to pass on Minimal-OS
// without being changed. tools/debug/ci_linux.py builds it and runs it in QEMU.
//   lxtest [folder]     everything; "LXTEST PASS" at the end
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: %s (errno %d)\n", __func__, __LINE__, #c, errno); fflush(stdout); } } while (0)

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
static void nap(int ms) { struct timespec t = { ms / 1000, ms % 1000 * 1000000L }; nanosleep(&t, NULL); }

/* ---------------------------------------------------------------- memory */

static void memory(void) {
    long P = 4096;
    char* m = mmap(NULL, 16 * P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(m != MAP_FAILED && m[0] == 0 && m[16 * P - 1] == 0);
    memset(m, 7, 16 * P);
    CHECK(munmap(m + 4 * P, 2 * P) == 0);
    CHECK(mmap(m + 4 * P, P, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == m + 4 * P);
    CHECK(mmap(m + 4 * P, P, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED && errno == EEXIST);
    CHECK(m[4 * P] == 0 && m[3 * P] == 7 && m[6 * P] == 7);
    CHECK(mmap(m, 2 * P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == m && m[0] == 0 && m[2 * P] == 7);
    CHECK(madvise(m + 2 * P, P, MADV_DONTNEED) == 0 && m[2 * P] == 0 && m[3 * P] == 7);
    CHECK(mprotect(m + 5 * P, P, PROT_READ) == -1 && errno == ENOMEM);
    CHECK(munmap(m, 16 * P) == 0);

    // A large reservation costs nothing until it is used.
    char* r = mmap(NULL, 64ul << 30, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    CHECK(r != MAP_FAILED && mprotect(r + (5ul << 30), P, PROT_READ | PROT_WRITE) == 0);
    r[5ul << 30] = 1;
    CHECK(munmap(r, 64ul << 30) == 0);

    char* g = mmap(NULL, 3 * P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(g, 9, 3 * P);
    g = mremap(g, 3 * P, 100 * P, MREMAP_MAYMOVE);
    CHECK(g != MAP_FAILED && g[3 * P - 1] == 9 && g[3 * P] == 0);
    g = mremap(g, 100 * P, P, 0);
    CHECK(g != MAP_FAILED && g[0] == 9);
    munmap(g, P);

    char* b = sbrk(0);
    CHECK(sbrk(100000) == b && (b[99999] = 3) == 3 && sbrk(-100000) == b + 100000 && sbrk(0) == b);

    void* big = malloc(50 << 20);
    CHECK(big && (memset(big, 1, 50 << 20), 1));
    free(big);
}

/* ----------------------------------------------------------------- files */

static char g_dir[200];
static char* in_dir(const char* name) {
    static char paths[4][300];
    static int i;
    i = (i + 1) & 3;
    snprintf(paths[i], sizeof(paths[i]), "%s/%s", g_dir, name);
    return paths[i];
}

static void files(void) {
    char b[300];
    struct stat st;
    unlink(in_dir("a")); unlink(in_dir("b")); unlink(in_dir("d/x")); rmdir(in_dir("d"));
    CHECK(open(in_dir("a"), O_RDONLY) == -1 && errno == ENOENT);
    int f = open(in_dir("a"), O_RDWR | O_CREAT | O_EXCL, 0644);
    CHECK(f >= 0);
    CHECK(open(in_dir("a"), O_RDWR | O_CREAT | O_EXCL, 0644) == -1 && errno == EEXIST);
    CHECK(write(f, "0123456789", 10) == 10 && lseek(f, 0, SEEK_CUR) == 10);
    CHECK(pwrite(f, "AB", 2, 4) == 2 && pread(f, b, 10, 0) == 10 && !memcmp(b, "0123AB6789", 10));
    CHECK(lseek(f, 20, SEEK_SET) == 20 && write(f, "z", 1) == 1);
    CHECK(pread(f, b, 50, 8) == 13 && !memcmp(b, "89\0\0\0\0\0\0\0\0\0\0z", 13));
    // Another open of the same path sees it at once.
    int f2 = open(in_dir("a"), O_RDONLY);
    CHECK(f2 >= 0 && fstat(f2, &st) == 0 && st.st_size == 21 && S_ISREG(st.st_mode));
    CHECK(stat(in_dir("a"), &st) == 0 && st.st_size == 21);
    CHECK(write(f2, "x", 1) == -1 && errno == EBADF);
    CHECK(ftruncate(f, 5) == 0 && read(f2, b, 50) == 5 && read(f2, b, 50) == 0);
    int fa = open(in_dir("a"), O_WRONLY | O_APPEND);
    CHECK(write(fa, "++", 2) == 2 && pread(f2, b, 50, 0) == 7 && !memcmp(b, "0123A++", 7));
    struct iovec v[2] = { { "xy", 2 }, { "z", 1 } };
    CHECK(writev(fa, v, 2) == 3 && lseek(f2, 0, SEEK_END) == 10);
    close(fa);

    // A file mapped, and the page after its end.
    char* m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, f2, 0);
    CHECK(m != MAP_FAILED && !memcmp(m, "0123A++xyz", 10) && m[10] == 0);
    m[0] = '!';
    CHECK(pread(f2, b, 1, 0) == 1 && b[0] == '0');
    munmap(m, 4096);

    // Renamed, replaced and deleted while open.
    CHECK(rename(in_dir("a"), in_dir("b")) == 0 && access(in_dir("a"), F_OK) == -1);
    CHECK(pwrite(f, "r", 1, 0) == 1 && pread(f2, b, 2, 0) == 2 && b[0] == 'r');
    CHECK(unlink(in_dir("b")) == 0 && stat(in_dir("b"), &st) == -1 && errno == ENOENT);
    CHECK(pread(f2, b, 50, 0) == 10 && b[0] == 'r' && write(f, "k", 1) == 1);
    close(f); close(f2);
    CHECK(access(in_dir("b"), F_OK) == -1);

    CHECK(mkdir(in_dir("d"), 0755) == 0 && mkdir(in_dir("d"), 0755) == -1 && errno == EEXIST);
    int d = open(in_dir("d"), O_RDONLY | O_DIRECTORY);
    int x = openat(d, "x", O_CREAT | O_WRONLY, 0644);
    CHECK(d >= 0 && x >= 0 && close(x) == 0);
    CHECK(rmdir(in_dir("d")) == -1 && errno == ENOTEMPTY);
    DIR* dp = opendir(in_dir("d"));
    int n = 0;
    for (struct dirent* e; dp && (e = readdir(dp));) n += !strcmp(e->d_name, "x") ? 10 : 1;
    CHECK(n == 12);
    if (dp) closedir(dp);
    char old[300], cwd[300];
    CHECK(getcwd(old, sizeof(old)) && chdir(in_dir("d")) == 0 && getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, in_dir("d")));
    CHECK(access("x", R_OK) == 0 && access("../d/./x", R_OK) == 0 && access("y", R_OK) == -1);
    CHECK(chdir(old) == 0);
    close(d);
    CHECK(open(in_dir("d/x/y"), O_RDONLY) == -1);
    CHECK(unlink(in_dir("d")) == -1 && unlink(in_dir("d/x")) == 0 && rmdir(in_dir("d")) == 0);

    // More than goes through the kernel in one piece.
    size_t big = 300001;
    char *w = malloc(big), *r = malloc(big);
    for (size_t i = 0; i < big; i++) w[i] = (char)(i * 31 >> 3);
    FILE* o = fopen(in_dir("a"), "w+");
    CHECK(o && fwrite(w, 1, big, o) == big && fflush(o) == 0 && fsync(fileno(o)) == 0);
    rewind(o);
    CHECK(fread(r, 1, big, o) == big && !memcmp(w, r, big));
    fclose(o);
    unlink(in_dir("a"));
    free(w); free(r);

    int z = open("/dev/zero", O_RDONLY), u = open("/dev/urandom", O_RDONLY), nul = open("/dev/null", O_RDWR);
    b[0] = 1;
    CHECK(read(z, b, 4) == 4 && !b[0] && read(nul, b, 4) == 0 && write(nul, b, 4) == 4);
    uint64_t q[2] = { 0, 0 };
    CHECK(read(u, q, 16) == 16 && q[0] != q[1]);
    close(z); close(u); close(nul);
    o = fopen("/proc/self/maps", "r");
    int stack = 0;
    while (o && fgets(b, sizeof(b), o)) stack += strstr(b, "[stack]") != NULL;
    CHECK(stack == 1);
    if (o) fclose(o);
    ssize_t l = readlink("/proc/self/exe", b, sizeof(b) - 1);
    CHECK(l > 0 && (b[l] = 0, strstr(b, "lxtest")));
    CHECK(readlink(g_dir, b, sizeof(b)) == -1);
}

/* --------------------------------------------------------------- threads */

static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static long g_sum;
static int g_turn;
static __thread int tls_value = 5;

static void* adder(void* a) {
    tls_value += (int)(long)a;
    for (int i = 0; i < 20000; i++) { pthread_mutex_lock(&g_mutex); g_sum++; pthread_mutex_unlock(&g_mutex); }
    return (void*)(long)tls_value;
}
static void* quick(void* a) { return a; }
static void* ping(void* a) {
    for (int i = 0; i < 500; i++) {
        pthread_mutex_lock(&g_mutex);
        while (g_turn != (int)(long)a) pthread_cond_wait(&g_cond, &g_mutex);
        g_turn = !g_turn;
        pthread_cond_broadcast(&g_cond);
        pthread_mutex_unlock(&g_mutex);
    }
    return NULL;
}

// Threads that map and unmap all the time get each other's old addresses. What
// one has written must stay, and new memory must be empty.
static void* mapper(void* a) {
    uint64_t me = (uint64_t)(long)a + 1;
    long bad = 0;
    for (uint64_t round = 1; round <= 60; round++) {
        size_t size = (size_t)(1 + (round * me) % 5) << 21;
        char* m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) return (void*)-1;
        for (int pass = 0; pass < 2; pass++)
            for (size_t at = 0; at < size; at += 65536) {
                uint64_t* w = (uint64_t*)(m + at);
                if (*w != (pass ? me << 32 | round : 0)) bad++;
                *w = me << 32 | round;
            }
        munmap(m, size);
    }
    return (void*)bad;
}

static void threads(void) {
    pthread_t t[8];
    void* r;
    for (long i = 0; i < 8; i++) CHECK(pthread_create(&t[i], NULL, adder, (void*)i) == 0);
    for (long i = 0; i < 8; i++) CHECK(pthread_join(t[i], &r) == 0 && (long)r == 5 + i);
    CHECK(g_sum == 160000 && tls_value == 5);
    int ok = 1;
    for (long i = 0; i < 300; i++)
        ok &= pthread_create(&t[0], NULL, quick, (void*)i) == 0 && pthread_join(t[0], &r) == 0 && (long)r == i;
    CHECK(ok);
    for (long i = 0; i < 4; i++) pthread_create(&t[i], NULL, mapper, (void*)i);
    for (long i = 0; i < 4; i++) { pthread_join(t[i], &r); CHECK(r == NULL); }
    pthread_create(&t[0], NULL, ping, (void*)0);
    pthread_create(&t[1], NULL, ping, (void*)1);
    pthread_join(t[0], NULL); pthread_join(t[1], NULL);
    CHECK(g_turn == 0);

    struct timespec until;
    uint64_t t0 = now_ms();
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 30000000;
    if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
    pthread_mutex_lock(&g_mutex);
    CHECK(pthread_cond_timedwait(&g_cond, &g_mutex, &until) == ETIMEDOUT);
    pthread_mutex_unlock(&g_mutex);
    CHECK(now_ms() - t0 >= 28 && now_ms() - t0 < 2000);
    t0 = now_ms();
    nap(20);
    CHECK(now_ms() - t0 >= 19);
    int word = 1;
    CHECK(syscall(SYS_futex, &word, 0, 2, NULL, NULL, 0) == -1 && errno == EAGAIN);
    CHECK(syscall(SYS_futex, (void*)8, 0, 2, NULL, NULL, 0) == -1 && errno == EFAULT);

    pthread_attr_t at;
    void* base; size_t size;
    CHECK(pthread_getattr_np(pthread_self(), &at) == 0 && pthread_attr_getstack(&at, &base, &size) == 0);
    CHECK((char*)&at > (char*)base && (char*)&at < (char*)base + size);
    cpu_set_t set;
    CHECK(sched_getaffinity(0, sizeof(set), &set) == 0 && CPU_COUNT(&set) >= 1 && CPU_COUNT(&set) == sysconf(_SC_NPROCESSORS_ONLN));
}

/* --------------------------------------------------------------- signals */

static volatile sig_atomic_t g_hits, g_last, g_on_alt;
static char* g_alt;
static sigjmp_buf g_back;

static void count(int s) { g_hits++; g_last = s; }
static void with_info(int s, siginfo_t* si, void* c) {
    (void)c;
    char here;
    g_hits++; g_last = s;
    g_on_alt = &here > g_alt && &here < g_alt + 65536 && si->si_signo == s && si->si_pid == getpid();
}
static void jump(int s, siginfo_t* si, void* c) { (void)s; (void)c; g_last = (int)(si->si_code); siglongjmp(g_back, 1); }
// Goes on after the instruction that faulted (2 bytes: mov (%rax),%eax).
static void step_over(int s, siginfo_t* si, void* c) {
    ucontext_t* u = c;
    g_last = s;
    CHECK(si->si_addr == (void*)0x1230 && u->uc_mcontext.gregs[REG_CR2] == 0x1230 && u->uc_mcontext.gregs[REG_TRAPNO] == 14);
    u->uc_mcontext.gregs[REG_RIP] += 2;
    u->uc_mcontext.gregs[REG_RAX] = 77;
    double d = 1; for (int i = 0; i < 9; i++) d *= 1.5;     // the interrupted code's registers survive
    *(volatile double*)&d = d;
}
static void set(int s, void* h, int flags) {
    struct sigaction a;
    memset(&a, 0, sizeof(a));
    a.sa_sigaction = (void (*)(int, siginfo_t*, void*))h;
    a.sa_flags = flags;
    CHECK(sigaction(s, &a, NULL) == 0);
}

static atomic_int g_spin, g_tid;
static void* spinner(void* a) { (void)a; g_tid = (int)syscall(SYS_gettid); while (!g_spin) { } return NULL; }
static void stop_spin(int s) { (void)s; if (syscall(SYS_gettid) == g_tid) g_spin = 1; }
static sem_t g_sem;
static void* reader(void* a) { char c; long r = read((int)(long)a, &c, 1); return (void*)(r == -1 ? -errno : r); }

static void signals(void) {
    set(SIGUSR1, count, 0);
    CHECK(raise(SIGUSR1) == 0 && g_hits == 1 && g_last == SIGUSR1);
    sigset_t s, old, pend;
    sigemptyset(&s); sigaddset(&s, SIGUSR1);
    CHECK(sigprocmask(SIG_BLOCK, &s, &old) == 0 && raise(SIGUSR1) == 0 && g_hits == 1);
    CHECK(sigpending(&pend) == 0 && sigismember(&pend, SIGUSR1));
    sigsuspend(&old);
    CHECK(errno == EINTR && g_hits == 2);
    raise(SIGUSR1);
    siginfo_t si;
    struct timespec zero = { 0, 0 };
    CHECK(sigtimedwait(&s, &si, &zero) == SIGUSR1 && g_hits == 2 && sigtimedwait(&s, &si, &zero) == -1 && errno == EAGAIN);
    sigprocmask(SIG_SETMASK, &old, NULL);
    CHECK(g_hits == 2);

    g_alt = malloc(65536);
    stack_t ss = { .ss_sp = g_alt, .ss_size = 65536 };
    CHECK(sigaltstack(&ss, NULL) == 0);
    set(SIGUSR2, with_info, SA_SIGINFO | SA_ONSTACK);
    CHECK(kill(getpid(), SIGUSR2) == 0 && g_last == SIGUSR2 && g_on_alt);

    set(SIGSEGV, step_over, SA_SIGINFO);
    double keep = 3.25;
    long v;
    __asm__ volatile("movsd %1, %%xmm7; mov $0x1230, %%rax; .byte 0x8B, 0x00; movsd %%xmm7, %1; mov %%rax, %0"
                     : "=r"(v), "+m"(keep) :: "rax", "xmm7");
    CHECK(v == 77 && g_last == SIGSEGV && keep == 3.25);
    set(SIGSEGV, jump, SA_SIGINFO | SA_ONSTACK);
    char* p = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (!sigsetjmp(g_back, 1)) { *(volatile char*)p = 1; CHECK(0); }
    CHECK(g_last == SEGV_ACCERR);
    if (!sigsetjmp(g_back, 1)) { *(volatile char*)0x10; CHECK(0); }
    CHECK(g_last == SEGV_MAPERR);
    set(SIGFPE, jump, SA_SIGINFO);
    volatile int zero_i = 0;
    if (!sigsetjmp(g_back, 1)) { zero_i = 5 / zero_i; CHECK(0); }
    CHECK(g_last == FPE_INTDIV);
    set(SIGILL, jump, SA_SIGINFO);
    if (!sigsetjmp(g_back, 1)) { __asm__ volatile("ud2"); CHECK(0); }
    signal(SIGSEGV, SIG_DFL); signal(SIGFPE, SIG_DFL); signal(SIGILL, SIG_DFL);

    // A thread that never calls the kernel still gets its signal.
    pthread_t t;
    signal(SIGUSR1, stop_spin);
    g_spin = 0; g_tid = 0;
    pthread_create(&t, NULL, spinner, NULL);
    while (!g_tid) nap(1);
    CHECK(pthread_kill(t, SIGUSR1) == 0 && pthread_join(t, NULL) == 0);

    // Waiting calls: EINTR without SA_RESTART, unnoticed with it.
    int fds[2];
    void* r;
    CHECK(pipe(fds) == 0);
    set(SIGUSR1, count, 0);
    pthread_create(&t, NULL, reader, (void*)(long)fds[0]);
    nap(20);
    pthread_kill(t, SIGUSR1);
    pthread_join(t, &r);
    CHECK((long)r == -EINTR);
    set(SIGUSR1, count, SA_RESTART);
    int before = g_hits;
    pthread_create(&t, NULL, reader, (void*)(long)fds[0]);
    nap(20);
    pthread_kill(t, SIGUSR1);
    nap(20);
    CHECK(write(fds[1], "x", 1) == 1);
    pthread_join(t, &r);
    CHECK((long)r == 1 && g_hits == before + 1);
    close(fds[0]);
    signal(SIGPIPE, SIG_IGN);
    CHECK(write(fds[1], "x", 1) == -1 && errno == EPIPE);
    close(fds[1]);
    signal(SIGUSR1, SIG_IGN);
    CHECK(raise(SIGUSR1) == 0);
    CHECK(kill(getpid(), 0) == 0);
}

/* ------------------------------------------------------- pipes and waiting */

static void* late_write(void* a) { nap(20); CHECK(write((int)(long)a, "12345678", 8) == 8); return NULL; }
static void* feeder(void* a) {
    static char block[10000];
    for (int i = 0; i < 50; i++) { memset(block, i, sizeof(block)); CHECK(write((int)(long)a, block, sizeof(block)) == sizeof(block)); }
    close((int)(long)a);
    return NULL;
}

static void waiting(void) {
    int p[2];
    pthread_t t;
    char b[64];
    CHECK(pipe2(p, O_NONBLOCK | O_CLOEXEC) == 0 && read(p[0], b, 1) == -1 && errno == EAGAIN);
    CHECK((fcntl(p[0], F_GETFL) & O_NONBLOCK) && fcntl(p[0], F_GETFD) == FD_CLOEXEC);
    struct pollfd f = { p[0], POLLIN, 0 };
    uint64_t t0 = now_ms();
    CHECK(poll(&f, 1, 30) == 0 && now_ms() - t0 >= 29);
    pthread_create(&t, NULL, late_write, (void*)(long)p[1]);
    CHECK(poll(&f, 1, 5000) == 1 && f.revents == POLLIN && read(p[0], b, 64) == 8);
    pthread_join(t, NULL);
    fd_set rs;
    struct timeval tv = { 0, 10000 };
    FD_ZERO(&rs); FD_SET(p[0], &rs);
    CHECK(select(p[0] + 1, &rs, NULL, NULL, &tv) == 0);
    close(p[1]);
    CHECK(poll(&f, 1, 0) == 1 && (f.revents & POLLHUP) && read(p[0], b, 1) == 0);
    close(p[0]);

    // More than the pipe holds.
    CHECK(pipe(p) == 0);
    pthread_create(&t, NULL, feeder, (void*)(long)p[1]);
    long total = 0, sum = 0, n;
    unsigned char c[7001];
    while ((n = read(p[0], c, sizeof(c))) > 0) { total += n; for (long i = 0; i < n; i++) sum += c[i]; }
    pthread_join(t, NULL);
    CHECK(total == 500000 && sum == 10000l * (49 * 50 / 2));
    close(p[0]);

    int e = eventfd(0, EFD_NONBLOCK), ep = epoll_create1(EPOLL_CLOEXEC);
    uint64_t v = 3;
    struct epoll_event ev = { .events = EPOLLIN, .data.u64 = 42 }, got[4];
    CHECK(e >= 0 && ep >= 0 && read(e, &v, 8) == -1 && errno == EAGAIN);
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, e, &ev) == 0 && epoll_ctl(ep, EPOLL_CTL_ADD, e, &ev) == -1 && errno == EEXIST);
    CHECK(epoll_wait(ep, got, 4, 0) == 0);
    pthread_create(&t, NULL, late_write, (void*)(long)e);
    CHECK(epoll_wait(ep, got, 4, 5000) == 1 && got[0].data.u64 == 42 && got[0].events == EPOLLIN);
    pthread_join(t, NULL);
    CHECK(read(e, &v, 8) == 8 && v == 0x3837363534333231ull);
    CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, e, NULL) == 0);
    close(e); close(ep);

    int s[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0);
    CHECK(write(s[0], "ab", 2) == 2 && send(s[1], "cde", 3, 0) == 3 && read(s[1], b, 64) == 2 && recv(s[0], b, 64, 0) == 3 && b[2] == 'e');
    CHECK(shutdown(s[0], SHUT_WR) == 0 && read(s[1], b, 64) == 0 && write(s[1], "z", 1) == 1 && read(s[0], b, 1) == 1);
    close(s[0]); close(s[1]);

    int d = dup(1), d2 = dup2(1, 50);
    CHECK(d > 2 && d2 == 50 && close(d) == 0 && close(d2) == 0 && close(d2) == -1 && errno == EBADF);
    (void)g_sem;
}

static void system_info(void) {
    struct timeval tv;
    struct rusage ru;
    struct rlimit rl;
    CHECK(gettimeofday(&tv, NULL) == 0 && tv.tv_sec > 1700000000);
    CHECK(getrusage(RUSAGE_SELF, &ru) == 0 && ru.ru_maxrss > 0);
    CHECK(getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur >= 65536);
    CHECK(sysconf(_SC_PHYS_PAGES) > 1000 && sysconf(_SC_PAGESIZE) == 4096);
    CHECK(getenv("PATH") && getpid() > 0 && syscall(SYS_gettid) == getpid());
    CHECK(syscall(9999) == -1 && errno == ENOSYS);
}

static void* ends_it(void* a) { (void)a; nap(20); printf("LXTEST PASS\n"); fflush(stdout); exit(7); }

/* ============================================================== direction */

// A program may run with the direction flag set (a copy that goes backwards).
// Interrupts arrive meanwhile; the kernel must not copy backwards because of
// it, and the flag must still be set afterwards.
static void direction(void) {
    int lost = 0;
    for (uint64_t end = now_ms() + 300; now_ms() < end;) {
        uint64_t flags;
        __asm__ volatile("std; mov $2000000, %%ecx; 1: dec %%ecx; jnz 1b; lea -128(%%rsp), %%rsp;"
                         "pushfq; pop %0; lea 128(%%rsp), %%rsp; cld" : "=r"(flags) :: "rcx", "cc", "memory");
        if (!(flags & 0x400)) lost++;
    }
    CHECK(lost == 0);
}

// Uses memory until there is none left. The system stops this program, and only this one.
static int use_up(void) {
    size_t mb = 0;
    for (;; mb++) {
        char* p = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) break;
        for (size_t i = 0; i < 1 << 20; i += 4096) p[i] = 1;
        if (mb % 64 == 0) printf("lxtest: %zu MB used\n", mb);
    }
    printf("lxtest: mmap refused more than %zu MB\n", mb);
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "use-up")) { setvbuf(stdout, NULL, _IOLBF, 0); return use_up(); }
    snprintf(g_dir, sizeof(g_dir), "%s", argc > 1 ? argv[1] : "/tmp");
    setvbuf(stdout, NULL, _IOLBF, 0);
    memory();
    files();
    threads();
    signals();
    waiting();
    direction();
    system_info();
    printf("lxtest: %d checks, %d failed\n", checks, failures);
    if (failures) { printf("LXTEST FAIL\n"); return 1; }
    // Threads that wait and compute must not keep the program from ending,
    // and the first thread may be gone by then.
    pthread_t t;
    int p[2];
    CHECK(pipe(p) == 0);
    g_spin = 0;
    pthread_create(&t, NULL, reader, (void*)(long)p[0]);
    pthread_create(&t, NULL, spinner, NULL);
    pthread_create(&t, NULL, ends_it, NULL);
    pthread_exit(NULL);
}
