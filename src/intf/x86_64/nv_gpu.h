#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "x86_64/gpucore.h"
#include "x86_64/nv_hw.h"

/*
 * Kernel side of NVIDIA hardware rendering: register access, falcons,
 * firmware files and the bring-up status ('gpu nvidia').
 */

static inline uint32_t nv_rd32(gpu_adapter_t* a, uint32_t reg) {
    if (!a->mmio || (uint64_t)reg + 4 > a->mmio_size) return 0xFFFFFFFFu;
    return a->mmio[reg / 4];
}

static inline void nv_wr32(gpu_adapter_t* a, uint32_t reg, uint32_t value) {
    if (!a->mmio || (uint64_t)reg + 4 > a->mmio_size) return;
    a->mmio[reg / 4] = value;
}

static inline uint16_t nv_chipset(gpu_adapter_t* a) {
    uint32_t boot0 = nv_rd32(a, NV_PMC_BOOT_0);
    return nv_pri_error(boot0) ? 0 : (uint16_t)((boot0 >> 20) & 0x1FF);
}

typedef struct {
    const char* name;
    uint32_t base;
} nv_falcon_t;

typedef struct {
    bool present;               // its registers answer
    uint32_t hwcfg, cpuctl, mailbox0, mailbox1;
    uint32_t imem_bytes, dmem_bytes;
    bool halted, stopped;
} nv_falcon_state_t;

// Reads a falcon's state. Read-only, safe on any card.
bool nv_falcon_read_state(gpu_adapter_t* a, const nv_falcon_t* f, nv_falcon_state_t* out);

/* Loading and starting falcon code (for GSP boot, step 2). Not called yet.
 * Data is padded to 256-byte IMEM blocks / 4-byte DMEM words. */
void nv_falcon_imem_write(gpu_adapter_t* a, const nv_falcon_t* f, uint32_t dst,
                          const void* src, uint32_t bytes, uint32_t tag, bool secure);
void nv_falcon_dmem_write(gpu_adapter_t* a, const nv_falcon_t* f, uint32_t dst,
                          const void* src, uint32_t bytes);
void nv_falcon_dmem_read(gpu_adapter_t* a, const nv_falcon_t* f, uint32_t src,
                         void* dst, uint32_t bytes);
void nv_falcon_start(gpu_adapter_t* a, const nv_falcon_t* f, uint32_t boot_vector);
// Polls until the falcon halts; false on timeout.
bool nv_falcon_wait_halted(gpu_adapter_t* a, const nv_falcon_t* f, uint32_t timeout_ms);

// The falcons the report shows for a chipset (NULL-name terminated).
const nv_falcon_t* nv_falcons(uint16_t chipset);

// Reads the VBIOS through BAR0's PROM window (ctx = the adapter). The
// caller turns ROM shadowing off around it (NV_PCI_ROM_SHADOW bit 0).
bool nv_prom_read(void* ctx, uint64_t offset, void* buf, uint32_t len);

// Step 2b, first part: runs the VBIOS's FWSEC on the GSP falcon with the
// FRTS command, which sets up the protected WPR2 region GSP-RM boots in.
// Writes to the card; 'gpu nvidia boot'. Prints what it does.
bool nv_gsp_fwsec_frts(gpu_adapter_t* a, void (*print)(const char* text));

// WPR2 bounds as set by FWSEC-FRTS; false while there is none.
bool nv_gsp_wpr2(gpu_adapter_t* a, uint64_t* lo, uint64_t* hi);

// Step 2b, second part, and step 3a (nv_gsp_rm.c): after FWSEC-FRTS,
// runs booter_load on SEC2, which starts GSP-RM on the GSP core, waits
// for GSP_INIT_DONE and makes a first RPC. Writes to the card; prints
// what it does and saves it to 0:/gsp_boot.log.
bool nv_gsp_rm_boot(gpu_adapter_t* a, void (*print)(const char* text));
bool nv_gsp_rm_running(gpu_adapter_t* a);
void nv_gsp_rm_set_print(void (*print)(const char* text));
// RM's internal client and subdevice (from GET_GSP_STATIC_INFO), for
// internal controls. False if not known.
bool nv_gsp_rm_internal_handles(gpu_adapter_t* a, uint32_t* client, uint32_t* subdevice);
// GSP-RM puts BAR1 into virtual mode with its own page tables; this puts
// it back into physical mode (BAR1 offset = VRAM address), which the
// screen and the VRAM heap rely on. True if it had to.
bool nv_bar1_keep_physical(gpu_adapter_t* a);

