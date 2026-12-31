#ifndef SYSCALL_H
#define SYSCALL_H

#include <stdint.h>
#include "fgpu_abi.h"
#include "media_abi.h"

#define SYS_WRITE   1
#define SYS_EXIT    2
#define SYS_GETPID  3
#define SYS_UPTIME  4
#define SYS_SLEEP   5
#define SYS_OPEN    6
#define SYS_READ    7
#define SYS_CLOSE   8
#define SYS_EXISTS  9
#define SYS_IS_DIR  10
#define SYS_GETTIME 11
#define SYS_SEEK    12
#define SYS_SIZE    13
#define SYS_MKDIR   14
#define SYS_GRAPHICS 15
#define SYS_MANAGER  16
#define SYS_USB      17

// ===========================================
// MinimaFS extension syscalls
// ===========================================
// These operate on the same "fd" concept SYS_OPEN already established -
// the raw minimafs_file_handle_t* returned by SYS_OPEN, cast to a
// register value. No new handle table, no new lifetime rules: SYS_CLOSE
// still owns closing it.
#define SYS_FWRITE        18  // write to an open MinimaFS handle (not stdout - see SYS_WRITE)
#define SYS_LISTDIR       19  // list a directory into a syscall_dirent_t[] buffer
#define SYS_DELETE        20  // delete a file
#define SYS_RMDIR         21  // remove an (empty) directory
#define SYS_GET_METADATA  22  // read a file's MinimaFS metadata
#define SYS_TELL          23  // current read/write position of an open handle
#define SYS_EOF           24  // true if an open handle is at EOF

// ===========================================
// MPKG (.mpkg archive) syscall
// ===========================================
#define SYS_PKG           25
#define SYS_REGISTER_CLEANUP 28
#define SYS_MOUSE         29

// ===========================================
// NETWORK (SYS_NET), USER HEAP (SYS_HEAP), CSPRNG (SYS_RANDOM)
// ===========================================
// SYS_NET exposes the kernel's existing net stack (src/impl/net/*) to
// user processes. It is a dispatch syscall in the same shape as
// SYS_GRAPHICS / SYS_PKG: rdi points at a syscall_net_request_t.
//
// Connections are referred to by small integer handles owned by
// net_syscall.c, NOT by raw tcp_conn_t* - the kernel struct is free to
// keep changing shape without breaking this ABI, and the handle table
// gives the kernel a place to validate what userland hands back.
#define SYS_NET           30
// Userland heap. Every process currently shares the kernel's PML4
// (see proc_create()), so this is a thin shim over the kernel
// allocator rather than a separate per-process address space.
#define SYS_HEAP          31
// Kernel entropy source - needed for anything generating session keys.
#define SYS_RANDOM        32
// Launch another program (a .run bundle), the same way the terminal's
// `run` command does. rdi = path, rsi = const char** extra argv,
// rdx = extra argc. Returns the new pid.
//
// A .run program could already do anything the kernel can - it shares
// the kernel's address space - so this grants no new authority; it
// just makes the existing capability reachable. It is what makes an
// [Install.<platform>] `run=` directive executable without a shell.
#define SYS_EXEC          33
// Create a new (empty) MinimaFS file. SYS_OPEN only ever opens an
// existing file - minimafs_open() has no create-on-missing behaviour -
// so without this a user program can read and append but can never
// bring a new file into existence, which is the whole job of a package
// manager. rdi = path, rsi = filetype (e.g. "binary"), rdx = format
// (e.g. "bin"); both default sensibly when NULL.
#define SYS_CREATE        34
#define SYS_GETCWD        35
#define SYS_INPUT_READ    36
#define SYS_WINDOW        37
// SYS_GPU (40) and its structures: see fgpu_abi.h

#define SYS_O_RDONLY 0
// Anything non-zero opens writable; SYS_OPEN maps flags==SYS_O_RDONLY
// to minimafs_open(path, read_only=true).
#define SYS_O_RDWR   1

#define SYS_SUCCESS       0
#define SYS_ERR_GENERIC  ((uint64_t)-1)
#define SYS_ERR_BADFD    ((uint64_t)-2)
#define SYS_ERR_NOTFOUND ((uint64_t)-3)
#define SYS_ERR_INVAL    ((uint64_t)-4)
// Returned when a PROC_PRIVILEGE_USER process (see process_privilege_t
// in proc.h) calls a syscall/operation reserved for kernel-privilege
// callers. See the syscall_user_may_call() privilege table in
// syscall.c for exactly which operations this applies to, and why.
#define SYS_ERR_PERM     ((uint64_t)-5)
// The (non-reentrant) network stack is already in use by another
// process/core; the caller should retry rather than treat this as a
// hard failure. See net_syscall.c.
#define SYS_ERR_BUSY     ((uint64_t)-6)
// Non-blocking call with nothing to report yet (SYS_NET_TCP_ACCEPT with
// an empty backlog). Not an error: call again.
#define SYS_ERR_AGAIN    ((uint64_t)-7)
// Out of memory (kernel heap or video memory).
#define SYS_ERR_NOMEM    ((uint64_t)-8)
// A timed wait ran out (SYS_FUTEX_WAIT with a timeout).
#define SYS_ERR_TIMEDOUT ((uint64_t)-9)
// SYS_NET_TLS13_CONNECT: the server could not prove who it is. *out_handle
// holds the reason, an mssl_result from minimaSSL/x509.h.
#define SYS_ERR_CERT     ((uint64_t)-10)

typedef enum {
    SYS_GRAPHICS_GET_WIDTH = 1,
    SYS_GRAPHICS_GET_HEIGHT,
    SYS_GRAPHICS_CLEAR,
    SYS_GRAPHICS_PIXEL,
    SYS_GRAPHICS_LINE,
    SYS_GRAPHICS_CIRCLE,
    SYS_GRAPHICS_FILL_CIRCLE,
    SYS_GRAPHICS_RECTANGLE,
    SYS_GRAPHICS_FILL_RECTANGLE,
    SYS_GRAPHICS_TRIANGLE,
    SYS_GRAPHICS_FILL_TRIANGLE,
    SYS_GRAPHICS_ELLIPSE,
    SYS_GRAPHICS_TEXT,
    SYS_GRAPHICS_MEASURE_TEXT,
    SYS_GRAPHICS_SET_RESOLUTION,
    SYS_GRAPHICS_TERMINAL_CLEAR,
    SYS_GRAPHICS_ACQUIRE,
    SYS_GRAPHICS_RELEASE,
    SYS_GRAPHICS_OWNER,
    SYS_GRAPHICS_BLIT,
    SYS_GRAPHICS_PRESENT,
    SYS_GRAPHICS_INFO,
} syscall_graphics_op_t;

#define SYS_GRAPHICS_ABI_VERSION 1u
#define SYS_GRAPHICS_BLIT_OPAQUE 1u
#define SYS_GRAPHICS_BLIT_ALPHA 2u
#define SYS_GRAPHICS_PIXEL_FORMAT_ARGB8888 1u
#define SYSCALL_GFX_MAX_DIMENSION 16384u
#define SYSCALL_GFX_MAX_BUFFER_BYTES (256u * 1024u * 1024u)

#define SYS_INPUT_ABI_VERSION 1u
#define SYSCALL_INPUT_KEY_DOWN 1u
#define SYSCALL_INPUT_KEY_UP 2u
#define SYSCALL_INPUT_MOUSE_MOVE 3u
#define SYSCALL_INPUT_MOUSE_BUTTON 4u
#define SYSCALL_INPUT_MOUSE_WHEEL 5u
#define SYSCALL_INPUT_MOD_SHIFT (1u << 0)
#define SYSCALL_INPUT_MOD_CTRL (1u << 1)
#define SYSCALL_INPUT_MOD_ALT (1u << 2)
// Right Alt (AltGr): the layout's third character on a key. Left Alt is
// SYSCALL_INPUT_MOD_ALT; the two are reported separately.
#define SYSCALL_INPUT_MOD_ALTGR (1u << 3)
#define SYSCALL_INPUT_BTN_LEFT (1u << 0)
#define SYSCALL_INPUT_BTN_RIGHT (1u << 1)
#define SYSCALL_INPUT_BTN_MIDDLE (1u << 2)
#define SYSCALL_INPUT_QUEUE_CAPACITY 256u
#define SYSCALL_INPUT_MAX_READ 256u
#define SYSCALL_INPUT_MAX_TIMEOUT_MS 5000u

typedef struct {
    uint8_t type;
    uint8_t key;
    uint8_t mods;
    uint8_t buttons;
    int32_t dx;
    int32_t dy;
    int32_t wheel;
    uint32_t time_ms;
} syscall_input_event_t;

typedef struct {
    uint32_t size;
    uint32_t version;
    syscall_input_event_t* events;
    uint32_t capacity;
    uint32_t timeout_ms;
    uint64_t* dropped_count;
    uint32_t reserved[4];
} syscall_input_read_request_t;

typedef struct {
    uint32_t size;
    uint32_t version;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t pixel_format;
    uint8_t bytes_per_pixel;
    uint8_t red_position;
    uint8_t red_mask_size;
    uint8_t green_position;
    uint8_t green_mask_size;
    uint8_t blue_position;
    uint8_t blue_mask_size;
    uint8_t reserved;
} syscall_graphics_info_t;

