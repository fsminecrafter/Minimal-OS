// The formats of the NVIDIA display driver (nv_disp_fmt.c). The expected words were made with nouveau's own
// macros and class headers (Linux 6.8). Build and run: make test-host
#include <stdio.h>
#include <string.h>
#include "x86_64/nv_disp.h"

static int failures;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); failures++; } } while (0)

// CTA-861 mode 16: 1920x1080 at 60 Hz.
static const edid_mode_t k_1080p = { 1920, 1080, 60000, 148500, 2008, 2052, 2200, 1084, 1089, 1125,
                                     EDID_HPOS | EDID_VPOS | EDID_MODE_CTA, 16 };
static const edid_mode_t k_1440p165 = { 2560, 1440, 164999, 645000, 2568, 2600, 2640, 1443, 1448, 1481,
                                        EDID_HPOS, 0 };
static const edid_mode_t k_4k60 = { 3840, 2160, 60000, 594000, 4016, 4104, 4400, 2168, 2178, 2250,
                                    EDID_HPOS | EDID_VPOS | EDID_MODE_CTA, 97 };

// The value a method gets in a push, or 0xDEADBEEF.
static uint32_t value(const nv_dpush_t* p, uint32_t method) {
    uint32_t found = 0xDEADBEEFu;
    for (uint32_t i = 0; i < p->count;) {
        const uint32_t n = p->words[i] >> 18 & 0x3FFu, at = p->words[i] & 0x3FFCu;
        if (p->words[i] >> 29) return 0xBADu;
        if (method >= at && method < at + n * 4u) found = p->words[i + 1u + (method - at) / 4u];
        i += n + 1u;
    }
    return found;
}

static void test_core(void) {
    uint32_t w[96];
    nv_dpush_t p = { w, 0, 96, false };
    nv_disp_core_init(&p);
    CHECK(!p.overflow && p.count == 2u + 8u * 5u, "size of the start");
    CHECK(w[0] == 0x00040208u && w[1] == 0xF0000000u, "one word for one method");
    CHECK(value(&p, 0x1004) == 0xF && value(&p, 0x1388) == 0 && value(&p, 0x1390) == 0x00117FFFu, "window bounds");

    nv_disp_raster_t r;
    CHECK(nv_disp_raster(&k_1080p, &r), "1080p");
    p.count = 0;
    nv_disp_core_head_on(&p, 1, 2, NV_OR_TMDS_A, 0x100, &r);
    CHECK(value(&p, 0x2420) == 0x100, "output of head 1");
    CHECK(value(&p, 0x0340) == 0x102, "SOR 2: TMDS A, head 1");
    CHECK(value(&p, 0x244C) == 0x04380780u && value(&p, 0x2458) == 0x04380780u, "view");
    CHECK(value(&p, 0x2464) == (1125u << 16 | 2200u), "raster size");
    CHECK(value(&p, 0x2468) == (4u << 16 | 43u), "sync end");
    CHECK(value(&p, 0x246C) == (40u << 16 | 191u), "blank end");
    CHECK(value(&p, 0x2470) == (1120u << 16 | 2111u), "blank start");
    CHECK(value(&p, 0x2474) == 1 && value(&p, 0x2408) == 0, "not interlaced");
    CHECK(value(&p, 0x240C) == 148500000u && value(&p, 0x2428) == 148500000u, "pixel clock");
    CHECK(value(&p, 0x2430) == 0x1114u, "head bounds");
    CHECK(value(&p, 0x2404) == 0xFC000040u, "24 bits, positive syncs");
    nv_disp_raster(&k_1440p165, &r);
    CHECK(r.polarity == 8u, "only the vertical sync is negative");
    edid_mode_t bad = k_1080p;
    bad.hsync_start = 1900;
    CHECK(!nv_disp_raster(&bad, &r), "sync inside the picture");
    bad = k_1080p;
    bad.pixel_khz = 0;
    CHECK(!nv_disp_raster(&bad, &r), "no clock");

    p.count = 0;
    nv_disp_core_lut(&p, 0, 0x12345000u);
    CHECK(value(&p, 0x2280) == 0x00040509u && value(&p, 0x2284) == 0xFFFFFFFFu &&
          value(&p, 0x2288) == 0xF0000001u && value(&p, 0x228C) == 0x123450u, "output LUT");
    p.count = 0;
    nv_disp_core_owners(&p);
    CHECK(value(&p, 0x1000) == 0 && value(&p, 0x1080) == 0 && value(&p, 0x1100) == 1 && value(&p, 0x1380) == 3, "owners");
    p.count = 0;
    nv_disp_core_update(&p, 4);
    CHECK(p.count == 9 && w[1] == 0x1000u && value(&p, 0x218) == 0 && value(&p, 0x21C) == 4 &&
          value(&p, 0x200) == 1 && value(&p, 0x20C) == 0, "update with notifier");
    p.count = 0;
    nv_disp_core_head_off(&p, 3, 1);
    CHECK(value(&p, 0x2E88) == 0 && value(&p, 0x2C20) == 0 && value(&p, 0x320) == 0, "head off");
}

