#pragma once
/*
 * The display lines of GRUB.CFG on an installed disk's FAT32 boot partition: the resolution GRUB sets, which
 * the kernel then keeps (a real graphics card cannot change it later without a driver of its own).
 *
 * The installer writes them with a fixed width, so a change replaces a few characters in place: no file is
 * created, moved or resized, and no FAT or directory entry is written. Anything unexpected on the partition
 * (no such file, other text, a broken cluster chain) means nothing is written at all.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "x86_64/blockdev.h"

#define BOOTCFG_MARK "# mosdisplay (changed by Settings > Display; keep the width)\n"

// The three lines for a mode; width 0 = the screen's own. Returns the length (without the NUL), 0 if cap is
// too small.
size_t bootcfg_lines(char* out, size_t cap, uint32_t width, uint32_t height, uint32_t screen_w, uint32_t screen_h);

// Whether the partition has the lines; *width and *height (may be NULL) get the mode, 0 x 0 = the screen's own.
bool bootcfg_read(blockdev_t* esp, uint32_t* width, uint32_t* height);
// Replaces them and reads them back. screen_w x screen_h is the screen now: with the screen's own resolution
// it picks the loading picture of the right shape. On an error the old text is there again.
bool bootcfg_write(blockdev_t* esp, uint32_t width, uint32_t height, uint32_t screen_w, uint32_t screen_h);
