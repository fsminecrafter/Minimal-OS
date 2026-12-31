#include "x86_64/hyperv.h"
#include "x86_64/display.h"
#include <stdint.h>
#include <stdbool.h>
#include "string.h"
#include "x86_64/sysconf.h"
#include "graphics.h"
#include "serial.h"
#include "x86_64/commandhandler.h"
#include "x86_64/commandreg.h"
#include "x86_64/globaldatatable.h"
#include "x86_64/pci.h"
#include "x86_64/smp.h"
#include "x86_64/gpu.h"
#include "prochandler.h"
#include "x86_64/mmio.h"
#include "x86_64/gpucore.h"
#include "x86_64/acpi.h"
#include "x86_64/nv_gpu.h"
#include "x86_64/fgpu.h"
#include "x86_64/fgpu_jit_x64.h"
#include "x86_64/fgpu_backend.h"
#include "x86_64/scheduler.h"
#include "x86_64/minimafs.h"
#include "time.h"
#include "x86_64/isr_crash.h"

static void cpuid(uint32_t leaf, uint32_t subleaf, uint32_t* eax,
                  uint32_t* ebx, uint32_t* ecx, uint32_t* edx) {
    asm volatile("cpuid"
                 : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
                 : "a"(leaf), "c"(subleaf));
}

static uint32_t cpuid_max_leaf(void) {
    uint32_t eax;
    uint32_t ebx;
    uint32_t ecx;
    uint32_t edx;
    cpuid(0, 0, &eax, &ebx, &ecx, &edx);
    return eax;
}

static uint32_t cpuid_max_extended_leaf(void) {
    uint32_t eax;
    uint32_t ebx;
    uint32_t ecx;
    uint32_t edx;
    cpuid(0x80000000, 0, &eax, &ebx, &ecx, &edx);
    return eax;
}

static void get_cpu_name(char* name) {
    if (cpuid_max_extended_leaf() < 0x80000004) {
        name[0] = 'U';
        name[1] = 'n';
        name[2] = 'k';
        name[3] = 'n';
        name[4] = 'o';
        name[5] = 'w';
        name[6] = 'n';
        name[7] = '\0';
        return;
    }

    uint32_t* words = (uint32_t*)name;
    for (uint32_t leaf = 0; leaf < 3; leaf++) {
        uint32_t eax;
        uint32_t ebx;
        uint32_t ecx;
        uint32_t edx;
        cpuid(0x80000002 + leaf, 0, &eax, &ebx, &ecx, &edx);
        words[leaf * 4 + 0] = eax;
        words[leaf * 4 + 1] = ebx;
        words[leaf * 4 + 2] = ecx;
        words[leaf * 4 + 3] = edx;
    }
    name[48] = '\0';
}

static void info_text(const char* text) {
    graphics_write_textr(text);
}

static void info_number(uint64_t value) {
    graphics_write_textr_udec(value);
}

static void info_hex(uint64_t value) {
    graphics_write_textr_hex(value);
}

