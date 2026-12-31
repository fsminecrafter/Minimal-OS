#include "x86_64/edid.h"
#include "string.h"

/*
 * Timings that an EDID only names: by VESA DMT size and rate (standard and established timings), or by CTA-861
 * video code (`vic`). Interlaced and pixel-doubled ones are left out.
 */
typedef struct { uint32_t vic; edid_mode_t m; } known_t;    // vic 0: VESA DMT
static const known_t g_known[] = {
    // { vic, { width, height, refresh, kHz, hsync start, end, total, vsync start, end, total, flags } }
    { 0, { 640, 480, 0, 25175, 656, 752, 800, 490, 492, 525, 0, 0 } },
    { 0, { 640, 480, 0, 31500, 664, 704, 832, 489, 492, 520, 0, 0 } },
    { 0, { 640, 480, 0, 31500, 656, 720, 840, 481, 484, 500, 0, 0 } },
    { 0, { 640, 480, 0, 36000, 696, 752, 832, 481, 484, 509, 0, 0 } },
    { 0, { 800, 600, 0, 36000, 824, 896, 1024, 601, 603, 625, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 800, 600, 0, 40000, 840, 968, 1056, 601, 605, 628, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 800, 600, 0, 50000, 856, 976, 1040, 637, 643, 666, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 800, 600, 0, 49500, 816, 896, 1056, 601, 604, 625, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 800, 600, 0, 56250, 832, 896, 1048, 601, 604, 631, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 800, 600, 0, 73250, 848, 880, 960, 603, 607, 636, EDID_HPOS | EDID_MODE_REDUCED, 0 } },
    { 0, { 1024, 768, 0, 65000, 1048, 1184, 1344, 771, 777, 806, 0, 0 } },
    { 0, { 1024, 768, 0, 75000, 1048, 1184, 1328, 771, 777, 806, 0, 0 } },
    { 0, { 1024, 768, 0, 78750, 1040, 1136, 1312, 769, 772, 800, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 1024, 768, 0, 94500, 1072, 1168, 1376, 769, 772, 808, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 1024, 768, 0, 115500, 1072, 1104, 1184, 771, 775, 813, EDID_HPOS | EDID_MODE_REDUCED, 0 } },
    { 0, { 1280, 720, 0, 74250, 1390, 1430, 1650, 725, 730, 750, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 1280, 800, 0, 71000, 1328, 1360, 1440, 803, 809, 823, EDID_HPOS | EDID_MODE_REDUCED, 0 } },
    { 0, { 1280, 800, 0, 83500, 1352, 1480, 1680, 803, 809, 831, EDID_VPOS, 0 } },
    { 0, { 1280, 800, 0, 106500, 1360, 1488, 1696, 803, 809, 838, EDID_VPOS, 0 } },
    { 0, { 1280, 800, 0, 122500, 1360, 1496, 1712, 803, 809, 843, EDID_VPOS, 0 } },
    { 0, { 1280, 800, 0, 146250, 1328, 1360, 1440, 803, 809, 847, EDID_HPOS | EDID_MODE_REDUCED, 0 } },
    { 0, { 1280, 1024, 0, 108000, 1328, 1440, 1688, 1025, 1028, 1066, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 1280, 1024, 0, 135000, 1296, 1440, 1688, 1025, 1028, 1066, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 1280, 1024, 0, 157500, 1344, 1504, 1728, 1025, 1028, 1072, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 1280, 1024, 0, 187250, 1328, 1360, 1440, 1027, 1034, 1084, EDID_HPOS | EDID_MODE_REDUCED, 0 } },
    { 0, { 1366, 768, 0, 85500, 1436, 1579, 1792, 771, 774, 798, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 1366, 768, 0, 72000, 1380, 1436, 1500, 769, 772, 800, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 1440, 900, 0, 88750, 1488, 1520, 1600, 903, 909, 926, EDID_HPOS | EDID_MODE_REDUCED, 0 } },
    { 0, { 1440, 900, 0, 106500, 1520, 1672, 1904, 903, 909, 934, EDID_VPOS, 0 } },
    { 0, { 1440, 900, 0, 136750, 1536, 1688, 1936, 903, 909, 942, EDID_VPOS, 0 } },
    { 0, { 1440, 900, 0, 157000, 1544, 1696, 1952, 903, 909, 948, EDID_VPOS, 0 } },
    { 0, { 1440, 900, 0, 182750, 1488, 1520, 1600, 903, 909, 953, EDID_HPOS | EDID_MODE_REDUCED, 0 } },
    { 0, { 1600, 900, 0, 108000, 1624, 1704, 1800, 901, 904, 1000, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 1600, 1200, 0, 162000, 1664, 1856, 2160, 1201, 1204, 1250, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 1600, 1200, 0, 175500, 1664, 1856, 2160, 1201, 1204, 1250, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 1600, 1200, 0, 189000, 1664, 1856, 2160, 1201, 1204, 1250, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 1600, 1200, 0, 202500, 1664, 1856, 2160, 1201, 1204, 1250, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 1600, 1200, 0, 229500, 1664, 1856, 2160, 1201, 1204, 1250, EDID_HPOS | EDID_VPOS, 0 } },
    { 0, { 1600, 1200, 0, 268250, 1648, 1680, 1760, 1203, 1207, 1271, EDID_HPOS | EDID_MODE_REDUCED, 0 } },
    { 0, { 1680, 1050, 0, 119000, 1728, 1760, 1840, 1053, 1059, 1080, EDID_HPOS | EDID_MODE_REDUCED, 0 } },
    { 0, { 1680, 1050, 0, 146250, 1784, 1960, 2240, 1053, 1059, 1089, EDID_VPOS, 0 } },
    { 0, { 1680, 1050, 0, 187000, 1800, 1976, 2272, 1053, 1059, 1099, EDID_VPOS, 0 } },
    { 0, { 1680, 1050, 0, 214750, 1808, 1984, 2288, 1053, 1059, 1105, EDID_VPOS, 0 } },
    { 0, { 1680, 1050, 0, 245500, 1728, 1760, 1840, 1053, 1059, 1112, EDID_HPOS | EDID_MODE_REDUCED, 0 } },
    { 0, { 1920, 1080, 0, 148500, 2008, 2052, 2200, 1084, 1089, 1125, 0, 0 } },
    { 0, { 1920, 1200, 0, 154000, 1968, 2000, 2080, 1203, 1209, 1235, EDID_HPOS | EDID_MODE_REDUCED, 0 } },
    { 0, { 1920, 1200, 0, 193250, 2056, 2256, 2592, 1203, 1209, 1245, EDID_VPOS, 0 } },
    { 0, { 1920, 1200, 0, 245250, 2056, 2264, 2608, 1203, 1209, 1255, EDID_VPOS, 0 } },
    { 0, { 1920, 1200, 0, 281250, 2064, 2272, 2624, 1203, 1209, 1262, EDID_VPOS, 0 } },
    { 0, { 1920, 1200, 0, 317000, 1968, 2000, 2080, 1203, 1209, 1271, EDID_HPOS | EDID_MODE_REDUCED, 0 } },
    { 0, { 2560, 1600, 0, 268500, 2608, 2640, 2720, 1603, 1609, 1646, EDID_HPOS | EDID_MODE_REDUCED, 0 } },
    { 0, { 2560, 1600, 0, 348500, 2752, 3032, 3504, 1603, 1609, 1658, EDID_VPOS, 0 } },
    { 0, { 2560, 1600, 0, 443250, 2768, 3048, 3536, 1603, 1609, 1672, EDID_VPOS, 0 } },
    { 0, { 2560, 1600, 0, 505250, 2768, 3048, 3536, 1603, 1609, 1682, EDID_VPOS, 0 } },
    { 0, { 2560, 1600, 0, 552750, 2608, 2640, 2720, 1603, 1609, 1694, EDID_HPOS | EDID_MODE_REDUCED, 0 } },
    { 1, { 640, 480, 0, 25175, 656, 752, 800, 490, 492, 525, 0, 0 } },
    { 4, { 1280, 720, 0, 74250, 1390, 1430, 1650, 725, 730, 750, EDID_HPOS | EDID_VPOS, 0 } },
    { 16, { 1920, 1080, 0, 148500, 2008, 2052, 2200, 1084, 1089, 1125, EDID_HPOS | EDID_VPOS, 0 } },
    { 19, { 1280, 720, 0, 74250, 1720, 1760, 1980, 725, 730, 750, EDID_HPOS | EDID_VPOS, 0 } },
    { 31, { 1920, 1080, 0, 148500, 2448, 2492, 2640, 1084, 1089, 1125, EDID_HPOS | EDID_VPOS, 0 } },
    { 32, { 1920, 1080, 0, 74250, 2558, 2602, 2750, 1084, 1089, 1125, EDID_HPOS | EDID_VPOS, 0 } },
    { 33, { 1920, 1080, 0, 74250, 2448, 2492, 2640, 1084, 1089, 1125, EDID_HPOS | EDID_VPOS, 0 } },
    { 34, { 1920, 1080, 0, 74250, 2008, 2052, 2200, 1084, 1089, 1125, EDID_HPOS | EDID_VPOS, 0 } },
    { 41, { 1280, 720, 0, 148500, 1720, 1760, 1980, 725, 730, 750, EDID_HPOS | EDID_VPOS, 0 } },
    { 47, { 1280, 720, 0, 148500, 1390, 1430, 1650, 725, 730, 750, EDID_HPOS | EDID_VPOS, 0 } },
    { 60, { 1280, 720, 0, 59400, 3040, 3080, 3300, 725, 730, 750, EDID_HPOS | EDID_VPOS, 0 } },
    { 61, { 1280, 720, 0, 74250, 3700, 3740, 3960, 725, 730, 750, EDID_HPOS | EDID_VPOS, 0 } },
    { 62, { 1280, 720, 0, 74250, 3040, 3080, 3300, 725, 730, 750, EDID_HPOS | EDID_VPOS, 0 } },
    { 63, { 1920, 1080, 0, 297000, 2008, 2052, 2200, 1084, 1089, 1125, EDID_HPOS | EDID_VPOS, 0 } },
    { 64, { 1920, 1080, 0, 297000, 2448, 2492, 2640, 1084, 1089, 1125, EDID_HPOS | EDID_VPOS, 0 } },
    { 86, { 2560, 1080, 0, 99000, 3558, 3602, 3750, 1084, 1089, 1100, EDID_HPOS | EDID_VPOS, 0 } },
    { 87, { 2560, 1080, 0, 90000, 3008, 3052, 3200, 1084, 1089, 1125, EDID_HPOS | EDID_VPOS, 0 } },
    { 88, { 2560, 1080, 0, 118800, 3328, 3372, 3520, 1084, 1089, 1125, EDID_HPOS | EDID_VPOS, 0 } },
    { 89, { 2560, 1080, 0, 185625, 3108, 3152, 3300, 1084, 1089, 1125, EDID_HPOS | EDID_VPOS, 0 } },
    { 90, { 2560, 1080, 0, 198000, 2808, 2852, 3000, 1084, 1089, 1100, EDID_HPOS | EDID_VPOS, 0 } },
    { 91, { 2560, 1080, 0, 371250, 2778, 2822, 2970, 1084, 1089, 1250, EDID_HPOS | EDID_VPOS, 0 } },
    { 92, { 2560, 1080, 0, 495000, 3108, 3152, 3300, 1084, 1089, 1250, EDID_HPOS | EDID_VPOS, 0 } },
    { 93, { 3840, 2160, 0, 297000, 5116, 5204, 5500, 2168, 2178, 2250, EDID_HPOS | EDID_VPOS, 0 } },
    { 94, { 3840, 2160, 0, 297000, 4896, 4984, 5280, 2168, 2178, 2250, EDID_HPOS | EDID_VPOS, 0 } },
    { 95, { 3840, 2160, 0, 297000, 4016, 4104, 4400, 2168, 2178, 2250, EDID_HPOS | EDID_VPOS, 0 } },
    { 96, { 3840, 2160, 0, 594000, 4896, 4984, 5280, 2168, 2178, 2250, EDID_HPOS | EDID_VPOS, 0 } },
    { 97, { 3840, 2160, 0, 594000, 4016, 4104, 4400, 2168, 2178, 2250, EDID_HPOS | EDID_VPOS, 0 } },
    { 108, { 1280, 720, 0, 90000, 2240, 2280, 2500, 725, 730, 750, EDID_HPOS | EDID_VPOS, 0 } },
    { 111, { 1920, 1080, 0, 148500, 2558, 2602, 2750, 1084, 1089, 1125, EDID_HPOS | EDID_VPOS, 0 } },
    { 113, { 2560, 1080, 0, 198000, 3558, 3602, 3750, 1084, 1089, 1100, EDID_HPOS | EDID_VPOS, 0 } },
    { 114, { 3840, 2160, 0, 594000, 5116, 5204, 5500, 2168, 2178, 2250, EDID_HPOS | EDID_VPOS, 0 } },
    { 117, { 3840, 2160, 0, 1188000, 4896, 4984, 5280, 2168, 2178, 2250, EDID_HPOS | EDID_VPOS, 0 } },
    { 118, { 3840, 2160, 0, 1188000, 4016, 4104, 4400, 2168, 2178, 2250, EDID_HPOS | EDID_VPOS, 0 } },
};
#define KNOWN (sizeof(g_known) / sizeof(g_known[0]))

