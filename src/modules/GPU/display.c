#include "x86_64/display.h"
#include "x86_64/acpi.h"
#include "x86_64/bootanim.h"
#include "x86_64/boot_options.h"
#include "x86_64/bootcfg.h"
#include "x86_64/edid.h"
#include "x86_64/gpucore.h"
#include "x86_64/partition.h"
#include "x86_64/scheduler.h"
#include "x86_64/sysconf.h"
#include "graphics.h"
#include "minimafshandler.h"
#include "prochandler.h"
#include "serial.h"
#include "string.h"
#include "time.h"

#define DRIVER_TRIAL_MS 30000u
static volatile uint64_t g_driver_until;    // the PC restarts then, unless the user says it works (0: no trial)

static uint32_t g_trial_w, g_trial_h;       // this start tries that mode (0: no trial)

typedef struct {
    gpu_adapter_t* a;                       // NULL: nothing here can set its mode
    uint32_t head;
    gpu_device_t fb;                        // what it shows; display 0 uses the system framebuffer instead
    uint32_t refresh_mhz;
    bool shown;                             // it has a place on the desktop
    int32_t x, y;
} display_t;

// Display 0 always exists. Entries stay where they are while the system runs: programs know them by number.
static display_t g_displays[SYS_DISPLAY_MAX];
static uint32_t g_display_count;
static uint64_t g_changes;

static bool switches(const gpu_adapter_t* a) {
    return a && (a->caps & GPU_CAP_MODESET) && a->set_mode && a->aperture;
}

void display_rescan(void) {
    const gpu_device_t* screen = getSystemGPU();
    if (!screen || !screen->fb) return;
    gpu_adapter_t* primary = gpu_primary_adapter();
    if (!g_display_count) g_display_count = 1;
    if (switches(primary) && primary->scanout_in_vram) {
        g_displays[0].a = primary;
        g_displays[0].head = primary->main_head;
    }
    for (uint32_t i = 0; i < gpu_adapter_count(); i++) {
        gpu_adapter_t* a = gpu_adapter_get(i);
        if (!switches(a)) continue;
        for (uint32_t h = 0; h < a->head_count; h++) {
            bool known = false;
            for (uint32_t k = 0; k < g_display_count; k++)
                if (g_displays[k].a == a && g_displays[k].head == h) known = true;
            if (known || !a->heads[h].connected || g_display_count == SYS_DISPLAY_MAX) continue;
            g_displays[g_display_count] = (display_t){ .a = a, .head = h };
            g_display_count++;
        }
    }
    g_changes++;
}

static display_t* display_at(uint32_t display) {
    if (!g_display_count) display_rescan();
    return display < g_display_count ? &g_displays[display] : NULL;
}

uint32_t display_count(void) {
    display_at(0);
    return g_display_count;
}

uint64_t display_changes(void) { return g_changes; }
void display_changed(void) { g_changes++; }

static gpu_device_t* screen_of(display_t* d) { return d == &g_displays[0] ? getSystemGPU() : &d->fb; }
static const edid_t* edid_of(const display_t* d) { return &d->a->heads[d->head].edid; }

static gpu_adapter_t* switchable(void) {
    display_t* d = display_at(0);
    return d ? d->a : NULL;
}

