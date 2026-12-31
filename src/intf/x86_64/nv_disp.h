#pragma once
/*
 * NVIDIA Turing display engine: the formats (nv_disp_fmt.c, no hardware access, tested on the host by
 * tests/host/nv_disp_tests.c). The driver is nv_disp.c.
 *
 * From nouveau (Linux 6.8): dispnv50/{core,head,wndw,sor}*.c, nvkm/engine/disp/{r535,gv100}.c, and the
 * open-gpu-kernel-modules 535.113.01 headers it carries.
 */
#include <stdbool.h>
#include <stdint.h>
#include "x86_64/edid.h"

/* ------------------------------------------------------------ RM controls (535.113.01) */

#define NV_CLASS_DISP_COMMON   0x0073u      // NV04_DISPLAY_COMMON
#define NV_CLASS_DISP_TU       0xC570u
#define NV_CLASS_DISP_CORE_TU  0xC57Du
#define NV_CLASS_DISP_WNDW_TU  0xC57Eu

#define NV_CTRL_DISP_WRITE_INST_MEM 0x20800A49u     // on RM's own subdevice, like the next two
typedef struct { uint64_t addr, size; uint32_t space, cache; } nv_ctrl_disp_inst_t;
#define NV_ADDR_SYSMEM 1u
#define NV_ADDR_FBMEM  2u
#define NV_MEMORY_WRITECOMBINED 2u

#define NV_CTRL_DISP_PUSHBUFFER 0x20800A58u
typedef struct {
    uint32_t space;
    uint64_t addr, limit;
    uint32_t snoop, hclass, instance;
    uint8_t valid;
} nv_ctrl_disp_push_t;

#define NV_CTRL_DISP_STATIC_INFO 0x20800A01u
typedef struct {
    uint32_t hw_caps, window_mask;
    uint8_t remapper;
    uint32_t heads;
    uint8_t primary_vga;
    uint32_t i2c_port, internal_active;
} nv_ctrl_disp_static_t;

// The rest is on the NV04_DISPLAY_COMMON object. `sub` is always 0; `id` has one bit: the output.
#define NV_CTRL_DISP_NUM_HEADS 0x730102u
typedef struct { uint32_t sub, flags, heads; } nv_ctrl_disp_heads_t;
#define NV_CTRL_DISP_SUPPORTED 0x730120u
typedef struct { uint32_t sub, mask, mask_ddc; } nv_ctrl_disp_supported_t;
#define NV_CTRL_DISP_CONNECTED 0x730122u
typedef struct { uint32_t sub, flags, mask, retry_ms; } nv_ctrl_disp_connected_t;
#define NV_CTRL_DISP_ACTIVE 0x730126u
typedef struct { uint32_t sub, head, flags, id; } nv_ctrl_disp_active_t;
#define NV_CTRL_DISP_EDID 0x730245u
typedef struct { uint32_t sub, id, size, flags; uint8_t data[2048]; } nv_ctrl_disp_edid_t;
#define NV_CTRL_DISP_HDMI_ENABLE 0x730273u
typedef struct { uint8_t sub; uint32_t id; uint8_t enable; } nv_ctrl_disp_hdmi_t;
#define NV_CTRL_DISP_HDMI_CAPS 0x730293u
typedef struct { uint32_t sub, id, caps; } nv_ctrl_disp_hdmi_caps_t;
#define NV_HDMI_CAPS_SCDC (1u << 2)
#define NV_CTRL_DISP_HEAD_MASK 0x730287u
typedef struct { uint32_t sub, mask; } nv_ctrl_disp_head_mask_t;

#define NV_CTRL_DISP_OR_INFO 0x73028Bu
typedef struct {
    uint32_t sub, id, index, type, protocol, dither_type, dither_algo, location, root_port, dcb_index;
    uint64_t vbios_address;
    uint8_t lit_by_vbios, dynamic;
} nv_ctrl_disp_or_t;
#define NV_OR_TYPE_SOR 2u
#define NV_OR_TMDS_A   1u                   // SOR protocols: also what SOR_SET_CONTROL takes
#define NV_OR_TMDS_B   2u
#define NV_OR_TMDS_DUAL 5u
#define NV_OR_DP_A     8u
#define NV_OR_DP_B     9u

#define NV_CTRL_DISP_ASSIGN_SOR 0x731152u
typedef struct {
    uint32_t sub, id;
    uint8_t exclude;
    uint32_t slave, sublink;
    uint8_t two_heads;
    uint32_t list[4];
    struct { uint32_t mask, type; } tagged[4];
    uint8_t reserved;
    uint32_t flags;
} nv_ctrl_disp_sor_t;

