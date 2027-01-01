// GLFW 3.4 for Linux programs on Minimal-OS: windows are mosWM windows, OpenGL is linuxlibs/gl.
// Written for Minimal-OS; only glfw3.h (the interface) is GLFW's own.
//
// Left out because mosWM has nothing like it: cursor pictures and a hidden cursor that still moves
// freely, window icons, opacity, gamma, joysticks and Vulkan. Programs are told so or see no effect.
#define _GNU_SOURCE
#define GLFW_INCLUDE_NONE
#define _GLFW_BUILD_DLL
#define VK_VERSION_1_0 1
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
typedef void* VkInstance;
typedef void* VkPhysicalDevice;
typedef uint64_t VkSurfaceKHR;
typedef int VkResult;
typedef struct VkAllocationCallbacks VkAllocationCallbacks;
typedef void (*PFN_vkVoidFunction)(void);
typedef PFN_vkVoidFunction (*PFN_vkGetInstanceProcAddr)(VkInstance, const char*);
#include "glfw3.h"
#include "../gl/mosgl.h"
#include "syscall.h"

#define WINDOWS 16
#define MONITORS 8
#define MODES 64
enum { K_SHIFT = 2, K_ALTGR = 0x40 };       // SYS_USB_KEY_TO_ASCII's modifier bits

struct GLFWmonitor { bool used; uint32_t index; char name[96]; int x, y; GLFWvidmode mode; GLFWvidmode modes[MODES]; int mode_count; void* user; };
struct GLFWcursor { int shape; };
struct GLFWwindow {
    bool used;
    uint32_t id;
    char title[256];
    int width, height, x, y;                // the size the program draws
    int real_w, real_h;                     // the window's; another one only in full screen with a size of its own (own_size)
    bool own_size;
    int min_w, min_h, max_w, max_h;
    int before[4];                          // size and place before full screen
    bool should_close, focused, iconified, maximized, visible, resizable, decorated, floating, focus_on_show, auto_iconify, hovered, pass_through;
    GLFWmonitor* monitor;
    void* user;
    mosgl_context_t* gl;
    int gl_width, gl_height, gl_real_w, gl_real_h;                // the back buffer's size (the context's thread)
    int major, minor, profile, forward, debug, api, robustness;
    int cursor_mode, sticky_keys, sticky_buttons, lock_mods, raw;
    double mouse_x, mouse_y;
    uint32_t buttons;
    unsigned char key[GLFW_KEY_LAST + 1], button[8];   // GLFW_PRESS, GLFW_RELEASE, or STUCK
    GLFWwindowposfun on_pos; GLFWwindowsizefun on_size; GLFWwindowclosefun on_close; GLFWwindowrefreshfun on_refresh; GLFWwindowfocusfun on_focus;
    GLFWwindowiconifyfun on_iconify; GLFWwindowmaximizefun on_maximize; GLFWframebuffersizefun on_fb_size; GLFWwindowcontentscalefun on_scale;
    GLFWkeyfun on_key; GLFWcharfun on_char; GLFWcharmodsfun on_char_mods; GLFWmousebuttonfun on_button; GLFWcursorposfun on_cursor; GLFWcursorenterfun on_enter;
    GLFWscrollfun on_scroll; GLFWdropfun on_drop;
};
#define STUCK 3

static bool ready;
static struct GLFWwindow windows[WINDOWS];
static struct GLFWmonitor monitors[MONITORS];
static GLFWmonitor* monitor_list[MONITORS];
static int monitor_count;
static uint64_t display_changes, time_base;
static GLFWerrorfun on_error;
static GLFWmonitorfun on_monitor;
static char* clipboard;
static volatile int wake_up;
static __thread int last_error;
static __thread char last_text[256];
static __thread GLFWwindow* current;
static struct { int resizable, visible, decorated, focused, auto_iconify, floating, maximized, focus_on_show, pass_through, x, y, api, major, minor, robustness, forward, debug, profile; } hint;

static void fail(int code, const char* format, ...) {
    va_list v;
    va_start(v, format);
    vsnprintf(last_text, sizeof(last_text), format, v);
    va_end(v);
    last_error = code;
    if (on_error) on_error(code, last_text);
}
#define NEED(result) do { if (!ready) { fail(GLFW_NOT_INITIALIZED, "The GLFW library is not initialized"); return result; } } while (0)

/* ---- Minimal-OS's calls ---- */

static uint64_t call(uint64_t number, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    uint64_t result;
    register uint64_t r10 __asm__("r10") = d;
    __asm__ volatile("int $0x80" : "=a"(result), "+r"(r10) : "a"(number), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory", "cc");
    return result;
}
static uint64_t window_call(syscall_window_request_t* r, uint32_t op, uint32_t id) {
    r->size = sizeof(*r);
    r->version = SYS_WINDOW_ABI_VERSION;
    r->op = op;
    r->id = id;
    return call(SYS_WINDOW, (uint64_t)(uintptr_t)r, 0, 0, 0);
}
static bool window_info(GLFWwindow* w, syscall_window_info_t* info) {
    syscall_window_request_t r = { .info = info };
    return window_call(&r, SYS_WINDOW_GET_INFO, w->id) == SYS_SUCCESS;
}
// Changes flags; the focus bit is the window manager's.
static void window_flags(GLFWwindow* w, uint32_t clear, uint32_t set) {
    syscall_window_info_t info;
    if (!window_info(w, &info)) return;
    syscall_window_request_t r = { .flags = ((info.flags & ~clear) | set) & ~SYSCALL_WINDOW_FOCUSED };
    window_call(&r, SYS_WINDOW_SET_FLAGS, w->id);
}
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }

/* ---- starting and ending ---- */

static GLFWvidmode video_mode(uint32_t w, uint32_t h, uint32_t mhz) { return (GLFWvidmode){ (int)w, (int)h, 8, 8, 8, mhz ? (int)((mhz + 500) / 1000) : 60 }; }

static int mode_order(const void* a, const void* b) {
    const GLFWvidmode *x = a, *y = b;
    int d = x->width * x->height - y->width * y->height;
    return d ? d : x->width != y->width ? x->width - y->width : x->refreshRate - y->refreshRate;
}