// Sends an RPC to the running GSP-RM and waits for the reply of the same
// function, handling events meanwhile. Returns the reply's nv_rpc_hdr_t
// (payload after it), valid until the next RPC; NULL on timeout.
void* nv_gsp_rpc(gpu_adapter_t* a, uint32_t function, const void* payload, uint32_t len,
                 uint32_t timeout_ms);
// Handles messages GSP-RM has queued (events, error reports).
void nv_gsp_rm_poll(gpu_adapter_t* a);
// While on, nv_gsp_rm_poll does nothing: the replies belong to whoever holds the queue.
void nv_gsp_rm_hold(bool on);
// Did GSP-RM report an error on this channel (in an event handled so far)? It runs nothing any more.
bool nv_gsp_rm_channel_error(gpu_adapter_t* a, uint32_t chid);

// Step 3b (nv_rm_chan.c): RM client/device/VA space, GPU page tables,
// a channel on a copy engine, then (step 4a) the 3D engine's context and
// channel. Prints what it does. Needs GSP-RM running. True when at least
// the copy engine works.
bool nv_rm_chan_init(gpu_adapter_t* a, void (*print)(const char* text));
bool nv_rm_chan_ready(gpu_adapter_t* a);
// Fills a pitch-linear rectangle of 32-bit elements in VRAM (offset into
// the adapter's aperture) with `value`, through the copy engine; waits
// until it is done. False if the channel is not up or the GPU did not
// finish.
bool nv_rm_ce_fill(gpu_adapter_t* a, uint64_t vram_offset, uint32_t width, uint32_t height,
                   uint32_t pitch_bytes, uint32_t value);
// Step 4a: the 3D engine (TURING_A) has a channel and a context.
bool nv_rm_3d_ready(gpu_adapter_t* a);
// Clears a pitch-linear XRGB8888 rectangle in VRAM with the 3D engine
// (alpha written as 0xFF); offset and pitch 128-byte aligned. Waits.
bool nv_rm_3d_clear(gpu_adapter_t* a, uint64_t vram_offset, uint32_t width, uint32_t height,
                    uint32_t pitch_bytes, uint32_t xrgb);
// 3D jobs (nv_3d.c): begin takes the GPU and returns the 3D channel's
// empty pushbuffer (NULL: not up, or busy); submit runs it and waits,
// cancel gives the GPU back unused. A job that does not finish switches
// the 3D path off.
nv_push_t* nv_rm_3d_begin(gpu_adapter_t* a);
bool nv_rm_3d_submit(void);
void nv_rm_3d_cancel(void);
void nv_rm_3d_disable(void);
// Asynchronous 3D batches: submit_async queues n words (at most nv_rm_3d_async_capacity()) and returns at
// once with the batch's fence (0: not queued; use the synchronous path). wait blocks until the batch is
// done (false: it did not finish and the 3D path is off); done only looks.
uint32_t nv_rm_3d_async_capacity(void);
uint32_t nv_rm_3d_submit_async(gpu_adapter_t* a, const uint32_t* words, uint32_t n);
bool nv_rm_3d_wait(uint32_t fence);
// Thread `pid` was killed: if it held the job lock (a job it was waiting for), releases it. The next job
// waits for the abandoned one first. Waits for nothing itself.
void nv_rm_job_abandon(uint64_t pid);
bool nv_rm_3d_done(uint32_t fence);
// Engine use since boot, for the Task Manager: nanoseconds busy and jobs, by engine.
enum { NV_RM_ENGINE_3D = 0, NV_RM_ENGINE_COPY = 1, NV_RM_ENGINE_DECODE = 2, NV_RM_ENGINE_ENCODE = 3, NV_RM_ENGINES = 4 };
void nv_rm_engine_stats(uint64_t busy_ns[NV_RM_ENGINES], uint64_t jobs[NV_RM_ENGINES]);
// Step 5a: the video decoder (NVDEC) has a channel. Jobs as for 3D.
bool nv_rm_dec_ready(gpu_adapter_t* a);
nv_push_t* nv_rm_dec_begin(gpu_adapter_t* a);
bool nv_rm_dec_submit(void);
void nv_rm_dec_disable(void);
// GPU virtual address of a VRAM offset, and how much VRAM is mapped.
// Words a 3D job's pushbuffer takes (nv_rm_3d_begin).
uint32_t nv_rm_3d_push_capacity(void);
// A block-linear surface (one-GOB blocks) in VRAM to / from system memory through the staging pages.
bool nv_rm_ce_bl_to_cpu(gpu_adapter_t* a, uint64_t bl_off, uint32_t bl_width_bytes, uint32_t bl_height,
                        uint32_t row_bytes, uint32_t rows, void* dst, uint32_t dst_pitch);