static uint64_t read_tsc(void) {
    uint32_t low;
    uint32_t high;
    asm volatile("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

static uint32_t cpu_speed_mhz(void) {
    uint32_t max_leaf = cpuid_max_leaf();
    uint32_t eax;
    uint32_t ebx;
    uint32_t ecx;
    uint32_t edx;

    if (max_leaf >= 0x16) {
        cpuid(0x16, 0, &eax, &ebx, &ecx, &edx);
        if (eax != 0) return eax;
    }

    if (max_leaf >= 0x15) {
        cpuid(0x15, 0, &eax, &ebx, &ecx, &edx);
        if (eax != 0 && ebx != 0 && ecx != 0) {
            return (uint32_t)(((uint64_t)ecx * ebx) / eax / 1000000ULL);
        }
    }

    uint64_t start_tsc = read_tsc();
    uint64_t start_ms = time_get_uptime_ms();
    sleep(100);
    uint64_t elapsed_ms = time_get_uptime_ms() - start_ms;
    uint64_t elapsed_tsc = read_tsc() - start_tsc;
    if (elapsed_ms == 0) return 0;
    return (uint32_t)(elapsed_tsc / elapsed_ms / 1000ULL);
}

static void get_cpu_vendor(char* vendor) {
    uint32_t eax;
    uint32_t ebx;
    uint32_t ecx;
    uint32_t edx;
    cpuid(0, 0, &eax, &ebx, &ecx, &edx);
    ((uint32_t*)vendor)[0] = ebx;
    ((uint32_t*)vendor)[1] = edx;
    ((uint32_t*)vendor)[2] = ecx;
    vendor[12] = '\0';
}

static void print_pci_location(const pci_device_t* dev) {
    info_number(dev->bus);
    info_text(":");
    info_number(dev->device);
    info_text(".");
    info_number(dev->function);
}

void cmd_clear(int argc, const char** argv) {
    graphics_terminal_clear();
    serial_write_str("clear: done\n");
}

void cmd_info(int argc, const char** argv) {
    char cpu_name[49];
    get_cpu_name(cpu_name);

    info_text("CPU name: ");
    info_text(cpu_name);
    info_text("\nCore amount: ");
    info_number(smp_online_cpu_count());
    info_text("\nCPU speed: ");

    uint32_t speed = cpu_speed_mhz();
    if (speed == 0) {
        info_text("Unavailable");
    } else {
        info_number(speed);
        info_text(" MHz");
    }

    info_text("\nPCI devices:\n");
    for (int i = 0; i < pci_device_count; i++) {
        info_text(" device ");
        info_number((uint64_t)i + 1);
        info_text(" at ");
        info_hex(pci_devices[i].device_id);
        info_text(" (bus ");
        info_number(pci_devices[i].bus);
        info_text(", slot ");
        info_number(pci_devices[i].device);
        info_text(", function ");
        info_number(pci_devices[i].function);
        info_text(")\n");
    }

    info_text("RAM amount: ");
    info_number(findvar("totalrambytes") / (1024 * 1024));
    info_text(" MiB\nRAM speed: Not reported by firmware\n");
}

void cmd_cpu(int argc, const char** argv) {
    char vendor[13];
    char name[49];
    uint32_t eax;
    uint32_t ebx;
    uint32_t ecx;
    uint32_t edx;
    get_cpu_vendor(vendor);
    get_cpu_name(name);
    cpuid(1, 0, &eax, &ebx, &ecx, &edx);

    uint32_t base_family = (eax >> 8) & 0xF;
    uint32_t base_model = (eax >> 4) & 0xF;
    uint32_t extended_family = (eax >> 20) & 0xFF;
    uint32_t extended_model = (eax >> 16) & 0xF;
    uint32_t family = base_family == 0xF ? base_family + extended_family : base_family;
    uint32_t model = (base_family == 0x6 || base_family == 0xF)
                   ? (extended_model << 4) | base_model : base_model;

    info_text("CPU vendor: ");
    info_text(vendor);
    info_text("\nCPU name: ");
    info_text(name);
    info_text("\nFamily: ");
    info_number(family);
    info_text("  Model: ");
    info_number(model);
    info_text("  Stepping: ");
    info_number(eax & 0xF);
    info_text("\nOnline cores: ");
    info_number(smp_online_cpu_count());
    info_text("\nLogical processors reported by CPUID: ");
    info_number((ebx >> 16) & 0xFF);
    info_text("\nFrequency: ");
    uint32_t speed = cpu_speed_mhz();
    if (speed == 0) info_text("Unavailable");
    else {
        info_number(speed);
        info_text(" MHz");
    }
    info_text("\nFeatures: ");
    if (edx & (1U << 9)) info_text("APIC ");
    if (edx & (1U << 25)) info_text("SSE ");
    if (edx & (1U << 26)) info_text("SSE2 ");
    if (ecx & (1U << 28)) info_text("AVX ");
    if (ecx & (1U << 21)) info_text("x2APIC ");
    info_text("\n");
}

static void gpu_size_text(uint64_t bytes) {
    char buf[24];
    if (bytes >= (1ull << 30) && (bytes % (1ull << 30)) == 0)
        snprintf(buf, sizeof(buf), "%llu GiB", bytes >> 30);
    else
        snprintf(buf, sizeof(buf), "%llu MiB", bytes >> 20);
    info_text(buf);
}

static void jit_say(const char* line) {
    info_text(line);
    info_text("\n");
    serial_write_str(line);
    serial_write_str("\n");
}

// GSP boot on every NVIDIA card: FWSEC-FRTS, then booter_load and GSP-RM, the RPC channels and the 3D engine;
// FarcadeGL then picks the card's backend. Writes to the card. True when FarcadeGL got a hardware backend.
static bool nvidia_boot(void (*say)(const char*)) {
    uint32_t count = gpu_adapter_count();
    bool any = false, ok = false;
    for (uint32_t i = 0; i < count; i++) {
        gpu_adapter_t* a = gpu_adapter_get(i);
        if (a->vendor != GPU_VENDOR_NVIDIA) continue;
        any = true;
        uint64_t lo, hi;
        bool frts = nv_gsp_rm_running(a) || nv_gsp_wpr2(a, &lo, &hi);
        if (frts) {
            say("GSP boot, step 2b: FWSEC-FRTS already done (WPR2 is set up)\n");
        } else {
            say("GSP boot, step 2b: FWSEC-FRTS\n");
            frts = nv_gsp_fwsec_frts(a, say);
        }
        // Step 3: channel on a copy engine, then pixels on the screen;
        // FGPU then sends clears of VRAM surfaces to the GPU.
        if (frts && nv_gsp_rm_boot(a, say) && nv_rm_chan_init(a, say)) {
            nv_rm_screen_test(a, say);
            fgpu_backend_select();
            const char* why = "";
            const fgpu_backend_t* hw = fgpu_hw_backend(&why);
            say(hw ? "FGPU: clears of VRAM surfaces now run on the GPU.\n" : "FGPU: still on the CPU: ");
            if (!hw) { say(why); say("\n"); }
            ok = ok || hw != NULL;
        }
        nv_rm_chan_quiet();
    }
    if (!any) say("No NVIDIA GPU found.\n");
    return ok;
}

static void serial_say(const char* line) { serial_write_str(line); }

static bool conf_true(const char* key) {
    char v[8];
    return sysconf_get(key, v, sizeof(v)) && (v[0] == 't' || v[0] == 'T' || v[0] == '1' || v[0] == 'y' || v[0] == 'Y');
}

// At boot, once 0: is mounted: the bring-up again when it worked before (NvidiaAutoBoot=true). A boot that
// hung or crashed in it leaves NvidiaAutoBootTrying=true behind; the next boot then skips it and turns it off.
static void nvidia_display_autostart(void);

void gpu_nvidia_autoboot(void) {
    if (!conf_true("NvidiaAutoBoot")) return;
    bool nvidia = false;
    for (uint32_t i = 0; i < gpu_adapter_count(); i++)
        if (gpu_adapter_get(i)->vendor == GPU_VENDOR_NVIDIA) nvidia = true;
    if (!nvidia) return;                        // the disk moved to another computer
    if (conf_true("NvidiaAutoBootTrying")) {
        serial_write_str("gpu: the NVIDIA bring-up did not finish at the last boot; it no longer runs at boot "
                         "(run 'gpu nvidia boot' to try again)\n");
        sysconf_set("NvidiaAutoBoot", "false");
        sysconf_set("NvidiaAutoBootTrying", "false");
        return;
    }
    sysconf_set("NvidiaAutoBootTrying", "true");
    serial_write_str("gpu: NVIDIA bring-up at boot (NvidiaAutoBoot=true)\n");
    bool ok = nvidia_boot(serial_say);
    sysconf_set("NvidiaAutoBootTrying", "false");
    serial_write_str(ok ? "gpu: NVIDIA bring-up at boot done: FarcadeGL draws on the card\n"
                        : "gpu: NVIDIA bring-up at boot did not finish; FarcadeGL stays on the CPU\n");
    nvidia_display_autostart();
}

// The card's display driver, at boot: only after it was confirmed once ('gpu nvidia display'). The same guard
// against a start that hangs in it; a start without a picture turns it off and restarts the PC.
static void nvidia_display_autostart(void) {
    if (!conf_true("NvidiaDisplay")) return;
    if (conf_true("NvidiaDisplayTrying")) {
        serial_write_str("gpu: the NVIDIA display driver did not finish at the last boot; it is off now\n");
        sysconf_set("NvidiaDisplay", "false");
        sysconf_set("NvidiaDisplayTrying", "false");
        return;
    }
    for (uint32_t i = 0; i < gpu_adapter_count(); i++) {
        gpu_adapter_t* a = gpu_adapter_get(i);
        if (a->vendor != GPU_VENDOR_NVIDIA || !nv_rm_chan_ready(a)) continue;
        if (!sysconf_set("NvidiaDisplayTrying", "true")) return;
        bool dark = nv_disp_start(a, serial_say) && !display_driver_started();
        sysconf_set("NvidiaDisplayTrying", "false");
        if (dark && sysconf_set("NvidiaDisplay", "false")) {
            serial_write_str("gpu: the NVIDIA display driver gives no picture; restarting without it\n");
            acpi_reboot();
        }
        return;
    }
}

static void nvidia_display(int argc, const char** argv) {
    if (argc >= 4 && strcmp(argv[3], "keep") == 0) {
        info_text(display_driver_keep() ? "The display driver stays.\n" : "Nothing is being tried out.\n");
        return;
    }
    if (argc >= 4 && strcmp(argv[3], "off") == 0) {
        info_text(sysconf_set("NvidiaDisplay", "false") ? "The next start is without the display driver.\n"
                                                        : "This could not be saved.\n");
        return;
    }
    if (argc != 3) {
        info_text("Usage: gpu nvidia display [keep|off]\n");
        return;
    }
    for (uint32_t i = 0; i < gpu_adapter_count(); i++) {
        gpu_adapter_t* a = gpu_adapter_get(i);
        if (a->vendor != GPU_VENDOR_NVIDIA) continue;
        if (nv_disp_ready(a)) {
            info_text("The display driver is already running.\n");
            return;
        }
        if (!nv_rm_chan_ready(a)) {
            info_text("Run 'gpu nvidia boot' first: the display driver needs the card's firmware.\n");
            return;
        }
        a->driver_trial = !conf_true("NvidiaDisplay");
        if (!nv_disp_start(a, info_text)) return;
        if (a->driver_trial)
            info_text("\nThis driver is new on this PC. When it first changes the picture, you have 30 seconds to say\n"
                      "that you can see it (the desktop asks; in the terminal: 'gpu nvidia display keep'). Otherwise\n"
                      "the PC restarts without it. Save your work first.\n"
                      "Choose a mode in Settings > Display, or with 'chgres'. With several screens the desktop\n"
                      "starts to use them now.\n");
        display_rescan();
        return;
    }
    info_text("No NVIDIA GPU found.\n");
}

void cmd_gpu(int argc, const char** argv) {
    uint32_t count = gpu_adapter_count();
    if (argc >= 3 && strcmp(argv[1], "nvidia") == 0 && strcmp(argv[2], "display") == 0) {
        nvidia_display(argc, argv);
        return;
    }
    if (argc >= 3 && strcmp(argv[1], "nvidia") == 0 && strcmp(argv[2], "boot") == 0) {
        if (!nvidia_boot(info_text)) return;
        // Worked once: run it at every boot from now on (mossettings set nvidiaboot false stops that).
        char v[8];
        if (!sysconf_get("NvidiaAutoBoot", v, sizeof(v)) || (v[0] != 't' && v[0] != 'T' && v[0] != '1')) {
            if (sysconf_set("NvidiaAutoBoot", "true"))
                info_text("The NVIDIA bring-up now runs at every boot ('mossettings set nvidiaboot false' turns that off).\n");
        }
        return;
    }
    if (argc >= 2 && strcmp(argv[1], "perf") == 0) {
        fgpu_perf_report(info_text);
        return;
    }
    if (argc >= 2 && strcmp(argv[1], "verify") == 0) {
        // 'gpu verify [frames]' arms the comparison; 'gpu verify report' shows what it found.
        if (argc >= 3 && strcmp(argv[2], "report") == 0) { fgpu_verify_report(info_text); return; }
        uint32_t frames = 0;
        for (const char* c = argc >= 3 ? argv[2] : ""; *c >= '0' && *c <= '9' && frames < 1000; c++)
            frames = frames * 10u + (uint32_t)(*c - '0');
        fgpu_verify_start(frames);
        info_text("gpu verify: the card's draws of the next frame(s) are drawn by the CPU too and compared.\n"
                  "Open the app (it runs slowly meanwhile), then run 'gpu verify report'.\n");
        return;
    }
    if (argc >= 2 && strcmp(argv[1], "jit") == 0) {
        // OS-4: shader JIT self-check (interpreter against JIT, also on the other cores).
        fgpu_jit_selfcheck(jit_say);
        return;
    }
    if (argc >= 2 && strcmp(argv[1], "nvidia") == 0) {
        // Hardware rendering bring-up status (read only).
        bool any = false;
        for (uint32_t i = 0; i < count; i++) {
            gpu_adapter_t* a = gpu_adapter_get(i);
            if (a->vendor != GPU_VENDOR_NVIDIA) continue;
            nv_bringup_report(a, info_text);
            any = true;
        }
        if (!any) info_text("No NVIDIA GPU found.\n");
        return;
    }
    if (argc >= 2) {
        info_text("Usage: gpu [nvidia [boot | display] | jit | perf | verify [frames|report]]\n");
        return;
    }
    if (count == 0) info_text("No GPU adapter found.\n");
    for (uint32_t i = 0; i < count; i++) {
        gpu_adapter_t* a = gpu_adapter_get(i);
        char line[160];
        snprintf(line, sizeof(line), "GPU %u: %s\n", i, a->name);
        info_text(line);
        snprintf(line, sizeof(line), "  Family:  %s   driver: %s   PCI %x:%x\n",
                 a->family, a->driver, (unsigned)a->pci->vendor_id,
                 (unsigned)a->pci->device_id);
        info_text(line);
        info_text("  VRAM:    ");
        if (a->vram_size) gpu_size_text(a->vram_size); else info_text("unknown");
        info_text("   window ");
        gpu_size_text(a->aperture_size);
        snprintf(line, sizeof(line), " at 0x%llx\n", a->aperture_phys);
        info_text(line);
        if (a->scanout_in_vram) {
            snprintf(line, sizeof(line), "  Screen:  framebuffer in VRAM at offset 0x%llx (",
                     a->scanout_offset);
            info_text(line);
            gpu_size_text(a->scanout_size);
            info_text(")\n");
        }
        if (a->caps & GPU_CAP_VRAM_HEAP) {
            info_text("  Heap:    ");
            gpu_size_text(gpu_vram_used(a));
            info_text(" used of ");
            gpu_size_text(a->heap_end - a->heap_start);
            info_text("\n");
        }
        info_text("  Can:    ");
        if (a->caps & GPU_CAP_SCANOUT) info_text(" display");
        if (a->caps & GPU_CAP_VRAM_HEAP) info_text(" vram-buffers");
        if (a->caps & GPU_CAP_PAGE_FLIP) info_text(" page-flip");
        if (a->caps & GPU_CAP_MODESET) info_text(" modeset");
        if (a->caps & GPU_CAP_HW_3D) info_text(" hw-3d");
        info_text("\n");
        if (a->notes[0]) {
            info_text("  Notes:   ");
            info_text(a->notes);
            info_text("\n");
        }
    }

    gpu_device_t* screen = getSystemGPU();
    if (screen && screen->fb) {
        char line[96];
        snprintf(line, sizeof(line), "Display: %ux%u, %u bpp, pitch %u, %s\n",
                 screen->width, screen->height, (unsigned)screen->bpp * 8,
                 screen->pitch,
                 pat_write_combining_available() ? "write-combining" : "uncached");
        info_text(line);
    }
}

// chgres: the resolution now and the ones there are; chgres <width> <height> [Hz] or chgres auto sets one.
void cmd_cgres(int argc, const char** argv) {
    char line[96];
    syscall_display_info_t info;
    if (display_info(0, &info) != SYS_SUCCESS) {
        info_text("chgres: no display\n");
        return;
    }
    const bool automatic = argc == 2 && strcmp(argv[1], "auto") == 0;
    if (argc != 3 && argc != 4 && !automatic) {
        snprintf(line, sizeof(line), "Now %ux%u. Usage: chgres <width> <height> [Hz] | chgres auto\n",
                 (unsigned)info.width, (unsigned)info.height);
        info_text(line);
        static syscall_display_mode_t modes[SYS_DISPLAY_MODES_MAX];
        const uint32_t n = display_modes(0, modes, SYS_DISPLAY_MODES_MAX);
        for (uint32_t i = 0; i < n; i++) {
            char rate[24] = "";
            if (modes[i].refresh_mhz) snprintf(rate, sizeof(rate), " %u", (unsigned)(modes[i].refresh_mhz + 500) / 1000);
            snprintf(line, sizeof(line), "  %u %u%s%s\n", (unsigned)modes[i].width, (unsigned)modes[i].height, rate,
                     (modes[i].flags & SYS_DISPLAY_MODE_CURRENT) ? "  (now)" : "");
            info_text(line);
        }
        return;
    }
    uint32_t w = 0, h = 0, refresh = 0;
    if (!automatic) {
        for (const char* p = argv[1]; *p >= '0' && *p <= '9' && w < 10000; p++) w = w * 10 + (uint32_t)(*p - '0');
        for (const char* p = argv[2]; *p >= '0' && *p <= '9' && h < 10000; p++) h = h * 10 + (uint32_t)(*p - '0');
        if (argc == 4) {
            uint32_t hz = 0;
            for (const char* p = argv[3]; *p >= '0' && *p <= '9' && hz < 1000; p++) hz = hz * 10 + (uint32_t)(*p - '0');
            // The rate as people say it: 60 is also the screen's 59.94.
            static syscall_display_mode_t modes[SYS_DISPLAY_MODES_MAX];
            const uint32_t n = display_modes(0, modes, SYS_DISPLAY_MODES_MAX);
            for (uint32_t i = 0; i < n && !refresh; i++)
                if (modes[i].width == w && modes[i].height == h && (modes[i].refresh_mhz + 500) / 1000 == hz)
                    refresh = modes[i].refresh_mhz;
            if (!refresh) {
                info_text("chgres: the display has no such refresh rate at that resolution\n");
                return;
            }
        }
        if (w < 640 || h < 400 || w > 8192 || h > 8192) {
            info_text("chgres: the resolution must be between 640x400 and 8192x8192\n");
            return;
        }
    }
    const bool now = (info.flags & SYS_DISPLAY_CAN_SWITCH) != 0, save = (info.flags & SYS_DISPLAY_CAN_SAVE) != 0;
    if (now && display_set(0, w, h, refresh, SYS_DISPLAY_SET_NOW) != SYS_SUCCESS) {
        info_text("chgres: the display does not take that resolution now\n");
        return;
    }
    if (!now && !save) {
        info_text("chgres: this graphics card keeps the resolution it was started with. It can be changed on an\n"
                  "       installed system, where it counts from the next start.\n");
        return;
    }
    // Where it only counts from the next start nobody has seen it yet: that start is a trial.
    const bool saved = save && display_set(0, w, h, refresh, SYS_DISPLAY_SET_SAVE | (now ? 0 : SYS_DISPLAY_SET_TRIAL)) == SYS_SUCCESS;
    if (now) display_changed();
    if (now) graphics_terminal_clear();         // the cursor is at the top again: not over the old text
    if (now) info_text(saved ? "Resolution changed and saved.\n" : "Resolution changed until the next start.\n");
    else info_text(!saved ? "chgres: the boot partition could not be changed\n"
                  : automatic ? "Saved: the next start uses the screen's own resolution.\n"
                  : "Saved: the next start tries it. Keep it in the desktop's question, or it goes back.\n");
}

// Get CPU TSC per core (simple metric for utilization tracking)
void cmd_usage(int argc, const char** argv) {
    info_text("CPU utilisation\n");
    info_text("=============================\n");

    uint32_t online_cpus = smp_online_cpu_count();
    if (online_cpus == 0) {
        info_text("No online CPUs detected\n");
        return;
    }

    for (uint32_t i = 0; i < online_cpus && i < MAX_CPUS; i++) {
        if (!g_cpus[i].online) continue;

        uint32_t average = 0;
        uint32_t usage = 0;
        smp_get_cpu_usage(i, &average, &usage);

        info_text("Core ");
        info_number(i + 1);
        info_text(" ");
        info_number(average);
        info_text("% avg ");
        info_number(usage);
        info_text("% usg");
        if (smp_is_master_core_id(i)) info_text(" (Master)");
        // What used the core in the last second, busiest first.
        cpu_top_entry_t top[CPU_TOP_SHOWN];
        uint32_t k = smp_get_cpu_top(i, top);
        for (uint32_t j = 0; j < k; j++) {
            info_text(j ? ", " : "  ");
            info_text(top[j].name);
            info_text(" ");
            info_number(top[j].ticks);
            info_text("%");
        }
        info_text("\n");
    }
}

void cmd_hyperv(int argc, const char** argv) {
    (void)argc; (void)argv;
    hyperv_report(info_text);
}

// crashes: the last user programs killed by a CPU exception. The offset
// is into the program image (linked at 0):
//   addr2line -f -e Minimal-OS-SDK/build/<program>/<program>.elf 0x<offset>
static void cmd_crashes(int argc, const char** argv) {
    (void)argc; (void)argv;
    uint32_t n = isr_user_crash_count();
    if (!n) { graphics_write_textr("No program has crashed since boot.\n"); return; }
    uint64_t now = time_get_uptime_ms();
    for (uint32_t i = 0; i < n; i++) {
        const user_crash_info_t* c = isr_user_crash_get(i);
        graphics_write_textr(c->name);
        graphics_write_textr(" (pid ");
        graphics_write_textr_dec((int64_t)c->pid);
        graphics_write_textr("), ");
        graphics_write_textr_dec((int64_t)((now - c->uptime_ms) / 1000));
        graphics_write_textr(" s ago: vector ");
        graphics_write_textr_dec(c->vector);
        if (c->rip >= c->image_base && c->rip - c->image_base < c->image_size) {
            graphics_write_textr(" at offset ");
            graphics_write_textr_hex64(c->rip - c->image_base);
        } else {
            graphics_write_textr(" at rip ");
            graphics_write_textr_hex64(c->rip);
            graphics_write_textr(" (outside the program)");
        }
        graphics_write_textr(", error ");
        graphics_write_textr_hex64(c->error_code);
        if (c->vector == 14) {
            graphics_write_textr(", address ");
            graphics_write_textr_hex64(c->fault_address);
        }
        graphics_write_textr("\n");
    }
}

void register_system_info_commands(void) {
    command_register("crashes", cmd_crashes);
    command_register("clear", cmd_clear);
    command_register("info", cmd_info);
    command_register("cpu", cmd_cpu);
    command_register("gpu", cmd_gpu);
    command_register("hyperv", cmd_hyperv);
    command_register("chgres", cmd_cgres);
    command_register("usage", cmd_usage);
}

REGISTER_COMMAND(register_system_info_commands);