static void read_monitors(void) {
    display_changes = call(SYS_DISPLAY, SYS_DISPLAY_CHANGES, 0, 0, 0);
    uint64_t count = call(SYS_DISPLAY, SYS_DISPLAY_COUNT, 0, 0, 0);
    if (!count || count > MONITORS) count = 1;
    for (uint32_t i = 0; i < count; i++) {
        GLFWmonitor* m = &monitors[i];
        syscall_display_info_t info = { .size = sizeof(info) };
        if (call(SYS_DISPLAY, SYS_DISPLAY_INFO, i, (uint64_t)(uintptr_t)&info, 0) != SYS_SUCCESS || !info.width) { info.width = 1024; info.height = 768; info.name[0] = 0; }
        m->index = i;
        m->x = info.x;
        m->y = info.y;
        m->mode = video_mode(info.width, info.height, info.refresh_mhz);
        snprintf(m->name, sizeof(m->name), "%.32s", info.name[0] ? info.name : "Display");
        syscall_display_mode_t list[MODES];
        uint64_t n = call(SYS_DISPLAY, SYS_DISPLAY_MODES, i, (uint64_t)(uintptr_t)list, MODES);
        m->mode_count = 0;
        // Full screen always has the desktop's size; the smaller ones are sizes for windows.
        for (uint64_t k = 0; n <= MODES && k < n; k++) if (list[k].width <= info.width && list[k].height <= info.height) m->modes[m->mode_count++] = video_mode(list[k].width, list[k].height, list[k].refresh_mhz);
        bool have = false;
        for (int k = 0; k < m->mode_count; k++) have |= m->modes[k].width == m->mode.width && m->modes[k].height == m->mode.height;
        if (!have) { if (m->mode_count == MODES) m->mode_count--; m->modes[m->mode_count++] = m->mode; }
        qsort(m->modes, (size_t)m->mode_count, sizeof(m->modes[0]), mode_order);
        monitor_list[i] = m;
        m->used = true;
    }
    for (int i = (int)count; i < monitor_count; i++) { monitors[i].used = false; if (on_monitor) on_monitor(&monitors[i], GLFW_DISCONNECTED); }
    int before = monitor_count;
    monitor_count = (int)count;
    for (int i = before; before && i < monitor_count; i++) if (on_monitor) on_monitor(&monitors[i], GLFW_CONNECTED);
}

int glfwInit(void) {
    if (ready) return GLFW_TRUE;
    syscall_gpu_info_t info = { .size = sizeof(info) };
    syscall_gpu_request_t r = { .size = sizeof(r), .version = SYS_GPU_ABI_VERSION, .op = SYS_GPU_INFO, .out = &info };
    if (call(SYS_GPU, (uint64_t)(uintptr_t)&r, 0, 0, 0) != SYS_SUCCESS) { fail(GLFW_PLATFORM_UNAVAILABLE, "This is not Minimal-OS, or it has no FarcadeGL"); return GLFW_FALSE; }
    time_base = now_ns();
    monitor_count = 0;
    read_monitors();
    ready = true;
    glfwDefaultWindowHints();
    return GLFW_TRUE;
}
void glfwTerminate(void) {
    if (!ready) return;
    for (int i = 0; i < WINDOWS; i++) if (windows[i].used) glfwDestroyWindow(&windows[i]);
    free(clipboard);
    clipboard = NULL;
    on_monitor = NULL;
    monitor_count = 0;
    ready = false;
}
void glfwInitHint(int h, int v) { (void)h; (void)v; }
void glfwInitAllocator(const GLFWallocator* a) { (void)a; }
void glfwInitVulkanLoader(PFN_vkGetInstanceProcAddr f) { (void)f; }
void glfwGetVersion(int* major, int* minor, int* rev) { if (major) *major = GLFW_VERSION_MAJOR; if (minor) *minor = GLFW_VERSION_MINOR; if (rev) *rev = GLFW_VERSION_REVISION; }
const char* glfwGetVersionString(void) { return "3.4.0 Minimal-OS mosWM FarcadeGL"; }
int glfwGetError(const char** text) { int e = last_error; if (text) *text = e ? last_text : NULL; last_error = 0; return e; }
GLFWerrorfun glfwSetErrorCallback(GLFWerrorfun f) { GLFWerrorfun old = on_error; on_error = f; return old; }
// Programs know only GLFW's own systems. X11 is what a Linux program is most at home with, but one that
// then asks for the X11 display gets nothing, so this says "none of them".
int glfwGetPlatform(void) { NEED(0); return GLFW_PLATFORM_NULL; }
int glfwPlatformSupported(int p) { return p == GLFW_PLATFORM_NULL; }

/* ---- monitors ---- */

GLFWmonitor** glfwGetMonitors(int* count) { *count = 0; NEED(NULL); *count = monitor_count; return monitor_count ? monitor_list : NULL; }
GLFWmonitor* glfwGetPrimaryMonitor(void) { NEED(NULL); return monitor_list[0]; }
void glfwGetMonitorPos(GLFWmonitor* m, int* x, int* y) { if (x) *x = m->x; if (y) *y = m->y; }
void glfwGetMonitorWorkarea(GLFWmonitor* m, int* x, int* y, int* w, int* h) { if (x) *x = m->x; if (y) *y = m->y; if (w) *w = m->mode.width; if (h) *h = m->mode.height > 100 ? m->mode.height - 48 : m->mode.height; }
void glfwGetMonitorPhysicalSize(GLFWmonitor* m, int* w, int* h) { if (w) *w = m->mode.width * 254 / 960; if (h) *h = m->mode.height * 254 / 960; }    // not known: 96 dots per inch
void glfwGetMonitorContentScale(GLFWmonitor* m, float* x, float* y) { (void)m; if (x) *x = 1; if (y) *y = 1; }
const char* glfwGetMonitorName(GLFWmonitor* m) { return m->name; }
void glfwSetMonitorUserPointer(GLFWmonitor* m, void* p) { m->user = p; }
void* glfwGetMonitorUserPointer(GLFWmonitor* m) { return m->user; }
GLFWmonitorfun glfwSetMonitorCallback(GLFWmonitorfun f) { GLFWmonitorfun old = on_monitor; on_monitor = f; return old; }
const GLFWvidmode* glfwGetVideoModes(GLFWmonitor* m, int* count) { *count = m->mode_count; return m->modes; }
const GLFWvidmode* glfwGetVideoMode(GLFWmonitor* m) { return &m->mode; }
void glfwSetGamma(GLFWmonitor* m, float g) { (void)m; (void)g; fail(GLFW_FEATURE_UNAVAILABLE, "Gamma cannot be set"); }
const GLFWgammaramp* glfwGetGammaRamp(GLFWmonitor* m) {
    (void)m;
    static unsigned short ramp[256];
    static GLFWgammaramp r = { ramp, ramp, ramp, 256 };
    for (int i = 0; i < 256; i++) ramp[i] = (unsigned short)(i * 257);
    return &r;
}
void glfwSetGammaRamp(GLFWmonitor* m, const GLFWgammaramp* r) { (void)m; (void)r; fail(GLFW_FEATURE_UNAVAILABLE, "Gamma cannot be set"); }

/* ---- windows ---- */