static uint32_t rate_of(const edid_mode_t* m) {
    const uint64_t dots = (uint64_t)m->htotal * m->vtotal;
    return dots ? (uint32_t)(((uint64_t)m->pixel_khz * 1000000u + dots / 2u) / dots) : 0;
}

static uint32_t apart(uint32_t a, uint32_t b) { return a > b ? a - b : b - a; }

static void add(edid_t* e, edid_mode_t m) {
    m.refresh_mhz = rate_of(&m);
    if (m.width < 640u || m.height < 400u || m.width > 8192u || m.height > 8192u || m.refresh_mhz < 20000u ||
        m.refresh_mhz > 600000u || m.hsync_start < m.width || m.hsync_end <= m.hsync_start ||
        m.htotal < m.hsync_end || m.vsync_start < m.height || m.vsync_end <= m.vsync_start ||
        m.vtotal < m.vsync_end)
        return;
    for (uint32_t i = 0; i < e->mode_count; i++) {
        edid_mode_t* o = &e->modes[i];
        if (o->width != m.width || o->height != m.height || apart(o->refresh_mhz, m.refresh_mhz) > 250u) continue;
        // The same picture twice: the first one counts (detailed timings come first), with what the other knows.
        o->flags |= m.flags & (EDID_MODE_PREFERRED | EDID_MODE_CTA);
        if (!o->vic) o->vic = m.vic;
        return;
    }
    uint32_t at = 0;
    const uint64_t area = (uint64_t)m.width * m.height;
    while (at < e->mode_count) {
        const edid_mode_t* o = &e->modes[at];
        const uint64_t other = (uint64_t)o->width * o->height;
        if (other < area || (other == area && (o->width < m.width ||
            (o->width == m.width && o->refresh_mhz < m.refresh_mhz)))) break;
        at++;
    }
    if (e->mode_count == EDID_MAX_MODES) {
        if (at == EDID_MAX_MODES) return;
        e->mode_count--;                                // the smallest goes
    }
    for (uint32_t i = e->mode_count; i > at; i--) e->modes[i] = e->modes[i - 1];
    e->modes[at] = m;
    e->mode_count++;
}

