// Host tests for the EDID reader (src/modules/GPU/edid.c): real layouts built byte by byte, and random damage.
// Build and run: make test-host
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "x86_64/edid.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", #cond, __LINE__); failures++; } } while (0)

static uint8_t d[512];
static edid_t e;

static void seal(uint8_t* b) {
    uint8_t s = 0;
    for (int i = 0; i < 127; i++) s = (uint8_t)(s + b[i]);
    b[127] = (uint8_t)(0u - s);
}
static void dtd(uint8_t* t, uint32_t khz, uint32_t w, uint32_t hb, uint32_t ho, uint32_t hs, uint32_t h, uint32_t vb,
                uint32_t vo, uint32_t vs, uint8_t flags) {
    t[0] = (uint8_t)(khz / 10); t[1] = (uint8_t)(khz / 10 >> 8);
    t[2] = (uint8_t)w; t[3] = (uint8_t)hb; t[4] = (uint8_t)((w >> 8 << 4) | (hb >> 8));
    t[5] = (uint8_t)h; t[6] = (uint8_t)vb; t[7] = (uint8_t)((h >> 8 << 4) | (vb >> 8));
    t[8] = (uint8_t)ho; t[9] = (uint8_t)hs; t[10] = (uint8_t)((vo & 15) << 4 | (vs & 15));
    t[11] = (uint8_t)((ho >> 8 << 6) | (hs >> 8 << 4) | (vo >> 4 << 2) | (vs >> 4));
    t[17] = flags;
}
static void base(void) {
    static const uint8_t magic[8] = { 0, 255, 255, 255, 255, 255, 255, 0 };
    memset(d, 0, sizeof(d));
    memcpy(d, magic, 8);
    memset(d + 38, 1, 16);
    // 2560x1440 at 59.95 Hz, reduced blanking
    dtd(d + 54, 241500, 2560, 160, 48, 32, 1440, 41, 3, 5, 0x1A);
    memcpy(d + 72, "\0\0\0\xFC\0Farcade 27\n  ", 18);
    memcpy(d + 90, "\0\0\0\xFD\0\x30\x90\x1E\xDE\x3C\0\n      ", 18);
    seal(d);
}
static void put16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