void glfwDefaultWindowHints(void) {
    memset(&hint, 0, sizeof(hint));
    hint.resizable = hint.visible = hint.decorated = hint.focused = hint.auto_iconify = hint.focus_on_show = 1;
    hint.x = hint.y = (int)GLFW_ANY_POSITION;
    hint.api = GLFW_OPENGL_API;
    hint.major = 1;
}
void glfwWindowHint(int h, int v) {
    switch (h) {
        case GLFW_RESIZABLE: hint.resizable = v; break;
        case GLFW_VISIBLE: hint.visible = v; break;
        case GLFW_DECORATED: hint.decorated = v; break;
        case GLFW_FOCUSED: hint.focused = v; break;
        case GLFW_AUTO_ICONIFY: hint.auto_iconify = v; break;
        case GLFW_FLOATING: hint.floating = v; break;
        case GLFW_MAXIMIZED: hint.maximized = v; break;
        case GLFW_FOCUS_ON_SHOW: hint.focus_on_show = v; break;
        case GLFW_MOUSE_PASSTHROUGH: hint.pass_through = v; break;
        case GLFW_POSITION_X: hint.x = v; break;
        case GLFW_POSITION_Y: hint.y = v; break;
        case GLFW_CLIENT_API: hint.api = v; break;
        case GLFW_CONTEXT_VERSION_MAJOR: hint.major = v; break;
        case GLFW_CONTEXT_VERSION_MINOR: hint.minor = v; break;
        case GLFW_CONTEXT_ROBUSTNESS: hint.robustness = v; break;
        case GLFW_OPENGL_FORWARD_COMPAT: hint.forward = v; break;
        case GLFW_CONTEXT_DEBUG: hint.debug = v; break;
        case GLFW_OPENGL_PROFILE: hint.profile = v; break;
        default: break;                     // bits per channel, samples, ...: there is one kind of window
    }
}
void glfwWindowHintString(int h, const char* v) { (void)h; (void)v; }

static void send_title(GLFWwindow* w) {
    syscall_window_request_t r = { 0 };
    size_t n = strlen(w->title);
    if (n > sizeof(r.title) - 1) { n = sizeof(r.title) - 1; while (n && ((unsigned char)w->title[n] & 0xC0) == 0x80) n--; }
    memcpy(r.title, w->title, n);
    window_call(&r, SYS_WINDOW_SET_TITLE, w->id);
}

// The back buffer follows the window: at once when this thread draws, else when that thread swaps.
static void fit_back_buffer(GLFWwindow* w) {
    if (!w->gl || current != w) return;
    int width = __atomic_load_n(&w->width, __ATOMIC_ACQUIRE), height = __atomic_load_n(&w->height, __ATOMIC_ACQUIRE);
    int real_w = w->own_size ? w->real_w : 0, real_h = w->own_size ? w->real_h : 0;
    if (real_w != w->gl_real_w || real_h != w->gl_real_h) mosgl_show_size(w->gl, w->gl_real_w = real_w, w->gl_real_h = real_h);
    if (width == w->gl_width && height == w->gl_height) return;
    w->gl_width = width;
    w->gl_height = height;
    mosgl_resize(w->gl, width, height);
}

static void set_size(GLFWwindow* w, int width, int height) {
    if (width <= 0 || height <= 0 || (width == w->width && height == w->height)) return;
    __atomic_store_n(&w->width, width, __ATOMIC_RELEASE);
    __atomic_store_n(&w->height, height, __ATOMIC_RELEASE);
    fit_back_buffer(w);
    if (w->on_fb_size) w->on_fb_size(w, width, height);
    if (w->on_size) w->on_size(w, width, height);
    if (w->on_refresh) w->on_refresh(w);
}

// Full screen in a smaller size than the desktop's: the display keeps its mode, the picture is enlarged.
static void full_screen_size(GLFWwindow* w, int width, int height) {
    const GLFWvidmode* d = &w->monitor->mode;
    w->real_w = d->width;
    w->real_h = d->height;
    w->own_size = width > 0 && height > 0 && width <= d->width && height <= d->height && (width < d->width || height < d->height);
    if (w->own_size) set_size(w, width, height); else set_size(w, d->width, d->height);
    fit_back_buffer(w);
}
// From a place in the window to the same place in the picture.
static void to_picture(const GLFWwindow* w, double* x, double* y) {
    if (!w->own_size) return;
    double sx = (double)w->real_w / w->width, sy = (double)w->real_h / w->height, s = sx < sy ? sx : sy;
    *x = (int)((*x - (w->real_w - w->width * s) / 2) / s);
    *y = (int)((*y - (w->real_h - w->height * s) / 2) / s);
    // On the black bars: the nearest edge.
    *x = *x < 0 ? 0 : *x > w->width - 1 ? w->width - 1 : *x;
    *y = *y < 0 ? 0 : *y > w->height - 1 ? w->height - 1 : *y;
}

static void set_bounds(GLFWwindow* w, int x, int y, int width, int height) {
    syscall_window_request_t r = { .x = (uint32_t)(x < 0 ? 0 : x), .y = (uint32_t)(y < 0 ? 0 : y), .width = (uint32_t)width, .height = (uint32_t)height };
    // GLFW_RESIZABLE is about the user; the system applies its flag to the program too.
    if (!w->resizable) window_flags(w, 0, SYSCALL_WINDOW_RESIZABLE);
    bool ok = window_call(&r, SYS_WINDOW_SET_BOUNDS, w->id) == SYS_SUCCESS;
    if (!w->resizable) window_flags(w, SYSCALL_WINDOW_RESIZABLE, 0);
    if (!ok) { fail(GLFW_PLATFORM_ERROR, "The window cannot be %d x %d", width, height); return; }
    w->x = (int)r.x;
    w->y = (int)r.y;
    set_size(w, width, height);
}

