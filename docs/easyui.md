# easyui

Buttons, sliders, text inputs, radio buttons and more for mosWM apps, in
one header. Include `easyui.h`.

easyui opens one window, keeps a list of widgets, draws them, and turns
mouse and keyboard events into callbacks. Text is smooth, anti-aliased
Inter drawn by the same OpenType renderer mosWM uses. Its colours follow
the MOSdesk theme picked in Settings > Appearance, and they change while
the app is running when the user picks another theme.

```c
#include "easyui.h"

static int label1;

static void clicked(int value) {
    easyui.settext(label1, "Thanks!");
}

int main(void) {
    easyui.init("Hello", 320, 160);
    int button1 = easyui.createbutton(20, 20, 200, 40, "Click me!");
    label1 = easyui.createlabel(20, 80, 280, 24, "Nobody clicked yet");
    easyui.recallfunc(button1, ONCLICK, clicked);
    return easyui.run();
}
```

Build it like any program (`./build.sh hello.c`), or open the **Widgets
(easyui)** sample in Run Studio. `examples/easyui-demo.c` uses every
widget.

## How it works

- **One object.** Every function is called through `easyui`:
  `easyui.createbutton(...)`, `easyui.setvalue(...)`. It is a constant
  structure of function pointers, so it works the same from C and C++.
- **Widgets are ints.** Each `create...` call returns a widget number (1 …
  128), or `0` if there was no room. Keep it in an `int` and pass it to the
  other calls. Calls with an invalid widget do nothing.
- **Coordinates** are pixels inside the window's content area: `(0, 0)` is
  the top-left corner below the title bar. Widgets are drawn in the order
  they were created, so create a panel before the widgets on it.
