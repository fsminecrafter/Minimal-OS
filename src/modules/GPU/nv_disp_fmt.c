#include "x86_64/nv_disp.h"
#include "string.h"

/* ------------------------------------------------------------ pushbuffers */

void nv_dpush(nv_dpush_t* p, uint32_t method, const uint32_t* data, uint32_t count) {
    if (p->count + count + 1u > p->room) { p->overflow = true; return; }
    p->words[p->count++] = count << 18 | (method & 0x3FFCu);
    for (uint32_t i = 0; i < count; i++) p->words[p->count++] = data[i];
}

void nv_dpush1(nv_dpush_t* p, uint32_t method, uint32_t value) { nv_dpush(p, method, &value, 1); }

#define PUSH(p, method, ...) \
    nv_dpush(p, method, (const uint32_t[]){ __VA_ARGS__ }, sizeof((const uint32_t[]){ __VA_ARGS__ }) / 4u)

// Core channel (NVC57D)
#define CORE_UPDATE            0x0200u
#define CORE_CTX_NOTIFIER      0x0208u
#define CORE_NOTIFIER_CONTROL  0x020Cu
#define CORE_INTERLOCK         0x0218u          // cursors, then windows
#define CORE_SOR_CONTROL(s)    (0x0300u + (s) * 0x20u)
#define CORE_WINDOW(w)         (0x1000u + (w) * 0x80u)
#define CORE_HEAD(h)           (0x2000u + (h) * 0x400u)
#define HEAD_PROCAMP           0x00u
#define HEAD_OUTPUT            0x04u
#define HEAD_INTERLACE         0x08u
#define HEAD_PIXEL_CLOCK       0x0Cu
#define HEAD_DITHER            0x18u
#define HEAD_DISPLAY_ID        0x20u
#define HEAD_PIXEL_CLOCK_MAX   0x28u
#define HEAD_USAGE             0x30u
#define HEAD_VIEW_IN           0x4Cu
#define HEAD_VIEW_OUT          0x58u
#define HEAD_RASTER            0x64u            // size, sync end, blank end, blank start
#define HEAD_BLANK2            0x74u
#define HEAD_LUT_CONTROL       0x280u           // control, scale, context DMA, offset
#define HEAD_LUT_CTX           0x288u

#define NOTIFY_ENABLE          0x1000u

// Window channel (NVC57E)
#define WIN_UPDATE             0x200u
#define WIN_SIZE               0x224u           // size, storage, params, pitch
#define WIN_CTX_ISO            0x240u
#define WIN_OFFSET             0x260u
#define WIN_POINT_IN           0x290u
#define WIN_SIZE_IN            0x298u
#define WIN_SIZE_OUT           0x2A4u
#define WIN_COMPOSITION        0x2ECu           // control, alpha, factors, keys
#define WIN_PRESENT            0x308u
#define WIN_INTERLOCK          0x370u           // core and cursors, then windows
#define WIN_CSC                0x400u
#define WIN_LUT_CONTROL        0x440u           // control, context DMA, offset
#define WIN_LUT_CTX            0x444u

#define LUT_SIZE_FIELD  ((4u + 1024u + 1u) << 8)
#define LUT_DIRECT10    (2u << 2)
#define LUT_INTERPOLATE 1u

bool nv_disp_raster(const edid_mode_t* m, nv_disp_raster_t* r) {
    if (!m->width || !m->height || m->hsync_start < m->width || m->hsync_end <= m->hsync_start ||
        m->htotal < m->hsync_end || m->htotal <= m->hsync_start + 1u || m->vsync_start < m->height ||
        m->vsync_end <= m->vsync_start || m->vtotal < m->vsync_end || m->vtotal <= m->vsync_start + 1u ||
        m->htotal > 0x7FFFu || m->vtotal > 0x7FFFu || !m->pixel_khz || m->pixel_khz > 2000000u) return false;
    const uint32_t hsync = m->hsync_end - m->hsync_start - 1u, vsync = m->vsync_end - m->vsync_start - 1u;
    const uint32_t hblank = m->htotal - m->hsync_start - 1u, vblank = m->vtotal - m->vsync_start - 1u;
    r->size = m->vtotal << 16 | m->htotal;
    r->sync_end = vsync << 16 | hsync;
    r->blank_end = vblank << 16 | hblank;
    r->blank_start = (vblank + m->height) << 16 | (hblank + m->width);
    r->view = m->height << 16 | m->width;
    r->pixel_hz = m->pixel_khz * 1000u;
    r->polarity = ((m->flags & EDID_HPOS) ? 0 : 1u << 2) | ((m->flags & EDID_VPOS) ? 0 : 1u << 3);
    return true;
}