GLFWwindow* glfwCreateWindow(int width, int height, const char* title, GLFWmonitor* monitor, GLFWwindow* share) {
    NEED(NULL);
    if (width <= 0 || height <= 0) { fail(GLFW_INVALID_VALUE, "Invalid window size %ix%i", width, height); return NULL; }
    if (hint.api == GLFW_OPENGL_ES_API) { fail(GLFW_API_UNAVAILABLE, "There is OpenGL but not OpenGL ES"); return NULL; }
    if (hint.api == GLFW_OPENGL_API && (hint.major > 3 || (hint.major == 3 && hint.minor > 3))) { fail(GLFW_VERSION_UNAVAILABLE, "OpenGL %d.%d was asked for, there is 3.3", hint.major, hint.minor); return NULL; }
    GLFWwindow* w = NULL;
    for (int i = 0; i < WINDOWS && !w; i++) if (!windows[i].used) w = &windows[i];
    if (!w) { fail(GLFW_OUT_OF_MEMORY, "Too many windows"); return NULL; }
    memset(w, 0, sizeof(*w));
    snprintf(w->title, sizeof(w->title), "%s", title ? title : "");
    w->resizable = hint.resizable; w->decorated = hint.decorated; w->visible = hint.visible || monitor; w->floating = hint.floating;
    w->focus_on_show = hint.focus_on_show; w->auto_iconify = hint.auto_iconify; w->pass_through = hint.pass_through;
    w->api = hint.api; w->profile = hint.profile; w->forward = hint.forward; w->debug = hint.debug; w->robustness = hint.robustness;
    w->major = 3; w->minor = 3;
    w->cursor_mode = GLFW_CURSOR_NORMAL;
    w->min_w = w->min_h = w->max_w = w->max_h = GLFW_DONT_CARE;
    GLFWmonitor* m = monitor ? monitor : monitor_list[0];
    w->before[0] = width;
    w->before[1] = height;
    w->x = hint.x != (int)GLFW_ANY_POSITION ? hint.x : m->x + (m->mode.width > width ? (m->mode.width - width) / 2 : 0);
    w->y = hint.y != (int)GLFW_ANY_POSITION ? hint.y : m->y + (m->mode.height > height + 80 ? (m->mode.height - height - 48) / 2 : 32);
    if (w->x < 0) w->x = 0;
    if (w->y < 0) w->y = 0;
    w->before[2] = w->x;
    w->before[3] = w->y;
    int own_w = width, own_h = height;
    if (monitor) { w->x = m->x; w->y = m->y; width = m->mode.width; height = m->mode.height; w->monitor = monitor; }
    syscall_window_request_t r = { .x = (uint32_t)w->x, .y = (uint32_t)w->y, .width = (uint32_t)width, .height = (uint32_t)height,
        .flags = (w->visible ? SYSCALL_WINDOW_VISIBLE : 0) | (w->resizable ? SYSCALL_WINDOW_RESIZABLE : 0) | (monitor ? SYSCALL_WINDOW_FULLSCREEN : hint.maximized ? SYSCALL_WINDOW_MAXIMIZED : 0) };
    uint64_t id = window_call(&r, SYS_WINDOW_CREATE, 0);
    if (!id || id > SYSCALL_WINDOW_MAX_WINDOWS) { fail(GLFW_PLATFORM_ERROR, "The window could not be made (is the desktop running?)"); return NULL; }
    w->id = (uint32_t)id;
    w->width = w->gl_width = width;
    w->height = w->gl_height = height;
    w->maximized = !monitor && hint.maximized;
    send_title(w);
    if (w->api == GLFW_OPENGL_API) {
        w->gl = mosgl_create(w->id, width, height, share ? share->gl : NULL);
        if (!w->gl) { syscall_window_request_t c = { 0 }; window_call(&c, SYS_WINDOW_CLOSE, w->id); fail(GLFW_VERSION_UNAVAILABLE, "OpenGL could not be started"); return NULL; }
    }
    w->used = true;
    if (monitor) full_screen_size(w, own_w, own_h);
    return w;
}
void glfwDestroyWindow(GLFWwindow* w) {
    if (!w || !w->used) return;
    if (current == w) glfwMakeContextCurrent(NULL);
    if (w->gl) mosgl_destroy(w->gl);
    syscall_window_request_t r = { 0 };
    window_call(&r, SYS_WINDOW_CLOSE, w->id);
    memset(w, 0, sizeof(*w));
}
int glfwWindowShouldClose(GLFWwindow* w) { return w->should_close; }
void glfwSetWindowShouldClose(GLFWwindow* w, int v) { w->should_close = v != 0; }
const char* glfwGetWindowTitle(GLFWwindow* w) { return w->title; }
void glfwSetWindowTitle(GLFWwindow* w, const char* t) {
    if (!t || !strcmp(t, w->title)) return;
    snprintf(w->title, sizeof(w->title), "%s", t);
    send_title(w);
}
void glfwSetWindowIcon(GLFWwindow* w, int n, const GLFWimage* i) { (void)w; (void)n; (void)i; }
static void read_place(GLFWwindow* w) {
    syscall_window_info_t info;
    if (!window_info(w, &info) || ((int)info.x == w->x && (int)info.y == w->y)) return;
    w->x = (int)info.x;
    w->y = (int)info.y;
    if (w->on_pos) w->on_pos(w, w->x, w->y);
}
void glfwGetWindowPos(GLFWwindow* w, int* x, int* y) {
    syscall_window_info_t info;
    bool ok = window_info(w, &info);
    if (x) *x = ok ? (int)info.x : w->x;
    if (y) *y = ok ? (int)info.y : w->y;
}
void glfwSetWindowPos(GLFWwindow* w, int x, int y) { if (!w->monitor) set_bounds(w, x, y, w->width, w->height); }
void glfwGetWindowSize(GLFWwindow* w, int* x, int* y) { if (x) *x = w->width; if (y) *y = w->height; }
static int limit(int v, int low, int high) { if (low != GLFW_DONT_CARE && v < low) v = low; if (high != GLFW_DONT_CARE && v > high) v = high; return v; }
void glfwSetWindowSizeLimits(GLFWwindow* w, int a, int b, int c, int d) {
    w->min_w = a; w->min_h = b; w->max_w = c; w->max_h = d;
    int x = limit(w->width, a, c), y = limit(w->height, b, d);
    if (!w->monitor && !w->maximized && (x != w->width || y != w->height)) glfwSetWindowSize(w, x, y);
}
void glfwSetWindowAspectRatio(GLFWwindow* w, int a, int b) { (void)w; (void)a; (void)b; }
void glfwSetWindowSize(GLFWwindow* w, int width, int height) {
    if (width <= 0 || height <= 0) return;
    w->before[0] = width;
    w->before[1] = height;
    if (w->monitor) { full_screen_size(w, width, height); return; }
    if (w->maximized) glfwRestoreWindow(w);
    int x, y;
    glfwGetWindowPos(w, &x, &y);
    set_bounds(w, x, y, width, height);
}
void glfwGetFramebufferSize(GLFWwindow* w, int* x, int* y) { glfwGetWindowSize(w, x, y); }
void glfwGetWindowFrameSize(GLFWwindow* w, int* l, int* t, int* r, int* b) { bool bar = !w->monitor; if (l) *l = bar; if (t) *t = bar ? 32 : 0; if (r) *r = bar; if (b) *b = bar; }
void glfwGetWindowContentScale(GLFWwindow* w, float* x, float* y) { (void)w; if (x) *x = 1; if (y) *y = 1; }
float glfwGetWindowOpacity(GLFWwindow* w) { (void)w; return 1; }
void glfwSetWindowOpacity(GLFWwindow* w, float o) { (void)w; if (o < 1) fail(GLFW_FEATURE_UNAVAILABLE, "Windows cannot be see-through"); }
#define STATES (SYSCALL_WINDOW_MINIMIZED | SYSCALL_WINDOW_MAXIMIZED | SYSCALL_WINDOW_FULLSCREEN)
void glfwIconifyWindow(GLFWwindow* w) { window_flags(w, STATES, SYSCALL_WINDOW_MINIMIZED); }
void glfwRestoreWindow(GLFWwindow* w) { window_flags(w, STATES, w->monitor ? SYSCALL_WINDOW_FULLSCREEN : 0); }
void glfwMaximizeWindow(GLFWwindow* w) { if (!w->monitor) window_flags(w, STATES, SYSCALL_WINDOW_MAXIMIZED); }
void glfwShowWindow(GLFWwindow* w) { w->visible = true; window_flags(w, 0, SYSCALL_WINDOW_VISIBLE); }
void glfwHideWindow(GLFWwindow* w) { if (w->monitor) return; w->visible = false; window_flags(w, SYSCALL_WINDOW_VISIBLE, 0); }
void glfwFocusWindow(GLFWwindow* w) { (void)w; }     // the window manager decides; a new window gets the focus
void glfwRequestWindowAttention(GLFWwindow* w) { (void)w; }
GLFWmonitor* glfwGetWindowMonitor(GLFWwindow* w) { return w->monitor; }
void glfwSetWindowMonitor(GLFWwindow* w, GLFWmonitor* m, int x, int y, int width, int height, int rate) {
    (void)rate;
    if (m) {
        if (!w->monitor) { w->before[0] = w->width; w->before[1] = w->height; glfwGetWindowPos(w, &w->before[2], &w->before[3]); }
        w->monitor = m;
        window_flags(w, STATES, SYSCALL_WINDOW_FULLSCREEN);
        full_screen_size(w, width, height);
        return;
    }
    bool was = w->monitor != NULL;
    w->monitor = NULL;
    w->own_size = false;
    if (was) window_flags(w, STATES, 0);
    if (width > 0 && height > 0) set_bounds(w, x, y, width, height);
}
int glfwGetWindowAttrib(GLFWwindow* w, int a) {
    switch (a) {
        case GLFW_FOCUSED: return w->focused;
        case GLFW_ICONIFIED: return w->iconified;
        case GLFW_MAXIMIZED: return w->maximized;
        case GLFW_HOVERED: return w->hovered;
        case GLFW_VISIBLE: return w->visible;
        case GLFW_RESIZABLE: return w->resizable;
        case GLFW_DECORATED: return w->decorated;
        case GLFW_FLOATING: return w->floating;
        case GLFW_AUTO_ICONIFY: return w->auto_iconify;
        case GLFW_FOCUS_ON_SHOW: return w->focus_on_show;
        case GLFW_MOUSE_PASSTHROUGH: return w->pass_through;
        case GLFW_TRANSPARENT_FRAMEBUFFER: return 0;
        case GLFW_DOUBLEBUFFER: return 1;
        case GLFW_CLIENT_API: return w->api;
        case GLFW_CONTEXT_CREATION_API: return GLFW_NATIVE_CONTEXT_API;
        case GLFW_CONTEXT_VERSION_MAJOR: return w->major;
        case GLFW_CONTEXT_VERSION_MINOR: return w->minor;
        case GLFW_CONTEXT_REVISION: return 0;
        case GLFW_CONTEXT_ROBUSTNESS: return w->robustness;
        case GLFW_CONTEXT_RELEASE_BEHAVIOR: return GLFW_RELEASE_BEHAVIOR_FLUSH;
        case GLFW_OPENGL_FORWARD_COMPAT: return w->forward;
        case GLFW_CONTEXT_DEBUG: return w->debug;
        case GLFW_OPENGL_PROFILE: return w->profile;
        case GLFW_CONTEXT_NO_ERROR: return 0;
        default: fail(GLFW_INVALID_ENUM, "Invalid window attribute 0x%08X", a); return 0;
    }
}
void glfwSetWindowAttrib(GLFWwindow* w, int a, int v) {
    v = v != 0;
    switch (a) {
        case GLFW_RESIZABLE: w->resizable = v; window_flags(w, v ? 0 : SYSCALL_WINDOW_RESIZABLE, v ? SYSCALL_WINDOW_RESIZABLE : 0); break;
        case GLFW_DECORATED: w->decorated = v; break;
        case GLFW_FLOATING: w->floating = v; break;
        case GLFW_AUTO_ICONIFY: w->auto_iconify = v; break;
        case GLFW_FOCUS_ON_SHOW: w->focus_on_show = v; break;
        case GLFW_MOUSE_PASSTHROUGH: w->pass_through = v; break;
        default: fail(GLFW_INVALID_ENUM, "Invalid window attribute 0x%08X", a);
    }
}
void glfwSetWindowUserPointer(GLFWwindow* w, void* p) { w->user = p; }
void* glfwGetWindowUserPointer(GLFWwindow* w) { return w->user; }