static void test_window(void) {
    uint32_t w[64];
    nv_dpush_t p = { w, 0, 64, false };
    nv_disp_window_on(&p, 1920, 1080, 7680, 0x200000, 0x4000);
    CHECK(!p.overflow, "fits");
    CHECK(value(&p, 0x308) == 1 && value(&p, 0x224) == 0x04380780u && value(&p, 0x228) == 0x10 &&
          value(&p, 0x22C) == 0xCF && value(&p, 0x230) == 120, "layout");
    CHECK(value(&p, 0x240) == 0xF0000001u && value(&p, 0x260) == 0x2000 && value(&p, 0x290) == 0 &&
          value(&p, 0x298) == 0x04380780u && value(&p, 0x2A4) == 0x04380780u, "picture");
    CHECK(value(&p, 0x400) == 0x10000 && value(&p, 0x414) == 0x10000 && value(&p, 0x428) == 0x10000 &&
          value(&p, 0x404) == 0 && value(&p, 0x42C) == 0, "colours unchanged");
    CHECK(value(&p, 0x440) == 0x00040508u && value(&p, 0x444) == 0xF0000001u && value(&p, 0x448) == 0x40, "input LUT");
    CHECK(value(&p, 0x2EC) == 0xFF0 && value(&p, 0x2F0) == 0xFF && value(&p, 0x2F4) == 0x4422 &&
          value(&p, 0x2F8) == 0xFFFF0000u && value(&p, 0x304) == 0xFFFF0000u, "blending");
    p.count = 0;
    nv_disp_window_update(&p, 2);
    CHECK(value(&p, 0x370) == 1 && value(&p, 0x374) == 4 && value(&p, 0x200) == 1, "update with the core");
    p.count = 0;
    p.room = 3;
    nv_disp_window_update(&p, 2);
    CHECK(p.overflow && p.count <= 3, "a full buffer is not written past");
}

static void test_memory(void) {
    static uint32_t t[1024];
    CHECK(nv_disp_ramht_insert(t, 3, 0xC1D0A001u, 0xF0000001u, 0x1020), "insert");
    // 9-bit parts of the handle: 1, 0, 0, 0x1E; the channel << 5.
    const uint32_t slot = (1u ^ 0x1Eu ^ 3u << 5) * 2u;
    CHECK(t[slot] == 0xF0000001u && t[slot + 1] == (0x1020u << 9 | 3u << 25 | 0x2001u), "where and what");
    CHECK(nv_disp_ramht_insert(t, 3, 0xC1D0A001u, 0xF0000001u, 0x1040) && t[slot + 2] == 0xF0000001u, "next free one");
    memset(t, 0xFF, sizeof(t));
    CHECK(!nv_disp_ramht_insert(t, 0, 1, 2, 0x1000), "full");
    uint32_t d[6];
    nv_disp_ctxdma(d, 0x10000, 0x17FFFFFFFull);
    CHECK(d[0] == 0x45 && d[1] == 0x100 && d[2] == 0 && d[3] == 0x17FFFFFu && d[4] == 0, "context DMA");

    static uint32_t lut[NV_DISP_LUT_WORDS + 1];
    lut[NV_DISP_LUT_WORDS] = 0x5AFE;
    nv_disp_lut(lut, false);
    CHECK(lut[0] == 0 && lut[7] == 0 && lut[8] == 0 && lut[10] == 0x00400040u, "output LUT");
    CHECK(lut[8 + 1023 * 2] == 0xFFC0FFC0u && lut[8 + 1024 * 2] == 0xFFC0FFC0u, "its end");
    nv_disp_lut(lut, true);
    CHECK((lut[8 + 512 * 2] & 0xFFFF) == 0x3800, "one half as a 16-bit float");
    CHECK((lut[8 + 256 * 2] & 0xFFFF) == 0x3400, "one quarter");
    CHECK((lut[8 + 768 * 2] & 0xFFFF) == 0x3A00, "three quarters");
    CHECK(lut[NV_DISP_LUT_WORDS] == 0x5AFE, "nothing behind it");
}

