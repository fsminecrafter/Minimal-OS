// The kernel's FarcadeGL (src/modules/GPU) as a part of a Linux program: what fgpu.c needs from
// the rest of the kernel, so that libGL can be tested on the build machine. CPU backend only.
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "x86_64/fgpu.h"
#include "x86_64/fgpu_backend.h"
#include "x86_64/gpucore.h"
#include "x86_64/proc.h"
#include "x86_64/smp.h"
#include "x86_64/smp_par.h"
#include "x86_64/user_ptr.h"
#include "x86_64/waitq.h"
#include "x86_64/window_manager.h"
#include "graphics.h"
#include "prochandler.h"
#include "serial.h"

static process_t g_self;
cpu_local_t g_cpus[MAX_CPUS];
volatile uint32_t g_tlb_pending;
fgpu_backend_t fgpu_backend_nvidia;

void tlb_service(void) {}
uint32_t smp_current_cpu_id(void) { return 0; }
void* alloc(size_t n) { return calloc(1, n ? n : 1); }
void* alloc_unzeroed(size_t n) { return malloc(n ? n : 1); }
void free_mem(void* p) { free(p); }
process_t* findProcessByPID(uint64_t pid) { (void)pid; return &g_self; }
process_t* proc_create(const char* name, void (*entry)()) { (void)name; (void)entry; return NULL; }
gpu_device_t* getSystemGPU(void) { return NULL; }
gpu_adapter_t* gpu_primary_adapter(void) { return NULL; }
uint64_t proc_window_pid(void) { return 1; }
uint64_t gpu_vram_alloc(gpu_adapter_t* a, uint64_t size, uint64_t align, uint64_t owner) { (void)a; (void)size; (void)align; (void)owner; return GPU_VRAM_INVALID; }
void gpu_vram_free(gpu_adapter_t* a, uint64_t o) { (void)a; (void)o; }
uint64_t gpu_vram_used(const gpu_adapter_t* a) { (void)a; return 0; }
uint32_t graphics_get_width(void) { return 1920; }
uint32_t graphics_get_height(void) { return 1080; }
bool graphics_has_screen_owner(void) { return false; }
uint64_t graphics_screen_owner_pid(void) { return 0; }
bool graphics_present_scaled(const gfx_surface_t* s, uint32_t scale, int32_t x, int32_t y) { (void)s; (void)scale; (void)x; (void)y; return false; }
bool window_manager_present_target(uint32_t w, uint64_t o, window_present_target_t* t) { (void)w; (void)o; (void)t; return false; }
uint64_t window_manager_present_done(uint32_t i, uint64_t o, window_present_target_t* t, uint32_t x, uint32_t y, uint32_t w, uint32_t h) { (void)i; (void)o; (void)t; (void)x; (void)y; (void)w; (void)h; return 0; }
uint64_t window_manager_syscall(const syscall_window_request_t* r, uint64_t o, bool m) { (void)r; (void)o; (void)m; return SYS_ERR_INVAL; }
void graphics_terminal_redraw(void) {}
void serial_write_str(const char* s) { (void)s; }
bool syscall_user_range_ok(const void* p, size_t n, bool w) { (void)n; (void)w; return p != NULL; }
bool syscall_user_copy_out(void* d, const void* s, size_t n) { memcpy(d, s, n); return true; }
int clock_gettime(int clock, long t[2]);       // <time.h> is the kernel's here
uint64_t clock_monotonic_ns(void) { long t[2]; clock_gettime(1, t); return (uint64_t)t[0] * 1000000000ull + (uint64_t)t[1]; }
uint64_t time_get_uptime_ms(void) { return clock_monotonic_ns() / 1000000; }
waitq_result_t waitq_wait(const void* a, uint64_t k, bool (*f)(void*), void* arg, uint64_t d) { (void)a; (void)k; (void)f; (void)arg; (void)d; return WAITQ_WOKEN; }
uint32_t waitq_wake(const void* a, uint64_t k, uint32_t n) { (void)a; (void)k; (void)n; return 0; }

// Several workers, one after another: finds work split wrongly between cores.
uint32_t smp_par_workers(void) { return 4; }
void smp_par_run(smp_par_fn fn, void* ctx, uint32_t parts) { for (uint32_t i = 0; i < parts; i++) fn(ctx, i, i % 4); }

uint64_t mos_gl_host_syscall(void* request) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    g_self.pid = 1;
    g_cpus[0].current_process = &g_self;
    uint64_t r = fgpu_syscall(request);
    pthread_mutex_unlock(&lock);
    return r;
}