void nv_disp_core_init(nv_dpush_t* p) {
    nv_dpush1(p, CORE_CTX_NOTIFIER, NV_DISP_H_SYNC);
    for (uint32_t w = 0; w < NV_DISP_WINDOWS; w++) {
        PUSH(p, CORE_WINDOW(w) + 0x04u, 0xFu, 0u);          // RGB of 1, 2, 4 and 8 bytes; nothing rotated
        nv_dpush1(p, CORE_WINDOW(w) + 0x10u, 0x00117FFFu);  // any width, input LUT, no scaling up
    }
}

void nv_disp_core_owners(nv_dpush_t* p) {
    for (uint32_t w = 0; w < NV_DISP_WINDOWS; w++) nv_dpush1(p, CORE_WINDOW(w), w >> 1);
}

void nv_disp_core_head_on(nv_dpush_t* p, uint32_t head, uint32_t sor, uint32_t protocol, uint32_t id,
                          const nv_disp_raster_t* r) {
    const uint32_t h = CORE_HEAD(head);
    nv_dpush1(p, h + HEAD_DISPLAY_ID, id);
    nv_dpush1(p, CORE_SOR_CONTROL(sor), protocol << 8 | 1u << head);
    nv_dpush1(p, h + HEAD_VIEW_IN, r->view);
    nv_dpush1(p, h + HEAD_VIEW_OUT, r->view);
    PUSH(p, h + HEAD_RASTER, r->size, r->sync_end, r->blank_end, r->blank_start);
    nv_dpush1(p, h + HEAD_BLANK2, 1u);
    nv_dpush1(p, h + HEAD_INTERLACE, 0u);
    nv_dpush1(p, h + HEAD_PIXEL_CLOCK, r->pixel_hz);
    nv_dpush1(p, h + HEAD_PIXEL_CLOCK_MAX, r->pixel_hz);
    nv_dpush1(p, h + HEAD_USAGE, 0x1114u);
    nv_dpush1(p, h + HEAD_DITHER, 0u);
    nv_dpush1(p, h + HEAD_PROCAMP, 0u);                     // RGB, full range
    nv_dpush1(p, h + HEAD_OUTPUT, 0xFC000000u | 4u << 4 | r->polarity);     // 24 bits a pixel
}

void nv_disp_core_lut(nv_dpush_t* p, uint32_t head, uint64_t lut) {
    PUSH(p, CORE_HEAD(head) + HEAD_LUT_CONTROL, LUT_SIZE_FIELD | LUT_DIRECT10 | LUT_INTERPOLATE, 0xFFFFFFFFu,
         NV_DISP_H_VRAM, (uint32_t)(lut >> 8));
}

void nv_disp_core_head_off(nv_dpush_t* p, uint32_t head, uint32_t sor) {
    nv_dpush1(p, CORE_HEAD(head) + HEAD_LUT_CTX, 0u);
    nv_dpush1(p, CORE_HEAD(head) + HEAD_DISPLAY_ID, 0u);
    nv_dpush1(p, CORE_SOR_CONTROL(sor), 0u);
}

void nv_disp_core_update(nv_dpush_t* p, uint32_t window_mask) {
    nv_dpush1(p, CORE_NOTIFIER_CONTROL, NOTIFY_ENABLE);
    PUSH(p, CORE_INTERLOCK, 0u, window_mask);
    nv_dpush1(p, CORE_UPDATE, 1u);
    nv_dpush1(p, CORE_NOTIFIER_CONTROL, 0u);
}