typedef struct {
    uint32_t size;
    uint32_t version;
    uint32_t flags;
    uint32_t src_w;
    uint32_t src_h;
    uint32_t src_pitch;
    const uint32_t* src;
    int32_t sx;
    int32_t sy;
    int32_t sw;
    int32_t sh;
    int32_t dx;
    int32_t dy;
    uint32_t reserved[4];
} syscall_blit_request_t;

typedef struct {
    uint64_t op;
    int64_t args[10];
    const char* text;
    uint32_t* out_width;
    uint32_t* out_height;
    const syscall_blit_request_t* blit;
    syscall_graphics_info_t* info;
} syscall_graphics_request_t;

typedef enum {
    SYS_MANAGER_GPU = 1,
    SYS_MANAGER_AUDIO,
    SYS_MANAGER_STORAGE,
    SYS_MANAGER_USB,
} syscall_manager_id_t;

typedef enum {
    SYS_MANAGER_INIT = 1,
    SYS_MANAGER_UPDATE,
    SYS_MANAGER_START,
    SYS_MANAGER_HAS_DATA,
    SYS_MANAGER_SET_SAMPLE_RATE,
} syscall_manager_op_t;

typedef enum {
    SYS_USB_INIT = 1,
    SYS_USB_POLL,
    SYS_USB_HAS_KEYBOARD,
    SYS_USB_KEY_TO_ASCII,
    SYS_USB_KEY_IS_PRESSED,
    SYS_USB_KEYBOARD_INFO,
} syscall_usb_op_t;

typedef struct {
    uint8_t address;
    uint8_t port;
    uint8_t state;
    uint16_t vendor_id;
    uint16_t product_id;
    uint8_t class_code;
    uint8_t is_keyboard;
} syscall_usb_keyboard_info_t;

// ===========================================
// MOUSE (SYS_MOUSE)
// ===========================================

typedef enum {
    SYS_MOUSE_INIT = 1,
    SYS_MOUSE_POLL,
    SYS_MOUSE_HAS_MOUSE,
    SYS_MOUSE_GET_STATE,   // consumes accumulated delta since last call
} syscall_mouse_op_t;

#define SYSCALL_MOUSE_BTN_LEFT   (1 << 0)
#define SYSCALL_MOUSE_BTN_RIGHT  (1 << 1)
#define SYSCALL_MOUSE_BTN_MIDDLE (1 << 2)

typedef struct {
    int32_t dx;      // relative movement since last GET_STATE call
    int32_t dy;
    int32_t wheel;   // relative scroll since last GET_STATE call
    uint8_t buttons; // SYSCALL_MOUSE_BTN_* bitmask, current state
} syscall_mouse_state_t;

// ===========================================
// Window manager (SYS_WINDOW)
// ===========================================
#define SYS_WINDOW_ABI_VERSION 1u
#define SYSCALL_WINDOW_MAX_TITLE 64u
#define SYSCALL_WINDOW_MAX_WINDOWS 64u
#define SYSCALL_WINDOW_MAX_EVENTS 16u
#define SYSCALL_WINDOW_MAX_WAIT_MS 60000u

typedef enum {
    SYS_WINDOW_CREATE = 1,
    SYS_WINDOW_CLOSE,
    SYS_WINDOW_SET_BOUNDS,
    SYS_WINDOW_SET_TITLE,
    SYS_WINDOW_SET_FLAGS,
    SYS_WINDOW_SET_STYLE,
    SYS_WINDOW_PRESENT,
    SYS_WINDOW_GET_INFO,
    SYS_WINDOW_LIST,
    SYS_WINDOW_GET_FRAME,
    SYS_WINDOW_NEXT_EVENT,
    SYS_WINDOW_POST_EVENT,
    SYS_WINDOW_REGISTER_MANAGER,
    // Shared frames (no pixel copies); see syscall_window_shared_t.
    SYS_WINDOW_MAP_FRAME,        // map the window's frame buffers (owner: RW, manager: RO)
    SYS_WINDOW_PRESENT_SHARED,   // owner: buffer `flags` is ready, damage x/y/width/height
    SYS_WINDOW_TAKE_DAMAGE,      // manager: damage since the last call + current buffer
    // Sleep until window `id` (0: any window the caller created) has an event
    // to read, at most `capacity` milliseconds (SYSCALL_WINDOW_MAX_WAIT_MS).
    // SYS_SUCCESS, SYS_ERR_TIMEDOUT, or SYS_ERR_NOTFOUND without such a window.
    SYS_WINDOW_WAIT_EVENT,
} syscall_window_op_t;

// A window that has been mapped with SYS_WINDOW_MAP_FRAME has two buffers
// of width*4 bytes per row, `buffer_stride` bytes apart, in one shared
// object. `front` is the one last presented: the manager reads it, the
// owner draws into the other and presents it with SYS_WINDOW_PRESENT_SHARED.
// Passed in the `shared` member of the request; kernel fills every field.
#define SYSCALL_WINDOW_SHARED_BUFFERS 2u
typedef struct {
    uint64_t address;        // buffer 0 in the caller's space (buffer i: + i*buffer_stride)
    uint64_t buffer_stride;  // bytes from one buffer to the next
    uint32_t width;
    uint32_t height;
    uint32_t pitch;          // bytes per row
    uint32_t buffer_count;   // SYSCALL_WINDOW_SHARED_BUFFERS, 0 = the window uses the copy path
    uint32_t generation;     // changes whenever the buffers are replaced (resize)
    uint32_t front;          // buffer last presented
    uint32_t frame_version;  // counts presents
    uint32_t damage_x;       // TAKE_DAMAGE: changed area since the last call
    uint32_t damage_y;
    uint32_t damage_width;   // 0: nothing changed
    uint32_t damage_height;
} syscall_window_shared_t;

#define SYSCALL_WINDOW_VISIBLE      (1u << 0)
#define SYSCALL_WINDOW_RESIZABLE    (1u << 1)
#define SYSCALL_WINDOW_FULLSCREEN   (1u << 2)
#define SYSCALL_WINDOW_MAXIMIZED   (1u << 3)
#define SYSCALL_WINDOW_MINIMIZED   (1u << 4)
#define SYSCALL_WINDOW_FOCUSED     (1u << 5)
// The window takes the mouse while it is focused (games): the window
// manager hides the cursor and sends SYSCALL_WINDOW_EVENT_MOUSE_RELATIVE
// instead of moving it. It ends when the flag is cleared, the window
// loses focus, or a window manager menu opens.
#define SYSCALL_WINDOW_POINTER_LOCK (1u << 6)

typedef enum {
    SYSCALL_WINDOW_EVENT_RESIZED = 1,
    SYSCALL_WINDOW_EVENT_CLOSE_REQUEST,
    SYSCALL_WINDOW_EVENT_MINIMIZED,
    SYSCALL_WINDOW_EVENT_MAXIMIZED,
    SYSCALL_WINDOW_EVENT_RESTORED,
    SYSCALL_WINDOW_EVENT_FOCUS_GAINED,
    SYSCALL_WINDOW_EVENT_FOCUS_LOST,
    SYSCALL_WINDOW_EVENT_KEY,
    SYSCALL_WINDOW_EVENT_MOUSE,
    SYSCALL_WINDOW_EVENT_MOUSE_WHEEL,
    // While the window has SYSCALL_WINDOW_POINTER_LOCK and focus: the
    // mouse moved by x, y (pixels, y down) since the last such event.
    SYSCALL_WINDOW_EVENT_MOUSE_RELATIVE,
} syscall_window_event_type_t;

typedef struct {
    uint32_t title_bar;
    uint32_t title_text;
    uint32_t close_button;
    uint32_t minimize_button;
    uint32_t maximize_button;
    uint32_t close_icon;
    uint32_t minimize_icon;
    uint32_t maximize_icon;
    uint32_t border;
    uint32_t content_background;
} syscall_window_style_t;

typedef struct {
    uint32_t id;
    uint32_t parent_id;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t flags;
    uint32_t frame_version;
    uint64_t owner_pid;
    char title[SYSCALL_WINDOW_MAX_TITLE];
    syscall_window_style_t style;
} syscall_window_info_t;

typedef struct {
    uint32_t id;
    uint32_t type;
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
    uint32_t key;
    uint32_t buttons;
    int32_t wheel;
    uint8_t mods;
    // KEY events: reserved[0] is 1 on a key-down the window manager repeats
    // while the key is held (see SYSCALL_WINDOW_KEY_IS_REPEAT). Others: 0.
    uint8_t reserved[3];
    uint32_t time_ms;
} syscall_window_event_t;

// True for an auto-repeated key-down; programs that act on presses only
// (toggles, game actions) skip these, text input takes them.
#define SYSCALL_WINDOW_KEY_IS_REPEAT(ev) ((ev)->reserved[0] != 0)

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t* pixels;
} syscall_window_frame_t;

