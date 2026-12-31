#pragma once
/*
 * What a screen says about itself (EDID, VESA E-EDID 1.4 with the CTA-861 and DisplayID extensions): its name
 * and the modes it takes, with the timings a display driver needs. No hardware and no allocation: tested on
 * the host (tests/host/edid_tests.c).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define EDID_BLOCK 128u
#define EDID_MAX_MODES 64u

#define EDID_HPOS           (1u << 0)   // the sync pulse is positive
#define EDID_VPOS           (1u << 1)
#define EDID_MODE_REDUCED   (1u << 2)   // reduced blanking
#define EDID_MODE_PREFERRED (1u << 3)   // the screen's own
#define EDID_MODE_CTA       (1u << 4)   // `vic` of the CTA extension: HDMI announces it by number

typedef struct {
    uint32_t width, height;
    uint32_t refresh_mhz;               // thousandths of a hertz
    uint32_t pixel_khz;
    uint32_t hsync_start, hsync_end, htotal;
    uint32_t vsync_start, vsync_end, vtotal;
    uint32_t flags;                     // EDID_*
    uint32_t vic;
} edid_mode_t;

typedef struct {
    char name[14];                      // "" when it gives none
    uint32_t mode_count;                // the biggest first, then the fastest
    edid_mode_t modes[EDID_MAX_MODES];
    bool hdmi;                          // an HDMI sink (otherwise DVI)
    uint32_t max_tmds_khz;              // 0: not given
    bool scdc;                          // HDMI 2.0: the screen can be told about scrambling
    uint32_t max_pixel_khz;             // range limits, 0: not given
} edid_t;

// False when the first block is not an EDID. Extensions that are missing or damaged are left out.
bool edid_parse(const uint8_t* data, size_t bytes, edid_t* out);

// The screen's own mode, or the biggest; NULL without modes.
const edid_mode_t* edid_preferred(const edid_t* e);

// The mode with this size: refresh_mhz as near as possible (within 1 Hz), or the fastest for 0. NULL: none.
const edid_mode_t* edid_find(const edid_t* e, uint32_t width, uint32_t height, uint32_t refresh_mhz);