- **Callbacks** take one `int`, the event's value (see [Events](#events)).
  Register them with [`easyui.recallfunc`](#easyui-recallfunc). Inside a
  callback, [`easyui.current`](#easyui-current) says which widget fired, so
  one function can serve several widgets.
- **The main loop** is [`easyui.run`](#easyui-run). It handles events,
  runs timers, redraws only when something changed and sleeps until the
  next event or timer, so an app that nobody touches uses no processor
  time. Callbacks can change any widget; the window is repainted
  afterwards.
- **Memory.** Widgets live in a fixed table (`EASYUI_MAX_WIDGETS`, 128).
  Widget text holds up to 127 bytes. List and dropdown items are copied to
  the heap and freed by `clearitems` and `remove`.

## Several source files

The implementation is inside the header. In a program with more than one
`.c` file, include `easyui.h` normally in one file, and in every other file
write:

```c
#define EASYUI_NO_IMPLEMENTATION
#include "easyui.h"
```

## Events

Pass one of these to `recallfunc`. The short names (`ONCLICK`) are macros
for `EASYUI_ONCLICK` and friends; define `EASYUI_NO_SHORT_NAMES` before the
include if they clash with your own names.

| Event | When | Value passed to the callback |
| --- | --- | --- |
| `ONPRESS` | The left mouse button goes down on the widget, or Space/Enter is pressed while it has focus | `1` |
| `ONRELEASE` | The button comes up again after an `ONPRESS`, wherever the pointer is | `0` |
| `ONCLICK` | Pressed and released on the same widget | `0` |
| `ONCE` | Like `ONCLICK`, but only the first time; the callback is then removed | `0` |
| `ONCHANGE` | The widget's value changed, by the user or by `setvalue` | the new value (see below) |
| `ONSUBMIT` | Enter in a text input; Enter or a double-click in a list box | text length, or the item index |
| `ONHOVER` | The pointer moved onto the widget | `0` |
| `ONLEAVE` | The pointer moved off it | `0` |
| `ONFOCUS` | It got keyboard focus | `0` |
| `ONBLUR` | It lost keyboard focus | `0` |
| `ONKEY` | A key went down while it had focus (on `EASYUI_WINDOW`: any key) | `key \| (modifiers << 8)` |
| `ONDRAW` | Canvas only: draw your content now | `0` |
| `ONMOUSE` | Canvas only: the pointer moved over it, moved with a button held that was pressed on it, or a button changed. It does not repaint by itself: call `redraw` if something changed | the buttons held (bit 0 left, 1 right) |
| `ONFRAME` | Window only: about 60 times a second. The app never sleeps longer while it is set, so set it only while something moves, and remove it with `recallfunc(EASYUI_WINDOW, ONFRAME, 0)` | uptime in ms |
| `ONCLOSE` | Window only: the close button was clicked | `0` |
| `ONRESIZE` | Window only: the window changed size | the new width |
| `ONWHEEL` | Canvas only: the mouse wheel turned over it | `1` up, `-1` down |

`ONCHANGE` values by widget:

| Widget | Value |
| --- | --- |
| Slider, progress bar | The new value |
| Checkbox, toggle | `1` checked / on, `0` not |
| Radio button | `1` when it becomes selected, `0` when another in its group does |
| Text input | The text's new length (read the text with `gettext`) |
| Dropdown, list box | Index of the selected item |

Window events use `EASYUI_WINDOW` (`0`) as the widget:

```c
static void closing(int value) {
    easyui.messagebox("Not yet", "Save your work first.");   /* or easyui.quit() */
}
easyui.recallfunc(EASYUI_WINDOW, ONCLOSE, closing);
```

Without an `ONCLOSE` callback, clicking the close button ends `run()`.

## Keyboard

Click a widget or press Tab (Shift+Tab backwards) to give it focus; a ring
in the accent colour shows which one has it, once the keyboard was used.
[`easyui.keeptab`](#easyui-keeptab) gives Tab to an editor instead.

| Widget | Keys |
| --- | --- |
| Button, checkbox, toggle | Space or Enter clicks it |
| Radio button | Space selects; arrow keys move to the previous/next button of the same group and select it |
| Slider | Arrows step by `setstep` (default 1); Home and End jump to the ends |
| Text input | Typing, Backspace, Delete, Left, Right, Home, End; with Shift they select, with Ctrl Left and Right go by words. Ctrl+A selects all, Ctrl+C copies, Ctrl+X cuts, Ctrl+V pastes. Enter submits; Escape leaves the field |
| Dropdown | Space or Enter opens it; in the open list Up and Down move the mark, Enter chooses and Escape closes. Closed, Up and Down change the selection |
| List box | Up and Down move the selection; Enter submits |

The number pad types digits and signs, and its Enter is `EASYUI_KEY_ENTER`.

Key codes are USB HID usage codes. `easyui.h` defines the common ones:
`EASYUI_KEY_ENTER` (40), `_ESCAPE` (41), `_BACKSPACE` (42), `_TAB` (43),
`_SPACE` (44), `_HOME` (74), `_DELETE` (76), `_END` (77), `_RIGHT` (79),
`_LEFT` (80), `_DOWN` (81), `_UP` (82). Letters are 4 (`a`) … 29 (`z`).

## Theme

MOSdesk stores the chosen theme as an accent colour in
`0:/programs/mosdesk/settings.dat`. easyui reads it when the window opens
and again once a second, and repaints when it changes. Without MOSdesk
(no settings file), the accent is MOSdesk's default blue, `0xFF3DAEE9`.

The other colours match mosWM: the light palette of its dialogs and the
Settings app by default, or the dark palette of its menus and Files window
after [`easyui.setdarkmode(1)`](#easyui-setdarkmode).

| Theme | Accent |
| --- | --- |
| Blue | `0xFF59A6D8` |
| Teal | `0xFF48B8A5` |
| Copper | `0xFFD28C54` |
| Forest | `0xFF69A86A` |
| Rose | `0xFFD66B83` |
| Gold | `0xFFE1B64C` |

## Text

easyui draws text the way mosWM does:

- **Smooth text (normal).** `easyui_text.h` is a bundled copy of
  ttrend_outline, the anti-aliased OpenType/TrueType renderer mosWM uses
  (integer maths only, no libc). When the window opens, easyui loads the
  Inter fonts mosWM installs, `0:/programs/mosWM/assets/fonts/Inter-Regular.otf`
  and `Inter-Medium.otf`. Text size 1 is 12 px Inter Regular; size 2 and up
  is `8 × size` px Inter Medium, the same sizes mosWM uses for its own text.
  Text is proportional: wrapping, alignment and the text-input caret are
  measured with the real glyph widths.
- **Bitmap fallback.** If neither font can be read (mosWM is not installed,
  or the files are missing), or after
  [`easyui.setsmoothtext(0)`](#easyui-setsmoothtext), text uses the 8 × 8
  bitmap font mosWM falls back to, scaled by the text size.
- **Your own font.** [`easyui.loadfont`](#easyui-loadfont) loads any
  `.otf` or `.ttf` file instead.

Run Studio's preview has the same Inter files at the same path, so smooth
text looks the same there as on MOSdesk.

`include/easyui_text.h` is generated from MOSdesk's
`mosdesk/libraries/ttrend_outline` by `tools/bundle-ttrend.py`; do not edit
it by hand.

## Styling widgets

Every widget can have its own font, text size, text and background colour,
border, corner radius and padding:

```c
int save = easyui.createbutton(20, 20, 160, 44, "Save");
easyui.setfont(save, EASYUI_FONT_MEDIUM);
easyui.setfontsize(save, 18);                 /* 18 px text */
easyui.setbackground(save, 0xFF2E7D32);       /* green; hover and pressed shades follow */
easyui.setradius(save, 12);
easyui.setborder(save, 0xFF1B5E20, 2);
```

Pass `EASYUI_WINDOW` instead of a widget to set the default for every widget
that has no setting of its own (`setbackground(EASYUI_WINDOW, ...)` colours
the window itself):

```c
int mono = easyui.addfont("0:/programs/notes/Resources/Mono.ttf");
easyui.setfont(EASYUI_WINDOW, mono);          /* the whole app in Mono */
easyui.setfontsize(EASYUI_WINDOW, 14);
```

A widget's own setting wins over the window's, which wins over the theme.
`0` (colours, `setfontsize`) or `-1` (`setborder` width, `setradius`,
`setpadding`) goes back to the default. [`easyui.copystyle`](#easyui-copystyle)
gives one widget another's whole style.

| Call | Buttons | Labels | Text inputs, lists, dropdowns, panels | Others |
| --- | --- | --- | --- | --- |
| `setfont`, `setfontsize` | label | text | text and rows | label text; canvases' `drawtext` |
| `settextcolor` | label | text | text | label text |
| `setbackground` | fill | box behind the text | fill | box behind (checkbox, radio, toggle, image, canvas); track (slider, progress) |
| `setborder`, `setradius` | outline, corners | outline, corners | outline, corners | outline, corners |
| `setpadding` | text inset (8) | text inset (0) | text inset (8, rows 10) | space before the box |

## Looks: Modern and 2000s Aero

When the user picks **2000s Aero** under Settings > Appearance > Window
style, easyui windows follow it: grey glass push buttons that turn light
blue on hover, Windows 7 style check boxes, radio buttons, sunken text
fields, a green progress bar, blue list selections and a white message box
over a grey button strip. Like the accent colour, it changes while the app
runs. [`easyui.setlook`](#easyui-setlook) fixes one look for an app.

## File and folder pickers

[`easyui.pickfile`](#easyui-pickfile), [`easyui.savefile`](#easyui-savefile)
and [`easyui.pickfolder`](#easyui-pickfolder) open a dialog over the window,
in the current look: Home, its Documents, Pictures and Desktop folders and
System on the left; Home, System and Up buttons and the current folder on
top; the folder's contents in the middle (folders first); a name field and
Cancel / Open (Save, Select) at the bottom. They return at once; the
callback runs when the user is done, with `1` for a choice and `0` for
Cancel or Escape, and [`easyui.pickedpath`](#easyui-pickedpath) gives the
path.

```c
static void opened(int chosen) {
    if (chosen) load_document(easyui.pickedpath());
}
easyui.pickfile("Open a note", 0, "txt;md", opened);
```

| Keys | |
| --- | --- |
| Up, Down | Move the selection |
| Enter | Open the selected folder, or choose (same as the main button) |
| Backspace | Up one folder (in the save dialog: edit the name) |
| Escape | Cancel |
| Double-click | Open a folder, or choose a file |

While a picker is up the window's widgets ignore input; timers and
`ONFRAME` keep running. One picker at a time.

The save dialog selects the name without its ending, and asks for a second
Save before it returns the name of a file that exists.

## An app with a toolbar and a start page

Most MOSdesk apps have the same parts: a toolbar along the top, and a start
page while nothing is open.

```c
static int start, save;

static void opened(int chosen) {
    if (!chosen) return;
    load(easyui.pickedpath());
    easyui.setvisible(start, 0);
    easyui.setenabled(save, 1);
}
static void open_file(int v) { easyui.pickfile("Open a note", 0, "txt", opened); }
static void recent(int row)  { load(easyui.getitem(start, row)); }

int bar = easyui.createtoolbar();
easyui.addtool(bar, EASYUI_ICON_OPEN, "Open", open_file);
save = easyui.addtool(bar, EASYUI_ICON_SAVE, "Save", save_file);
easyui.setenabled(save, 0);

start = easyui.createstartpage(EASYUI_ICON_TEXT, "Open a note",
                               "Notes are .txt files.", "Open note");
easyui.recallfunc(start, ONCLICK, open_file);    /* its button */
easyui.recallfunc(start, ONCHANGE, recent);      /* a file in its list */
easyui.additem(start, "0:/users/ann/Documents/todo.txt");
```

## Limits

| Limit | Value |
| --- | --- |
| Widgets | `EASYUI_MAX_WIDGETS` (128) |
| Fonts from `addfont` | `EASYUI_MAX_FONTS` (8) |
| Picker paths | `EASYUI_PATH_MAX` - 1 (255) bytes; 256 entries per folder |
| Widget text | `EASYUI_TEXT_MAX` - 1 (127) bytes |
| Timers | `EASYUI_MAX_TIMERS` (8) |
| Windows | One per program |
| Text | Inter via the OpenType renderer (8 × 8 bitmap fallback); ASCII from the keyboard. No kerning or right-to-left text |

## `easyui.init`

```c
int easyui.init(const char* title, int width, int height);
```

Opens the app's window and loads the MOSdesk theme. Call it before
creating any widget.

| Parameter | Description |
| --- | --- |
| `title` | Title bar text (63 bytes at most) |
| `width`, `height` | Content size in pixels, at least 64 × 48 |

**Returns** `1`, or `0` if the window could not be created (no window
manager running, or out of memory). Calling it again does nothing and
returns `1`.

**Example**

```c
if (!easyui.init("Notes", 480, 320)) {
    mos_puts("Start MOSdesk first\n");
    return 1;
}
```

## `easyui.run`

```c
int easyui.run(void);
```

Runs the app until the window is closed or [`easyui.quit`](#easyui-quit)
is called, then closes the window.

**Returns** `0`, so `return easyui.run();` ends `main` with exit code 0.

**Notes** Each frame handles all pending window events, polls the theme,
runs due timers, fires `ONFRAME`, repaints if anything changed and then
sleeps until something happens (16 ms at most while `ONFRAME` is set). When
another thread of the program changes widgets, it looks every 16 ms.

## `easyui.update`

```c
int easyui.update(void);
```

One frame of [`easyui.run`](#easyui-run) without the sleep, for programs
with their own loop. [`easyui.wait`](#easyui-wait) is the sleep.

**Returns** `1` while the app should keep running, `0` once it is closing.

**Example**

```c
while (easyui.update()) {
    simulate_step();
    mos_sleep(10);
}
```

## `easyui.quit`

```c
void easyui.quit(void);
```

Makes `run()` return (and `update()` return 0) after the current frame.

## `easyui.settitle`

```c
void easyui.settitle(const char* title);
```

Changes the window's title.

## `easyui.width`

```c
int easyui.width(void);
```

**Returns** the current content width. It changes when the user resizes
the window.

## `easyui.height`

```c
int easyui.height(void);
```

**Returns** the current content height.

## `easyui.window`

```c
uint32_t easyui.window(void);
```

**Returns** the mosWM window ID, for calls from `window.h` such as
[`mos_window_set_flags`](windows.md#mos_window_set_flags).

**Example**

```c
mos_window_set_resizable(easyui.window(), false);   /* fixed-size window */
```

## `easyui.redraw`

```c
void easyui.redraw(void);
```

Asks for a repaint on the next frame. Only needed after changing something
easyui cannot see, such as the pixels behind an image widget or the state a
canvas draws.

## `easyui.setdarkmode`

```c
void easyui.setdarkmode(int on);
```

Switches between the light palette (default) and the dark one. The accent
colour is unchanged.

**Example**

```c
easyui.recallfunc(dark_toggle, ONCHANGE, easyui.setdarkmode);
```

## `easyui.setaccent`

```c
void easyui.setaccent(uint32_t argb);
```

Uses `argb` as the accent colour instead of MOSdesk's. Pass `0` to follow
MOSdesk again.

## `easyui.accent`

```c
uint32_t easyui.accent(void);
```

**Returns** the accent colour in use, as `0xFFRRGGBB`. Use it to draw your
own content in the theme colour.

## `easyui.theme`

```c
const easyui_theme_t* easyui.theme(void);
```

**Returns** every colour easyui is using. The structure is read-only.

| Field | Used for |
| --- | --- |
| `background` | Window content |
| `surface` | Text inputs, lists, panels, slider knobs |
| `border` | Outlines and separators |
| `text`, `muted` | Normal text; placeholders and panel titles |
| `button`, `button_hover`, `button_pressed` | Secondary buttons and dropdowns |
| `accent`, `accent_hover`, `accent_pressed`, `accent_text` | Primary buttons, selection, focus rings; text on accent |
| `track` | Slider, progress and toggle tracks |
| `disabled`, `disabled_text` | Disabled widgets |
| `danger` | `EASYUI_DANGER` buttons |

**Example**

```c
easyui.fillrect(x, y, w, h, easyui.theme()->surface);
```

## `easyui.loadfont`

```c
int easyui.loadfont(const char* path, int bold);
```

Loads an OpenType (`.otf`, CFF outlines) or TrueType (`.ttf`) font file
and uses it for every widget.

| Parameter | Description |
| --- | --- |
| `path` | Font file, for example a resource of your app: `"0:/programs/myapp/Resources/Font.ttf"` |
| `bold` | `0` for size-1 text, `1` for size 2 and larger. Load the same file into both to use one face everywhere |

**Returns** `1`, or `0` if the file could not be read or is not a font the
renderer understands (CID-keyed CFF, variable or colour fonts). The font
already loaded stays in use when it fails.

**Notes** Call it after `init`, which has already loaded Inter. The file
is read into the heap and kept for the life of the program.

**Example**

```c
if (!easyui.loadfont("0:/programs/notes/Resources/Mono.ttf", 0))
    mos_puts("using Inter\n");
```

## `easyui.setsmoothtext`

```c
void easyui.setsmoothtext(int on);
```

`0` draws every text with the 8 × 8 bitmap font even when a font is
loaded (for a retro look, or pixel-exact layouts); `1` (the default) goes
back to smooth text.

## `easyui.smoothtext`

```c
int easyui.smoothtext(void);
```

**Returns** `1` if text is being drawn with an outline font, `0` if it is
using the bitmap fallback.

**Example**

```c
if (!easyui.smoothtext()) easyui.settext(status, "Install mosWM for nicer text");
```

## `easyui.createbutton`

```c
int easyui.createbutton(int x, int y, int w, int h, const char* text);
```

A push button. By default it is filled with the accent colour; see
[`easyui.setstyle`](#easyui-setstyle) for the other styles.

| Parameter | Description |
| --- | --- |
| `x`, `y`, `w`, `h` | Bounds |
| `text` | Label, centred; wraps onto several lines if it is too wide |

**Returns** the widget, or `0`.

**Events** `ONPRESS`, `ONRELEASE`, `ONCLICK`, `ONCE`, `ONHOVER`,
`ONLEAVE`, `ONFOCUS`, `ONBLUR`, `ONKEY`.

**Example**

```c
int save = easyui.createbutton(20, 20, 120, 36, "Save");
easyui.recallfunc(save, ONCLICK, save_file);
```

## `easyui.createlabel`

```c
int easyui.createlabel(int x, int y, int w, int h, const char* text);
```

Text. It wraps at word boundaries to fit `w`, and `\n` starts a new line;
the block is centred vertically in `h`. Change it with `settext`, its
colour with `setcolor`, its size with `settextsize` and its alignment with
`setalign`.

**Returns** the widget, or `0`.

**Notes** Labels get `ONCLICK` too, which makes them usable as links.

## `easyui.createslider`

```c
int easyui.createslider(int x, int y, int w, int h, int min, int max, int value);
```

A slider. It is horizontal, or vertical when `h` is greater than `w`
(the top is `max`).

| Parameter | Description |
| --- | --- |
| `min`, `max` | Range |
| `value` | Starting value, clamped to the range |

**Returns** the widget, or `0`.

**Events** `ONCHANGE` with the new value whenever it moves (dragging,
clicking the track, the mouse wheel, arrow keys or `setvalue`), plus
`ONPRESS` / `ONRELEASE` around a drag.

**Example**

```c
static void volume_changed(int value) { set_volume(value); }

int vol = easyui.createslider(20, 60, 200, 24, 0, 100, 50);
easyui.recallfunc(vol, ONCHANGE, volume_changed);
easyui.setstep(vol, 5);   /* arrow keys and wheel move by 5 */
```

## `easyui.createcheckbox`

```c
int easyui.createcheckbox(int x, int y, int w, int h, const char* text, int checked);
```

A checkbox with a label to its right. Clicking anywhere on the widget
toggles it.

**Returns** the widget, or `0`. Read the state with `getvalue` (`1` or
`0`).

**Events** `ONCHANGE` (`1` / `0`), `ONCLICK`.

## `easyui.createradio`

```c
int easyui.createradio(int x, int y, int w, int h, const char* text, int group);
```

A radio button. Radio buttons with the same `group` number exclude each
other: selecting one clears the others. The first one created in a group
starts selected.

| Parameter | Description |
| --- | --- |
| `group` | Any number you choose; one per set of choices |

**Returns** the widget, or `0`.

**Events** `ONCHANGE` with `1` on the button that became selected and `0`
on the one that was cleared.

**Example**

```c
static int small, medium, large;

static void size_picked(int selected) {
    if (!selected) return;                  /* ignore the one being cleared */
    int w = easyui.current();
    set_size(w == small ? 1 : w == medium ? 2 : 3);
}

small  = easyui.createradio(20, 20, 120, 24, "Small", 1);
medium = easyui.createradio(20, 48, 120, 24, "Medium", 1);
large  = easyui.createradio(20, 76, 120, 24, "Large", 1);
easyui.recallfunc(small, ONCHANGE, size_picked);
easyui.recallfunc(medium, ONCHANGE, size_picked);
easyui.recallfunc(large, ONCHANGE, size_picked);
```

## `easyui.createtoggle`

```c
int easyui.createtoggle(int x, int y, int w, int h, const char* text, int on);
```

An on/off switch with a label. Behaves like a checkbox.

**Returns** the widget, or `0`.

**Events** `ONCHANGE` (`1` / `0`), `ONCLICK`.

## `easyui.createtextinput`

```c
int easyui.createtextinput(int x, int y, int w, int h, const char* placeholder);
```

A one-line text field. `placeholder` is shown in grey while the field is
empty and not focused.

**Returns** the widget, or `0`.

**Events** `ONCHANGE` after every edit (value: the new length),
`ONSUBMIT` when Enter is pressed (value: the length), `ONFOCUS`, `ONBLUR`,
`ONKEY`.

**Notes**

- Typing uses a US keyboard layout. Text is limited to 127 bytes, or less
  with [`easyui.setmaxlength`](#easyui-setmaxlength).
- [`easyui.setpassword`](#easyui-setpassword) shows `*` instead of the
  characters.
- Read the text with `gettext`, change it with `settext`.

**Example**

```c
static int search;

static void run_search(int length) {
    if (length) find(easyui.gettext(search));
}

search = easyui.createtextinput(20, 20, 260, 32, "Search");
easyui.recallfunc(search, ONSUBMIT, run_search);
```

## `easyui.createprogress`

```c
int easyui.createprogress(int x, int y, int w, int h, int max);
```

A progress bar from 0 to `max`. Set it with `setvalue`; change the range
with `setrange`.

**Returns** the widget, or `0`.

**Example**

```c
int bar = easyui.createprogress(20, 20, 300, 10, total_files);
...
easyui.setvalue(bar, files_done);
```

## `easyui.createdropdown`

```c
int easyui.createdropdown(int x, int y, int w, int h);
```

A drop-down list. Add choices with `additem`. Until one is selected it
shows its text (`"Choose..."`; change it with `settext`). Clicking opens a
list of up to 8 rows below it (above, if there is more room), which scrolls
with the wheel and shows a check mark at the selected item.

**Returns** the widget, or `0`. `getvalue` is the selected index (`-1` for
none) and `gettext` the selected item's text.

**Events** `ONCHANGE` with the selected index.

**Example**

```c
int lang = easyui.createdropdown(20, 20, 200, 30);
easyui.additem(lang, "English");
easyui.additem(lang, "Svenska");
easyui.setvalue(lang, 0);
easyui.recallfunc(lang, ONCHANGE, language_changed);
```

## `easyui.createlistbox`

```c
int easyui.createlistbox(int x, int y, int w, int h);
```

A scrolling list. Add rows with `additem`. Clicking a row selects it; the
wheel scrolls.

**Returns** the widget, or `0`. `getvalue` is the selected index (`-1` for
none).

**Events** `ONCHANGE` with the selected index, `ONSUBMIT` with the index
on a double-click or Enter.

**Example**

```c
static int files;

static void open_file(int index) { open(easyui.getitem(files, index)); }

files = easyui.createlistbox(20, 20, 240, 200);
for (long i = 0; i < n; i++) easyui.additem(files, entries[i].name);
easyui.recallfunc(files, ONSUBMIT, open_file);
```

## `easyui.createpanel`

```c
int easyui.createpanel(int x, int y, int w, int h, const char* title);
```

A rounded box with an optional title in its top-left corner, for grouping
widgets. Create it before the widgets that sit on it. `setcolor` changes
its fill.

**Returns** the widget, or `0`.

## `easyui.createimage`

```c
int easyui.createimage(int x, int y, int w, int h, const uint32_t* pixels,
                       int image_w, int image_h);
```

Shows an ARGB8888 image, scaled to `w × h`. Pixels with alpha below 255
are blended.

| Parameter | Description |
| --- | --- |
| `pixels` | `image_w × image_h` pixels, row by row. Not copied: keep the buffer alive while the widget exists |
| `image_w`, `image_h` | Image size |

**Returns** the widget, or `0`.

**Notes** After changing the pixels, call `easyui.redraw()`. Images get
`ONCLICK`, `ONPRESS` and the hover events.

## `easyui.createcanvas`

```c
int easyui.createcanvas(int x, int y, int w, int h);
```

An area you draw yourself. Its `ONDRAW` callback runs whenever the window
is repainted, with drawing clipped to the canvas. Use the drawing calls
below, in window coordinates.

**Returns** the widget, or `0`.

**Example**

```c
static int chart;

static void draw_chart(int value) {
    int x = easyui.getx(chart), y = easyui.gety(chart), h = easyui.getheight(chart);
    for (int i = 0; i < 10; i++)
        easyui.fillrect(x + i * 20, y + h - data[i], 16, data[i], easyui.accent());
}

chart = easyui.createcanvas(20, 20, 200, 120);
easyui.recallfunc(chart, ONDRAW, draw_chart);
```

## `easyui.createseparator`

```c
int easyui.createseparator(int x, int y, int w);
```

A one-pixel horizontal line in the border colour.

**Returns** the widget, or `0`.

## `easyui.remove`

```c
void easyui.remove(int widget);
```

Deletes a widget and frees its items. Its number may be reused by the next
`create...` call.

## `easyui.recallfunc`

```c
int easyui.recallfunc(int widget, int event, easyui_callback fn);
```

Sets the function called when `event` happens on `widget`. Each widget has
one callback per event; registering again replaces it.

| Parameter | Description |
| --- | --- |
| `widget` | A widget, or `EASYUI_WINDOW` (0) for window events |
| `event` | One of the [events](#events) |
| `fn` | `void fn(int value)`, or `NULL` to remove the callback |

**Returns** `1`, or `0` for an unknown widget or event.

**Example**

```c
static void pressed(int v)  { easyui.settext(status, "Holding..."); }
static void released(int v) { easyui.settext(status, "Let go"); }

int button1 = easyui.createbutton(0, 0, 200, 100, "Click me!");
easyui.recallfunc(button1, ONPRESS, pressed);
easyui.recallfunc(button1, ONRELEASE, released);
```

## `easyui.current`

```c
int easyui.current(void);
```

**Returns** the widget whose callback is running (`0` for window events
and timers).

**Example**

```c
static void digit(int v) { append(easyui.gettext(easyui.current())); }

for (int i = 0; i < 10; i++) {
    char t[2] = { (char)('0' + i), 0 };
    easyui.recallfunc(easyui.createbutton(20 + i * 44, 20, 40, 40, t), ONCLICK, digit);
}
```

## `easyui.settext`

```c
void easyui.settext(int widget, const char* text);
```

Changes the text of a button, label, checkbox, radio button, toggle, text
input (the cursor moves to the end), panel title or the dropdown's
"nothing selected" text. Longer text is cut at 127 bytes. Does not fire
`ONCHANGE`.

## `easyui.gettext`

```c
const char* easyui.gettext(int widget);
```

**Returns** the widget's text; for a dropdown or list box, the selected
item's text. The pointer stays valid until the text changes. An invalid
widget returns `""`.

## `easyui.setvalue`

```c
void easyui.setvalue(int widget, int value);
```

Sets the value: a slider or progress bar position (clamped to the range),
a checkbox or toggle (`0` / `1`), a radio button (`1` selects it), or the
selected index of a dropdown or list box (`-1` for none). Fires `ONCHANGE`
if the value changed.

## `easyui.getvalue`

```c
int easyui.getvalue(int widget);
```

**Returns** the value described under `setvalue`.

## `easyui.setrange`

```c
void easyui.setrange(int widget, int min, int max);
```

Changes a slider's or progress bar's range and clamps its value into it.

## `easyui.setstep`

```c
void easyui.setstep(int widget, int step);
```

How far a slider moves per arrow key or wheel notch, and what dragging
snaps to. Default `1`.

## `easyui.additem`

```c
int easyui.additem(int widget, const char* text);
```

Adds a row to a dropdown or list box. The text is copied.

**Returns** the new item's index, or `-1` if memory ran out.

## `easyui.clearitems`

```c
void easyui.clearitems(int widget);
```

Removes every item and clears the selection (to `-1`).

## `easyui.getitem`

```c
const char* easyui.getitem(int widget, int index);
```

**Returns** an item's text, or `""` for an index out of range.

## `easyui.itemcount`

```c
int easyui.itemcount(int widget);
```

**Returns** the number of items.

## `easyui.setenabled`

```c
void easyui.setenabled(int widget, int enabled);
```

Disables (`0`) or enables (`1`) a widget. A disabled widget is drawn grey,
cannot get focus and ignores clicks and keys.

## `easyui.setvisible`

```c
void easyui.setvisible(int widget, int visible);
```

Hides (`0`) or shows (`1`) a widget. Hidden widgets get no events.

**Example**

```c
/* simple tabs: show one page's widgets at a time */
for (int i = 0; i < page1_count; i++) easyui.setvisible(page1[i], tab == 0);
```

## `easyui.setposition`

```c
void easyui.setposition(int widget, int x, int y);
```

Moves a widget.

## `easyui.setsize`

```c
void easyui.setsize(int widget, int width, int height);
```

Resizes a widget.

## `easyui.setanchor`

```c
void easyui.setanchor(int widget, uint32_t anchors);
```

Says which window edges the widget keeps its distance to when the window
is resized. The default is `EASYUI_ANCHOR_LEFT | EASYUI_ANCHOR_TOP`: it
stays put.

| Anchors | Effect when the window grows |
| --- | --- |
| `RIGHT` | Moves right with the right edge |
| `LEFT \| RIGHT` | Stretches horizontally |
| `BOTTOM` | Moves down with the bottom edge |
| `TOP \| BOTTOM` | Stretches vertically |

(Each name is prefixed with `EASYUI_ANCHOR_`.) The distances are measured
when `setanchor` is called.

**Example**

```c
int ok = easyui.createbutton(easyui.width() - 110, easyui.height() - 46, 90, 32, "OK");
easyui.setanchor(ok, EASYUI_ANCHOR_RIGHT | EASYUI_ANCHOR_BOTTOM);   /* stays in the corner */
```

## `easyui.setcolor`

```c
void easyui.setcolor(int widget, uint32_t argb);
```

Gives one widget its own colour: the accent of a button, slider, checkbox,
radio, toggle, progress bar, list or dropdown; the text colour of a label;
the fill of a panel. Pass `0` to go back to the theme.

## `easyui.settextsize`

```c
void easyui.settextsize(int widget, int size);
```

Text size, 1 … 8. With smooth text, size 1 is 12 px Inter Regular and
size `n` (2 and up) is `8 × n` px Inter Medium, as in mosWM. With the
bitmap font, each size is `8 × n` pixels tall. Checkbox, radio and toggle
boxes and list rows grow with it.

**Example**

```c
int title = easyui.createlabel(20, 10, 300, 30, "Settings");
easyui.settextsize(title, 2);
```

## `easyui.setalign`

```c
void easyui.setalign(int widget, int align);
```

`EASYUI_ALIGN_LEFT`, `EASYUI_ALIGN_CENTER` or `EASYUI_ALIGN_RIGHT`, for
labels and buttons. Buttons are centred by default, labels left-aligned.

## `easyui.setstyle`

```c
void easyui.setstyle(int widget, int style);
```

A button's look:

| Style | Look |
| --- | --- |
| `EASYUI_PRIMARY` | Filled with the accent colour (default) |
| `EASYUI_SECONDARY` | Grey, like mosWM's Cancel buttons |
| `EASYUI_DANGER` | Red, for destructive actions |
| `EASYUI_FLAT` | No background until hovered; accent-coloured text |

**Example**

```c
easyui.setstyle(cancel, EASYUI_SECONDARY);
easyui.setstyle(delete_button, EASYUI_DANGER);
```

## `easyui.setpassword`

```c
void easyui.setpassword(int widget, int hidden);
```

Shows a text input's characters as `*` when `hidden` is `1`.

## `easyui.setmaxlength`

```c
void easyui.setmaxlength(int widget, int length);
```

The most characters a text input accepts, at most 127.

## `easyui.setimage`

```c
void easyui.setimage(int widget, const uint32_t* pixels, int image_w, int image_h);
```

Changes an image widget's pixels.

## `easyui.setfocus`

```c
void easyui.setfocus(int widget);
```

Gives a widget keyboard focus (`0` removes focus). Useful to put the cursor
in a text input when the window opens.

## `easyui.focused`

```c
int easyui.focused(void);
```

**Returns** the widget with keyboard focus, or `0`.

## `easyui.type`

```c
int easyui.type(int widget);
```

**Returns** the kind of widget: `EASYUI_BUTTON`, `EASYUI_LABEL`,
`EASYUI_SLIDER`, `EASYUI_CHECKBOX`, `EASYUI_RADIO`, `EASYUI_TOGGLE`,
`EASYUI_TEXTINPUT`, `EASYUI_PROGRESS`, `EASYUI_DROPDOWN`,
`EASYUI_LISTBOX`, `EASYUI_PANEL`, `EASYUI_IMAGE`, `EASYUI_CANVAS`,
`EASYUI_SEPARATOR`, or `EASYUI_NONE` for an invalid one.

## `easyui.getx`

```c
int easyui.getx(int widget);
```

**Returns** the widget's left edge. `gety`, `getwidth` and `getheight`
return the rest of its bounds, which change when anchors move it.

## `easyui.gety`

```c
int easyui.gety(int widget);
```

**Returns** the widget's top edge.

## `easyui.getwidth`

```c
int easyui.getwidth(int widget);
```

**Returns** the widget's width.

## `easyui.getheight`

```c
int easyui.getheight(int widget);
```

**Returns** the widget's height.

## `easyui.settimer`

```c
int easyui.settimer(int interval_ms, easyui_callback fn);
```

Calls `fn` every `interval_ms` milliseconds while `run()` (or `update()`)
is running. The value passed is the timer number.

**Returns** a timer number (1 … 8), or `0` if all timers are in use.

**Notes** Timers run between frames, so their resolution is about 16 ms.
The window is repainted after each one, unless it called
[`easyui.unchanged`](#easyui-unchanged).
To run something once, stop the timer in its own callback.

**Example**

```c
static int clock_label;

static void tick(int timer) {
    char t[16];
    format_time(t, mos_uptime() / 1000);
    easyui.settext(clock_label, t);
}

easyui.settimer(1000, tick);
```

## `easyui.stoptimer`

```c
void easyui.stoptimer(int timer);
```

Stops a timer from `settimer`.

**Example**

```c
static void once_later(int timer) {
    easyui.stoptimer(timer);
    easyui.settext(status, "Ready");
}
easyui.settimer(2000, once_later);
```

## `easyui.messagebox`

```c
void easyui.messagebox(const char* title, const char* text);
```

Shows a message over the window with an OK button. It returns at once;
while the message is up, the window's widgets ignore input. OK, Enter,
Space or Escape closes it.

| Parameter | Description |
| --- | --- |
| `title` | Heading, up to 63 bytes |
| `text` | Message, up to 255 bytes, word-wrapped |

## `easyui.alert`

```c
void easyui.alert(int kind, const char* title, const char* text);
```

`easyui.messagebox` with an icon that says what kind of message it is.
Limits and keys are the same.

| `kind` | Icon |
| --- | --- |
| `EASYUI_ALERT_MESSAGE` | Blue circle with an "i" |
| `EASYUI_ALERT_WARNING` | Yellow triangle with an exclamation mark |
| `EASYUI_ALERT_ERROR` | Red circle with a cross |
| `EASYUI_ALERT_CRASH` | A window with a red cross |

```c
if (!save(path)) easyui.alert(EASYUI_ALERT_ERROR, "Could not save the file", path);
```

For a pop-up in a window of its own, also from a program without a window,
see [Pop-ups](popup.md).

## `easyui.drawalerticon`

```c
void easyui.drawalerticon(int kind, int x, int y, int size);
```

Draws the icon of an alert, `size` pixels square, from a canvas's `ONDRAW`.

## `easyui.pixels`

```c
uint32_t* easyui.pixels(void);
```

**Returns** the window's ARGB8888 pixel buffer, `easyui.width()` pixels
per row. easyui repaints it completely each time something changes, so
draw from a canvas's `ONDRAW` rather than writing here directly.

## `easyui.fillrect`

```c
void easyui.fillrect(int x, int y, int w, int h, uint32_t argb);
```

Fills a rectangle. Colours with alpha below 255 are blended. Like all the
drawing calls, it is clipped to the window (and to the canvas inside
`ONDRAW`).

## `easyui.drawrect`

```c
void easyui.drawrect(int x, int y, int w, int h, uint32_t argb);
```

Draws a one-pixel rectangle outline.

## `easyui.fillroundrect`

```c
void easyui.fillroundrect(int x, int y, int w, int h, int radius, uint32_t argb);
```

Fills a rectangle with rounded corners.

## `easyui.fillcircle`

```c
void easyui.fillcircle(int cx, int cy, int radius, uint32_t argb);
```

Fills a circle centred on `(cx, cy)`.

## `easyui.drawline`

```c
void easyui.drawline(int x1, int y1, int x2, int y2, uint32_t argb);
```

Draws a one-pixel line.

## `easyui.drawtext`

```c
void easyui.drawtext(int x, int y, const char* text, uint32_t argb, int size);
```

Draws text with its top-left corner at `(x, y)`, in the same font as the
widgets (blended onto what is underneath). `\n` starts a new line one line
height lower.

## `easyui.textwidth`

```c
int easyui.textwidth(const char* text, int size);
```

**Returns** the width in pixels of the longest line of `text` at `size`.

**Example**

```c
int w = easyui.textwidth(msg, 1);
easyui.drawtext(x + (cw - w) / 2, y + 10, msg, easyui.theme()->text, 1);
```

## `easyui.drawpixels`

```c
void easyui.drawpixels(int x, int y, const uint32_t* pixels, int w, int h);
```

Copies a `w × h` ARGB8888 image with its top-left at `(x, y)`, blending
pixels that are not opaque.

## `easyui.addfont`

```c
int easyui.addfont(const char* path);
```

Loads another OpenType (`.otf`) or TrueType (`.ttf`) font for
[`easyui.setfont`](#easyui-setfont), next to the Inter fonts.

**Returns** the font's number (`EASYUI_FONT_CUSTOM` and up), or `0` if the
file could not be read or used, or 8 fonts are already loaded.

## `easyui.setfont`

```c
void easyui.setfont(int widget, int font);
```

The font a widget's text is drawn in:

| Font | |
| --- | --- |
| `EASYUI_FONT_DEFAULT` | By text size: Inter Regular at size 1, Inter Medium above (the default) |
| `EASYUI_FONT_REGULAR` | Inter Regular |
| `EASYUI_FONT_MEDIUM` | Inter Medium, for bolder text |
| `EASYUI_FONT_BITMAP` | The 8 × 8 bitmap font |
| a number from `addfont` | That font |

`EASYUI_WINDOW` sets the font of every widget that has none of its own.

## `easyui.setfontsize`

```c
void easyui.setfontsize(int widget, int pixels);
```

Text height in pixels, 6 … 128, for any size between the steps of
[`settextsize`](#easyui-settextsize). Whichever of the two was called last
applies; `0` goes back to the text size. With the bitmap font the size is
rounded down to a multiple of 8 (at least 8). Check, radio and toggle boxes and list rows
grow with it.

## `easyui.settextcolor`

```c
void easyui.settextcolor(int widget, uint32_t argb);
```

The colour of a widget's text (a button's label, a label's text, a text
input's characters ...). `0` goes back to the theme. Disabled widgets keep
the theme's disabled colour.

## `easyui.setbackground`

```c
void easyui.setbackground(int widget, uint32_t argb);
```

A widget's fill (see the table in [Styling widgets](#styling-widgets)).
Buttons derive their hover and pressed shades from it and pick black or
white text to suit. On `EASYUI_WINDOW` it is the window's background. `0`
goes back to the theme.

## `easyui.setborder`

```c
void easyui.setborder(int widget, uint32_t argb, int width);
```

Draws an outline `width` pixels thick (at most 16) along the widget's edge,
following its corner radius. Width `0` means no outline; `-1` goes back to
the widget's own look. A colour of `0` uses the theme's border colour.

## `easyui.setradius`

```c
void easyui.setradius(int widget, int radius);
```

Corner radius in pixels of the widget's box (buttons, text inputs, lists,
panels, progress bars, dropdowns, and the background or border of the
others). `-1` goes back to the default.

## `easyui.setpadding`

```c
void easyui.setpadding(int widget, int pixels);
```

Space between a widget's edge and its text. `-1` goes back to the default.

## `easyui.copystyle`

```c
void easyui.copystyle(int to, int from);
```

Gives widget `to` the font, sizes, colours, border, radius, padding,
alignment and button style of `from`.

**Example**

```c
int ok = easyui.createbutton(20, 20, 100, 36, "OK");
easyui.setfontsize(ok, 16);
easyui.setradius(ok, 18);
int cancel = easyui.createbutton(130, 20, 100, 36, "Cancel");
easyui.copystyle(cancel, ok);
easyui.setstyle(cancel, EASYUI_SECONDARY);
```

## `easyui.drawtextfont`

```c
void easyui.drawtextfont(int x, int y, const char* text, uint32_t argb, int font, int pixels);
```

Like [`easyui.drawtext`](#easyui-drawtext), in a given font
(`EASYUI_FONT_...` or a number from `addfont`) and pixel size. For
canvases.

## `easyui.textwidthfont`

```c
int easyui.textwidthfont(const char* text, int font, int pixels);
```

**Returns** the width of `text` in that font and size.

## `easyui.setlook`

```c
void easyui.setlook(int look);
```

`EASYUI_LOOK_AUTO` (the default) follows MOSdesk's window style;
`EASYUI_LOOK_MODERN`, `EASYUI_LOOK_AERO` or `EASYUI_LOOK_LIQUID` keeps one
look whatever the user picks.

The modern look is lightly tinted by the colour theme picked in Settings >
Appearance. The Liquid Glass look is dark frosted glass: the window
background is see-through and mosWM shows its blurred glass behind it, so
draw your own backgrounds with some transparency if you want the glass to
show through them too.

## `easyui.look`

```c
int easyui.look(void);
```

**Returns** the look in use: `EASYUI_LOOK_MODERN`, `EASYUI_LOOK_AERO` or
`EASYUI_LOOK_LIQUID`.

## `easyui.pickfile`

```c
int easyui.pickfile(const char* title, const char* folder, const char* extensions,
                    easyui_callback done);
```

Asks the user for a file to open.

| Parameter | Description |
| --- | --- |
| `title` | Dialog title, or `NULL` for "Open a file" |
| `folder` | Folder to start in, or `NULL` for the user's home |
| `extensions` | Files to offer, separated by `;` (`"txt;md"`), or `NULL` for all |
| `done` | `void done(int chosen)`: `1` with a file, `0` if cancelled |

**Returns** `1`, or `0` if a picker is already open or there is no window.

## `easyui.savefile`

```c
int easyui.savefile(const char* title, const char* folder, const char* name,
                    easyui_callback done);
```

Asks where to save, with `name` (or `NULL`) already typed in. Clicking a
file takes its name. The chosen path may be an existing file; ask before
replacing it if that matters.

## `easyui.pickfolder`

```c
int easyui.pickfolder(const char* title, const char* folder, easyui_callback done);
```

Asks for a folder. Select chooses the folder selected in the list, or the
one shown when none is.

## `easyui.pickedpath`

```c
const char* easyui.pickedpath(void);
```

**Returns** the full path from the last picker (`"0:/users/ann/notes.txt"`),
or `""` after Cancel.

## `easyui.mouse`

```c
void easyui.mouse(int* x, int* y, int* buttons);
```

The pointer in window coordinates (`-1, -1` when it is outside the
window) and its buttons (bit 0 = left). Any argument may be `NULL`. Useful
in a canvas's `ONPRESS` or `ONMOUSE` to see where a click landed or to
follow a drag.

## `easyui.wait`

```c
void easyui.wait(int max_ms);
```

Sleeps until `update()` has something to do, `max_ms` at most: an event, a
timer, the text cursor. For programs with their own loop:

```c
while (easyui.update()) easyui.wait(60000);     /* what easyui.run() does */
```

## `easyui.createtoolbar`

```c
int easyui.createtoolbar(void);
int easyui.addtool(int toolbar, int icon, const char* text, easyui_callback clicked);
void easyui.addtotoolbar(int toolbar, int widget);
void easyui.addtoolgap(int toolbar);
```

A bar along the top of the window, `EASYUI_TOOLBAR_HEIGHT` (44) pixels high.
`addtool` adds a button with an icon (`EASYUI_ICON_...`, or 0) and a text, and
returns it. `addtotoolbar` puts any widget in: a slider, a toggle, a
separator (`createseparator(0, 0, 9)`). What comes after `addtoolgap` is at
the right end.

When the window is too narrow the buttons lose their texts, and show them
when the pointer rests on them. `easyui.setvalue(tool, 1)` keeps a button
highlighted, for a tool that is chosen.

## `easyui.createstartpage`

```c
int easyui.createstartpage(int icon, const char* title, const char* text, const char* button);
```

What an app shows while nothing is open: an icon, a title, one line of
explanation and a button (`NULL` for none). It fills the window under the
toolbar. Paths added with `additem` are listed below the button, at most 6.

**Events** `ONCLICK` for the button, `ONCHANGE` with the index of the path
that was clicked. Hide it with `setvisible(page, 0)`.

## `easyui.seticon`

```c
void easyui.seticon(int widget, int icon);
void easyui.drawicon(int icon, int x, int y, int size, uint32_t argb);
```

`seticon` puts an icon on a button, before its text or alone when the text is
empty. `drawicon` draws one in `ONDRAW`, `size` pixels wide and high. The
icons are the `EASYUI_ICON_...` names in `easyui.h`; they are lines, sharp at
every size.

## `easyui.selectall`

```c
void easyui.selectall(int textinput);
```

Selects the text of an input, so that typing replaces it.

## `easyui.ask`

```c
void easyui.ask(const char* title, const char* text, const char* yes, const char* no,
                easyui_callback done);
```

A question with three buttons. `done` gets `1` for `yes`, `0` for `no` and
`-1` for Cancel or Escape.

```c
static void answered(int answer) {
    if (answer == 1 && !save_file()) return;
    if (answer >= 0) easyui.quit();
}
static void closing(int v) {
    if (!changed) easyui.quit();
    else easyui.ask("Save your changes?", path, "Save", "Don't save", answered);
}
easyui.recallfunc(EASYUI_WINDOW, ONCLOSE, closing);
```

## `easyui.keeptab`

```c
void easyui.keeptab(int on);
```

`1`: while no widget has the focus, the Tab key goes to the window's `ONKEY`
and does not move the focus. For editors and terminals.

## `easyui.active`

```c
int easyui.active(void);
```

**Returns** `1` while the window has the keyboard. Stop blinking when it
does not.

## `easyui.unchanged`

```c
void easyui.unchanged(void);
```

Called in a timer: nothing changed, so the window need not be repainted
because of it.

```c
static void look(int timer) {
    int now = songs_playing();
    if (now == shown) easyui.unchanged();
    else show(now);
}
```