typedef struct {
    uint32_t size;
    uint32_t version;
    uint32_t op;
    uint32_t id;
    uint32_t parent_id;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t flags;
    char title[SYSCALL_WINDOW_MAX_TITLE];
    const uint32_t* pixels;
    uint32_t pitch;
    syscall_window_info_t* info;
    syscall_window_info_t* windows;
    uint32_t capacity;
    union {
        syscall_window_frame_t* frame;
        syscall_window_shared_t* shared;   // the shared-frame ops
    };
    syscall_window_event_t* event;
    syscall_window_style_t style;
} syscall_window_request_t;

// ===========================================
// MinimaFS extension structures
// ===========================================
//
// Deliberately independent of minimafs_dir_entry_t / minimafs_file_metadata_t
// (kernel-internal structs that are free to keep growing - see minimafs.h) so
// this syscall ABI never has to change shape just because the filesystem's
// internal representation does. Only the fields a user program can actually
// use are exposed here.

#define SYSCALL_DIRENT_NAME_SIZE 64

// type field values, matching minimafs_filetype_t's ordering (kept in sync
// manually - see minimafs.h's minimafs_filetype_t).
#define SYSCALL_DIRENT_TYPE_FILE       0
#define SYSCALL_DIRENT_TYPE_DIR        1
#define SYSCALL_DIRENT_TYPE_EXECUTABLE 2
#define SYSCALL_DIRENT_TYPE_SYMLINK    3

typedef struct {
    char name[SYSCALL_DIRENT_NAME_SIZE];
    uint8_t type;     // SYSCALL_DIRENT_TYPE_*
    uint8_t hidden;
} syscall_dirent_t;

typedef struct {
    char filetype[64];
    char fileformat[16];
    uint32_t data_length;
    uint8_t runnable;
    uint8_t hidden;
    uint64_t entrypoint;
    char created_date[32];
    char last_changed[32];
} syscall_file_metadata_t;

// ===========================================
// MPKG (.mpkg archive) syscall structures
// ===========================================

typedef enum {
    SYS_PKG_UNZIP = 1,   // extract `path` (archive) into `extra` (target dir)
    SYS_PKG_ZIP,         // archive `path` (file/dir) using `extra` (algorithm, may be NULL)
    SYS_PKG_INFO,        // inspect `path` (archive), report entry count via out_count
} syscall_pkg_op_t;

typedef struct {
    uint64_t op;               // syscall_pkg_op_t
    const char* path;          // archive path (unzip/info) or source path (zip)
    const char* extra;         // unzip: target dir. zip: algorithm ("lzss"|"store", NULL=default). info: unused.
    char* out_path;             // zip only: buffer to receive the produced "<source>.mpkg" path
    uint32_t out_path_size;     // zip only: size of out_path buffer
    uint32_t* out_count;        // unzip: installed-entry count. info: total entry count.
    uint32_t* out_failed;       // unzip only: failed-entry count
} syscall_pkg_request_t;


// ===========================================
// NETWORK (SYS_NET) structures
// ===========================================
//
// All IPv4 addresses in this ABI are host-order uint32_t (the same
// representation ip.c uses internally and that ip_parse() produces),
// NOT network order. Ports are host order too.

typedef enum {
    SYS_NET_STATUS = 1,     // fill out_status; no side effects
    SYS_NET_DHCP,           // kernel-only: mutates global interface config
    SYS_NET_RESOLVE,        // host -> out_ip (uses timeout_ms)
    SYS_NET_POLL,           // pump the NIC once; cheap, safe to call in a loop

    SYS_NET_TCP_CONNECT = 0x10, // ip/port/timeout_ms -> out_handle
    SYS_NET_TCP_SEND,           // handle/buf/len -> bytes actually sent
    SYS_NET_TCP_RECV,           // handle/buf/len -> bytes (0 = nothing yet)
    SYS_NET_TCP_CLOSE,          // handle
    SYS_NET_TCP_STATE,          // handle -> SYSCALL_NET_TCP_*

    // Passive open (server side). Listener handles and connection
    // handles are separate namespaces: a listener handle is only ever
    // valid for ACCEPT/UNLISTEN, a connection handle for the TCP_* ops
    // above.
    SYS_NET_TCP_LISTEN,         // local_port, len = backlog (0 = default) -> out_handle
    SYS_NET_TCP_ACCEPT,         // handle = listener; NON-BLOCKING. SYS_SUCCESS fills
                                // out_handle/out_from_ip/out_from_port, SYS_ERR_AGAIN = none yet
    SYS_NET_TCP_UNLISTEN,       // handle = listener
    SYS_NET_TCP_HANDOFF,        // handle = connection, len = pid to give it to (see below)

    SYS_NET_UDP_BIND = 0x20,    // local_port -> out_handle
    SYS_NET_UDP_UNBIND,         // handle
    SYS_NET_UDP_RECV,           // handle/buf/len -> bytes, fills out_from_*
    SYS_NET_UDP_SEND,           // ip/port/local_port/buf/len

    // TLS-style sessions (ktls). Separate handle namespace from TCP.
    SYS_NET_TLS_CONNECT = 0x30, // ip/port/timeout_ms -> out_handle. TCP up + hello sent;
                                // handshake completes in the background (poll TLS_STATE)
    SYS_NET_TLS_ACCEPT,         // handle = TCP conn you own -> out_handle. The TCP handle
                                // becomes unusable for raw ops; closing the TLS handle closes it
    SYS_NET_TLS_STATE,          // handle -> SYSCALL_NET_TLS_*  (also advances the handshake)
    SYS_NET_TLS_SEND,           // handle/buf/len -> bytes (<= 4096 per call), SYS_ERR_AGAIN while handshaking
    SYS_NET_TLS_RECV,           // handle/buf/len -> bytes, 0 = nothing yet, SYS_ERR_NOTFOUND = closed/dead
    SYS_NET_TLS_CLOSE,          // handle

    // Blocking TLS 1.3 client sessions for ordinary HTTPS servers. The
    // server's certificate must be valid for `host`.
    SYS_NET_TLS13_CONNECT = 0x40, // ip/port/host/timeout_ms -> out_handle, or SYS_ERR_CERT
    SYS_NET_TLS13_SEND,           // handle/buf/len -> bytes
    SYS_NET_TLS13_RECV,           // handle/buf/len/timeout_ms -> bytes or SYS_ERR_NOTFOUND
    SYS_NET_TLS13_CLOSE,          // handle
    SYS_NET_TLS13_CONNECT_INSECURE, // same as TLS13_CONNECT, but does NOT check who the
                                  // server is. For tests and explicit user choice only

    SYS_NET_ADAPTERS = 0x50,      // buf/len = syscall_net_adapters_t; no side effects
} syscall_net_op_t;

// SYS_NET_ADAPTERS: the network adapters the kernel drives.
#define SYSCALL_NET_MAX_ADAPTERS 4
#define SYSCALL_NET_ADAPTER_ETHERNET 0
#define SYSCALL_NET_ADAPTER_WIFI     1
#define SYSCALL_NET_LINK_UNKNOWN 0
#define SYSCALL_NET_LINK_DOWN    1
#define SYSCALL_NET_LINK_UP      2

typedef struct {
    char     name[24];      // driver / chip, e.g. "RTL8168"
    uint8_t  kind;          // SYSCALL_NET_ADAPTER_*
    uint8_t  active;        // carries the IPv4 configuration below
    uint8_t  link;          // SYSCALL_NET_LINK_*
    uint8_t  full_duplex;
    uint8_t  mac[6];
    uint16_t reserved;
    uint32_t speed_mbps;    // 0 when unknown
} syscall_net_adapter_t;

typedef struct {
    uint32_t count;
    uint32_t reserved;
    syscall_net_adapter_t adapters[SYSCALL_NET_MAX_ADAPTERS];
} syscall_net_adapters_t;

// Handle ownership. Every connection and listener handle belongs to the
// process that created (or accepted) it. When that process is gone
// (exited, crashed, or was killed) the kernel closes its handles the
// next time any process makes a handle-allocating call, so a dead
// program cannot exhaust the table. A server that hands an accepted
// connection to a child process calls SYS_NET_TCP_HANDOFF with the
// child's pid right after starting it (only the current owner may hand a
// handle over, which also stops a stale handle number that has since
// been reused from being stolen). Until then the accepting process still
// owns it. The child does not need to do anything to receive it: the
// handle number is passed on its command line.

// Mirrors tcp_state_t (net/tcp.h) but kept separate so the kernel enum
// can grow (SYN_RCVD is folded into CONNECTING today) without
// changing what userland sees.
#define SYSCALL_NET_TCP_CLOSED      0
#define SYSCALL_NET_TCP_CONNECTING  1
#define SYSCALL_NET_TCP_ESTABLISHED 2
#define SYSCALL_NET_TCP_CLOSING     3
#define SYSCALL_NET_TCP_PEER_CLOSED 4
#define SYSCALL_NET_TLS_CLOSED       0   /* failed or closed */
#define SYSCALL_NET_TLS_HANDSHAKING  1
#define SYSCALL_NET_TLS_ESTABLISHED  2

// 255.255.255.255 - accepted as a destination by ip_send().
#define SYSCALL_NET_IP_BROADCAST 0xFFFFFFFFu

typedef struct {
    uint8_t  has_driver;    // a NIC driver is registered
    uint8_t  configured;    // an IPv4 address is set (ip_is_configured())
    uint8_t  mac[6];
    uint32_t local_ip;
    uint32_t netmask;
    uint32_t gateway;
    uint32_t dns;
} syscall_net_status_t;