static void add_known(edid_t* e, uint32_t w, uint32_t h, uint32_t hz) {
    const known_t* best = NULL;
    for (uint32_t i = 0; i < KNOWN; i++) {
        const known_t* k = &g_known[i];
        if (k->vic || k->m.width != w || k->m.height != h || apart(rate_of(&k->m), hz * 1000u) > 1000u) continue;
        if (!best || (best->m.flags & EDID_MODE_REDUCED)) best = k;
    }
    if (best) add(e, best->m);
}

static void add_vic(edid_t* e, uint32_t vic) {
    for (uint32_t i = 0; i < KNOWN; i++) {
        if (!g_known[i].vic || g_known[i].vic != vic) continue;
        edid_mode_t m = g_known[i].m;
        m.vic = vic;
        m.flags |= EDID_MODE_CTA;
        add(e, m);
    }
}

/* ------------------------------------------------------------ descriptors */

static void detailed(edid_t* e, const uint8_t* t, bool preferred) {
    const uint32_t clock = (t[0] | ((uint32_t)t[1] << 8)) * 10u;
    if (!clock || (t[17] & 0x80u)) return;              // interlaced
    const uint32_t hblank = t[3] | ((uint32_t)(t[4] & 0x0Fu) << 8), vblank = t[6] | ((uint32_t)(t[7] & 0x0Fu) << 8);
    const uint32_t hoff = t[8] | ((uint32_t)(t[11] & 0xC0u) << 2), hwide = t[9] | ((uint32_t)(t[11] & 0x30u) << 4);
    const uint32_t voff = (t[10] >> 4) | ((uint32_t)(t[11] & 0x0Cu) << 2), vwide = (t[10] & 0x0Fu) |
                          ((uint32_t)(t[11] & 0x03u) << 4);
    edid_mode_t m = { .width = t[2] | ((uint32_t)(t[4] & 0xF0u) << 4), .height = t[5] | ((uint32_t)(t[7] & 0xF0u) << 4),
                      .pixel_khz = clock };
    m.hsync_start = m.width + hoff;
    m.hsync_end = m.hsync_start + hwide;
    m.htotal = m.width + hblank;
    m.vsync_start = m.height + voff;
    m.vsync_end = m.vsync_start + vwide;
    m.vtotal = m.height + vblank;
    if ((t[17] & 0x18u) == 0x18u) {                     // separate sync: the polarities are given
        if (t[17] & 0x02u) m.flags |= EDID_HPOS;
        if (t[17] & 0x04u) m.flags |= EDID_VPOS;
    }
    if (preferred) m.flags |= EDID_MODE_PREFERRED;
    add(e, m);
}

