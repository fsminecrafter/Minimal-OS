#pragma once
/*
 * Display modes (SYS_DISPLAY, syscall.h). A graphics adapter with set_mode (QEMU's) switches while running.
 * Everything else keeps the mode GRUB set, so there a mode is saved in GRUB.CFG on the boot partition
 * (bootcfg.h) and counts from the next start.
 *
 * Display 0 is the system framebuffer: the console, the boot animation and programs that take the screen for
 * themselves use it. Other displays (a second QEMU card, more outputs of a card with a display driver) are dark
 * until the owner of the screen gives them a place on its desktop.
 *
 * System.conf: DisplayMode=auto|<width>x<height>[@<refresh in mHz>]; DisplayModeTrial=true while a mode is tried out for one
 * start. That start puts "auto" back before anything is on the screen, so a mode the screen cannot show is
 * gone after switching the computer off and on again.
 */
#include <stdbool.h>
#include <stdint.h>
#include "x86_64/syscall.h"

// Once 0: is mounted: the saved mode, and the end of a trial.
void display_apply_saved(void);

uint32_t display_count(void);
uint64_t display_changes(void);
uint64_t display_info(uint32_t display, syscall_display_info_t* out);
uint32_t display_modes(uint32_t display, syscall_display_mode_t* out, uint32_t cap);
// The rest is without the check of who asks (the syscall does that). SYS_SUCCESS or an error:
// SYS_ERR_AGAIN when a 3D program uses the video memory the new mode needs.
uint64_t display_set(uint32_t display, uint32_t width, uint32_t height, uint32_t refresh_mhz, uint32_t flags);
uint64_t display_layout(const syscall_display_place_t* places, uint32_t count);
// A command changed a display behind the window manager's back: it looks at them again.
void display_changed(void);
// A graphics card's own display driver (nv_disp.c) is new on every PC, so its first mode starts a trial
// (gpu_adapter_t.driver_trial): unless the user says that there is a picture, the PC restarts after 30 s, and the
// driver stays off. Saying so (true when there was a trial) writes NvidiaDisplay=true to System.conf: the driver
// then starts with the PC.
bool display_driver_keep(void);
// At boot, that driver has started: display 0 gets the saved mode, or the screen's own. False: no picture.
bool display_driver_started(void);
// An adapter's outputs changed (its driver started, a screen was plugged in).
void display_rescan(void);