typedef struct {
    uint64_t op;                // syscall_net_op_t
    uint64_t handle;            // tcp/udp handle for ops that take one

    uint32_t ip;                // remote IPv4, host order
    uint16_t port;              // remote port
    uint16_t local_port;        // udp bind / udp send source port
    uint32_t timeout_ms;        // connect / resolve

    void*    buf;               // send source or recv destination
    uint32_t len;               // size of buf

    const char* host;           // SYS_NET_RESOLVE

    uint64_t* out_handle;
    uint32_t* out_ip;
    uint32_t* out_from_ip;      // udp recv: datagram source
    uint16_t* out_from_port;
    syscall_net_status_t* out_status;
} syscall_net_request_t;

// ===========================================
// USER HEAP (SYS_HEAP)
// ===========================================
// rdi = op, rsi = pointer, rdx = size. Returns the allocation address
// as a uint64_t, or one of the SYS_ERR_* values. Addresses that high
// are not valid heap pointers, so the two cannot be confused.
typedef enum {
    SYS_HEAP_ALLOC = 1,     // rdx = size            -> address
    SYS_HEAP_FREE,          // rsi = pointer         -> SYS_SUCCESS
    SYS_HEAP_RESIZE,        // rsi = pointer, rdx = new size -> address
    SYS_HEAP_ALLOC_ZEROED,  // rdx = size            -> address, zeroed
} syscall_heap_op_t;

// Layout MUST match the push order in syscall_isr.asm exactly.
typedef struct __attribute__((packed)) {
    uint64_t rax;
    uint64_t rbx;
    uint64_t rcx;
    uint64_t rdx;
    uint64_t rsi;
    uint64_t rdi;
    uint64_t rbp;
    uint64_t r8;
    uint64_t r9;
    uint64_t r10;
    uint64_t r11;
    uint64_t r12;
    uint64_t r13;
    uint64_t r14;
    uint64_t r15;
} syscall_regs_t;

#define SYS_SYSINFO 26

// ===========================================
// INTERNET TIME (SYS_TIMESYNC)
// ===========================================
//
// rdi = syscall_timesync_t*. The kernel polls an HTTP(S) address that
// answers with the current Unix time in MILLISECONDS (for example
// https://timeapi.io/api/v1/time/current/unix_ms) and sets the system
// clock, in UTC, from it. CONFIGURE replaces the settings (enabled, url,
// interval_s 5-60); STATUS fills in the result fields.
#define SYS_TIMESYNC 38

#define SYS_TIMESYNC_CONFIGURE 1u
#define SYS_TIMESYNC_STATUS    2u
#define SYS_TIMESYNC_URL_SIZE   192u
#define SYS_TIMESYNC_ERROR_SIZE 64u
#define SYS_TIMESYNC_MIN_INTERVAL 5u
#define SYS_TIMESYNC_MAX_INTERVAL 60u

typedef struct {
    uint32_t op;
    uint32_t enabled;
    uint32_t interval_s;
    uint32_t synced;            // STATUS: 1 once a sync has succeeded
    char url[SYS_TIMESYNC_URL_SIZE];
    uint64_t last_unix_ms;      // STATUS: time from the last good answer
    uint64_t last_sync_age_ms;  // STATUS: how long ago that was
    uint64_t attempts;          // STATUS: requests made since boot
    char error[SYS_TIMESYNC_ERROR_SIZE]; // STATUS: last failure, "" if none
} syscall_timesync_t;

// ===========================================
// RUN A KERNEL COMMAND (SYS_ROOT)
// ===========================================
//
// rdi = syscall_root_t*. Lets a user program (the MOSdesk Terminal) run a
// kernel terminal command as root (like sudo). The kernel checks the password of a
// MOSdesk account itself (0:/programs/mosdesk/accounts.dat) and then gives
// the calling process a ticket for SYS_ROOT_TICKET_MS, so the password is
// asked for once and not for every command.
//   AUTH   username + password -> status 0 and a ticket, or an error
//   RUN    command (needs a ticket) -> starts it; one command at a time
//   READ   copies the output printed since the last READ; running = 0
//          once the command has finished
//   STATUS ticket_ms_left for the caller
//   DROP   ends the caller's ticket (root -k)
#define SYS_ROOT 39

#define SYS_ROOT_AUTH   1u
#define SYS_ROOT_RUN    2u
#define SYS_ROOT_READ   3u
#define SYS_ROOT_STATUS 4u
#define SYS_ROOT_DROP   5u
#define SYS_ROOT_TICKET_MS (5u * 60u * 1000u)
#define SYS_ROOT_OUTPUT_SIZE 2048u

typedef struct {
    uint32_t op;
    uint32_t running;           // READ: 1 while the command still runs
    char username[32];
    char password[64];
    char command[256];
    uint64_t ticket_ms_left;    // STATUS/AUTH/RUN
    uint32_t output_length;     // READ
    char output[SYS_ROOT_OUTPUT_SIZE];
} syscall_root_t;

// ===========================================
// PROCESS LIST (SYS_PSLIST)
// ===========================================
//
// Deliberately independent of process_t (proc.h) - only the fields a
// user program can actually use are exposed, kept separate so the
// kernel struct can keep growing without breaking this ABI. Call with
// mos_pslist(buffer, max_entries) - see minimalos.h.
#define SYS_PSLIST 27

#define SYSCALL_PROCESS_NAME_SIZE 128   // matches MAX_PROCESS_NAME_LEN in proc.h

#define SYSCALL_PROC_STATE_READY      0
#define SYSCALL_PROC_STATE_RUNNING    1
#define SYSCALL_PROC_STATE_WAITING    2
#define SYSCALL_PROC_STATE_PAUSED     3
#define SYSCALL_PROC_STATE_ZOMBIE     4
#define SYSCALL_PROC_STATE_TERMINATED 5

#define SYSCALL_PROC_PRIV_KERNEL 0
#define SYSCALL_PROC_PRIV_USER   1

typedef struct {
    uint64_t pid;
    char name[SYSCALL_PROCESS_NAME_SIZE];
    uint8_t state;       // SYSCALL_PROC_STATE_*
    uint8_t privilege;   // SYSCALL_PROC_PRIV_*
    uint32_t sched_cpu;
    uint32_t sched_level;
} syscall_process_info_t;

typedef enum {
    SYS_SYSINFO_CPU_USAGE       = 0x01, // avg CPU usage % across all online cores
    SYS_SYSINFO_RAM_TOTAL       = 0x02, // total RAM, bytes
    SYS_SYSINFO_RAM_USED        = 0x03, // used RAM (heap + PMM), bytes
    SYS_SYSINFO_RAM_FREE        = 0x04, // free RAM, bytes
    SYS_SYSINFO_UPTIME_MS       = 0x05,
    SYS_SYSINFO_PROCESS_COUNT   = 0x06,
    SYS_SYSINFO_CORE_COUNT      = 0x07, // online core count
    SYS_SYSINFO_HEAP_USED       = 0x08, // allocator (kernel heap), bytes
    SYS_SYSINFO_HEAP_FREE       = 0x09,
    SYS_SYSINFO_PMM_USED_PAGES  = 0x0A, // 4KB physical pages
    SYS_SYSINFO_PMM_FREE_PAGES  = 0x0B,
    SYS_SYSINFO_CPU_FEATURES    = 0x0C, // SYS_CPU_* bit mask (usable, not merely present)
    SYS_SYSINFO_XCR0            = 0x0D, // XCR0 the OS enabled (0 without XSAVE/AVX)
    // 0x0E-0x0F reserved for future global stats

    // Per-core usage: op = SYS_SYSINFO_CORE_USAGE_BASE + core_id.
    // Deliberately last/open-ended since core count can vary between
    // boots (SMP bring-up may bring up fewer cores than expected).
    SYS_SYSINFO_CORE_USAGE_BASE = 0x10,
} syscall_sysinfo_op_t;

// SYS_SYSINFO_CPU_FEATURES bits. The AVX family (AVX, AVX2, FMA, F16C and the
// AVX-512 bits) is only set when the OS enabled the register state, so a set
// bit means a program can run those instructions; with the 'noavx' boot flag
// or on a CPU without XSAVE/AVX they are clear. The others are plain CPUID
// reports (they need no OS support).
#define SYS_CPU_SSE3      (1ull << 0)
#define SYS_CPU_SSSE3     (1ull << 1)
#define SYS_CPU_SSE41     (1ull << 2)
#define SYS_CPU_SSE42     (1ull << 3)
#define SYS_CPU_POPCNT    (1ull << 4)
#define SYS_CPU_AVX       (1ull << 5)
#define SYS_CPU_AVX2      (1ull << 6)
#define SYS_CPU_FMA       (1ull << 7)
#define SYS_CPU_BMI1      (1ull << 8)
#define SYS_CPU_BMI2      (1ull << 9)
#define SYS_CPU_F16C      (1ull << 10)
#define SYS_CPU_AVX512F   (1ull << 11)
#define SYS_CPU_AVX512DQ  (1ull << 12)
#define SYS_CPU_AVX512BW  (1ull << 13)
#define SYS_CPU_AVX512VL  (1ull << 14)
#define SYS_CPU_AVX512CD  (1ull << 15)
#define SYS_CPU_LZCNT     (1ull << 16)
#define SYS_CPU_AES       (1ull << 17)
#define SYS_CPU_PCLMUL    (1ull << 18)
#define SYS_CPU_MOVBE     (1ull << 19)
#define SYS_CPU_RDRAND    (1ull << 20)
#define SYS_CPU_RDSEED    (1ull << 21)
#define SYS_CPU_ADX       (1ull << 22)
#define SYS_CPU_SHA       (1ull << 23)

