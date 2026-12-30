#include "x86_64/display.h"
#include "x86_64/bootanim.h"
#include "x86_64/boot_options.h"
#include "x86_64/bootcfg.h"
#include "x86_64/gpucore.h"
#include "x86_64/partition.h"
#include "x86_64/sysconf.h"
#include "graphics.h"
#include "minimafshandler.h"
#include "prochandler.h"
#include "serial.h"
#include "string.h"

static uint32_t g_trial_w, g_trial_h;       // this start tries that mode (0: no trial)

static gpu_adapter_t* switchable(void) {
    gpu_adapter_t* a = gpu_primary_adapter();
    return a && (a->caps & GPU_CAP_MODESET) && a->set_mode && a->aperture ? a : NULL;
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

static bool parse_mode(const char* s, uint32_t* w, uint32_t* h) {
    uint32_t v[2] = { 0, 0 };
    int k = 0;
    for (; *s; s++) {
        if (*s >= '0' && *s <= '9' && v[k] < 10000u) v[k] = v[k] * 10u + (uint32_t)(*s - '0');
        else if ((*s == 'x' || *s == 'X') && k == 0) k = 1;
        else return false;
    }
    if (v[0] < 640u || v[1] < 400u || v[0] > 8192u || v[1] > 8192u) return false;
    *w = v[0];
    *h = v[1];
    return true;
}

static void saved_mode(uint32_t* w, uint32_t* h) {
    char v[24];
    *w = *h = 0;
    if (sysconf_get("DisplayMode", v, sizeof(v))) parse_mode(v, w, h);
}

static bool save_mode(uint32_t w, uint32_t h, bool trial) {
    char v[24] = "auto";
    if (w) snprintf(v, sizeof(v), "%ux%u", (unsigned)w, (unsigned)h);
    return sysconf_set("DisplayModeTrial", trial ? "true" : "false") && sysconf_set("DisplayMode", v);
}

/* ------------------------------------------------------------ modes */

static bool fits(const gpu_adapter_t* a, uint32_t w, uint32_t h) {
    return (uint64_t)w * h * 4u <= a->aperture_size;
}

uint32_t display_modes(uint32_t display, syscall_display_mode_t* out, uint32_t cap) {
    static const uint16_t usual[][2] = {
        { 3840, 2160 }, { 3440, 1440 }, { 2560, 1600 }, { 2560, 1440 }, { 2560, 1080 }, { 1920, 1200 },
        { 1920, 1080 }, { 1680, 1050 }, { 1600, 900 }, { 1440, 900 }, { 1366, 768 }, { 1280, 1024 },
        { 1280, 800 }, { 1280, 720 }, { 1024, 768 },
    };
    const gpu_device_t* screen = getSystemGPU();
    if (display != 0 || !screen || !screen->fb) return 0;
    const gpu_adapter_t* a = switchable();
    uint32_t n = 0;
    for (uint32_t i = 0; i < sizeof(usual) / sizeof(usual[0]) + 2u; i++) {
        syscall_display_mode_t m = { screen->width, screen->height, 0, 0 };
        if (i == 1) {                                   // what the screen says about itself
            if (!a || !a->native_width) continue;
            m.width = a->native_width;
            m.height = a->native_height;
        } else if (i > 1) {
            m.width = usual[i - 2][0];
            m.height = usual[i - 2][1];
        }
        if (i && a && !fits(a, m.width, m.height)) continue;
        if (m.width == screen->width && m.height == screen->height) m.flags |= SYS_DISPLAY_MODE_CURRENT;
        if (a && m.width == a->native_width && m.height == a->native_height) m.flags |= SYS_DISPLAY_MODE_PREFERRED;
        uint32_t at = 0;                                // the biggest first
        while (at < n && (uint64_t)out[at].width * out[at].height > (uint64_t)m.width * m.height) at++;
        if (at < n && out[at].width == m.width && out[at].height == m.height) continue;
        if (n == cap) continue;
        for (uint32_t k = n; k > at; k--) out[k] = out[k - 1];
        out[at] = m;
        n++;
    }
    return n;
}

uint64_t display_info(uint32_t display, syscall_display_info_t* out) {
    const gpu_device_t* screen = getSystemGPU();
    if (display != 0 || !screen || !screen->fb) return SYS_ERR_NOTFOUND;
    const gpu_adapter_t* a = gpu_primary_adapter();
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    out->width = screen->width;
    out->height = screen->height;
    if (switchable()) out->flags |= SYS_DISPLAY_CAN_SWITCH;
    if (!kernel_boot_ramfs && !kernel_boot_no_disk && (switchable() || boot_partition())) {
        out->flags |= SYS_DISPLAY_CAN_SAVE;
        saved_mode(&out->saved_width, &out->saved_height);
    }
    if (g_trial_w) {
        out->flags |= SYS_DISPLAY_ON_TRIAL;
        out->wanted_width = g_trial_w;
        out->wanted_height = g_trial_h;
    }
    if (a) {
        strncpy(out->name, a->screen_name, sizeof(out->name) - 1);
        strncpy(out->adapter, a->name, sizeof(out->adapter) - 1);
    }
    return SYS_SUCCESS;
}

/* ------------------------------------------------------------ setting one */

uint64_t display_set(uint32_t display, uint32_t width, uint32_t height, uint32_t flags) {
    if (display != 0) return SYS_ERR_NOTFOUND;
    if (!flags || (flags & ~(SYS_DISPLAY_SET_NOW | SYS_DISPLAY_SET_SAVE | SYS_DISPLAY_SET_TRIAL)) ||
        (!width != !height) || (width && (width < 640u || height < 400u || width > 8192u || height > 8192u)))
        return SYS_ERR_INVAL;
    const gpu_device_t* screen = getSystemGPU();
    if (!screen || !screen->fb) return SYS_ERR_NOTFOUND;
    if (flags & SYS_DISPLAY_SET_NOW) {
        gpu_adapter_t* a = switchable();
        const uint32_t w = width ? width : a ? a->native_width : 0, h = width ? height : a ? a->native_height : 0;
        if (!a || !w || !fits(a, w, h)) return SYS_ERR_INVAL;
        if ((w != screen->width || h != screen->height) && !gpu_core_set_mode(a, w, h)) return SYS_ERR_AGAIN;
    }
    if (flags & SYS_DISPLAY_SET_SAVE) {
        if (kernel_boot_ramfs || kernel_boot_no_disk) return SYS_ERR_PERM;
        blockdev_t* esp = boot_partition();
        if (!esp && !switchable()) return SYS_ERR_PERM;
        const bool trial = (flags & SYS_DISPLAY_SET_TRIAL) && width;
        if (esp && !bootcfg_write(esp, width, height, screen->width, screen->height)) return SYS_ERR_GENERIC;
        if (!save_mode(width, height, trial)) return SYS_ERR_GENERIC;
        g_trial_w = g_trial_h = 0;                      // answered
    }
    return SYS_SUCCESS;
}

void display_apply_saved(void) {
    const gpu_device_t* screen = getSystemGPU();
    if (!screen || !screen->fb || kernel_boot_ramfs) return;
    uint32_t w, h;
    char v[8];
    saved_mode(&w, &h);
    if (sysconf_get("DisplayModeTrial", v, sizeof(v)) && v[0] == 't') {
        // Put back first: if nobody can see this start, the next one is as before.
        blockdev_t* esp = boot_partition();
        if (esp) bootcfg_write(esp, 0, 0, screen->width, screen->height);
        save_mode(0, 0, false);
        g_trial_w = w;
        g_trial_h = h;
        serial_write_str("display: this start tries another resolution\n");
    }
    gpu_adapter_t* a = switchable();
    if (a && w && fits(a, w, h) && (w != screen->width || h != screen->height)) {
        bootanim_pause(true);
        if (!gpu_core_set_mode(a, w, h)) serial_write_str("display: the saved resolution could not be set\n");
        bootanim_pause(false);
    }
}
