#include "x86_64/bootanim.h"
#include "x86_64/cpu_simd.h"
#include "x86_64/ramdisk.h"
#include "x86_64/netlog.h"
#include "x86_64/hyperv.h"
#include "print.h"
#include "x86_64/commandhandler.h"
#include "x86_64/multiboot2parse.h"
#include "x86_64/memlayout.h"
#include "x86_64/mmio.h"
#include "panic.h"
#include "x86_64/boot_options.h"
#include "x86_64/memory_test.h"
#include "x86_64/startuproutine.h"
#include "x86_64/proc.h"
#include "x86_64/scheduler.h"
#include "x86_64/idt.h"
#include "x86_64/gdt.h"
#include "x86_64/gpu.h"
#include "x86_64/fgpu.h"
#include "x86_64/smp_par.h"
#include "x86_64/gpu_manager.h"
#include "x86_64/gpucore.h"
#include "time.h"
#include "prochandler.h"
#include "usb/uhci.h"
#include "x86_64/usb_manager.h"
#include "x86_64/globaldatatable.h"
#include "x86_64/exec_trace.h"
#include "serial.h"

#include "audio.h"
#include "keyboard/usbkeyboard.h"
#include "keyboard/swedishKeyboard.h"
#include "keyboard/usKeyboard.h"
#include "applications/terminal.h"
#include "x86_64/ahci.h"
#include "x86_64/storage_manager.h"
#include "x86_64/ps2.h"
#include "minimafshandler.h"
#include "x86_64/global_audio_state.h"
#include "x86_64/smp.h"

#include "x86_64/network_manager.h"
#include "x86_64/rtl8139.h"
#include "x86_64/rtl8168.h"
#include "net/ethernet.h"
#include "net/arp.h"
#include "net/ip.h"
#include "net/pppoe.h"
#include "net/udp.h"
#include "net/tcp.h"
#include "x86_64/net_syscall.h"
#include "x86_64/random.h"
#include "string.h"

bool kernel_boot_no_disk;
bool kernel_boot_ramfs;
bool kernel_boot_threads_multicore = true;   // OS-3; see boot_options.h
uint32_t kernel_boot_ramfs_mib;
multiboot2_info_t* kernel_multiboot_info;
bool kernel_boot_debug;
bool kernel_boot_serial_echo;


void busy(void) {
    serial_write_str("Busy process\n");
    process_exit();
}

void audioupdate(void) {
    while (1) {
        if (g_audio_state.playing && g_audio_state.player) {
            audio_player_update(g_audio_state.player);
        }
        sleep(2);
    }
}

/*
 * usb_keyboard_update() (declared in keyboard/usbkeyboard.h) is a
 * single-pass function meant to be invoked periodically - it checks
 * whether the currently-held key has been down long enough to fire a
 * repeat, then returns. It has no internal loop.
 *
 * It must NOT be used directly as a process entry point: every process
 * entry function is expected to either loop forever or terminate
 * itself via process_exit()/kill(). A function that simply returns
 * once is now caught by proc_trampoline()'s safety net (so it can no
 * longer corrupt/hang the system), but running it only once still
 * means USB key-repeat handling would silently stop working after the
 * very first tick. This wrapper gives it the periodic loop it actually
 * needs.
 */
void usb_keyboard_update_task(void) {
    while (1) {
        usb_keyboard_update();
        sleep(10);
    }
}

static uint16_t boot_vlan;      /* vlan= on the kernel command line */
static char boot_pppoe[140];     /* pppoe=<user>:<password> */