static void test_links(void) {
    const nv_dp_link_t hbr2 = { 0x14, 4 }, hbr3 = { 0x1E, 4 }, rbr = { 0x06, 1 };
    nv_dp_stream_t s;
    CHECK(nv_dp_stream(&hbr2, &k_1080p, true, false, &s) && s.watermark == 20 && s.hblank == 960 && s.vblank == 6823,
          "1080p on four lanes of 5.4 Gbit/s");
    CHECK(nv_dp_stream(&hbr2, &k_1440p165, true, true, &s), "1440p at 165 Hz");
    CHECK(!nv_dp_stream(&rbr, &k_1080p, true, false, &s), "too slow a link");
    nv_dp_link_t l[12];
    uint32_t n = nv_dp_links(&hbr3, &k_1080p, l);
    CHECK(n > 3 && l[0].bw == 0x1E && l[0].lanes == 4, "the best link first");
    for (uint32_t i = 0; i < n; i++) CHECK(l[i].bw * 27000u * l[i].lanes * 8u > 148500u * 24u, "each is fast enough");
    n = nv_dp_links(&hbr2, &k_1440p165, l);
    CHECK(n == 1, "only the fastest");

    static edid_t e;
    nv_disp_link_t tmds = { .protocol = NV_OR_TMDS_A }, dual = { .protocol = NV_OR_TMDS_DUAL },
                   dp = { .protocol = NV_OR_DP_A, .dp = { 0x14, 4 } };
    CHECK(nv_disp_mode_ok(&tmds, &e, &k_1080p) && !nv_disp_mode_ok(&tmds, &e, &k_4k60), "DVI");
    edid_mode_t m = k_1080p;
    m.pixel_khz = 300000;
    CHECK(!nv_disp_mode_ok(&tmds, &e, &m) && nv_disp_mode_ok(&dual, &e, &m), "DVI with two links");
    e.hdmi = true;
    CHECK(nv_disp_mode_ok(&tmds, &e, &m) && !nv_disp_mode_ok(&tmds, &e, &k_4k60), "HDMI");
    e.max_tmds_khz = 225000;
    CHECK(!nv_disp_mode_ok(&tmds, &e, &m), "more than the HDMI screen takes");
    CHECK(nv_disp_mode_ok(&dp, &e, &k_4k60), "4K at 60 Hz over DisplayPort");

    uint32_t f[5];
    nv_hdmi_avi(&k_1080p, f);
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 5; i++) for (uint32_t b = 0; b < 4; b++) sum += f[i] >> (8 * b) & 0xFF;
    CHECK(f[0] == 0x000D0282u && (f[1] >> 8 & 0xFF) == 0x12 && (f[1] >> 16 & 0xFF) == 0x28 && (f[2] & 0xFF) == 16 &&
          (sum & 0xFF) == 0, "AVI InfoFrame");
}

int main(void) {
    test_core();
    test_window();
    test_memory();
    test_links();
    printf(failures ? "nv_disp_tests: %d failures\n" : "nv_disp_tests: ok\n", failures);
    return failures != 0;
}