#define CALLBACK(name, type, field) type name(GLFWwindow* w, type f) { type old = w->field; w->field = f; return old; }
CALLBACK(glfwSetWindowPosCallback, GLFWwindowposfun, on_pos)
CALLBACK(glfwSetWindowSizeCallback, GLFWwindowsizefun, on_size)
CALLBACK(glfwSetWindowCloseCallback, GLFWwindowclosefun, on_close)
CALLBACK(glfwSetWindowRefreshCallback, GLFWwindowrefreshfun, on_refresh)
CALLBACK(glfwSetWindowFocusCallback, GLFWwindowfocusfun, on_focus)
CALLBACK(glfwSetWindowIconifyCallback, GLFWwindowiconifyfun, on_iconify)
CALLBACK(glfwSetWindowMaximizeCallback, GLFWwindowmaximizefun, on_maximize)
CALLBACK(glfwSetFramebufferSizeCallback, GLFWframebuffersizefun, on_fb_size)
CALLBACK(glfwSetWindowContentScaleCallback, GLFWwindowcontentscalefun, on_scale)
CALLBACK(glfwSetKeyCallback, GLFWkeyfun, on_key)
CALLBACK(glfwSetCharCallback, GLFWcharfun, on_char)
CALLBACK(glfwSetCharModsCallback, GLFWcharmodsfun, on_char_mods)
CALLBACK(glfwSetMouseButtonCallback, GLFWmousebuttonfun, on_button)
CALLBACK(glfwSetCursorPosCallback, GLFWcursorposfun, on_cursor)
CALLBACK(glfwSetCursorEnterCallback, GLFWcursorenterfun, on_enter)
CALLBACK(glfwSetScrollCallback, GLFWscrollfun, on_scroll)
CALLBACK(glfwSetDropCallback, GLFWdropfun, on_drop)

/* ---- keys: a scancode is the key's USB number ---- */

static const short k_keys[256] = {
    [0x28] = GLFW_KEY_ENTER, GLFW_KEY_ESCAPE, GLFW_KEY_BACKSPACE, GLFW_KEY_TAB, GLFW_KEY_SPACE, GLFW_KEY_MINUS, GLFW_KEY_EQUAL, GLFW_KEY_LEFT_BRACKET, GLFW_KEY_RIGHT_BRACKET, GLFW_KEY_BACKSLASH,
    GLFW_KEY_BACKSLASH, GLFW_KEY_SEMICOLON, GLFW_KEY_APOSTROPHE, GLFW_KEY_GRAVE_ACCENT, GLFW_KEY_COMMA, GLFW_KEY_PERIOD, GLFW_KEY_SLASH, GLFW_KEY_CAPS_LOCK,
    [0x46] = GLFW_KEY_PRINT_SCREEN, GLFW_KEY_SCROLL_LOCK, GLFW_KEY_PAUSE, GLFW_KEY_INSERT, GLFW_KEY_HOME, GLFW_KEY_PAGE_UP, GLFW_KEY_DELETE, GLFW_KEY_END, GLFW_KEY_PAGE_DOWN, GLFW_KEY_RIGHT, GLFW_KEY_LEFT, GLFW_KEY_DOWN, GLFW_KEY_UP,
    GLFW_KEY_NUM_LOCK, GLFW_KEY_KP_DIVIDE, GLFW_KEY_KP_MULTIPLY, GLFW_KEY_KP_SUBTRACT, GLFW_KEY_KP_ADD, GLFW_KEY_KP_ENTER,
    [0x62] = GLFW_KEY_KP_0, GLFW_KEY_KP_DECIMAL, GLFW_KEY_WORLD_1, GLFW_KEY_MENU, [0x67] = GLFW_KEY_KP_EQUAL,
    [0xE0] = GLFW_KEY_LEFT_CONTROL, GLFW_KEY_LEFT_SHIFT, GLFW_KEY_LEFT_ALT, GLFW_KEY_LEFT_SUPER, GLFW_KEY_RIGHT_CONTROL, GLFW_KEY_RIGHT_SHIFT, GLFW_KEY_RIGHT_ALT, GLFW_KEY_RIGHT_SUPER };
