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
 * page flipping works on this device. A PC can have several of them, each
 * with a screen of its own; only the first can answer at the I/O ports.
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

#define BAR2_REGS 0x500
#define BAR2_EDID 256            // the screen's EDID, before the registers

// The registers of an adapter (driver_data); NULL: the I/O ports.
typedef volatile uint16_t* vbe_t;
static vbe_t vbe_of(gpu_adapter_t* a) { return (vbe_t)a->driver_data; }

static uint16_t vbe_read(vbe_t regs, uint16_t index) {
    if (regs) return regs[index];
    port_outw(VBE_INDEX, index);
    return port_inw(VBE_DATA);
}

static void vbe_write(vbe_t regs, uint16_t index, uint16_t value) {
    if (regs) { regs[index] = value; return; }
    port_outw(VBE_INDEX, index);
    port_outw(VBE_DATA, value);
}

static bool bochs_flip(gpu_adapter_t* a, uint64_t offset) {
    const vbe_t r = vbe_of(a);
    uint16_t xres = vbe_read(r, VBE_XRES);
    uint16_t bpp = vbe_read(r, VBE_BPP);
    if (!xres || bpp != 32) return false;
    uint64_t pitch = (uint64_t)xres * 4;
    if (offset % pitch) return false;
    uint64_t lines = a->aperture_size / pitch;
    if (lines > 0xFFFF) lines = 0xFFFF;
    if (offset / pitch + vbe_read(r, VBE_YRES) > lines) return false;
    vbe_write(r, VBE_VIRT_WIDTH, xres);
    vbe_write(r, VBE_VIRT_HEIGHT, (uint16_t)lines);
    vbe_write(r, VBE_X_OFFSET, 0);
    vbe_write(r, VBE_Y_OFFSET, (uint16_t)(offset / pitch));
    return true;
}

static bool bochs_set_mode(gpu_adapter_t* a, uint32_t head, const edid_mode_t* mode, uint64_t* offset,
                           uint32_t* pitch) {
    const vbe_t r = vbe_of(a);
    (void)head;
    vbe_write(r, VBE_ENABLE, 0);
    vbe_write(r, VBE_XRES, (uint16_t)mode->width);
    vbe_write(r, VBE_YRES, (uint16_t)mode->height);
    vbe_write(r, VBE_BPP, 32);
    vbe_write(r, VBE_ENABLE, VBE_ENABLED | VBE_LFB);
    vbe_write(r, VBE_VIRT_WIDTH, (uint16_t)mode->width);
    vbe_write(r, VBE_X_OFFSET, 0);
    vbe_write(r, VBE_Y_OFFSET, 0);
    *offset = 0;
    *pitch = mode->width * 4u;
    return vbe_read(r, VBE_XRES) == mode->width && vbe_read(r, VBE_YRES) == mode->height;
}

static void bochs_head_off(gpu_adapter_t* a, uint32_t head) {
    (void)head;
    vbe_write(vbe_of(a), VBE_ENABLE, 0);
}

static bool bochs_probe(gpu_adapter_t* a, pci_device_t* pci) {
    if (pci->vendor_id != 0x1234 || pci->device_id != 0x1111) return false;
    volatile uint8_t* bar2 = pci->bar_length[2] >= 0x600 ? (volatile uint8_t*)gpu_map_bar(pci, 2, 0x1000, false) : NULL;
    vbe_t regs = bar2 ? (vbe_t)(bar2 + BAR2_REGS) : NULL;
    uint16_t id = vbe_read(regs, VBE_ID);
    if (regs && (id < 0xB0C0 || id > 0xB0CF)) {
        regs = NULL;
        bar2 = NULL;
        id = vbe_read(regs, VBE_ID);
    }
    if (id < 0xB0C0 || id > 0xB0CF) return false;

    static bool ports_used;
    if (!regs) {                                        // there is one device behind the ports
        if (ports_used) return false;
        ports_used = true;
    }
    a->driver_data = (void*)regs;
    a->vendor = GPU_VENDOR_QEMU;
    strcpy(a->name, "QEMU/Bochs standard VGA");
    snprintf(a->family, sizeof(a->family), "Bochs DISPI 0x%x", (unsigned)id);
    uint64_t vram = (uint64_t)vbe_read(regs, VBE_VIDEO_MEM_64K) * 64 * 1024;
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
        a->head_off = bochs_head_off;
        a->head_count = 1;
        a->heads[0].connected = true;
        if (bar2) {
            uint8_t edid[BAR2_EDID];
            for (uint32_t i = 0; i < BAR2_EDID; i++) edid[i] = bar2[i];
            edid_parse(edid, sizeof(edid), &a->heads[0].edid);
        }
    }
    strcpy(a->notes, "virtual GPU: VRAM is host memory; 3D runs on the FGPU CPU backend");
    return true;
}

const gpu_adapter_driver_t gpu_bochs_adapter_driver = {
    .probe = bochs_probe,
    .name = "bochs",
};