int main(void) {
    base();
    CHECK(edid_parse(d, 128, &e));
    CHECK(!strcmp(e.name, "Farcade 27") && e.mode_count == 1 && e.max_pixel_khz == 600000 && !e.hdmi);
    const edid_mode_t* m = edid_preferred(&e);
    CHECK(m && m->width == 2560 && m->height == 1440 && m->refresh_mhz == 59951 && m->pixel_khz == 241500);
    CHECK(m->hsync_start == 2608 && m->hsync_end == 2640 && m->htotal == 2720);
    CHECK(m->vsync_start == 1443 && m->vsync_end == 1448 && m->vtotal == 1481);
    CHECK((m->flags & (EDID_HPOS | EDID_VPOS)) == EDID_HPOS);

    // Not an EDID, a wrong sum, too short.
    d[127]++; CHECK(!edid_parse(d, 128, &e)); base();
    d[1] = 0; seal(d); CHECK(!edid_parse(d, 128, &e)); base();
    CHECK(!edid_parse(d, 127, &e));

    // Standard and established timings.
    d[38] = 1920 / 8 - 31; d[39] = 3 << 6;                  // 1920x1080 60
    d[40] = 1280 / 8 - 31; d[41] = 2 << 6 | 15;             // 1280x1024 75
    d[35] = 0x21; d[36] = 0x08;
    seal(d);
    CHECK(edid_parse(d, 128, &e) && e.mode_count == 6);
    CHECK(edid_find(&e, 1920, 1080, 60000) && edid_find(&e, 1280, 1024, 75000) && edid_find(&e, 1024, 768, 60000) &&
          edid_find(&e, 800, 600, 0) && edid_find(&e, 640, 480, 0) && !edid_find(&e, 1920, 1080, 144000));
    CHECK(edid_preferred(&e)->width == 2560);

    // A CTA extension: video codes, HDMI 1.4 and 2.0 blocks, a 144 Hz detailed timing.
    base();
    d[126] = 1; seal(d);
    uint8_t* c = d + 128;
    c[0] = 2; c[1] = 3; c[3] = 0x40;
    uint8_t* p = c + 4;
    static const uint8_t vics[] = { 0x90, 4, 63, 97, 5, 200 };       // 16 native, 720p60, 1080p120, 4K60, 1080i, unknown
    *p++ = 2 << 5 | sizeof(vics); memcpy(p, vics, sizeof(vics)); p += sizeof(vics);
    memcpy(p, "\x67\x03\x0C\x00\x10\x00\x00\x3C", 8); p += 8;           // 300 MHz
    memcpy(p, "\x67\xD8\x5D\xC4\x01\x78\x80\x00", 8); p += 8;           // 600 MHz, SCDC
    c[2] = (uint8_t)(p - c);
    dtd(p, 586000, 2560, 160, 48, 32, 1440, 85, 3, 5, 0x1A);
    seal(c);
    CHECK(edid_parse(d, 256, &e) && e.hdmi && e.scdc && e.max_tmds_khz == 600000);
    CHECK(e.mode_count == 6 && e.modes[0].width == 3840 && e.modes[0].vic == 97 && e.modes[0].refresh_mhz == 60000);
    CHECK(e.modes[1].width == 2560 && e.modes[1].refresh_mhz > 141000 && e.modes[2].refresh_mhz == 59951);
    CHECK(e.modes[3].width == 1920 && e.modes[3].refresh_mhz == 120000 && e.modes[4].vic == 16);
    CHECK(edid_find(&e, 2560, 1440, 0) == &e.modes[1] && edid_find(&e, 2560, 1440, 60000) == &e.modes[2]);
    CHECK(edid_find(&e, 1920, 1080, 59940) == &e.modes[4]);
    CHECK(edid_preferred(&e) == &e.modes[2]);
    CHECK(edid_parse(d, 200, &e) && e.mode_count == 1);                 // the extension was not read
    c[127]++; CHECK(edid_parse(d, 256, &e) && e.mode_count == 1); c[127]--;

    // A DisplayID extension: 2560x1440 at 165 Hz.
    base();
    d[126] = 1; seal(d);
    c = d + 128;
    memset(c, 0, 128);
    c[0] = 0x70; c[1] = 0x12; c[2] = 23;
    c[5] = 3; c[7] = 20;
    p = c + 8;
    const uint32_t clock = 64600 - 1;                               // x 10 kHz
    p[0] = (uint8_t)clock; p[1] = (uint8_t)(clock >> 8); p[2] = (uint8_t)(clock >> 16);
    put16(p + 4, 2560 - 1); put16(p + 6, 160 - 1); put16(p + 8, (48 - 1) | 0x8000); put16(p + 10, 32 - 1);
    put16(p + 12, 1440 - 1); put16(p + 14, 100 - 1); put16(p + 16, 3 - 1); put16(p + 18, 5 - 1);
    seal(c);
    CHECK(edid_parse(d, 256, &e) && e.mode_count == 2);
    m = &e.modes[0];
    CHECK(m->pixel_khz == 646000 && m->htotal == 2720 && m->vtotal == 1540 && m->hsync_start == 2608 &&
          m->vsync_end == 1448 && m->refresh_mhz == 154221 && (m->flags & EDID_HPOS) && !(m->flags & EDID_VPOS));

    // Damage with a right sum: never outside the buffer (ASan), and only modes that make sense.
    srand(1);
    uint8_t good[256];
    memcpy(good, d, 256);
    for (int round = 0; round < 200000; round++) {
        uint8_t* b = malloc(256);
        memcpy(b, good, 256);
        for (int k = rand() % 12; k >= 0; k--) b[8 + rand() % 248] = (uint8_t)rand();
        if (round & 1) b[128] = 2;
        b[126] = (uint8_t)(rand() % 4);
        seal(b); seal(b + 128);
        if (edid_parse(b, 256, &e)) {
            for (uint32_t i = 0; i < e.mode_count; i++) {
                m = &e.modes[i];
                if (m->width < 640 || m->hsync_start < m->width || m->htotal < m->hsync_end || !m->refresh_mhz ||
                    (i && (uint64_t)m->width * m->height > (uint64_t)m[-1].width * m[-1].height)) { CHECK(!"mode"); round = 1 << 30; break; }
            }
        }
        free(b);
    }
    printf(failures ? "edid: %d failed\n" : "edid: ok\n", failures);
    return failures != 0;
}