void nv_disp_window_on(nv_dpush_t* p, uint32_t width, uint32_t height, uint32_t pitch, uint64_t offset,
                       uint64_t lut) {
    const uint32_t size = height << 16 | width;
    nv_dpush1(p, WIN_PRESENT, 1u);                          // at the next vertical blank
    PUSH(p, WIN_SIZE, size, 0x10u, 0xCFu, pitch >> 6);      // pitch layout, A8R8G8B8
    nv_dpush1(p, WIN_CTX_ISO, NV_DISP_H_VRAM);
    nv_dpush1(p, WIN_OFFSET, (uint32_t)(offset >> 8));
    nv_dpush1(p, WIN_POINT_IN, 0u);
    nv_dpush1(p, WIN_SIZE_IN, size);
    nv_dpush1(p, WIN_SIZE_OUT, size);
    PUSH(p, WIN_CSC, 0x10000u, 0u, 0u, 0u, 0u, 0x10000u, 0u, 0u, 0u, 0u, 0x10000u, 0u);
    PUSH(p, WIN_LUT_CONTROL, LUT_SIZE_FIELD | LUT_DIRECT10, NV_DISP_H_VRAM, (uint32_t)(lut >> 8));
    PUSH(p, WIN_COMPOSITION, 0xFF0u, 0xFFu, 0x4422u, 0xFFFF0000u, 0xFFFF0000u, 0xFFFF0000u, 0xFFFF0000u);
}

void nv_disp_window_off(nv_dpush_t* p) {
    nv_dpush1(p, WIN_PRESENT, 0u);
    nv_dpush1(p, WIN_CTX_ISO, 0u);
    nv_dpush1(p, WIN_LUT_CTX, 0u);
}

void nv_disp_window_update(nv_dpush_t* p, uint32_t window) {
    PUSH(p, WIN_INTERLOCK, 1u, 1u << window);               // together with the core channel
    nv_dpush1(p, WIN_UPDATE, 1u);
}

/* ------------------------------------------------------------ display instance memory */

bool nv_disp_ramht_insert(uint32_t* ramht, uint32_t chid, uint32_t client, uint32_t handle, uint32_t at) {
    const uint32_t bits = 9u, entries = 1u << bits;
    uint32_t hash = 0;
    for (uint32_t h = handle; h; h >>= bits) hash ^= h & (entries - 1u);
    hash ^= chid << (bits - 4u);
    hash &= entries - 1u;
    for (uint32_t i = 0; i < entries; i++) {
        uint32_t* e = &ramht[((hash + i) & (entries - 1u)) * 2u];
        if (e[0] || e[1]) continue;
        e[0] = handle;
        e[1] = at << 9 | chid << 25 | (client & 0x3FFFu);
        return true;
    }
    return false;
}

void nv_disp_ctxdma(uint32_t out[6], uint64_t start, uint64_t limit) {
    out[0] = 0x1u | 0x4u | 0x40u;                           // VRAM, read and write, small pages
    out[1] = (uint32_t)(start >> 8);
    out[2] = (uint32_t)(start >> 40);
    out[3] = (uint32_t)(limit >> 8);
    out[4] = (uint32_t)(limit >> 40);
    out[5] = 0;
}

static uint16_t half_float(uint16_t fixed) {                // fraction / 65536 as a 16-bit float
    int exponent = 0, mantissa = 0;
    if (fixed) {
        while (--exponent && !(fixed & 0x8000u)) fixed = (uint16_t)(fixed << 1);
        mantissa = ((uint16_t)(fixed << 1) & 0xFFC0u) >> 6;
        exponent += 15;
    }
    return (uint16_t)(exponent << 10 | mantissa);
}

void nv_disp_lut(uint32_t* out, bool input) {
    memset(out, 0, NV_DISP_LUT_WORDS * 4u);
    for (uint32_t i = 0; i <= 1024u; i++) {
        const uint32_t k = i < 1024u ? i : 1023u;           // one more to interpolate with
        const uint16_t fixed = (uint16_t)(k << 6);
        const uint32_t v = input ? half_float(fixed) : fixed;
        out[8u + i * 2u] = v | v << 16;
        out[9u + i * 2u] = v;
    }
}

/* ------------------------------------------------------------ links */