// Called by isr_syscall_wrapped (syscall_isr.asm) for every `int 0x80`.
// regs->rax = syscall number in, return value out. Args in
// rdi/rsi/rdx (SysV-ish - matches a future `syscall`-instruction ABI
// too, if ring3 ever lands). Return values are in rax; failures are
// negative values represented as uint64_t.
//
// Before dispatching, this enforces a privilege check for
// PROC_PRIVILEGE_USER callers - see syscall_user_may_call() in
// syscall.c. User processes enter through the DPL3 int 0x80 gate;
// syscall policy remains a separate capability boundary.
void syscall_dispatch(syscall_regs_t* regs);


// ===========================================
// STORAGE DEVICES (SYS_STORAGE)
// ===========================================
//
// rdi = syscall_storage_request_t*. Read-only view of the disks and
// partitions the kernel knows (the 'disks' command shows the same). Used
// by the MOSdesk Installer. Changing disks goes through SYS_ROOT commands
// (part, format, install), which need an account password.
#define SYS_STORAGE 41
#define SYS_STORAGE_ABI_VERSION 1u

#define SYS_STORAGE_LIST   1u   // fill devices[capacity], returns the count
#define SYS_STORAGE_STATUS 2u   // install_payload, boot_device
#define SYS_STORAGE_APPS   3u   // apps on the install media: "name bytes\n" lines
                                // into the char buffer at devices (capacity
                                // bytes, NUL-terminated); returns the count

#define SYSCALL_STORAGE_KIND_DISK      0u
#define SYSCALL_STORAGE_KIND_PARTITION 1u

#define SYSCALL_STORAGE_TABLE_NONE 0u
#define SYSCALL_STORAGE_TABLE_MBR  1u
#define SYSCALL_STORAGE_TABLE_GPT  2u

// fs: 0 unknown, 1 empty, 2 MinimaFS, 3 FAT, 4 partitioned
#define SYSCALL_STORAGE_FLAG_BOOT  (1u << 0)   // holds the running system (0:)
#define SYSCALL_STORAGE_FLAG_IN_USE (1u << 1)  // it or a partition on it is mounted

typedef struct {
    char name[16];          // "sata0", "nvme0p2"
    char parent[16];        // partitions: their disk
    char model[41];
    char label[37];
    uint8_t kind;
    uint8_t table;          // disks
    uint8_t fs;
    uint8_t part_kind;      // partitions: 0 minimafs, 1 esp, 2 biosboot, 3 fat, 4 other
    int32_t mounted_drive;  // -1 if not mounted
    uint32_t flags;
    uint32_t sector_size;
    uint64_t size_bytes;
} syscall_storage_device_t;

typedef struct {
    uint32_t size;          // sizeof(syscall_storage_request_t)
    uint32_t version;       // SYS_STORAGE_ABI_VERSION
    uint32_t op;
    uint32_t capacity;
    syscall_storage_device_t* devices;
    uint32_t install_payload;   // STATUS: 1 when 'install' can run
    char boot_device[16];       // STATUS: device mounted as 0:
} syscall_storage_request_t;

// ===========================================
// AUDIO PLAYBACK (SYS_AUDIO)
// ===========================================
//
// rdi = syscall_audio_request_t*. Plays .adi files through whichever
// sound card the kernel found (Intel HD Audio or AC97). One file plays
// at a time for the whole system; OPEN replaces whatever was playing,
// including a file started with the terminal's 'play' command.
#define SYS_AUDIO 42
#define SYS_AUDIO_ABI_VERSION 1u

#define SYS_AUDIO_OPEN   1u   // path: load and start playing; value: byte offset of
                              // the .adi data in the file (0; a .vid soundtrack)
#define SYS_AUDIO_PAUSE  2u
#define SYS_AUDIO_RESUME 3u   // also restarts a file that has ended
#define SYS_AUDIO_STOP   4u   // stop and unload
#define SYS_AUDIO_SEEK   5u   // value: position in milliseconds
#define SYS_AUDIO_VOLUME 6u   // value: 0-100
#define SYS_AUDIO_STATUS 7u   // fills status (works with nothing loaded)

#define SYSCALL_AUDIO_IDLE    0u   // nothing loaded
#define SYSCALL_AUDIO_PLAYING 1u
#define SYSCALL_AUDIO_PAUSED  2u
#define SYSCALL_AUDIO_ENDED   3u   // reached the end; RESUME plays it again

#define SYSCALL_AUDIO_PATH_MAX 256u

typedef struct {
    uint32_t state;          // SYSCALL_AUDIO_*
    uint32_t position_ms;
    uint32_t duration_ms;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t volume;         // 0-100
    char format[16];         // "IMA-ADPCM", "PCM16"
    char driver[24];         // sound card driver in use, "" if none
    char path[SYSCALL_AUDIO_PATH_MAX];
} syscall_audio_status_t;

typedef struct {
    uint32_t size;           // sizeof(syscall_audio_request_t)
    uint32_t version;        // SYS_AUDIO_ABI_VERSION
    uint32_t op;
    uint32_t value;
    char path[SYSCALL_AUDIO_PATH_MAX];
    syscall_audio_status_t status;
} syscall_audio_request_t;

// ===========================================
// AUDIO STREAMS (SYS_AUDIO_STREAM)
// ===========================================
//
// rdi = syscall_audio_stream_t*. Sound a program makes itself (a game's
// effects, a synthesizer), as 16-bit PCM. Up to SYSCALL_AUDIO_STREAMS
// streams play at once, mixed with each other and with the SYS_AUDIO file
// player; each has its own sample rate (resampled to the mix), channel
// count and volume. A stream belongs to the process that opened it and is
// closed when that process exits.
//
// WRITE copies as many frames as fit into the stream's buffer and returns
// that number (0 when it is full): a program writes a little ahead of
// what plays and uses QUERY's `queued` to keep about the same amount
// waiting. Frames that arrive too late are not played late: the stream
// plays silence until there is something again.
#define SYS_AUDIO_STREAM 46
#define SYS_AUDIO_STREAM_ABI_VERSION 1u

#define SYS_AUDIO_STREAM_OPEN   1u  // rate (8000-96000), channels (1-2) -> handle (returned)
#define SYS_AUDIO_STREAM_WRITE  2u  // handle, samples, frames -> frames taken (returned)
#define SYS_AUDIO_STREAM_QUERY  3u  // handle -> queued, capacity, mix_rate
#define SYS_AUDIO_STREAM_VOLUME 4u  // handle, volume (0-100)
#define SYS_AUDIO_STREAM_CLOSE  5u  // handle

#define SYSCALL_AUDIO_STREAMS 8u
#define SYSCALL_AUDIO_STREAM_FRAMES 16384u     // buffer of one stream, in frames

typedef struct {
    uint32_t size;              // sizeof(syscall_audio_stream_t)
    uint32_t version;           // SYS_AUDIO_STREAM_ABI_VERSION
    uint32_t op;
    uint32_t handle;            // 1 .. SYSCALL_AUDIO_STREAMS
    uint32_t rate;              // OPEN: frames per second
    uint32_t channels;          // OPEN: 1 mono, 2 stereo (interleaved L, R)
    uint32_t volume;            // VOLUME: 0-100
    uint32_t frames;            // WRITE: frames in samples
    const int16_t* samples;     // WRITE
    // QUERY (and every op on an open stream) fills in:
    uint32_t queued;            // frames waiting to be played
    uint32_t capacity;          // frames the buffer holds
    uint32_t mix_rate;          // the rate everything is mixed at now
    uint32_t underruns;         // times the stream ran dry while open
} syscall_audio_stream_t;

// ===========================================
// SOUND MIXER (SYS_AUDIO_MIXER)
// ===========================================
//
// rdi = syscall_audio_mixer_t*. Master volume and mute for everything
// played, and the output (jack) the sound card plays to. Every op fills
// in the current state afterwards.
#define SYS_AUDIO_MIXER 43

#define SYS_AUDIO_MIXER_GET    1u
#define SYS_AUDIO_MIXER_VOLUME 2u   // value: 0-100
#define SYS_AUDIO_MIXER_MUTE   3u   // value: 1 = muted
#define SYS_AUDIO_MIXER_OUTPUT 4u   // value: output index

#define SYSCALL_AUDIO_MAX_OUTPUTS 8u
#define SYSCALL_AUDIO_OUTPUT_NAME 40u

typedef struct {
    uint32_t op;
    uint32_t value;
    uint32_t volume;            // 0-100
    uint32_t muted;
    uint32_t output_count;      // 0: no sound card
    int32_t output;             // the output in use, -1 if none
    char driver[24];
    char outputs[SYSCALL_AUDIO_MAX_OUTPUTS][SYSCALL_AUDIO_OUTPUT_NAME];
} syscall_audio_mixer_t;

