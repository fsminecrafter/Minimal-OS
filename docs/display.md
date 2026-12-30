# Displays

`#include "display.h"` · [reference index](README.md)

The displays, their resolutions, and how to change one. Every program may read
them. Only the program that owns the screen (mosWM on the desktop) may set a
resolution; others get `SYS_ERR_PERM`. Displays are numbered from 0. There is
one for now, and the refresh rate is not known yet (`refresh_mhz` is 0).

A window does not need this: windows are placed in the desktop's own pixels,
which at 200 % scale are 2 x 2 of the screen's.

```c
#include "minimalos.h"
#include "stdio.h"
#include "display.h"

int main(void) {
    syscall_display_info_t info;
    if (mos_display_info(0, &info) != SYS_SUCCESS) return 1;
    printf("%s on %s: %u x %u\n", info.name, info.adapter,
           info.width, info.height);

    syscall_display_mode_t modes[24];
    uint32_t count = mos_display_modes(0, modes, 24);
    for (uint32_t i = 0; i < count; i++)
        printf("  %u x %u\n", modes[i].width, modes[i].height);
    return 0;
}
```

## `mos_display_count`

```c
uint32_t mos_display_count(void);
```

How many displays there are. 0 on a kernel without `SYS_DISPLAY`.

## `mos_display_info`

```c
uint64_t mos_display_info(uint32_t display, syscall_display_info_t* info);
```

Fills `info` (it sets `info->size` itself). Returns `SYS_SUCCESS`, or
`SYS_ERR_NOTFOUND` when there is no such display. `flags`:

| Flag | Meaning |
| --- | --- |
| `SYS_DISPLAY_CAN_SWITCH` | A resolution can be set at once (QEMU's graphics card) |
| `SYS_DISPLAY_CAN_SAVE` | It can be kept for the next starts (an installed system) |
| `SYS_DISPLAY_ON_TRIAL` | This start tries `wanted_width` x `wanted_height`: ask the user, and save it again if they want to keep it |

`saved_width` and `saved_height` are what the next start uses, 0 for the
screen's own resolution.

## `mos_display_modes`

```c
uint32_t mos_display_modes(uint32_t display, syscall_display_mode_t* modes, uint32_t max);
```

Writes up to `max` resolutions, the biggest first, and returns how many.
Without `SYS_DISPLAY_CAN_SWITCH` they are the usual sizes, and only a restart
shows whether the screen takes one.

## `mos_display_set`

```c
uint64_t mos_display_set(uint32_t display, uint32_t width, uint32_t height, uint32_t flags);
```

For the program that owns the screen. 0 x 0 is the screen's own resolution.

| Flag | Meaning |
| --- | --- |
| `SYS_DISPLAY_SET_NOW` | Switch now. Read `mos_graphics_info` again afterwards: the size and the pitch have changed, and the picture is black |
| `SYS_DISPLAY_SET_SAVE` | Keep it for the next starts |
| `SYS_DISPLAY_SET_TRIAL` | With `SAVE`: only for the next start, unless that one saves it again. Use it where nobody has seen the resolution yet |

**Returns** `SYS_SUCCESS`; `SYS_ERR_PERM` (not the screen's owner, or nothing
can be saved here); `SYS_ERR_INVAL` (a size it cannot show); `SYS_ERR_AGAIN`
(programs that use 3D hold the memory it needs); `SYS_ERR_GENERIC` (it could
not be stored).