// nv50_sor_dp_watermark_sst (which has it from NVIDIA's displayport.h), 8 bits a colour, no DSC.
bool nv_dp_stream(const nv_dp_link_t* l, const edid_mode_t* m, bool enhanced, bool increased,
                  nv_dp_stream_t* out) {
    const uint64_t rate = (uint64_t)l->bw * 27000000ull, pixel = (uint64_t)m->pixel_khz * 1000ull;
    const uint64_t precision = 100000u;
    const uint32_t depth = 24u, lanes = l->lanes, tu = 64u;
    if (!rate || !lanes || !pixel || m->htotal <= m->width || m->width <= 60u) return false;
    if (pixel * depth >= 8u * rate * lanes) return false;

    const uint64_t ratio = pixel * depth * precision / (8u * rate * lanes);
    const uint64_t fill = ratio * tu * (precision - ratio) / precision;
    uint32_t mark = (increased ? 8u : 2u) +
                    (uint32_t)((2u * (depth * precision / (8u * lanes)) + fill) / precision);
    const uint32_t per_line = m->width * depth / (8u * lanes);
    if (mark > 39u || mark > per_line) return false;
    const uint32_t least = increased ? 22u : 20u;
    if (mark < least) mark = least;

    uint32_t blanking = 24u * lanes * (enhanced ? 2u : 1u) + 96u;
    if (m->width % lanes) blanking += (lanes - m->width % lanes) * depth;
    const uint64_t clocks = blanking * precision / (8u * lanes);
    const uint32_t min_blank = (uint32_t)(clocks * pixel / rate / precision) + 12u;
    const uint32_t blank = m->htotal - m->width;
    if (min_blank > blank) return false;

    int64_t h = (int64_t)((blank - min_blank) * rate / pixel) - 4 - (lanes == 1u ? 9 : lanes == 2u ? 6 : 3);
    int64_t v = (int64_t)((m->width - 40u) * rate / pixel) - 1 - (lanes == 1u ? 39 : lanes == 2u ? 21 : 12);
    out->watermark = mark;
    out->hblank = h > 0 ? (uint32_t)h : 0;
    out->vblank = v > 0 ? (uint32_t)v : 0;
    return true;
}

uint32_t nv_dp_links(const nv_dp_link_t* max, const edid_mode_t* m, nv_dp_link_t out[12]) {
    static const uint32_t rates[] = { 0x1E, 0x14, 0x0A, 0x06 };
    uint32_t n = 0;
    nv_dp_stream_t s;
    for (uint32_t lanes = max->lanes; lanes; lanes >>= 1)
        for (uint32_t r = 0; r < 4u; r++) {
            const nv_dp_link_t l = { rates[r], lanes };
            if (l.bw <= max->bw && n < 12u && nv_dp_stream(&l, m, true, true, &s)) out[n++] = l;
        }
    return n;
}

void nv_hdmi_avi(const edid_mode_t* m, uint32_t out[5]) {
    uint8_t f[17] = { 0x82, 2, 13 };                        // type, version, length; then the checksum
    const uint32_t aspect = m->width * 9u == m->height * 16u ? 2u : m->width * 3u == m->height * 4u ? 1u : 0u;
    f[4] = 0x12;                                            // RGB, the whole picture is active and shown
    f[5] = (uint8_t)(aspect << 4 | 8u);
    f[7] = (m->flags & EDID_MODE_CTA) ? (uint8_t)m->vic : 0;
    uint8_t sum = 0;
    for (uint32_t i = 0; i < 17u; i++) sum = (uint8_t)(sum + f[i]);
    f[3] = (uint8_t)(0u - sum);
    out[0] = f[0] | (uint32_t)f[1] << 8 | (uint32_t)f[2] << 16;
    out[1] = f[3] | (uint32_t)f[4] << 8 | (uint32_t)f[5] << 16 | (uint32_t)f[6] << 24;
    out[2] = f[7] | (uint32_t)f[8] << 8 | (uint32_t)f[9] << 16;
    out[3] = f[10] | (uint32_t)f[11] << 8 | (uint32_t)f[12] << 16 | (uint32_t)f[13] << 24;
    out[4] = f[14] | (uint32_t)f[15] << 8 | (uint32_t)f[16] << 16;
}

bool nv_disp_mode_ok(const nv_disp_link_t* l, const edid_t* e, const edid_mode_t* m) {
    nv_disp_raster_t r;
    if (!nv_disp_raster(m, &r)) return false;
    if (nv_disp_is_dp(l)) {
        nv_dp_stream_t s;
        return m->pixel_khz >= 25000u && nv_dp_stream(&l->dp, m, l->enhanced, l->increased_watermark, &s);
    }
    if (e->hdmi) return m->pixel_khz <= NV_HDMI_MAX_KHZ && (!e->max_tmds_khz || m->pixel_khz <= e->max_tmds_khz);
    return m->pixel_khz <= (l->protocol == NV_OR_TMDS_DUAL ? 2u : 1u) * NV_DVI_MAX_KHZ;
}
