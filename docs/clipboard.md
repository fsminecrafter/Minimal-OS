# Clipboard

One text that every program copies to and pastes from. Include `clipboard.h`.
easyui's text inputs, Edit, Code, the Terminal and Mxplorer's address bar use
it already; Files puts the path of what you copy there.

```c
#include "clipboard.h"

mos_clipboard_set("Hello");

size_t length;
char* text = mos_clipboard_get(&length);
if (text) {
    insert(text, length);
    free(text);
}
```

| Function | |
| --- | --- |
| `int mos_clipboard_set(const char* text)` | Copies a text. `1` when done |
| `int mos_clipboard_set_n(const char* text, size_t length)` | The same with a length |
| `char* mos_clipboard_get(size_t* length)` | The text with a 0 at its end, or `NULL` when there is none. `free` it. `length` may be `NULL` |
| `size_t mos_clipboard_length(void)` | Its length, 0 when it is empty |
| `mos_clipboard_call(SYS_CLIPBOARD_CHANGES, 0, 0)` | A number that grows with every copy, to see whether another program copied something |

The text is at most `SYS_CLIPBOARD_MAX` (1 MiB); a longer one is refused and
leaves what was there. It is kept in memory only, until something else is
copied or the PC is shut down. **Every program can read it**, so don't copy
passwords. Pictures and files are not supported.