void kernel_main(uint64_t mb2_info_addr) {
    serial_init();
    smp_init_bsp();
    gdt_init();
    // Keep a private copy: GRUB put the original somewhere in free RAM,
    // which the heap may later reuse.
    multiboot2_info_t* mb_info =
        memlayout_save_multiboot((multiboot2_info_t*)mb2_info_addr);
    kernel_multiboot_info = mb_info;
    // XSAVE/AVX, before the IDT exists: the entry stubs pick their save
    // format from what this decides (see cpu_simd.h).
    cpu_simd_init_bsp(mb_info);
    memlayout_apply_cache_policy(mb_info);
    pat_init();
    kernel_boot_no_disk = multiboot2_has_cmdline_token(mb_info, "no-disk");
    kernel_boot_debug = multiboot2_has_cmdline_token(mb_info, "--debug");
    kernel_boot_serial_echo = multiboot2_has_cmdline_token(mb_info, "serial-echo");
    kernel_boot_fgpuold = multiboot2_has_cmdline_token(mb_info, "fgpuold");
    kernel_boot_smpparipi = multiboot2_has_cmdline_token(mb_info, "smpparipi");
    // Multicore user threads: on unless 'threads1cpu'; 'smpthreads' forces on.
    kernel_boot_threads_multicore = !multiboot2_has_cmdline_token(mb_info, "threads1cpu") ||
                                    multiboot2_has_cmdline_token(mb_info, "smpthreads");
    {
        char mib[12];
        bool sized = multiboot2_get_cmdline_value(mb_info, "ramfs=", mib, sizeof(mib));
        kernel_boot_ramfs = sized || multiboot2_has_cmdline_token(mb_info, "ramfs");
        kernel_boot_ramfs_mib = 0;
        for (const char* c = mib; sized && *c >= '0' && *c <= '9'; c++)
            kernel_boot_ramfs_mib = kernel_boot_ramfs_mib * 10 + (uint32_t)(*c - '0');
        if (!kernel_boot_ramfs_mib) kernel_boot_ramfs_mib = RAMDISK_DEFAULT_MIB;
    }
    multiboot2_get_cmdline_value(mb_info, "root=", kernel_boot_root,
                                 sizeof(kernel_boot_root));
    {
        // netlog=<ip>[:<port>]: send the kernel log to that PC (make netboot)
        char netlog[40];
        if (multiboot2_get_cmdline_value(mb_info, "netlog=", netlog, sizeof(netlog)))
            netlog_configure(netlog);
        // vlan=<id> and pppoe=<user>:<password>: for lines straight to an
        // ISP, e.g. from a live USB before anything is saved on disk
        char vlan[8];
        if (multiboot2_get_cmdline_value(mb_info, "vlan=", vlan, sizeof(vlan))) {
            uint32_t v = 0;
            for (const char* c = vlan; *c >= '0' && *c <= '9'; c++) v = v * 10 + (uint32_t)(*c - '0');
            if (v > 0 && v < 4095) boot_vlan = (uint16_t)v;
        }
        multiboot2_get_cmdline_value(mb_info, "pppoe=", boot_pppoe, sizeof(boot_pppoe));
    }
    uint64_t total_ram_bytes = get_total_memory(mb_info);
    print_clear();
    commandhandler_init();
    print_set_color(PRINT_COLOR_YELLOW, PRINT_COLOR_BLACK);
    print_str("Minimal OS\n");
    print_set_color(PRINT_COLOR_GREEN, PRINT_COLOR_BLACK);
    print_uint64_dec(total_ram_bytes / 1024);
    print_str("KiB ||  ");
    print_uint64_dec(total_ram_bytes / 1048576);
    print_str("MiB");
    print_set_color(PRINT_COLOR_WHITE, PRINT_COLOR_BLACK);
    print_str("\n");
    //init allocator only beyond - 0x300000
    //allocator_init((void*)0x300000, 1024);
    extern char _kernel_end;
    uint64_t heap_region_start = 0, heap_region_end = 0;
    if (!memlayout_pick_heap_region(mb_info, (uintptr_t)&_kernel_end,
                                    &heap_region_start, &heap_region_end)) {
        PANIC("No usable RAM region in the memory map");
    }
    serial_write_str("memlayout: heap region 0x");
    serial_write_hex(heap_region_start);
    serial_write_str(" - 0x");
    serial_write_hex(heap_region_end);
    serial_write_str("\n");
    startroutine(heap_region_start, heap_region_end);
    // The hourglass, from here until the terminal or mosWM takes over.
    bootanim_start(mb_info);
    //verify_memory_initialization((void*)0x400000, (void*)total_ram_bytes);

    //memory_scanner_init();
    //memory_scan_full();

    addvar(total_ram_bytes, "totalrambytes");

    pci_enumerate_all();

    // In a Hyper-V VM, devices passed through with DDA (a GPU, a USB
    // controller) sit behind VMBus; this adds them to the PCI device list
    // before the drivers below look for hardware. Nothing happens on
    // real hardware or other hypervisors.
    hyperv_bringup();

    // Registers every built-in usb_hw_driver_t with usb_manager and
    // brings up whichever host controller is actually present. See
    // usb_manager.h / usb_hw.h for the module interface.
    usb_manager_register_driver(uhci_get_driver());
    if (usb_manager_init()) {
        serial_write_str("USB keyboard available!\n");
    } else {
        serial_write_str("Falling back to PS/2\n");
    }
    // USB 3 controllers (every recent PC): keyboards and mice on them.
    extern uint32_t xhci_init_all(void);
    xhci_init_all();
    // Always set the 8042 up: without a USB keyboard driver for the
    // machine's controller (e.g. xHCI) PS/2 is the only way keys arrive,
    // and UEFI firmware may leave it disabled.
    {
        uint64_t rflags;
        __asm__ volatile("pushfq; pop %0; cli" : "=r"(rflags) :: "memory");
        ps2_controller_init();
        extern void ps2_keyboard_bridge_init(void);
        ps2_keyboard_bridge_init();
        if (rflags & 0x200) __asm__ volatile("sti");
    }

    // Registers every built-in gpu_hw_driver_t with gpu_manager and
    // initializes whichever one is actually present. See
    // gpu_manager.h / gpu_hw.h for the module interface.
    gpu_multiboot2_set_info(mb_info);
    gpu_manager_register_driver(gpu_multiboot2_get_driver());
    gpu_manager_register_driver(gpu_bochs_vbe_get_driver());
    bootanim_pause(true);              // the drivers may set a new mode
    if (!gpu_manager_init()) {
        serial_write_str("No display driver available - continuing headless\n");
    }
    // Graphics adapters beyond the framebuffer: VRAM, chip drivers.
    gpu_core_init();
    bootanim_pause(false);
    if (multiboot2_has_cmdline_token(mb_info, "memtest")) {
        memory_test_run();
    }
    const char* proc_list[32];
    getprocslistNames(proc_list, 32);
    serial_write_str(proc_list[0]);

    network_manager_register_driver(rtl8139_get_driver());
    network_manager_register_driver(rtl8168_get_driver());
    if (network_manager_init()) {
        eth_init();
        arp_init();
        ip_init();
        udp_init();
        tcp_init();
        // Handle table + per-port UDP receive queues that SYS_NET
        // hands to user processes (see net_syscall.c).
        net_syscall_init();
        uint8_t mac[6];
        network_manager_get_mac(mac);
        if (mac[0] == 0x52 && mac[1] == 0x54 && mac[2] == 0x00 &&
            mac[3] == 0x12 && mac[4] == 0x34 &&
            (mac[5] == 0x56 || mac[5] == 0x57)) {
            uint32_t static_ip = (mac[5] == 0x56) ? 0xC0A86402u : 0xC0A86403u;
            ip_configure(static_ip, 0xFFFFFF00u, 0);
            serial_write_str("Network: run-two static LAN address configured\n");
        } else {
            serial_write_str("Network: interface ready (run 'dhcp' to get an address)\n");
        }
    } else {
        serial_write_str("Network: no supported NIC found\n");
    }

    time_set_from_str_if_newer(BUILD_DATE);

    // Seeded after the clock is set so the RTC contributes something
    // real. Userland reaches this through SYS_RANDOM.
    random_init();

    // Registers every built-in audio_hw_driver_t with audio_manager
    // and initializes whichever one is actually present. See
    // audio_manager.h / audio_hw.h for the module interface.
    audio_init();

    // Register AHCI storage driver. The terminal's initdisk command owns
    // controller probing and MinimaFS device creation, so do not initialize
    // AHCI a second time here before the mount prompt.
    storage_manager_register_driver(ahci_get_storage_driver());

    smp_start_aps(mb_info);

    sti();
    createProcess("busy", busy);
    createProcess("kernelaudio", audioupdate);
    if (boot_vlan) eth_set_vlan(boot_vlan);
    if (boot_pppoe[0] && network_manager_has_driver()) {
        char* colon = strchr(boot_pppoe, ':');
        if (colon) {
            *colon = 0;
            pppoe_start(boot_pppoe, colon + 1);
        }
    }
    netlog_start();
    terminal_program_entry();
    // The boot core's idle loop (it used to spin here, which kept core 0 at 100%).
    scheduler_boot_idle_loop();
}
