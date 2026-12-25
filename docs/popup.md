# Pop-ups

Message, warning, error and crash pop-ups in a small window of their own.
Include `popup.h`. Any program can show one, also one that has no window.
In a window made with easyui, [`easyui.alert`](easyui.md#easyuialert) shows
the same thing over that window.

The window is drawn by `0:/programs/mos_dialog.run`, which is part of
MOSdesk. Without a desktop the text is printed on the terminal instead.

```c
#include "popup.h"

mos_popup(MOS_POPUP_ERROR, "Save failed", "The disk is full.");
```

`examples/popups.c` in the SDK shows all of them.

## `mos_popup`

```c
long mos_popup(int kind, const char* title, const char* text);
```

Shows a pop-up and returns at once.

| Parameter | Description |
| --- | --- |
| `kind` | `MOS_POPUP_MESSAGE`, `MOS_POPUP_WARNING`, `MOS_POPUP_ERROR` or `MOS_POPUP_CRASH` |
| `title` | Heading |
| `text` | Message, word-wrapped; may hold line breaks |

**Returns** the pop-up's pid, or a negative `SYS_ERR_*` when it could not be
shown (`SYS_ERR_NOTFOUND` where MOSdesk is not installed). The pop-up is a
child of the program: `mos_waitpid` waits until it is closed.

Enter, Escape or the button closes it. Keys count only after it has been up
for half a second, so typing in another window does not close it unseen.

## `mos_popup_wait`

```c
long mos_popup_wait(int kind, const char* title, const char* text);
```

The same, but returns only once the pop-up has been closed.

## When a program crashes

mosWM shows a crash pop-up by itself; a program does nothing for it. It says
what went wrong (for example "It used memory through an empty (null)
pointer") and where, and "Open again" starts the program once more. The
offset is one `addr2line` takes. A program that keeps crashing gets one
pop-up per 10 seconds, and at most three are open at once.

## `mos_task_crashes`

```c
long mos_task_crashes(syscall_crash_info_t* entries, size_t max_entries);
```

In `minimalos.h`. The last programs ended by a CPU exception, newest first.

**Returns** how many entries were written, at most `SYS_CRASH_HISTORY` (8),
or a negative `SYS_ERR_*`.

| Field | Meaning |
| --- | --- |
| `serial` | Counts crashes since boot; the first is 1. Remember the highest one seen to know which are new |
| `pid`, `name` | The program, as it was started (`0:/programs/app.run`) |
| `vector`, `error_code` | The CPU exception: 0 divide error, 6 invalid opcode, 13 general protection, 14 page fault ... |
| `rip` | Where it was |
| `offset` | `rip` within the program's image; valid when `flags` has `SYS_CRASH_IN_PROGRAM` |
| `fault_address` | Page faults: the address it used |
| `uptime_ms` | When |