#define NV_CTRL_DP_AUX 0x731341u
typedef struct {
    uint32_t sub, id;
    uint8_t addr_only;
    uint32_t cmd, addr;
    uint8_t data[16];
    uint32_t size;                          // bytes - 1
    uint32_t reply, retry_ms;
} nv_ctrl_dp_aux_t;
#define NV_AUX_NATIVE_WRITE 0x8u
#define NV_AUX_NATIVE_READ  0x9u
#define NV_AUX_I2C_WRITE    0x0u
#define NV_AUX_I2C_READ     0x1u
#define NV_AUX_I2C_MOT      0x4u            // the next message belongs to the same transfer

#define NV_CTRL_DP_TRAIN 0x731343u
typedef struct { uint32_t sub, id, cmd, data, err, retry_ms, eight_lane; } nv_ctrl_dp_train_t;
#define NV_CTRL_DP_MANUAL 0x731365u
typedef struct { uint32_t sub; } nv_ctrl_dp_manual_t;

#define NV_CTRL_DP_CAPS 0x731369u
typedef struct {
    uint32_t sub, sor, max_rate, versions, uhbr;
    uint8_t mst, sc, increased_watermark, pc2_off, single_mst, fec, repeater, override_bw;
    struct { uint8_t supported; uint32_t v[6]; } dsc;
} nv_ctrl_dp_caps_t;

#define NV_CTRL_DP_STREAM 0x731362u
typedef struct {
    uint32_t sub, head, sor, link;
    uint8_t override, mst;
    uint32_t multi_mode, hblank, vblank, color;
    uint8_t two_heads;
    struct { uint32_t start, end, pbn, timeslice; uint8_t act; uint32_t pipe; uint8_t audio; } mst_cfg;
    struct {
        uint8_t enhanced;
        uint32_t tu, watermark, pclk, link_clk;
        uint8_t audio;
        struct { uint32_t cnt, frac, pol; uint8_t war; uint32_t pclk, link_clk; } legacy;
    } sst;
} nv_ctrl_dp_stream_t;

typedef struct {                            // NV50VAIO_CHANNELDMA_ALLOCATION_PARAMETERS
    uint32_t instance, buffer, notify, offset;
    uint64_t control;
    uint32_t flags;
} nv_disp_chan_alloc_t;

// The sizes of the structures in NVIDIA's headers.
_Static_assert(sizeof(nv_ctrl_disp_inst_t) == 24, "nv_ctrl_disp_inst_t");
_Static_assert(sizeof(nv_ctrl_disp_push_t) == 40, "nv_ctrl_disp_push_t");
_Static_assert(sizeof(nv_ctrl_disp_static_t) == 28, "nv_ctrl_disp_static_t");
_Static_assert(sizeof(nv_ctrl_disp_heads_t) == 12, "nv_ctrl_disp_heads_t");
_Static_assert(sizeof(nv_ctrl_disp_supported_t) == 12, "nv_ctrl_disp_supported_t");
_Static_assert(sizeof(nv_ctrl_disp_connected_t) == 16, "nv_ctrl_disp_connected_t");
_Static_assert(sizeof(nv_ctrl_disp_active_t) == 16, "nv_ctrl_disp_active_t");
_Static_assert(sizeof(nv_ctrl_disp_edid_t) == 2064, "nv_ctrl_disp_edid_t");
_Static_assert(sizeof(nv_ctrl_disp_hdmi_t) == 12, "nv_ctrl_disp_hdmi_t");
_Static_assert(sizeof(nv_ctrl_disp_hdmi_caps_t) == 12, "nv_ctrl_disp_hdmi_caps_t");
_Static_assert(sizeof(nv_ctrl_disp_head_mask_t) == 8, "nv_ctrl_disp_head_mask_t");
_Static_assert(sizeof(nv_ctrl_disp_or_t) == 56, "nv_ctrl_disp_or_t");
_Static_assert(sizeof(nv_ctrl_disp_sor_t) == 80, "nv_ctrl_disp_sor_t");
_Static_assert(sizeof(nv_ctrl_dp_aux_t) == 48, "nv_ctrl_dp_aux_t");
_Static_assert(sizeof(nv_ctrl_dp_train_t) == 28, "nv_ctrl_dp_train_t");
_Static_assert(sizeof(nv_ctrl_dp_manual_t) == 4, "nv_ctrl_dp_manual_t");
_Static_assert(sizeof(nv_ctrl_dp_caps_t) == 56, "nv_ctrl_dp_caps_t");
_Static_assert(sizeof(nv_ctrl_dp_stream_t) == 116, "nv_ctrl_dp_stream_t");
_Static_assert(sizeof(nv_disp_chan_alloc_t) == 32, "nv_disp_chan_alloc_t");