static void standard(edid_t* e, const uint8_t* s) {
    if (s[0] <= 1u) return;                             // 01 01: not used
    const uint32_t w = (s[0] + 31u) * 8u, hz = (s[1] & 0x3Fu) + 60u;
    uint32_t h;
    switch (s[1] >> 6) {
        case 0: h = w * 10u / 16u; break;
        case 1: h = w * 3u / 4u; break;
        case 2: h = w * 4u / 5u; break;
        default: h = w * 9u / 16u; break;
    }
    add_known(e, w == 1360u && h == 765u ? 1366u : w, w == 1360u && h == 765u ? 768u : h, hz);
}

static void descriptor(edid_t* e, const uint8_t* d) {
    if (d[0] || d[1]) return;
    if (d[3] == 0xFCu && !e->name[0]) {
        uint32_t n = 0;
        while (n < 13u && d[5 + n] >= ' ' && d[5 + n] < 127u) { e->name[n] = (char)d[5 + n]; n++; }
        while (n && e->name[n - 1] == ' ') n--;
        e->name[n] = '\0';
    } else if (d[3] == 0xFDu) {
        e->max_pixel_khz = d[9] == 0xFFu ? 0 : d[9] * 10000u;
    } else if (d[3] == 0xFAu) {
        for (uint32_t i = 0; i < 6u; i++) standard(e, d + 5 + i * 2u);
    }
}

