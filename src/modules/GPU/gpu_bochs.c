#include "x86_64/gpucore.h"
#include "x86_64/port.h"
#include "serial.h"
#include "string.h"

/*
 * QEMU / Bochs standard VGA (PCI 1234:1111), also QEMU's bochs-display.
 *
 * BAR0 is the whole video memory. The "DISPI" registers (in BAR2 at 0x500,
 * or at I/O ports 0x1CE/0x1CF on an old QEMU or Bochs) report its size and set the mode; the virtual height and
 * Y offset registers let the display show any line of VRAM, which is how
 * page flipping works on this device.
 */

#define VBE_INDEX 0x01CE
#define VBE_DATA  0x01CF
#define VBE_ID           0x0
#define VBE_XRES         0x1
#define VBE_YRES         0x2
#define VBE_BPP          0x3
#define VBE_ENABLE       0x4
#define VBE_ENABLED      0x01
#define VBE_LFB          0x40
#define VBE_VIRT_WIDTH   0x6
#define VBE_VIRT_HEIGHT  0x7
#define VBE_X_OFFSET     0x8
#define VBE_Y_OFFSET     0x9
#define VBE_VIDEO_MEM_64K 0xA

#define BAR2_REGS 0x500          // the first 256 bytes are the screen's EDID

static volatile uint16_t* g_regs;    // NULL: the I/O ports

static uint16_t vbe_read(uint16_t index) {
    if (g_regs) return g_regs[index];
    port_outw(VBE_INDEX, index);
    return port_inw(VBE_DATA);
}

static void vbe_write(uint16_t index, uint16_t value) {
    if (g_regs) { g_regs[index] = value; return; }
    port_outw(VBE_INDEX, index);
    port_outw(VBE_DATA, value);
}

static bool bochs_flip(gpu_adapter_t* a, uint64_t offset) {
    uint16_t xres = vbe_read(VBE_XRES);
    uint16_t bpp = vbe_read(VBE_BPP);
    if (!xres || bpp != 32) return false;
    uint64_t pitch = (uint64_t)xres * 4;
    if (offset % pitch) return false;
    uint64_t lines = a->aperture_size / pitch;
    if (lines > 0xFFFF) lines = 0xFFFF;
    if (offset / pitch + vbe_read(VBE_YRES) > lines) return false;
    vbe_write(VBE_VIRT_WIDTH, xres);
    vbe_write(VBE_VIRT_HEIGHT, (uint16_t)lines);
    vbe_write(VBE_X_OFFSET, 0);
    vbe_write(VBE_Y_OFFSET, (uint16_t)(offset / pitch));
    return true;
}

static bool bochs_set_mode(gpu_adapter_t* a, uint32_t w, uint32_t h) {
    (void)a;
    vbe_write(VBE_ENABLE, 0);
    vbe_write(VBE_XRES, (uint16_t)w);
    vbe_write(VBE_YRES, (uint16_t)h);
    vbe_write(VBE_BPP, 32);
    vbe_write(VBE_ENABLE, VBE_ENABLED | VBE_LFB);
    vbe_write(VBE_VIRT_WIDTH, (uint16_t)w);
    vbe_write(VBE_X_OFFSET, 0);
    vbe_write(VBE_Y_OFFSET, 0);
    return vbe_read(VBE_XRES) == w && vbe_read(VBE_YRES) == h;
}

// The screen's own resolution (the first detailed timing) and its name.
static void read_edid(gpu_adapter_t* a, const volatile uint8_t* edid) {
    static const uint8_t magic[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    uint8_t e[128], sum = 0;
    for (uint32_t i = 0; i < 128; i++) { e[i] = edid[i]; sum = (uint8_t)(sum + e[i]); }
    if (sum || memcmp(e, magic, 8) != 0) return;
    const uint8_t* t = e + 54;
    const uint32_t w = t[2] | ((uint32_t)(t[4] & 0xF0) << 4), h = t[5] | ((uint32_t)(t[7] & 0xF0) << 4);
    if ((t[0] || t[1]) && w >= 640 && h >= 400) { a->native_width = w; a->native_height = h; }
    for (uint32_t d = 54; d < 126; d += 18) {
        if (e[d] || e[d + 1] || e[d + 3] != 0xFC) continue;
        for (uint32_t i = 0; i < 13 && e[d + 5 + i] >= ' ' && e[d + 5 + i] < 127; i++)
            a->screen_name[i] = (char)e[d + 5 + i];
        for (uint32_t i = 13; i && a->screen_name[i - 1] == ' '; i--) a->screen_name[i - 1] = '\0';
    }
}

static bool bochs_probe(gpu_adapter_t* a, pci_device_t* pci) {
    if (pci->vendor_id != 0x1234 || pci->device_id != 0x1111) return false;
    volatile uint8_t* bar2 = pci->bar_length[2] >= 0x600 ? (volatile uint8_t*)gpu_map_bar(pci, 2, 0x1000, false) : NULL;
    g_regs = bar2 ? (volatile uint16_t*)(bar2 + BAR2_REGS) : NULL;
    uint16_t id = vbe_read(VBE_ID);
    if (g_regs && (id < 0xB0C0 || id > 0xB0CF)) {
        g_regs = NULL;
        bar2 = NULL;
        id = vbe_read(VBE_ID);
    }
    if (id < 0xB0C0 || id > 0xB0CF) return false;

    a->vendor = GPU_VENDOR_QEMU;
    strcpy(a->name, "QEMU/Bochs standard VGA");
    snprintf(a->family, sizeof(a->family), "Bochs DISPI 0x%x", (unsigned)id);
    uint64_t vram = (uint64_t)vbe_read(VBE_VIDEO_MEM_64K) * 64 * 1024;
    a->aperture_phys = pci->bar_address[0];
    a->aperture_size = pci->bar_length[0];
    a->vram_size = vram ? vram : a->aperture_size;
    if (a->vram_size < a->aperture_size) a->aperture_size = a->vram_size;
    a->aperture = (volatile uint8_t*)gpu_map_bar(pci, 0, a->aperture_size, true);
    a->caps = GPU_CAP_MODESET | GPU_CAP_VRAM_FAST_READ;
    if (a->aperture) {
        a->caps |= GPU_CAP_VRAM_HEAP | GPU_CAP_PAGE_FLIP;
        a->flip = bochs_flip;
        a->set_mode = bochs_set_mode;
        if (bar2) read_edid(a, bar2);
    }
    strcpy(a->notes, "virtual GPU: VRAM is host memory; 3D runs on the FGPU CPU backend");
    return true;
}

const gpu_adapter_driver_t gpu_bochs_adapter_driver = {
    .probe = bochs_probe,
    .name = "bochs",
};