static int key_of(uint32_t code) {
    if (code >= 0x04 && code <= 0x1D) return GLFW_KEY_A + (int)code - 0x04;
    if (code >= 0x1E && code <= 0x26) return GLFW_KEY_1 + (int)code - 0x1E;
    if (code == 0x27) return GLFW_KEY_0;
    if (code >= 0x3A && code <= 0x45) return GLFW_KEY_F1 + (int)code - 0x3A;
    if (code >= 0x59 && code <= 0x61) return GLFW_KEY_KP_1 + (int)code - 0x59;
    if (code >= 0x68 && code <= 0x73) return GLFW_KEY_F13 + (int)code - 0x68;
    return code < 256 && k_keys[code] ? k_keys[code] : GLFW_KEY_UNKNOWN;
}
int glfwGetKeyScancode(int key) { for (uint32_t i = 4; i < 256; i++) if (key_of(i) == key && key > 0) return (int)i; return -1; }

// What a key types in the chosen keyboard layout (Latin-1), 0 = nothing.
static unsigned typed(uint32_t code, int mods) {
    if (code >= 0x54 && code <= 0x63 && code != 0x58) return (unsigned char)"/*-+\n1234567890."[code - 0x54];
    if (!((code >= 0x04 && code <= 0x27) || (code >= 0x2C && code <= 0x38) || code == 0x64)) return 0;
    if (code == 0x2C) return ' ';
    unsigned c = (unsigned char)call(SYS_USB, SYS_USB_KEY_TO_ASCII, code, (uint64_t)((mods & SYSCALL_INPUT_MOD_SHIFT ? K_SHIFT : 0) | (mods & SYSCALL_INPUT_MOD_ALTGR ? K_ALTGR : 0)), 0);
    return (c >= 32 && c < 127) || c >= 0xA0 ? c : 0;
}
const char* glfwGetKeyName(int key, int code) {
    static char name[3];
    NEED(NULL);
    if (key != GLFW_KEY_UNKNOWN) code = glfwGetKeyScancode(key);
    unsigned c = code < 0 || key == GLFW_KEY_SPACE ? 0 : typed((uint32_t)code, 0);
    if (!c) return NULL;
    if (c < 128) { name[0] = (char)c; name[1] = 0; } else { name[0] = (char)(0xC0 | c >> 6); name[1] = (char)(0x80 | (c & 63)); name[2] = 0; }
    return name;
}
static int glfw_mods(uint32_t m) { return (m & SYSCALL_INPUT_MOD_SHIFT ? GLFW_MOD_SHIFT : 0) | (m & SYSCALL_INPUT_MOD_CTRL ? GLFW_MOD_CONTROL : 0) | (m & (SYSCALL_INPUT_MOD_ALT | SYSCALL_INPUT_MOD_ALTGR) ? GLFW_MOD_ALT : 0); }

static void key_event(GLFWwindow* w, uint32_t code, bool down, bool repeat, uint32_t raw_mods) {
    int key = key_of(code), mods = glfw_mods(raw_mods);
    if (key != GLFW_KEY_UNKNOWN) {
        if (down) { repeat |= w->key[key] == GLFW_PRESS; w->key[key] = GLFW_PRESS; }
        else if (w->key[key] == GLFW_RELEASE) return;       // pressed in another window
        else w->key[key] = w->sticky_keys ? STUCK : GLFW_RELEASE;
    }
    if (w->on_key) w->on_key(w, key, (int)code, down ? repeat ? GLFW_REPEAT : GLFW_PRESS : GLFW_RELEASE, mods);
    if (!down || raw_mods & (SYSCALL_INPUT_MOD_CTRL | SYSCALL_INPUT_MOD_ALT)) return;
    unsigned c = typed(code, (int)raw_mods);
    if (c && w->on_char) w->on_char(w, c);
    if (c && w->on_char_mods) w->on_char_mods(w, c, mods);
}

/* ---- the mouse ---- */

static void button_events(GLFWwindow* w, uint32_t now, int mods) {
    uint32_t changed = now ^ w->buttons;
    w->buttons = now;
    for (int i = 0; i < 8; i++) if (changed >> i & 1) {     // left, right, middle: GLFW's order too
        bool down = now >> i & 1;
        w->button[i] = down ? GLFW_PRESS : w->sticky_buttons ? STUCK : GLFW_RELEASE;
        if (w->on_button) w->on_button(w, i, down, mods);
    }
}
static void cursor_event(GLFWwindow* w, double x, double y) {
    if (w->cursor_mode != GLFW_CURSOR_DISABLED) {
        bool in = x >= 0 && y >= 0 && x < w->width && y < w->height;
        if (in != w->hovered) { w->hovered = in; if (w->on_enter) w->on_enter(w, in); }
    }
    if (x == w->mouse_x && y == w->mouse_y) return;
    w->mouse_x = x;
    w->mouse_y = y;
    if (w->on_cursor) w->on_cursor(w, x, y);
}

static void release_all(GLFWwindow* w) {
    for (int k = 0; k <= GLFW_KEY_LAST; k++) if (w->key[k] == GLFW_PRESS) { w->key[k] = GLFW_RELEASE; if (w->on_key) w->on_key(w, k, glfwGetKeyScancode(k), GLFW_RELEASE, 0); }
    button_events(w, 0, 0);
}