/* ------------------------------------------------------------ extensions */

static void cta(edid_t* e, const uint8_t* b) {
    const uint32_t dtd = b[2] ? b[2] : 127u;
    if (b[1] >= 3u && dtd >= 4u && dtd <= 127u) {
        for (uint32_t at = 4; at < dtd;) {
            const uint32_t len = b[at] & 0x1Fu, tag = b[at] >> 5;
            const uint8_t* p = b + at + 1u;
            if (at + 1u + len > dtd) break;
            at += 1u + len;
            if (tag == 2u) {                            // video codes; 129..192 are 1..64, "native"
                for (uint32_t i = 0; i < len; i++) add_vic(e, p[i] >= 129u && p[i] <= 192u ? p[i] & 0x7Fu : p[i]);
            } else if (tag == 3u && len >= 5u && p[0] == 0x03u && p[1] == 0x0Cu && p[2] == 0x00u) {
                e->hdmi = true;
                if (len >= 7u && p[6] && e->max_tmds_khz < p[6] * 5000u) e->max_tmds_khz = p[6] * 5000u;
            } else if (tag == 3u && len >= 7u && p[0] == 0xD8u && p[1] == 0x5Du && p[2] == 0xC4u) {
                e->hdmi = true;                         // HDMI 2.0
                if (p[4] && e->max_tmds_khz < p[4] * 5000u) e->max_tmds_khz = p[4] * 5000u;
                e->scdc = (p[5] & 0x80u) != 0;
            }
        }
    }
    if (b[2] >= 4u)
        for (uint32_t at = b[2]; at + 18u <= 127u; at += 18u) detailed(e, b + at, false);
}