/* ------------------------------------------------------------ pushbuffers */

typedef struct {
    uint32_t* words;
    uint32_t count, room;
    bool overflow;
} nv_dpush_t;

#define NV_DPUSH_JUMP 0x20000000u           // | byte offset

void nv_dpush(nv_dpush_t* p, uint32_t method, const uint32_t* data, uint32_t count);
void nv_dpush1(nv_dpush_t* p, uint32_t method, uint32_t value);

#define NV_DISP_WINDOWS 8u                  // window i belongs to head i / 2; the driver uses the even ones
#define NV_DISP_H_SYNC 0xF0000000u          // context DMA handles: the notifier page, all of VRAM
#define NV_DISP_H_VRAM 0xF0000001u

typedef struct {
    uint32_t size, sync_end, blank_end, blank_start;    // NVC57D_HEAD_SET_RASTER_*
    uint32_t view;                                      // width | height << 16
    uint32_t pixel_hz;
    uint32_t polarity;                                  // for the output resource
} nv_disp_raster_t;

// False: timings that make no sense.
bool nv_disp_raster(const edid_mode_t* m, nv_disp_raster_t* out);

void nv_disp_core_init(nv_dpush_t* p);
void nv_disp_core_owners(nv_dpush_t* p);
void nv_disp_core_head_on(nv_dpush_t* p, uint32_t head, uint32_t sor, uint32_t protocol, uint32_t id,
                          const nv_disp_raster_t* r);
void nv_disp_core_lut(nv_dpush_t* p, uint32_t head, uint64_t lut);
void nv_disp_core_head_off(nv_dpush_t* p, uint32_t head, uint32_t sor);
void nv_disp_core_update(nv_dpush_t* p, uint32_t window_mask);
void nv_disp_window_on(nv_dpush_t* p, uint32_t width, uint32_t height, uint32_t pitch, uint64_t offset,
                       uint64_t lut);
void nv_disp_window_off(nv_dpush_t* p);
void nv_disp_window_update(nv_dpush_t* p, uint32_t window);

/* ------------------------------------------------------------ display instance memory */

#define NV_DISP_INST_SIZE  0x10000u
#define NV_DISP_RAMHT_SIZE 0x1000u          // at its start

// Makes `handle` stand for the context DMA at byte `at` of the instance memory, on one channel.
bool nv_disp_ramht_insert(uint32_t* ramht, uint32_t chid, uint32_t client, uint32_t handle, uint32_t at);
void nv_disp_ctxdma(uint32_t out[6], uint64_t start, uint64_t limit);

#define NV_DISP_LUT_WORDS ((0x20u + 1025u * 8u) / 4u)
void nv_disp_lut(uint32_t* out, bool input);

/* ------------------------------------------------------------ links */

typedef struct { uint32_t bw, lanes; } nv_dp_link_t;    // bw in 270 Mbit/s per lane

typedef struct { uint32_t watermark, hblank, vblank; } nv_dp_stream_t;
// How a mode travels over a link; false when it does not fit.
bool nv_dp_stream(const nv_dp_link_t* l, const edid_mode_t* m, bool enhanced, bool increased,
                  nv_dp_stream_t* out);
// The links to try for a mode, best first. Returns how many.
uint32_t nv_dp_links(const nv_dp_link_t* max, const edid_mode_t* m, nv_dp_link_t out[12]);

// AVI InfoFrame registers: header, subpack 0 low/high, subpack 1 low/high.
void nv_hdmi_avi(const edid_mode_t* m, uint32_t out[5]);

typedef struct {
    uint32_t protocol;                      // NV_OR_*
    nv_dp_link_t dp;                        // the most it can do, 0 lanes: not DisplayPort
    bool increased_watermark, enhanced;
} nv_disp_link_t;

static inline bool nv_disp_is_dp(const nv_disp_link_t* l) {
    return l->protocol == NV_OR_DP_A || l->protocol == NV_OR_DP_B;
}

#define NV_HDMI_MAX_KHZ 340000u             // above it the screen wants scrambling, set up over I2C: not done yet
#define NV_DVI_MAX_KHZ  165000u             // per link

bool nv_disp_mode_ok(const nv_disp_link_t* l, const edid_t* e, const edid_mode_t* m);