// The boot partition of the disk 0: is on; NULL when Minimal-OS was not started from an installed disk or
// its GRUB.CFG has no display lines (installed by an older version).
static blockdev_t* boot_partition(void) {
    if (kernel_boot_ramfs || kernel_boot_no_disk) return NULL;
    for (uint32_t i = 0; i < BLOCKDEV_MAX; i++) {
        blockdev_t* system = blockdev_get(i);
        if (!system || system->mounted_drive != 0 || !system->parent) continue;
        for (uint32_t k = 0; k < BLOCKDEV_MAX; k++) {
            blockdev_t* d = blockdev_get(k);
            if (d && d->parent == system->parent && partition_kind_of(d) == PART_KIND_ESP &&
                bootcfg_read(d, NULL, NULL)) return d;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------ System.conf */

static bool parse_mode(const char* s, uint32_t* w, uint32_t* h, uint32_t* refresh_mhz) {
    uint32_t v[3] = { 0, 0, 0 };
    int k = 0;
    for (; *s; s++) {
        if (*s >= '0' && *s <= '9' && v[k] < 1000000u) v[k] = v[k] * 10u + (uint32_t)(*s - '0');
        else if ((*s == 'x' || *s == 'X') && k == 0) k = 1;
        else if (*s == '@' && k == 1) k = 2;
        else return false;
    }
    *refresh_mhz = v[2];
    if (v[0] < 640u || v[1] < 400u || v[0] > 8192u || v[1] > 8192u) return false;
    *w = v[0];
    *h = v[1];
    return true;
}

static void saved_mode(uint32_t* w, uint32_t* h, uint32_t* refresh_mhz) {
    char v[32];
    *w = *h = *refresh_mhz = 0;
    if (sysconf_get("DisplayMode", v, sizeof(v))) parse_mode(v, w, h, refresh_mhz);
}

static bool save_mode(uint32_t w, uint32_t h, uint32_t refresh_mhz, bool trial) {
    char v[32] = "auto";
    if (w && refresh_mhz) snprintf(v, sizeof(v), "%ux%u@%u", (unsigned)w, (unsigned)h, (unsigned)refresh_mhz);
    else if (w) snprintf(v, sizeof(v), "%ux%u", (unsigned)w, (unsigned)h);
    return sysconf_set("DisplayModeTrial", trial ? "true" : "false") && sysconf_set("DisplayMode", v);
}

/* ------------------------------------------------------------ modes */

static bool fits(const gpu_adapter_t* a, uint32_t w, uint32_t h) {
    return (uint64_t)w * h * 4u <= a->aperture_size;
}

static uint32_t add_mode(syscall_display_mode_t* out, uint32_t n, uint32_t cap, syscall_display_mode_t m) {
    uint32_t at = 0;                                    // the biggest first, then the fastest
    const uint64_t area = (uint64_t)m.width * m.height;
    for (; at < n; at++) {
        const uint64_t other = (uint64_t)out[at].width * out[at].height;
        if (other == area && out[at].width == m.width && out[at].refresh_mhz == m.refresh_mhz) {
            out[at].flags |= m.flags;
            return n;
        }
        if (other < area || (other == area && (out[at].width < m.width ||
            (out[at].width == m.width && out[at].refresh_mhz < m.refresh_mhz)))) break;
    }
    if (at >= cap) return n;
    if (n == cap) n--;
    for (uint32_t k = n; k > at; k--) out[k] = out[k - 1];
    out[at] = m;
    return n + 1u;
}

uint32_t display_modes(uint32_t display, syscall_display_mode_t* out, uint32_t cap) {
    static const uint16_t usual[][2] = {
        { 3840, 2160 }, { 3440, 1440 }, { 2560, 1600 }, { 2560, 1440 }, { 2560, 1080 }, { 1920, 1200 },
        { 1920, 1080 }, { 1680, 1050 }, { 1600, 900 }, { 1440, 900 }, { 1366, 768 }, { 1280, 1024 },
        { 1280, 800 }, { 1280, 720 }, { 1024, 768 },
    };
    display_t* d = display_at(display);
    if (!d) return 0;
    const gpu_device_t* screen = screen_of(d);
    const edid_mode_t* own = d->a ? edid_preferred(edid_of(d)) : NULL;
    uint32_t n = 0;
    if (d->a && d->a->edid_modes_only) {
        const edid_t* e = edid_of(d);
        for (uint32_t i = 0; i < e->mode_count; i++) {
            const edid_mode_t* k = &e->modes[i];
            if (!fits(d->a, k->width, k->height)) continue;
            syscall_display_mode_t m = { k->width, k->height, k->refresh_mhz, 0 };
            if (screen->fb && m.width == screen->width && m.height == screen->height &&
                m.refresh_mhz == d->refresh_mhz) m.flags |= SYS_DISPLAY_MODE_CURRENT;
            if (k == own) m.flags |= SYS_DISPLAY_MODE_PREFERRED;
            n = add_mode(out, n, cap, m);
        }
        return n;
    }
    if (screen->fb)
        n = add_mode(out, n, cap, (syscall_display_mode_t){ screen->width, screen->height, 0, SYS_DISPLAY_MODE_CURRENT });
    if (own && fits(d->a, own->width, own->height))     // what the screen says about itself
        n = add_mode(out, n, cap, (syscall_display_mode_t){ own->width, own->height, 0, SYS_DISPLAY_MODE_PREFERRED });
    for (uint32_t i = 0; i < sizeof(usual) / sizeof(usual[0]); i++)
        if (!d->a || fits(d->a, usual[i][0], usual[i][1]))
            n = add_mode(out, n, cap, (syscall_display_mode_t){ usual[i][0], usual[i][1], 0, 0 });
    return n;
}

uint64_t display_info(uint32_t display, syscall_display_info_t* out) {
    display_t* d = display_at(display);
    if (!d) return SYS_ERR_NOTFOUND;
    const gpu_device_t* screen = screen_of(d);
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    if (screen->fb) {
        out->width = screen->width;
        out->height = screen->height;
        out->refresh_mhz = d->refresh_mhz;
    }
    if (d->shown || display == 0) out->flags |= SYS_DISPLAY_SHOWN;
    if (d->shown) { out->x = d->x; out->y = d->y; }
    if (d->a) {
        out->flags |= SYS_DISPLAY_CAN_SWITCH;
        strncpy(out->name, edid_of(d)->name, sizeof(out->name) - 1);
    }
    const gpu_adapter_t* a = d->a ? d->a : gpu_primary_adapter();
    if (a) strncpy(out->adapter, a->name, sizeof(out->adapter) - 1);
    const uint64_t until = g_driver_until, uptime = time_get_uptime_ms();
    if (until) {
        out->flags |= SYS_DISPLAY_DRIVER_TRIAL;
        out->trial_ms = until > uptime ? (uint32_t)(until - uptime) : 0;
    }
    if (display) return SYS_SUCCESS;                    // the rest is about how the PC starts
    if (!kernel_boot_ramfs && !kernel_boot_no_disk && (d->a || boot_partition())) {
        uint32_t refresh;
        out->flags |= SYS_DISPLAY_CAN_SAVE;
        saved_mode(&out->saved_width, &out->saved_height, &refresh);
    }
    if (g_trial_w) {
        out->flags |= SYS_DISPLAY_ON_TRIAL;
        out->wanted_width = g_trial_w;
        out->wanted_height = g_trial_h;
    }
    return SYS_SUCCESS;
}

/* ------------------------------------------------------------ a display driver's first try */

static void driver_trial_task(void) {
    while (g_driver_until) {
        if (time_get_uptime_ms() >= g_driver_until) {
            serial_write_str("display: nobody confirmed the display driver; restarting without it\n");
            acpi_reboot();
            break;
        }
        sleep(200);
    }
}

static bool driver_trial_start(void) {
    g_driver_until = time_get_uptime_ms() + DRIVER_TRIAL_MS;
    if (createProcess("display_trial", driver_trial_task)) return true;
    g_driver_until = 0;
    return false;
}

bool display_driver_keep(void) {
    if (!g_driver_until) return false;
    g_driver_until = 0;
    for (uint32_t i = 0; i < gpu_adapter_count(); i++) gpu_adapter_get(i)->driver_trial = false;
    if (!kernel_boot_ramfs && !kernel_boot_no_disk) sysconf_set("NvidiaDisplay", "true");
    return true;
}

/* ------------------------------------------------------------ setting one */

static uint64_t set_now(display_t* d, uint32_t w, uint32_t h, uint32_t refresh_mhz);

// Before the first mode on another output: display 0 as it looks now, but shown by the driver.
static uint64_t take_over(display_t* d) {
    display_t* main = &g_displays[0];
    if (d == main || main->a != d->a || !d->a->firmware_picture) return SYS_SUCCESS;
    const gpu_device_t* screen = getSystemGPU();
    const edid_t* e = edid_of(main);
    const edid_mode_t* same = edid_find(e, screen->width, screen->height, 60000u);
    if (!same) same = edid_find(e, screen->width, screen->height, 0);
    const uint64_t result = same ? set_now(main, same->width, same->height, same->refresh_mhz) : set_now(main, 0, 0, 0);
    g_changes++;                                        // its size may be another now
    return result;
}

// 0 x 0: the screen's own mode.
static uint64_t set_now(display_t* d, uint32_t w, uint32_t h, uint32_t refresh_mhz) {
    if (!d->a) return SYS_ERR_INVAL;
    const edid_t* e = edid_of(d);
    const edid_mode_t* known = w ? edid_find(e, w, h, refresh_mhz) : edid_preferred(e);
    edid_mode_t mode;
    if (d->a->edid_modes_only) {
        if (!known) return SYS_ERR_INVAL;
        mode = *known;
    } else {
        memset(&mode, 0, sizeof(mode));                 // the timings and the rate mean nothing here
        mode.width = w ? w : known ? known->width : 1024u;
        mode.height = w ? h : known ? known->height : 768u;
    }
    if (!fits(d->a, mode.width, mode.height)) return SYS_ERR_INVAL;
    gpu_device_t* screen = screen_of(d);
    if (screen->fb && screen->width == mode.width && screen->height == mode.height &&
        d->refresh_mhz == mode.refresh_mhz) return SYS_SUCCESS;
    const uint64_t taken = take_over(d);
    if (taken != SYS_SUCCESS) return taken;
    if (d->a->driver_trial && !g_driver_until && !driver_trial_start()) return SYS_ERR_AGAIN;
    gpu_device_t now;
    if (!gpu_core_set_mode(d->a, d->head, &mode, &now)) return SYS_ERR_AGAIN;
    d->refresh_mhz = mode.refresh_mhz;
    if (d == &g_displays[0]) return graphics_switch_screen(&now) ? SYS_SUCCESS : SYS_ERR_NOMEM;
    memset((void*)now.fb, 0, (size_t)now.pitch * now.height);
    d->fb = now;
    return SYS_SUCCESS;
}

uint64_t display_set(uint32_t display, uint32_t width, uint32_t height, uint32_t refresh_mhz, uint32_t flags) {
    display_t* d = display_at(display);
    if (!d) return SYS_ERR_NOTFOUND;
    if (flags == SYS_DISPLAY_SET_DRIVER) return display_driver_keep() ? SYS_SUCCESS : SYS_ERR_INVAL;
    if (!flags || (flags & ~(SYS_DISPLAY_SET_NOW | SYS_DISPLAY_SET_SAVE | SYS_DISPLAY_SET_TRIAL)) ||
        (!width != !height) || (width && (width < 640u || height < 400u || width > 8192u || height > 8192u)))
        return SYS_ERR_INVAL;
    if (flags & SYS_DISPLAY_SET_NOW) {
        const uint64_t result = set_now(d, width, height, refresh_mhz);
        if (result != SYS_SUCCESS) return result;
    }
    if (flags & SYS_DISPLAY_SET_SAVE) {
        // Only for display 0: the others are dark until the desktop sets them up, and it remembers how.
        if (display || kernel_boot_ramfs || kernel_boot_no_disk) return SYS_ERR_PERM;
        const gpu_device_t* screen = getSystemGPU();
        blockdev_t* esp = boot_partition();
        if (!esp && !switchable()) return SYS_ERR_PERM;
        const bool trial = (flags & SYS_DISPLAY_SET_TRIAL) && width;
        if (esp && !bootcfg_write(esp, width, height, screen->width, screen->height)) return SYS_ERR_GENERIC;
        if (!save_mode(width, height, refresh_mhz, trial)) return SYS_ERR_GENERIC;
        g_trial_w = g_trial_h = 0;                      // answered
    }
    return SYS_SUCCESS;
}

uint64_t display_layout(const syscall_display_place_t* places, uint32_t count) {
    graphics_place_t on[SYS_DISPLAY_MAX];
    bool shown[SYS_DISPLAY_MAX] = { false };
    display_at(0);
    for (uint32_t i = 0; i < count; i++) {
        const syscall_display_place_t* p = &places[i];
        if (p->display >= g_display_count || shown[p->display] || p->reserved) return SYS_ERR_INVAL;
        shown[p->display] = true;
    }
    if (count && !shown[0]) return SYS_ERR_INVAL;
    for (uint32_t i = 0; i < count; i++) {
        display_t* d = &g_displays[places[i].display];
        if (!screen_of(d)->fb) {
            const uint64_t result = set_now(d, 0, 0, 0);
            if (result != SYS_SUCCESS) return result;
        }
        on[i] = (graphics_place_t){ screen_of(d), places[i].x, places[i].y };
    }
    if (!graphics_set_places(on, count)) return SYS_ERR_INVAL;
    for (uint32_t i = 0; i < g_display_count; i++) {
        display_t* d = &g_displays[i];
        d->shown = shown[i];
        if (i && !shown[i] && d->fb.fb) {
            memset(&d->fb, 0, sizeof(d->fb));           // off: a place turns it on again
            if (d->a->head_off) d->a->head_off(d->a, d->head);
        }
        for (uint32_t k = 0; k < count; k++)
            if (places[k].display == i) { d->x = places[k].x; d->y = places[k].y; }
    }
    return SYS_SUCCESS;
}

void display_apply_saved(void) {
    const gpu_device_t* screen = getSystemGPU();
    if (!screen || !screen->fb || kernel_boot_ramfs) return;
    uint32_t w, h, refresh;
    char v[8];
    saved_mode(&w, &h, &refresh);
    if (sysconf_get("DisplayModeTrial", v, sizeof(v)) && v[0] == 't') {
        // Put back first: if nobody can see this start, the next one is as before.
        blockdev_t* esp = boot_partition();
        if (esp) bootcfg_write(esp, 0, 0, screen->width, screen->height);
        save_mode(0, 0, 0, false);
        g_trial_w = w;
        g_trial_h = h;
        serial_write_str("display: this start tries another resolution\n");
    }
    display_t* d = display_at(0);
    if (d && d->a && w && fits(d->a, w, h)) {
        bootanim_pause(true);
        if (set_now(d, w, h, refresh) != SYS_SUCCESS)
            serial_write_str("display: the saved resolution could not be set\n");
        bootanim_pause(false);
    }
}

bool display_driver_started(void) {
    display_rescan();
    display_t* d = display_at(0);
    if (!d || !d->a) return false;
    uint32_t w, h, refresh;
    saved_mode(&w, &h, &refresh);
    bootanim_pause(true);
    bool ok = w && set_now(d, w, h, refresh) == SYS_SUCCESS;
    if (!ok) ok = set_now(d, 0, 0, 0) == SYS_SUCCESS;
    bootanim_pause(false);
    return ok;
}