// DisplayID 1.x type I timings (tag 3) and 2.x type VII (tag 0x22): 20 bytes each. Fast screens list their
// highest rates here, because a detailed timing cannot hold them.
static void displayid(edid_t* e, const uint8_t* s, uint32_t room) {
    if (room < 5u || s[1] > room - 5u) return;
    const uint32_t end = 4u + s[1];
    for (uint32_t at = 4; at + 3u <= end;) {
        const uint32_t tag = s[at], len = s[at + 2];
        const uint8_t* p = s + at + 3u;
        if (at + 3u + len > end) break;
        if (!tag && !len) break;                        // the rest is empty
        at += 3u + len;
        if (tag != 0x03u && tag != 0x22u) continue;
        for (uint32_t i = 0; i + 20u <= len; i += 20u, p += 20) {
            const uint32_t clock = p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
            if (p[3] & 0x10u) continue;                 // interlaced
            #define TWO(k) (p[k] | ((uint32_t)p[(k) + 1] << 8))
            edid_mode_t m = { .width = TWO(4) + 1u, .height = TWO(12) + 1u,
                              .pixel_khz = (clock + 1u) * (tag == 0x22u ? 1u : 10u) };
            m.htotal = m.width + TWO(6) + 1u;
            m.hsync_start = m.width + (TWO(8) & 0x7FFFu) + 1u;
            m.hsync_end = m.hsync_start + TWO(10) + 1u;
            m.vtotal = m.height + TWO(14) + 1u;
            m.vsync_start = m.height + (TWO(16) & 0x7FFFu) + 1u;
            m.vsync_end = m.vsync_start + TWO(18) + 1u;
            if (TWO(8) & 0x8000u) m.flags |= EDID_HPOS;
            if (TWO(16) & 0x8000u) m.flags |= EDID_VPOS;
            #undef TWO
            add(e, m);
        }
    }
}

static bool sum_ok(const uint8_t* b) {
    uint8_t sum = 0;
    for (uint32_t i = 0; i < EDID_BLOCK; i++) sum = (uint8_t)(sum + b[i]);
    return sum == 0;
}

bool edid_parse(const uint8_t* data, size_t bytes, edid_t* out) {
    static const uint8_t magic[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    memset(out, 0, sizeof(*out));
    if (bytes < EDID_BLOCK || memcmp(data, magic, 8) != 0 || !sum_ok(data)) return false;
    for (uint32_t i = 0; i < 4u; i++) {
        const uint8_t* d = data + 54u + i * 18u;
        detailed(out, d, i == 0);                       // the first one is the screen's own
        descriptor(out, d);
    }
    for (uint32_t k = 1; k <= data[126] && (k + 1u) * EDID_BLOCK <= bytes; k++) {
        const uint8_t* b = data + k * EDID_BLOCK;
        if (!sum_ok(b)) continue;
        if (b[0] == 0x02u) cta(out, b);
        else if (b[0] == 0x70u) displayid(out, b + 1, EDID_BLOCK - 2u);
    }
    for (uint32_t i = 0; i < 8u; i++) standard(out, data + 38u + i * 2u);
    if (data[35] & 0x20u) add_known(out, 640, 480, 60);
    if (data[35] & 0x01u) add_known(out, 800, 600, 60);
    if (data[36] & 0x08u) add_known(out, 1024, 768, 60);
    if (data[36] & 0x02u) add_known(out, 1024, 768, 75);
    if (data[36] & 0x01u) add_known(out, 1280, 1024, 75);
    return true;
}

/* ------------------------------------------------------------ choosing */

const edid_mode_t* edid_preferred(const edid_t* e) {
    for (uint32_t i = 0; i < e->mode_count; i++)
        if (e->modes[i].flags & EDID_MODE_PREFERRED) return &e->modes[i];
    return e->mode_count ? &e->modes[0] : NULL;
}

const edid_mode_t* edid_find(const edid_t* e, uint32_t width, uint32_t height, uint32_t refresh_mhz) {
    const edid_mode_t* best = NULL;
    for (uint32_t i = 0; i < e->mode_count; i++) {
        const edid_mode_t* m = &e->modes[i];
        if (m->width != width || m->height != height) continue;
        if (!refresh_mhz) return m;                     // the fastest is first
        const uint32_t d = apart(m->refresh_mhz, refresh_mhz);
        if (d <= 1000u && (!best || d < apart(best->refresh_mhz, refresh_mhz))) best = m;
    }
    return best;
}