static void handle(GLFWwindow* w, const syscall_window_event_t* e) {
    int mods = glfw_mods(e->mods);
    switch (e->type) {
        case SYSCALL_WINDOW_EVENT_RESIZED:
            if (w->own_size) { w->real_w = e->width; w->real_h = e->height; fit_back_buffer(w); }
            else set_size(w, e->width, e->height);
            break;
        case SYSCALL_WINDOW_EVENT_CLOSE_REQUEST: w->should_close = true; if (w->on_close) w->on_close(w); break;
        case SYSCALL_WINDOW_EVENT_MINIMIZED: if (!w->iconified) { w->iconified = true; if (w->on_iconify) w->on_iconify(w, 1); } break;
        case SYSCALL_WINDOW_EVENT_MAXIMIZED:
            if (w->iconified) { w->iconified = false; if (w->on_iconify) w->on_iconify(w, 0); }
            if (!w->maximized && !w->monitor) { w->maximized = true; if (w->on_maximize) w->on_maximize(w, 1); }
            break;
        case SYSCALL_WINDOW_EVENT_RESTORED:
            if (w->iconified) { w->iconified = false; if (w->on_iconify) w->on_iconify(w, 0); }
            else if (w->maximized) { w->maximized = false; if (w->on_maximize) w->on_maximize(w, 0); }
            break;
        case SYSCALL_WINDOW_EVENT_FOCUS_GAINED: if (!w->focused) { w->focused = true; if (w->on_focus) w->on_focus(w, 1); } break;
        case SYSCALL_WINDOW_EVENT_FOCUS_LOST: if (w->focused) { w->focused = false; release_all(w); if (w->on_focus) w->on_focus(w, 0); } break;
        case SYSCALL_WINDOW_EVENT_KEY: key_event(w, e->key, e->buttons != 0, SYSCALL_WINDOW_KEY_IS_REPEAT(e), e->mods); break;
        case SYSCALL_WINDOW_EVENT_MOUSE:
            if (w->cursor_mode != GLFW_CURSOR_DISABLED) {
                double x = e->x, y = e->y;
                to_picture(w, &x, &y);
                cursor_event(w, x, y);
            }
            if (w->used) button_events(w, e->buttons, mods);
            break;
        case SYSCALL_WINDOW_EVENT_MOUSE_RELATIVE:
            if (w->cursor_mode == GLFW_CURSOR_DISABLED) cursor_event(w, w->mouse_x + e->x, w->mouse_y + e->y);
            if (w->used) button_events(w, e->buttons, mods);
            break;
        case SYSCALL_WINDOW_EVENT_MOUSE_WHEEL: if (w->on_scroll) w->on_scroll(w, 0, e->wheel); break;
    }
}

void glfwPollEvents(void) {
    NEED();
    static uint64_t looked;
    for (int i = 0; i < WINDOWS; i++) {
        GLFWwindow* w = &windows[i];
        syscall_window_event_t e;
        // A program that is slow to answer must still get back to its own work.
        for (int n = 0; w->used && n < 64; n++) {
            syscall_window_request_t r = { .event = &e };
            if (window_call(&r, SYS_WINDOW_NEXT_EVENT, w->id) != SYS_SUCCESS) break;
            handle(w, &e);
        }
    }
    uint64_t t = now_ns();
    if (t - looked < 100000000ull) return;      // what has no event, ten times a second
    looked = t;
    for (int i = 0; i < WINDOWS; i++) if (windows[i].used && !windows[i].iconified) read_place(&windows[i]);
    if (call(SYS_DISPLAY, SYS_DISPLAY_CHANGES, 0, 0, 0) != display_changes) read_monitors();
}
void glfwWaitEventsTimeout(double seconds) {
    NEED();
    uint64_t end = seconds < 0 ? 0 : seconds > 1e9 ? UINT64_MAX : now_ns() + (uint64_t)(seconds * 1e9);
    for (;;) {
        if (__atomic_exchange_n(&wake_up, 0, __ATOMIC_ACQ_REL)) break;
        uint64_t t = now_ns();
        if (t >= end) break;
        uint64_t ms = (end - t + 999999) / 1000000;     // short turns: glfwPostEmptyEvent can come at any time
        syscall_window_request_t r = { .capacity = ms > 10 ? 10 : (uint32_t)ms };
        uint64_t got = window_call(&r, SYS_WINDOW_WAIT_EVENT, 0);
        if (got == SYS_SUCCESS) break;
        if (got != SYS_ERR_TIMEDOUT) { struct timespec s = { 0, 5000000 }; nanosleep(&s, NULL); }     // no window yet
    }
    glfwPollEvents();
}
void glfwWaitEvents(void) { glfwWaitEventsTimeout(1e10); }
void glfwPostEmptyEvent(void) { __atomic_store_n(&wake_up, 1, __ATOMIC_RELEASE); }

/* ---- input state ---- */

int glfwGetInputMode(GLFWwindow* w, int mode) {
    switch (mode) {
        case GLFW_CURSOR: return w->cursor_mode;
        case GLFW_STICKY_KEYS: return w->sticky_keys;
        case GLFW_STICKY_MOUSE_BUTTONS: return w->sticky_buttons;
        case GLFW_LOCK_KEY_MODS: return w->lock_mods;
        case GLFW_RAW_MOUSE_MOTION: return w->raw;
        default: fail(GLFW_INVALID_ENUM, "Invalid input mode 0x%08X", mode); return 0;
    }
}
void glfwSetInputMode(GLFWwindow* w, int mode, int v) {
    switch (mode) {
        case GLFW_CURSOR:
            if (v == w->cursor_mode) return;
            if (v == GLFW_CURSOR_DISABLED) window_flags(w, 0, SYSCALL_WINDOW_POINTER_LOCK);
            else if (w->cursor_mode == GLFW_CURSOR_DISABLED) window_flags(w, SYSCALL_WINDOW_POINTER_LOCK, 0);
            w->cursor_mode = v;
            break;
        case GLFW_STICKY_KEYS: w->sticky_keys = v != 0; if (!v) for (int i = 0; i <= GLFW_KEY_LAST; i++) if (w->key[i] == STUCK) w->key[i] = GLFW_RELEASE; break;
        case GLFW_STICKY_MOUSE_BUTTONS: w->sticky_buttons = v != 0; if (!v) for (int i = 0; i < 8; i++) if (w->button[i] == STUCK) w->button[i] = GLFW_RELEASE; break;
        case GLFW_LOCK_KEY_MODS: w->lock_mods = v != 0; break;
        case GLFW_RAW_MOUSE_MOTION: w->raw = v != 0; break;
        default: fail(GLFW_INVALID_ENUM, "Invalid input mode 0x%08X", mode);
    }
}
int glfwRawMouseMotionSupported(void) { return GLFW_FALSE; }
int glfwGetKey(GLFWwindow* w, int key) {
    if (key < GLFW_KEY_SPACE || key > GLFW_KEY_LAST) { fail(GLFW_INVALID_ENUM, "Invalid key %i", key); return GLFW_RELEASE; }
    if (w->key[key] == STUCK) { w->key[key] = GLFW_RELEASE; return GLFW_PRESS; }
    return w->key[key];
}
int glfwGetMouseButton(GLFWwindow* w, int b) {
    if (b < 0 || b > 7) { fail(GLFW_INVALID_ENUM, "Invalid mouse button %i", b); return GLFW_RELEASE; }
    if (w->button[b] == STUCK) { w->button[b] = GLFW_RELEASE; return GLFW_PRESS; }
    return w->button[b];
}
void glfwGetCursorPos(GLFWwindow* w, double* x, double* y) { if (x) *x = w->mouse_x; if (y) *y = w->mouse_y; }
void glfwSetCursorPos(GLFWwindow* w, double x, double y) { if (w->cursor_mode == GLFW_CURSOR_DISABLED) { w->mouse_x = x; w->mouse_y = y; } }
GLFWcursor* glfwCreateCursor(const GLFWimage* i, int x, int y) { (void)i; (void)x; (void)y; NEED(NULL); return calloc(1, sizeof(GLFWcursor)); }
GLFWcursor* glfwCreateStandardCursor(int shape) { NEED(NULL); GLFWcursor* c = calloc(1, sizeof(*c)); if (c) c->shape = shape; return c; }
void glfwDestroyCursor(GLFWcursor* c) { free(c); }
void glfwSetCursor(GLFWwindow* w, GLFWcursor* c) { (void)w; (void)c; }