bool nv_rm_ce_cpu_to_bl(gpu_adapter_t* a, uint64_t bl_off, uint32_t bl_width_bytes, uint32_t bl_height,
                        uint32_t row_bytes, uint32_t rows, const void* src, uint32_t src_pitch);
uint64_t nv_rm_vram_va(uint64_t vram_offset);
uint64_t nv_rm_vram_mapped(gpu_adapter_t* a);
// Reads rows of VRAM into system memory through the copy engine and its
// staging memory (BAR1 reads are uncached and very slow).
bool nv_rm_ce_read(gpu_adapter_t* a, uint64_t vram_offset, uint32_t row_bytes, uint32_t rows,
                   uint32_t src_pitch, void* dst, uint32_t dst_pitch);
// Copies a row_bytes x rows rectangle between a pitch-linear surface and
// a block-linear one (blocks of one GOB, laid out as bl_width_bytes x
// bl_height) in VRAM with the copy engine; the side with pitch 0 is the
// block-linear one. Waits. The 3D backend's color shadows use it.
bool nv_rm_ce_copy_surface(gpu_adapter_t* a, uint64_t src_off, uint32_t src_pitch, uint64_t dst_off,
                           uint32_t dst_pitch, uint32_t bl_width_bytes, uint32_t bl_height, uint32_t row_bytes,
                           uint32_t rows);
// GSP-RM for the display driver (nv_disp.c). take: no other job or call runs until give; false when that does
// not come free in time. The others need it taken. new: parent 0 = the device; returns RM's error, 0 = fine.
// ask: a control on an object; the reply's parameters, valid until the next call, or NULL.
bool nv_rm_take(gpu_adapter_t* a, uint32_t ms);
void nv_rm_give(void);
uint32_t nv_rm_new(uint32_t parent, uint32_t handle, uint32_t cls, const void* params, uint32_t size,
                   const char* what);
void* nv_rm_ask(uint32_t object, uint32_t cmd, const void* params, uint32_t size, const char* what);
void* nv_rm_ask_status(uint32_t object, uint32_t cmd, const void* params, uint32_t size, const char* what,
                       uint32_t* error);     // the reply also with an RM error
void* nv_rm_ask_internal(uint32_t cmd, const void* params, uint32_t size, const char* what);
uint32_t nv_rm_client(void);
// Prints a line where the bring-up messages go.
void nv_rm_say(const char* text);
// Step 3c: draws a test pattern on the screen with the copy engine
// (and with the 3D engine when it is up).
bool nv_rm_screen_test(gpu_adapter_t* a, void (*print)(const char* text));
// After the command that set things up returns: later messages (channel
// errors, page faults) go to the serial/network log only.
void nv_rm_chan_quiet(void);
// Lines the driver logged after boot (the last 24), oldest first.
uint32_t nv_rm_log_count(void);
const char* nv_rm_log_line(uint32_t i);
bool nv_gsp_rm_rpc_ok(gpu_adapter_t* a);

// The display driver (nv_disp.c), after nv_rm_chan_init. Looks at the outputs and offers their modes
// (GPU_CAP_MODESET); what is on the screen stays the firmware's until the first gpu_core_set_mode.
bool nv_disp_start(gpu_adapter_t* a, void (*print)(const char* text));
bool nv_disp_ready(gpu_adapter_t* a);

// Prints the bring-up status of an NVIDIA adapter, line by line.
void nv_bringup_report(gpu_adapter_t* a, void (*print)(const char* text));