// ---------------------------------------------------------------------------
// POWER (SYS_POWER)
// ---------------------------------------------------------------------------
// rdi = SYS_POWER_SHUTDOWN or SYS_POWER_REBOOT. Open to user programs (the
// desktop's shutdown button). Returns only when the machine could not do
// it, with SYS_ERR_GENERIC.
#define SYS_POWER 44

#define SYS_POWER_SHUTDOWN 1u
#define SYS_POWER_REBOOT   2u

// ---------------------------------------------------------------------------
// THREADS (SYS_THREAD)
// ---------------------------------------------------------------------------
// rdi = operation, rsi = argument. A thread runs in its program's memory
// (same heap, same globals) on a stack the program provides. Threads of a
// program run in parallel on different CPUs: a new thread goes to the least
// loaded CPU its affinity allows, and the scheduler may move it later (the
// 'threads1cpu' boot flag keeps all of a program's threads on one CPU, see
// SYS_THREAD_INFO). It ends with SYS_EXIT (that thread only); the program
// exiting ends all its threads, and a crash in any thread ends the whole
// program. The SDK's thread.h wraps this.
#define SYS_THREAD 47

#define SYS_THREAD_CREATE 1u   // rsi = syscall_thread_t*: returns the thread id
#define SYS_THREAD_ALIVE  2u   // rsi = thread id: SYS_SUCCESS while it runs,
                               // SYS_ERR_NOTFOUND once it has ended (its
                               // stack may then be freed)

typedef struct {
    uint64_t entry;            // void entry(uint64_t arg), in the program
    uint64_t stack_top;        // end of the thread's stack (program memory)
    uint64_t arg;              // passed to entry in RDI
} syscall_thread_t;

#define SYS_THREAD_SET_FS    3u   // rsi = FS base of the calling thread (its TLS
                                  // block, below 0x0000800000000000); 0 clears it
#define SYS_THREAD_GET_FS    4u   // returns the calling thread's FS base
#define SYS_THREAD_CREATE_EX 5u   // rsi = syscall_thread_ex_t*: CREATE plus an FS
                                  // base and an exit futex; returns the thread id

typedef struct {
    uint64_t entry;            // void entry(uint64_t arg), in the program
    uint64_t stack_top;        // end of the thread's stack (program memory)
    uint64_t arg;              // passed to entry in RDI
    uint64_t fs_base;          // the thread's FS base (TLS); 0 for none
    uint64_t exit_futex;       // 0, or the address of a uint32_t that the kernel
                               // sets to 0 and wakes (all SYS_FUTEX waiters) once
                               // the thread has ended and left its stack
} syscall_thread_ex_t;

// Affinity, priority and CPU queries (threads of the calling program, or the
// caller itself with id 0). The CPU count is SYS_SYSINFO_CORE_COUNT.
//   SYS_THREAD_SET_AFFINITY: rsi = thread id (0 = caller), rdx = CPU mask,
//       bit n = CPU n; 0 = any CPU. SYS_ERR_INVAL when the mask names no
//       online CPU or the thread is not the caller's; SYS_ERR_PERM when the
//       kernel pins threads ('threads1cpu'). Takes effect at once: a thread
//       running on a CPU outside the mask moves.
//   SYS_THREAD_GET_AFFINITY: rsi = thread id (0 = caller): the mask (all
//       online CPUs when unrestricted), or a SYS_ERR_* value (negative).
//   SYS_THREAD_SET_PRIORITY: rsi = thread id (0 = caller), rdx =
//       SYS_THREAD_PRIO_*: the best scheduler level the thread may run at.
//       HIGH (the default) starts at the interactive level and is demoted
//       while it uses its whole time slice; NORMAL and LOW never run above
//       that level, so they only get a CPU when higher levels on it are
//       idle (LOW runs only when nothing else on its CPU wants it, except
//       for the periodic anti-starvation boost). New threads inherit the
//       creating thread's priority and affinity.
//   SYS_THREAD_GET_PRIORITY: rsi = thread id (0 = caller).
//   SYS_THREAD_GET_CPU: the CPU the calling thread runs on right now.
//   SYS_THREAD_INFO: flag bits, SYS_THREAD_INFO_*.
#define SYS_THREAD_SET_AFFINITY 6u
#define SYS_THREAD_GET_AFFINITY 7u
#define SYS_THREAD_SET_PRIORITY 8u
#define SYS_THREAD_GET_PRIORITY 9u
#define SYS_THREAD_GET_CPU      10u
#define SYS_THREAD_INFO         11u

#define SYS_THREAD_PRIO_HIGH   0u
#define SYS_THREAD_PRIO_NORMAL 1u
#define SYS_THREAD_PRIO_LOW    2u

#define SYS_THREAD_INFO_MULTICORE (1u << 0)   // threads run on any CPU (not pinned)

// ---------------------------------------------------------------------------
// WHAT A C LIBRARY NEEDS: futex, clocks, stat/rename, working directory,
// spawn/wait, environment
// ---------------------------------------------------------------------------
// Paths are MinimaFS paths ("0:/dir/file"). "/dir/file" is the root of the
// working directory's drive; anything else is relative to the program's
// working directory (SYS_CHDIR).

// FUTEX: rdi = operation. Waits on / wakes a 32-bit word in the program's
// memory; waiters and wakers are threads of one program.
//   SYS_FUTEX_WAIT: rsi = uint32_t* (4-byte aligned), rdx = expected value,
//                   r10 = timeout in nanoseconds (0 = none; rounded up to
//                   whole milliseconds). Sleeps only while *rsi == rdx,
//                   checked atomically against SYS_FUTEX_WAKE. Returns
//                   SYS_SUCCESS once woken (wake-ups can be spurious: look at
//                   the word again), SYS_ERR_AGAIN when *rsi != rdx, or
//                   SYS_ERR_TIMEDOUT.
//   SYS_FUTEX_WAKE: rsi = uint32_t*, rdx = most waiters to wake. Returns how
//                   many it woke.
#define SYS_FUTEX 48
#define SYS_FUTEX_WAIT 1u
#define SYS_FUTEX_WAKE 2u

// CLOCK: rdi = which clock; returns its value.
//   SYS_CLOCK_MONOTONIC: nanoseconds since boot. Never goes backwards; read
//                        from the CPU's time-stamp counter when it has one.
//   SYS_CLOCK_REALTIME:  nanoseconds since 1970-01-01 by the system clock (UTC
//                        with internet time sync on); millisecond steps, and
//                        it jumps when the clock is set.
//   SYS_CLOCK_TSC_HZ:    time-stamp counter ticks per second when RDTSC is a
//                        usable clock in user code (invariant TSC), else 0.
#define SYS_CLOCK 49
#define SYS_CLOCK_MONOTONIC 1u
#define SYS_CLOCK_REALTIME  2u
#define SYS_CLOCK_TSC_HZ    3u

// STAT: rdi = path, rsi = syscall_stat_t*. SYS_ERR_NOTFOUND when nothing is
// there. A directory reports size 0 and no times.
#define SYS_STAT 50
#define SYS_STAT_FILE 1u
#define SYS_STAT_DIR  2u
#define SYS_STAT_HIDDEN   (1u << 0)
#define SYS_STAT_RUNNABLE (1u << 1)

typedef struct {
    uint64_t size;             // data bytes (0 for a directory)
    uint32_t type;             // SYS_STAT_FILE or SYS_STAT_DIR
    uint32_t flags;            // SYS_STAT_HIDDEN, SYS_STAT_RUNNABLE
    int64_t created;           // seconds since 1970; MinimaFS keeps only the day
    int64_t modified;          // the same; 0 when unknown
} syscall_stat_t;

// RENAME: rdi = old path, rsi = new path, on the same drive. Moves a file or
// a directory, also into another directory. A file already at the new path
// is replaced; a directory there is an error, and so is moving a directory
// into itself.
#define SYS_RENAME 51

// CHDIR: rdi = directory. Sets the program's working directory (shared by
// its threads, inherited by programs it starts). SYS_GETCWD returns it; a
// program that never set one uses the terminal's.
#define SYS_CHDIR 52

// SPAWN: rdi = syscall_spawn_t*. Starts a program (a .run bundle or a plain
// ELF executable) as a child of the caller and returns its pid. Wait for it
// with SYS_WAIT.
#define SYS_SPAWN 53

typedef struct {
    uint64_t size;                  // sizeof(syscall_spawn_t)
    const char* path;               // the program
    const char* const* argv;        // argv[0..argc-1] as the child sees them (argv[0]
                                    // is normally the path); NULL: { path }
    uint64_t argc;
    const char* const* envp;        // NULL-terminated "NAME=value" strings; NULL:
                                    // the environment the caller started with
    const char* cwd;                // working directory; NULL: the caller's
    const char* stdout_path;        // NULL: wherever the caller's output goes; else a
                                    // file (replaced) that receives the child's output
    const char* stderr_path;        // the same for stderr; may name the same file
    uint64_t flags;                 // SYS_SPAWN_PIPE, SYS_SPAWN_STDIN
    uint64_t stack_size;            // bytes of main stack; 0: the default (8 MiB).
                                    // Between 64 KiB and 1 GiB. Stack pages only
                                    // take memory once they are used.
} syscall_spawn_t;

