# User Programs And SDK

## Program Model

The SDK produces self-contained x86_64 PIE programs with no dynamic linker.
The kernel loads these programs as user processes and enters them in ring 3.
The current process model still shares the kernel PML4, so the syscall ABI is a
capability boundary but not yet a fully isolated address-space boundary.

Build a program with:

```sh
Minimal-OS-SDK/build.sh Minimal-OS-SDK/examples/hello.c
```

The output is a `.run` bundle. Import it into MinimaFS, normally under
`0:/programs`, and run it with:

```text
run 0:/programs/hello.run
```

## `.run` Bundles

A `.run` contains a `MINIRUN1` header, an entry table, `main.elf`, and optional
resource files. The kernel extracts `main.elf`, loads its PT_LOAD segments, and
applies supported `R_X86_64_RELATIVE` relocations.

The loader validates:

- ELF64 little-endian format;
- x86_64 machine type;
- `ET_EXEC` or `ET_DYN` image type;
- program-header bounds;
- segment file-size and memory-size relationships;
- maximum file and image sizes.

The loader reads `main.elf` from the file one segment at a time, straight into
the program's pages, so a large program needs no large kernel buffer. A file may
be up to 256 MiB and an image up to 1 GiB; `.bss` takes memory only as it is used.

## Address Space

| Addresses | Contents |
| --- | --- |
| below 4 GiB | `SYS_HEAP` memory (`malloc`); the rest belongs to the kernel and is not accessible |
| `0x10000000000` (1 TiB) | the image, each segment with its own protection |
| from `0x20000000000` (2 TiB) | `SYS_VM` mappings |
| up to `0x7FFFF0000000` | the main stack: 8 MiB unless `SYS_SPAWN` sets `stack_size`, with 64 KiB of no-access guard below it |
| `0x7FFFF8000000` | `argv`, `envp` and their strings |

Stack and `SYS_VM` pages take physical memory on first use. The stack, `SYS_HEAP`
memory and `SYS_VM` mappings without `SYS_VM_PROT_EXEC` cannot be executed. The
SDK's `link.ld` still links everything into one segment, so an SDK program's
image is readable, writable and executable as a whole.

The SDK linker script keeps the image base-relative. External symbols are not
available because there is no dynamic linker or libc at runtime.

## Window Frames

`SYS_WINDOW_PRESENT` copies pixels into a kernel frame and mosWM copies them out
again (`SYS_WINDOW_GET_FRAME`); that path is unchanged. Three ops, appended to
`syscall_window_op_t`, share the frame instead (`syscall_window_shared_t`, passed in
the `shared` member of the request, which shares storage with `frame`):

- `SYS_WINDOW_MAP_FRAME` maps the window's two buffers (one object, `buffer_count` 2,
  `buffer_stride` bytes apart, `width * 4` bytes per row). The owner gets them
  writable, the registered manager read-only, nobody else (`SYS_ERR_PERM`). The first
  call by the owner turns the window into a shared one (its pixels become buffer 0);
  the manager asking about a window that is not shared gets `SYS_ERR_AGAIN` and keeps
  using `GET_FRAME`. `SYS_ERR_NOMEM`: no contiguous memory, or over the 128 MiB limit
  for shared frames (counted separately from the 64 MiB of the copy path). Every call
  makes a new mapping; the caller unmaps it (`SYS_VM_UNMAP`, `2 * buffer_stride`).
- `SYS_WINDOW_PRESENT_SHARED`: owner only; `flags` is the buffer number that is ready,
  `x/y/width/height` the damage (both 0: everything). That buffer becomes the front
  one (what the manager shows); the owner draws into the other. Damage is the
  part that differs from the buffer shown before.
- `SYS_WINDOW_TAKE_DAMAGE`: manager only. Returns the geometry, `generation`, `front`,
  `frame_version` and the union of damage rectangles since the last call (copy-path
  presents are included; `buffer_count` is 0 for those windows), and clears it.

Resizing replaces the object: the window drops its reference, `generation` increases,
`front` becomes 0 and the old front pixels are copied into the new buffer 0. Existing
mappings stay valid, show the old frame and are no longer updated; mapping again gives
the new buffers. The old frames are freed when the last process unmaps them or ends,
and a closed window's frames likewise. `window_manager_present_target()` /
`window_manager_present_done()` (the target holds its own reference on the frames) let kernel code (FGPU `op_present`) render into the
back buffer and publish it with a damage rectangle; they fall back to the copy path
(return false) when the window cannot be shared.

## Arguments And Exit

The first argument is the program path. Extra arguments follow it. The SDK
runtime calls `mos_exit(code)` to terminate, passing the low 8 bits of `code`
back to the kernel. Returning from `main()` passes its return value as the exit
code. A user-mode CPU fault terminates the program with code `0xff` and prints
a crash reason, such as `Program crashed! Code 0xff: Memory page fault.`

Use `mos_register_cleanup()` when a user program needs a chance to save state
before Ctrl+C or a requested termination. The kernel gives the cleanup callback
a bounded period before force termination.

Heap allocations made through the SDK are tracked by their owning process.
Explicitly free allocations when practical; any remaining allocations are
reclaimed when the process exits or is terminated. Invalid or cross-process
heap pointers are rejected by the heap syscalls. This is exit-time reclamation,
not tracing garbage collection, so it does not collect unreachable objects
while a process is still running.

## SDK Runtime

The SDK provides freestanding headers and small wrappers rather than a normal
libc. Common facilities include:

- `stdio.h`: terminal output helpers;
- `stdlib.h`: heap, random bytes, and integer conversion;
- `string.h`: memory and string operations;
- `minimalos.h`: core syscalls and package/file wrappers;
- `net.h`: TCP, UDP, DNS, and polling;
- `graphics.h`: graphics operations;
- `x86_64/user_sysinfo.h`: system and memory statistics.

The runtime is built with freestanding flags, no stack protector, no exceptions,
no RTTI, and no dynamic linker. See [SDK syscalls](user-sdk-syscalls.md) for
API contracts and examples.

## `.slib` Bundles

The SDK can build a shared-library bundle:

```sh
Minimal-OS-SDK/build.sh --slib Minimal-OS-SDK/libraries/minimaSSL
```

A `.slib` contains:

- `library.elf`;
- `exports.txt` with global symbols;
- public headers under `include/`.

Programs load libraries themselves, with the SDK's `slib.h`: the first call of a
library's function finds `NAME.slib` in the working folder or in
`0:/programs/libraries` and maps it. The kernel only provides the memory calls
(`SYS_VM`). The build puts the SDK's five libraries (`image`, `archive`, `json`,
`http`, `config`) into `0:/programs/libraries` on every ISO. How to use and make them:
[Shared libraries](../Minimal-OS-SDK/docs/libraries.md).

The kernel's own TLS code is linked into it. `minimaSSL.slib` is also installed, at
`0:/etc/minimaSSL.slib`, for programs that want it.

## Writing A Program

A minimal program should include the SDK headers, perform work, and terminate:

```c
#include "minimalos.h"
#include "stdio.h"

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    puts("hello from user space");
    mos_exit(0);
    return 0;
}
```

For long-running programs, sleep or poll rather than busy-looping. Network
programs must call `mos_net_poll()` or use the deadline helpers so the kernel
network stack can process incoming frames.

## Security And Capability Notes

User programs can access only syscall operations permitted by the kernel's
privilege table. DHCP is privileged. File, network, process, graphics, USB,
heap, random, and package operations have individual validation paths.

Do not pass kernel pointers through the ABI. Use the public request structures,
user buffers, and returned handles. Always close file, TCP, UDP, and TLS handles.