int glfwJoystickPresent(int j) { (void)j; return GLFW_FALSE; }
const float* glfwGetJoystickAxes(int j, int* n) { (void)j; *n = 0; return NULL; }
const unsigned char* glfwGetJoystickButtons(int j, int* n) { (void)j; *n = 0; return NULL; }
const unsigned char* glfwGetJoystickHats(int j, int* n) { (void)j; *n = 0; return NULL; }
const char* glfwGetJoystickName(int j) { (void)j; return NULL; }
const char* glfwGetJoystickGUID(int j) { (void)j; return NULL; }
void glfwSetJoystickUserPointer(int j, void* p) { (void)j; (void)p; }
void* glfwGetJoystickUserPointer(int j) { (void)j; return NULL; }
int glfwJoystickIsGamepad(int j) { (void)j; return GLFW_FALSE; }
GLFWjoystickfun glfwSetJoystickCallback(GLFWjoystickfun f) { static GLFWjoystickfun set; GLFWjoystickfun old = set; set = f; return old; }
int glfwUpdateGamepadMappings(const char* s) { return s != NULL; }
const char* glfwGetGamepadName(int j) { (void)j; return NULL; }
int glfwGetGamepadState(int j, GLFWgamepadstate* s) { (void)j; memset(s, 0, sizeof(*s)); return GLFW_FALSE; }

void glfwSetClipboardString(GLFWwindow* w, const char* s) {
    (void)w;
    if (call(SYS_CLIPBOARD, SYS_CLIPBOARD_SET, (uint64_t)(uintptr_t)s, strlen(s), 0) != SYS_SUCCESS) fail(GLFW_PLATFORM_ERROR, "The text is too long for the clipboard");
}
const char* glfwGetClipboardString(GLFWwindow* w) {
    (void)w;
    NEED(NULL);
    uint64_t n = call(SYS_CLIPBOARD, SYS_CLIPBOARD_GET, 0, 0, 0);
    if (!n || n > SYS_CLIPBOARD_MAX) { fail(GLFW_FORMAT_UNAVAILABLE, "The clipboard is empty"); return NULL; }
    char* text = malloc(n + 1);
    if (!text) return NULL;
    uint64_t got = call(SYS_CLIPBOARD, SYS_CLIPBOARD_GET, (uint64_t)(uintptr_t)text, n, 0);
    text[got < n ? got : n] = 0;
    free(clipboard);
    return clipboard = text;
}

/* ---- time ---- */

double glfwGetTime(void) { NEED(0); return (double)(now_ns() - time_base) / 1e9; }
void glfwSetTime(double t) { time_base = now_ns() - (uint64_t)(t * 1e9); }
uint64_t glfwGetTimerValue(void) { return now_ns(); }
uint64_t glfwGetTimerFrequency(void) { return 1000000000ull; }

/* ---- OpenGL ---- */

void glfwMakeContextCurrent(GLFWwindow* w) {
    if (w && !w->gl) { fail(GLFW_NO_WINDOW_CONTEXT, "The window has no OpenGL context"); return; }
    mosgl_make_current(w ? w->gl : NULL);
    current = w;
    if (w) fit_back_buffer(w);
}
GLFWwindow* glfwGetCurrentContext(void) { return current; }
void glfwSwapBuffers(GLFWwindow* w) {
    if (!w->gl) { fail(GLFW_NO_WINDOW_CONTEXT, "The window has no OpenGL context"); return; }
    mosgl_swap(w->gl);
    fit_back_buffer(w);
}
void glfwSwapInterval(int n) { if (!current) { fail(GLFW_NO_CURRENT_CONTEXT, "There is no current context"); return; } mosgl_swap_interval(current->gl, n); }
int glfwExtensionSupported(const char* name) {
    if (!current) { fail(GLFW_NO_CURRENT_CONTEXT, "There is no current context"); return 0; }
    const unsigned char* (*get)(unsigned) = (const unsigned char* (*)(unsigned))(uintptr_t)mosgl_proc("glGetString");
    const char* all = get ? (const char*)get(0x1F03) : NULL;        // GL_EXTENSIONS
    size_t n = strlen(name);
    for (const char* p = all; p && n && (p = strstr(p, name)); p += n) if ((p == all || p[-1] == ' ') && (p[n] == ' ' || !p[n])) return GLFW_TRUE;
    return GLFW_FALSE;
}
GLFWglproc glfwGetProcAddress(const char* name) {
    if (!current) { fail(GLFW_NO_CURRENT_CONTEXT, "There is no current context"); return NULL; }
    return (GLFWglproc)(uintptr_t)mosgl_proc(name);
}

int glfwVulkanSupported(void) { return GLFW_FALSE; }
const char** glfwGetRequiredInstanceExtensions(uint32_t* n) { *n = 0; fail(GLFW_API_UNAVAILABLE, "There is no Vulkan"); return NULL; }
GLFWvkproc glfwGetInstanceProcAddress(VkInstance i, const char* name) { (void)i; (void)name; fail(GLFW_API_UNAVAILABLE, "There is no Vulkan"); return NULL; }
int glfwGetPhysicalDevicePresentationSupport(VkInstance i, VkPhysicalDevice d, uint32_t q) { (void)i; (void)d; (void)q; fail(GLFW_API_UNAVAILABLE, "There is no Vulkan"); return GLFW_FALSE; }
VkResult glfwCreateWindowSurface(VkInstance i, GLFWwindow* w, const VkAllocationCallbacks* a, VkSurfaceKHR* s) { (void)i; (void)w; (void)a; *s = 0; fail(GLFW_API_UNAVAILABLE, "There is no Vulkan"); return -7; }

/* ---- typing with several keys for one character: in LWJGL's GLFW, not in glfw3.h ---- */

GLFWAPI void glfwGetPreeditCursorRectangle(GLFWwindow* w, int* x, int* y, int* width, int* height) { (void)w; if (x) *x = 0; if (y) *y = 0; if (width) *width = 0; if (height) *height = 0; }
GLFWAPI void glfwSetPreeditCursorRectangle(GLFWwindow* w, int x, int y, int width, int height) { (void)w; (void)x; (void)y; (void)width; (void)height; }
GLFWAPI void glfwResetPreeditText(GLFWwindow* w) { (void)w; }
GLFWAPI unsigned* glfwGetPreeditCandidate(GLFWwindow* w, int i, int* count) { (void)w; (void)i; if (count) *count = 0; return NULL; }
GLFWAPI void* glfwSetPreeditCallback(GLFWwindow* w, void* f) { (void)w; (void)f; return NULL; }
GLFWAPI void* glfwSetIMEStatusCallback(GLFWwindow* w, void* f) { (void)w; (void)f; return NULL; }
GLFWAPI void* glfwSetPreeditCandidateCallback(GLFWwindow* w, void* f) { (void)w; (void)f; return NULL; }