// syscall_spawn_t.flags: stdout and stderr, where no file is given for them,
// go into a pipe that the caller reads with SYS_SPAWN_READ (a terminal
// showing what a program prints while it runs). Programs the child starts
// write to the same pipe. A full pipe makes the writer wait; output written
// after the caller waited for the child (or ended) is dropped.
#define SYS_SPAWN_PIPE (1ull << 0)

// syscall_spawn_t.flags: the child gets a standard input that the caller fills
// with SYS_STDIN_WRITE. Without this it shares the caller's. A program that
// was started without any (by the kernel's own terminal, from the desktop)
// finds its input empty and at its end.
#define SYS_SPAWN_STDIN (1ull << 1)

// SPAWN_READ: rdi = child pid, rsi = buffer, rdx = its size. Takes what a
// child started with SYS_SPAWN_PIPE has printed. Never sleeps. Returns the
// number of bytes; SYS_ERR_AGAIN when there is nothing now but the child
// still runs; 0 once it has ended and everything was read (then SYS_WAIT
// for it, which closes the pipe); SYS_ERR_NOTFOUND when there is no such
// child or it has no pipe.
#define SYS_SPAWN_READ 57

// WAIT: rdi = child pid (SYS_WAIT_ANY for any child), rsi = flags, rdx =
// syscall_wait_t* or NULL. Waits for that child to end and returns its pid;
// its output files are complete by then. SYS_ERR_NOTFOUND when there is no
// such child, SYS_ERR_AGAIN with SYS_WAIT_NOHANG while it still runs. A child
// can be waited for once. Programs started with SYS_EXEC count as children.
#define SYS_WAIT 54
#define SYS_WAIT_ANY     0u
#define SYS_WAIT_NOHANG  (1u << 0)
#define SYS_WAIT_CRASHED (1u << 0)   // syscall_wait_t.flags: it crashed
#define SYS_WAIT_KILLED  (1u << 1)   // it was ended from outside

typedef struct {
    uint32_t exit_code;        // mos_exit()'s value (0-255)
    uint32_t flags;            // SYS_WAIT_CRASHED, SYS_WAIT_KILLED
    uint32_t crash_vector;     // the CPU exception, when it crashed
    uint32_t reserved;
} syscall_wait_t;

// ===========================================
// TASKS (SYS_TASK): what a task manager needs
// ===========================================
// SYS_TASK_LIST (mos_task_list() in minimalos.h):
//   rdi = SYS_TASK_LIST, rsi = buffer, rdx = max entries; returns the count
//   written. One entry per program (a program's threads are counted in
//   `threads`, not listed), kernel tasks included.
// SYS_TASK_END: rdi = SYS_TASK_END, rsi = pid. Ends a user program (and its
//   threads, windows, GPU and audio objects). Kernel tasks, the window
//   manager and the caller itself are refused (SYS_ERR_PERM).
#define SYS_TASK 56
#define SYS_TASK_ABI_VERSION 1u
#define SYS_TASK_LIST 1u
#define SYS_TASK_END  2u
#define SYS_TASK_GPU  3u    // rsi = syscall_gpu_stats_t*: the graphics card, for a Performance page
#define SYS_TASK_CPU  4u    // rsi = syscall_cpu_stats_t*: the processor and what each core ran
#define SYS_TASK_CRASHES 5u // rsi = syscall_crash_info_t*, rdx = max entries: programs that crashed

#define SYS_TASK_FLAG_WINDOW_MANAGER 1u
#define SYS_TASK_FLAG_CRASHED        2u

typedef struct {
    uint64_t pid;
    uint64_t parent_pid;
    char name[64];
    uint8_t state;              // SYSCALL_PROC_STATE_*
    uint8_t privilege;          // SYSCALL_PROC_PRIV_*
    uint16_t threads;           // user threads besides the main one
    uint32_t flags;             // SYS_TASK_FLAG_*
    uint32_t cpu;               // run queue it belongs to
    uint32_t reserved;
    uint64_t cpu_time_ms;       // scheduler ticks it ran (its threads included)
    uint64_t age_ms;            // since it started
    uint64_t memory_bytes;      // committed user pages + SYS_HEAP memory
} syscall_task_info_t;

// SYS_TASK_CRASHES: the last programs ended by a CPU exception, newest first
// (at most SYS_CRASH_HISTORY). Returns how many were written. `serial`
// counts crashes since boot, so a desktop that remembers the highest one it
// saw knows which are new.
#define SYS_CRASH_HISTORY 8u
#define SYS_CRASH_IN_PROGRAM 1u // `offset` is into the program's image (addr2line takes it)
typedef struct {
    uint64_t serial;            // 1 = the first crash since boot
    uint64_t pid;
    char name[64];              // what was started ("0:/programs/app.run")
    uint32_t vector;            // the CPU exception: 0 divide error, 6 invalid opcode, 13
                                // general protection, 14 page fault, ...
    uint32_t flags;             // SYS_CRASH_*
    uint64_t error_code;
    uint64_t rip;
    uint64_t offset;            // rip - image base, with SYS_CRASH_IN_PROGRAM
    uint64_t fault_address;     // page faults: the address it used
    uint64_t uptime_ms;         // when
} syscall_crash_info_t;

// SYS_TASK_GPU: the adapter driving the screen. Engine times are totals since boot: sample twice and divide
// the difference by the time between (now_ns) for a usage percentage, as a task manager does for the CPU.
#define SYS_GPU_ENGINE_3D     0u
#define SYS_GPU_ENGINE_COPY   1u
#define SYS_GPU_ENGINE_DECODE 2u    // video decode (NVDEC)
#define SYS_GPU_ENGINE_ENCODE 3u    // video encode (not used yet: always 0)
#define SYS_GPU_ENGINES       4u
#define SYS_GPU_STATS_ENGINES 1u    // engine_busy_ns is measured (a hardware backend runs)
#define SYS_GPU_STATS_HW_3D   2u    // FarcadeGL draws on the card's 3D engine
typedef struct {
    uint32_t size;                  // sizeof(syscall_gpu_stats_t), set by the caller
    uint32_t flags;                 // SYS_GPU_STATS_*
    char name[64];                  // "NVIDIA GeForce RTX 2060", "" = no graphics card
    char renderer[32];              // what draws FarcadeGL: "nvidia 3D engine", "CPU"
    uint64_t vram_total, vram_used; // bytes (dedicated video memory), 0 = unknown
    uint64_t now_ns;                // when these were taken (monotonic)
    uint64_t engine_busy_ns[SYS_GPU_ENGINES];
    uint64_t engine_jobs[SYS_GPU_ENGINES];
    uint64_t cpu_render_ns;         // FarcadeGL work the CPU did instead (draws and clears it ran)
} syscall_gpu_stats_t;

// SYS_TASK_CPU: the processor (CPUID) and, per online core, its usage over the last second and the
// programs that used it most then (a program's threads count for it; the idle loops do not count).
// Set `size` to sizeof(syscall_cpu_stats_t) before the call.
#define SYS_CPU_TOP          4u
#define SYS_CPU_MAX_CORES    64u
#define SYS_CPU_FEAT_SSE42   (1u << 0)
#define SYS_CPU_FEAT_AVX     (1u << 1)
#define SYS_CPU_FEAT_AVX2    (1u << 2)
#define SYS_CPU_FEAT_AVX512  (1u << 3)
#define SYS_CPU_FEAT_AES     (1u << 4)
#define SYS_CPU_FEAT_FMA     (1u << 5)
#define SYS_CPU_FEAT_VM      (1u << 6)     // running under a hypervisor (hypervisor[] names it)
typedef struct {
    uint64_t pid;
    uint32_t percent;               // of the core's last second
    uint32_t reserved;
    char name[32];
} syscall_cpu_top_t;
typedef struct {
    uint32_t usage;                 // percent busy, last second
    uint32_t top_count;
    syscall_cpu_top_t top[SYS_CPU_TOP];
} syscall_core_stats_t;
typedef struct {
    uint32_t size;
    uint32_t cores;                 // online logical cores (entries in core[])
    char brand[52];                 // "AMD Ryzen 7 3700X 8-Core Processor"
    char vendor[16];                // "AuthenticAMD", "GenuineIntel"
    char hypervisor[16];            // "KVMKVMKVM", "Microsoft Hv", "" = none
    uint32_t family, model, stepping;
    uint32_t base_mhz;              // 0 = unknown
    uint32_t l1d_kb, l1i_kb, l2_kb, l3_kb;
    uint32_t features;              // SYS_CPU_FEAT_*
    uint64_t uptime_ms;
    syscall_core_stats_t core[SYS_CPU_MAX_CORES];
} syscall_cpu_stats_t;

