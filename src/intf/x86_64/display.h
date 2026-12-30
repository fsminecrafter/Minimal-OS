#pragma once
/*
 * Display modes (SYS_DISPLAY, syscall.h). A graphics adapter with set_mode (QEMU's) switches while running.
 * Everything else keeps the mode GRUB set, so there a mode is saved in GRUB.CFG on the boot partition
 * (bootcfg.h) and counts from the next start.
 *
 * System.conf: DisplayMode=auto|<width>x<height>; DisplayModeTrial=true while a mode is tried out for one
 * start. That start puts "auto" back before anything is on the screen, so a mode the screen cannot show is
 * gone after switching the computer off and on again.
 */
#include <stdbool.h>
#include <stdint.h>
#include "x86_64/syscall.h"

// Once 0: is mounted: the saved mode, and the end of a trial.
void display_apply_saved(void);

uint64_t display_info(uint32_t display, syscall_display_info_t* out);
uint32_t display_modes(uint32_t display, syscall_display_mode_t* out, uint32_t cap);
// Without the check of who asks (the syscall does that). SYS_SUCCESS or an error:
// SYS_ERR_AGAIN when a 3D program uses the video memory the new mode needs.
uint64_t display_set(uint32_t display, uint32_t width, uint32_t height, uint32_t flags);