// VM: rdi = operation. Memory of the program's own, in whole 4 KiB pages,
// above everything else it has (addresses from 2 TiB up). Pages read as
// zero until written and take physical memory only from their first use,
// so a large mapping that is never touched costs nothing. Mappings the
// kernel places have an unmapped page on both sides: running off either
// end is a crash, not silent corruption. SYS_HEAP stays what malloc uses;
// SYS_VM is for big blocks, for memory that must be given back, for
// reserving address space, and for running generated or loaded code.
//   SYS_VM_MAP:      rsi = const syscall_vm_map_t*. Returns the address, or
//                    SYS_ERR_NOMEM / SYS_ERR_INVAL.
//   SYS_VM_UNMAP:    rsi = address (page aligned), rdx = length. Frees the
//                    pages; ones that are not mapped are skipped, so part
//                    of a mapping, or several at once, can go.
//   SYS_VM_PROTECT:  rsi = address, rdx = length, r10 = SYS_VM_PROT_* bits.
//                    The whole range must be mapped. Contents are kept,
//                    also while there is no access (SYS_VM_PROT_NONE).
//   SYS_VM_DECOMMIT: rsi = address, rdx = length. Gives the physical memory
//                    back; the pages stay mapped and read as zero again.
// Protection: writable implies readable, and so does executable. Without
// SYS_VM_PROT_EXEC the CPU refuses to run code from the pages. The main
// stack and SYS_HEAP memory are never executable.
#define SYS_VM 55
#define SYS_VM_MAP      1u
#define SYS_VM_UNMAP    2u
#define SYS_VM_PROTECT  3u
#define SYS_VM_DECOMMIT 4u

#define SYS_VM_PROT_NONE  0u
#define SYS_VM_PROT_READ  (1u << 0)
#define SYS_VM_PROT_WRITE (1u << 1)
#define SYS_VM_PROT_EXEC  (1u << 2)

#define SYS_VM_MAP_FIXED    (1u << 0)  // exactly at `address` (page aligned), which
                                       // must be free: nothing is ever replaced
#define SYS_VM_MAP_POPULATE (1u << 1)  // take the physical memory now: fails with
                                       // SYS_ERR_NOMEM instead of a later crash

typedef struct {
    uint64_t size;             // sizeof(syscall_vm_map_t)
    uint64_t address;          // 0: anywhere; else the lowest address wanted
    uint64_t length;           // bytes, rounded up to whole pages
    uint32_t prot;             // SYS_VM_PROT_*
    uint32_t flags;            // SYS_VM_MAP_*
} syscall_vm_map_t;

// SYS_DISPLAY: the displays and their modes. Reading is open to every
// program; only the one that owns the screen (mosWM) may set a mode or place
// them. Displays are numbered from 0, the one the PC started on.
//   SYS_DISPLAY_COUNT: how many displays there are.
//   SYS_DISPLAY_INFO:  rsi = display, rdx = syscall_display_info_t* (its
//                      `size` set). SYS_SUCCESS or an error.
//   SYS_DISPLAY_MODES: rsi = display, rdx = syscall_display_mode_t*, r10 =
//                      room. Returns how many were written, the biggest
//                      first. Without SYS_DISPLAY_CAN_SWITCH these are the
//                      usual sizes: which of them the screen takes shows
//                      only after the restart.
//   SYS_DISPLAY_SET:   rsi = display, rdx = const syscall_display_mode_t*
//                      (0 x 0 = the screen's own resolution; a
//                      refresh_mhz of 0 = the fastest), r10 =
//                      SYS_DISPLAY_SET_* bits.
//   SYS_DISPLAY_LAYOUT: rdx = const syscall_display_place_t*, r10 = how
//                      many, with display 0 among them. Makes one desktop
//                      of these displays: SYS_GRAPHICS_INFO then gives its
//                      whole size to the owner, whose drawing goes across
//                      all of them. Displays with the same place show the
//                      same picture; the ones left out are switched off.
//                      Without a layout (0 of them, or a new owner) there
//                      is display 0 alone. Read the size again after it,
//                      and set the layout again after a SYS_DISPLAY_SET.
//   SYS_DISPLAY_CHANGES: a number that changes when displays come or go.
#define SYS_DISPLAY 58
#define SYS_DISPLAY_COUNT 1u
#define SYS_DISPLAY_INFO  2u
#define SYS_DISPLAY_MODES 3u
#define SYS_DISPLAY_SET   4u
#define SYS_DISPLAY_LAYOUT  5u
#define SYS_DISPLAY_CHANGES 6u
#define SYS_DISPLAY_MAX 8u
#define SYS_DISPLAY_MODES_MAX 64u

#define SYS_DISPLAY_SET_NOW   (1u << 0)  // switch now (SYS_DISPLAY_CAN_SWITCH); the window
                                         // manager then reads SYS_GRAPHICS_INFO again
#define SYS_DISPLAY_SET_SAVE  (1u << 1)  // keep it for the next starts (SYS_DISPLAY_CAN_SAVE)
#define SYS_DISPLAY_SET_TRIAL (1u << 2)  // with SAVE: only for the next start, unless that one
                                         // saves it again (SYS_DISPLAY_ON_TRIAL)
#define SYS_DISPLAY_SET_DRIVER (1u << 3) // alone: the user sees a picture, so keep the display
                                         // driver being tried (SYS_DISPLAY_DRIVER_TRIAL)

#define SYS_DISPLAY_CAN_SWITCH (1u << 0)
#define SYS_DISPLAY_CAN_SAVE   (1u << 1)
#define SYS_DISPLAY_ON_TRIAL   (1u << 2)  // this start tries wanted_width x wanted_height: ask
                                          // the user, and SAVE it if they want to keep it

#define SYS_DISPLAY_SHOWN      (1u << 3)  // it shows a part of the desktop
#define SYS_DISPLAY_DRIVER_TRIAL (1u << 4)  // the graphics card's display driver is used for the
                                            // first time: ask the user. Without a
                                            // SYS_DISPLAY_SET_DRIVER the PC restarts, without the
                                            // driver, in trial_ms

#define SYS_DISPLAY_MODE_CURRENT   (1u << 0)
#define SYS_DISPLAY_MODE_PREFERRED (1u << 1)  // the screen's own, as far as it is known

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz;      // thousandths of a hertz, 0 = not known
    uint32_t flags;            // SYS_DISPLAY_MODE_*
} syscall_display_mode_t;

typedef struct {
    uint32_t size;             // sizeof(syscall_display_info_t)
    uint32_t flags;            // SYS_DISPLAY_CAN_* | SYS_DISPLAY_ON_TRIAL
    uint32_t width;            // now
    uint32_t height;
    uint32_t refresh_mhz;      // 0 = not known
    uint32_t saved_width;      // for the next starts, 0 = the screen's own
    uint32_t saved_height;
    uint32_t wanted_width;     // ON_TRIAL: what this start asked for (compare with width)
    uint32_t wanted_height;
    int32_t  x;                // where it is on the desktop
    int32_t  y;
    uint32_t trial_ms;         // DRIVER_TRIAL
    uint32_t reserved[4];
    char     name[32];         // the screen's name, "" = not known
    char     adapter[64];      // the graphics card
} syscall_display_info_t;

typedef struct {
    uint32_t display;
    int32_t  x;                // its top left corner on the desktop, from 0
    int32_t  y;
    uint32_t reserved;
} syscall_display_place_t;

// SYS_CLIPBOARD: the text every program copies to and pastes from. It is
// kept in memory only, and any program can read it (as on other systems).
//   SYS_CLIPBOARD_SET:     rsi = text, rdx = its length in bytes, at most
//                          SYS_CLIPBOARD_MAX (0 empties it). SYS_SUCCESS or
//                          an error, which leaves the old text.
//   SYS_CLIPBOARD_GET:     rsi = buffer, rdx = its size. Copies as much as
//                          fits (no terminating 0) and returns the whole
//                          length: call with a size of 0 to ask for it.
//   SYS_CLIPBOARD_CHANGES: a number that changes with every SET.
#define SYS_CLIPBOARD 59
#define SYS_CLIPBOARD_SET     1u
#define SYS_CLIPBOARD_GET     2u
#define SYS_CLIPBOARD_CHANGES 3u
#define SYS_CLIPBOARD_MAX (1024u * 1024u)

// FTRUNCATE: rdi = file opened for writing, rsi = length. Shorter drops the
// end, longer adds zeros. (Writing alone never makes a file shorter.) Like
// every write it reaches the disk when the file is closed.
#define SYS_FTRUNCATE 60

// SYS_STDIN: what is typed for a program, or otherwise given to it to read.
//   SYS_STDIN_READ:  rsi = buffer, rdx = its size. Waits until there is
//                    something and returns the number of bytes; 0 at the end
//                    of the input.
//   SYS_STDIN_WRITE: rsi = pid of a child started with SYS_SPAWN_STDIN,
//                    rdx = bytes, r10 = how many. Never sleeps. Returns how
//                    many it took; SYS_ERR_AGAIN when the child has to read
//                    some first; SYS_ERR_NOTFOUND when there is no such child.
//   SYS_STDIN_END:   rsi = pid: nothing more will come.
#define SYS_STDIN 61
#define SYS_STDIN_READ  1u
#define SYS_STDIN_WRITE 2u
#define SYS_STDIN_END   3u

// The environment: a program's entry point gets it as its third argument
// (RDI = argc, RSI = argv, RDX = envp), a NULL-terminated array of
// "NAME=value" strings at the bottom of its stack. The SDK's crt0 keeps it
// in `environ`.

#endif // SYSCALL_H
