# Improvement plan

What is missing in Minimal-OS, MOSdesk, the Farcade Engine and the apps, and in
which order to add it. Written 2026-12-30 from the source of all repositories.

- **Now** comes first: bugs, safety, and things that unblock others.
- **Next** is what people would notice most.
- **Later** is large, or waits for something else.
- **Size:** S = days, M = a week or two, L = a month or more (one person).

The engine has its own detailed plan, [farcade-engine-plan.md](farcade-engine-plan.md).
Its step names (OS-6, E0, H3...) are used here and not explained again.

## The short version

If only ten things get done, take these, in this order:

1. ~~Find the rare kernel crash after `smp_priority` (H3).~~ Done.
2. Finish and publish release 0.4.53, which is a draft without files.
3. Sign Deliver packages, and move Deliver from KTLS to TLS 1.3.
4. Turn on SMEP, SMAP and the stack protector in the kernel.
5. Make MinimaFS survive a power cut, and add a disk check tool.
6. Fix the known bugs of the Files windows.
7. ~~One clipboard for all apps.~~ Done.
8. ~~PNG and JPEG in Photos.~~ Done.
9. Job system, allocator and profiler for the engine (E0).
10. USB hubs and gamepads (OS-8).

## Done in this round: HTTPS that checks who it talks to

Until now the kernel's TLS 1.3 client accepted any certificate. It now checks
the issuer (Mozilla's roots), host name, dates and the server's signature, with
BearSSL inside MinimaSSL. `wget`, the clock sync and Mxplorer use it. See
[networking.md](networking.md#tls-and-wget). What is still open:

| Item | Why | Size | Done when |
| --- | --- | --- | --- |
| Outside review of `tls13.c` and MinimaSSL | Nobody independent has read it | - | A reviewer's findings are fixed and linked in `SECURITY.md` |
| Refresh the root list with every release | Issuers get added and distrusted | S | The release checklist runs `tools/make_roots.py` |
| Notice revoked certificates | A stolen certificate works until it expires | M | A revoked test certificate is refused (CRL sets or short-lived certificates) |
| Test on real machines | Only QEMU has run it | S | `wget https://...` works on a PC with RTL8168 |

## Done: starting, displays and the desktop's basics

The start is one continuous picture in the screen's own resolution, from GRUB to
the desktop ([boot-and-kernel.md](boot-and-kernel.md#the-picture-while-it-starts)).
Settings > Display changes the resolution
([installing.md](installing.md#resolution)) and the scale. The panel has room for
every window, with the programs' own icons. Alt+Tab, Alt+F4 and the Windows key
work, and typing in the open menu searches it.

## Done: apps that belong together

Every built-in app has the same toolbar, start page, file dialogs and colours,
made with [easyui](easyui.md). Paint saves pictures. All programs share one
[clipboard](clipboard.md) for text. Programs wait for events
([windows.md](windows.md#mos_window_wait_event)) instead of looking 60 times a
second: twelve open and unused apps took about 90 % of a processor core in QEMU
before, and take under 3 % now. Settings > Display has a drop-down list of
resolutions.

## Done: a compiler on Minimal-OS

`gcc` and `g++` 15.1 run on the OS with the whole C and C++ standard library
([build-targets.md](build-targets.md#the-compiler-on-the-iso)). They are on every
ISO, and the SDK is an option in `build.sh`. `msdk new myapp` and `msdk --run myapp`
make and start a windowed app without a PC. Programs can read what you type in
Terminal, and Ctrl+C also ends the helpers a program started. Folders hold up to
1024 entries instead of 64, and a busy program on the first processor core no
longer loses up to a third of its time to the idle loop.

Code is the editor for it: F5 builds and runs, errors are shown in the text and as
a list, and it has New project, search in all files and go to definition. A program
is written, built and corrected without Terminal. What is still open:

| Item | Why | Size | Done when |
| --- | --- | --- | --- |
| `make`, or incremental builds in `msdk` | Each build compiles every file | M | Changing one of ten files compiles one |
| A ready-made compiler to download | The first build of an ISO takes 15 to 40 minutes longer | S | `build.sh` downloads it and checks it |

## Done: shared libraries

`.slib` libraries load when a program first calls them, and `msdk` makes them on the
OS ([libraries.md](../Minimal-OS-SDK/docs/libraries.md)). Five come with the system:
`image` (PNG, JPEG, GIF, BMP, IMG), `archive` (zip, tar, gz), `json`, `http` and
`config`. Photos and Paint open all of these pictures and Paint saves PNG; the new app
Archives looks into zip and tar files, unpacks them and makes zip files.

Downloads no longer stall: the kernel now tells the server when its receive buffer has
room again. 700 KB took 20 seconds in QEMU before, 4 MB take 0.1 seconds now.

Open: WebP and saving JPEG, zip files over 4 GB, and Mxplorer still has its own copy of
the picture decoder.

## Done after that: Linux programs, Java and the H3 crash

- Programs made for Linux run without changes: [linux-programs.md](linux-programs.md).
- `java` and `javac` work in the Terminal, and Code builds and runs Java. Build option
  `JAVA=1`.
- The crash after `smp_priority` (H3): a timer interrupt between two instructions of the
  very first switch to a thread made the kernel go on at address 0. `context_switch.asm`
  now reads the address before it turns interrupts on. `os0test` starts 1,500 threads to
  check it.
- Memory of programs with threads: when one thread gave memory back while another got some
  at the same place, the new memory could be taken away again (`prune_tables` in `uvm.c`).
- Every new thread lost 16 KB of kernel memory.

## Done after that: windows and OpenGL for Linux and Java programs

- Programs that use GLFW open windows on the desktop, also Java programs with LWJGL.
- OpenGL 3.3 and older on top of FarcadeGL, with a compiler for GLSL:
  [linux-programs.md](linux-programs.md#windows-and-opengl). 39 scenes look like Mesa's.
- FarcadeGL draws textured, blended 2D about three times faster on processors with AVX2.

## In progress: Project Zomboid

- Sound for Linux programs: our own `libasound`, which OpenAL also uses.
- Folders with up to 32,768 files (the game's map has 12,212 in one), and `tools/mkdisk`,
  which makes a drive of a folder on another computer.
- Names of up to 255 bytes, which the game's database library needs.
- `./build.sh` has it as an option: [linux-programs.md](linux-programs.md#project-zomboid).
- The menu, saved games, a world and walking around work in VirtualBox.
- Not yet: a good speed, the video behind the menu, the game's sound.

After that, drawing with the graphics card.

## 1. Minimal-OS core

| When | Item | Why | Where | Size | Done when |
| --- | --- | --- | --- | --- | --- |
| Now | Publish 0.4.53 | The newest public download is 0.4.50; everything since exists only as source | GitHub release | S | The release has an ISO that boots |
| Now | Authenticated Deliver | KTLS sends its key in the clear, and packages are not signed: whoever controls the network can install programs | `src/impl/net/tls.c`, `programs/dlr`, Deliver server | L | A changed package or a false server is refused; KTLS is gone |
| Now | SMEP, SMAP, stack protector | None is on. They turn many kernel bugs from "takes over the PC" into "crashes" | `src/impl/x86_64`, `Makefile` | M | The kernel boots with all three and `ci-os0` passes; user memory is only touched through copy helpers |
| Next | MinimaFS crash safety and a check tool | A power cut during a write can leave the disk inconsistent, and nothing repairs it | `src/impl/filesystem` | L | A test that kills QEMU at random writes never loses an old file |
| Next | USB hubs, storage and gamepads (OS-8) | Keyboards behind a hub do not work; there is no way to bring files in by USB stick | `src/modules/USB` | L | A stick behind a hub shows up as a drive |
| Next | FAT32 through normal file calls (OS-8) | The driver exists, programs can't use it | `src/impl/filesystem` | M | Files opens a FAT32 partition |
| Next | Owners and permissions for files | Any program may read or change any user's files | filesystem, `mos_open`, login | L | One user can't open another's home |
| Next | More network cards: Intel e1000, virtio-net | Only RTL8139 and RTL8168 work | `src/modules/Network` | M each | DHCP and `wget` work on each in QEMU |
| Later | Address space randomisation | Makes attacks on programs and the kernel harder | loader, linker script | M | Two runs of a program have different addresses |
| Later | IPv6, Wi-Fi, suspend | Expected of a daily system; each is a project of its own | - | L each | - |

## 2. MOSdesk and mosWM

| When | Item | Why | Where | Size | Done when |
| --- | --- | --- | --- | --- | --- |
| Now | Fix the Files window bugs | On the 0.4.54 list | `mosWM/main.c` (`browser_*`) | S | Each has a written reproduction that no longer works |
| Now | Test compositing from shared frames (H4) | It replaces a copy per frame, but nobody has tested it | `mosWM/main.c` | S | Screenshots match the old path; the frame time is measured |
| Now | Split `mosWM/main.c` | 10,782 lines: compositor, Files, menus and settings in one file make every change risky | `mosWM/` | M | One file per part, same screenshots before and after |
| Next | Select and copy text on web pages; pictures on the clipboard | All apps share one text clipboard now, but Mxplorer copies only its address | `Mxplorer`, `SYS_CLIPBOARD` | M | Copy a sentence in Mxplorer, paste it in Edit |
| Next | A light or dark setting for all apps | Each app decides for itself now | Settings, `easyui`, `mosWM` | S | One switch changes every app |
| Next | Snap windows with the keyboard | Alt+Tab, Alt+F4 and the Windows key work; snapping still needs the mouse | `mosWM` | S | A key puts the window on a side |
| Next | Notifications with a history | Pop-ups vanish; there is no place to look them up | `mosWM`, `popup` service | M | A missed message can be read later |
| Next | Screenshots and a lock screen | Basic, and the lock needs only the existing login | `mosdesk/main.c`, `mosWM` | S each | Print Screen saves a picture; Super+L asks for the password |
| Next | "Open with" and default apps | File types are fixed in the code | Files, settings | S | A double-click respects the user's choice |
| Later | Virtual desktops; plugging a screen in while the system runs; display drivers for more cards | Several monitors and refresh rates are in. On a PC they need the NVIDIA driver (`gpu nvidia display`), which still has to be tried on a card | `mosWM`, GPU drivers | L | - |
| Later | Accessibility: high contrast, full keyboard use | There is a 200 % scale now; some people can't use a mouse | `easyui`, `mosWM` | L | Every built-in app is usable at 200 % and without a mouse |

## 3. Farcade Engine

The editor, Lua, forward renderer, particles, audio mixer, model import and game
export work. The gaps, checked against the engine's source:

| When | Item | Why | Step | Size | Done when |
| --- | --- | --- | --- | --- | --- |
| Now | Job system, allocator, profiler | `engine/core` holds only math, paks and the file layer; the engine uses one thread for its own work | E0.1 to E0.4, E0.10 | L | The frame scales on 4 cores and the profiler shows it |
| Now | Loading in the background | Paks load while the game waits | E1.9 | M | A level loads behind a moving loading screen |
| Now | Correct the audio docs | `docs/modules.md` says audio doesn't play yet, but `engine/audio` has a mixer | - | S | Docs and code agree |
| Next | Physics: Jolt, or finish the own solver | No continuous collision (fast bodies pass through walls), no sleeping bodies, no concave meshes | C6 | L | A bullet at 300 m/s hits a thin wall; 500 resting boxes cost almost nothing |
| Next | Prefabs and more templates | Objects can only be copied, not changed in one place | editor | M | Editing a prefab updates every copy |
| Next | Gamepads | Needs USB support from the OS | OS-8, E9.1 | M | A template game is playable with one |
| Next | Render targets | Needed for real shadows, mirrors and post effects on the GPU | OS-6.3 | L | The shadow map runs on the GPU |
| Later | C++ gameplay | Needs the native toolchain | E2, E4 | L | A C++ module reloads in the editor |
| Later | Virtual geometry, compute | The large step in picture quality | E5 to E8 | L | See the engine plan |

## 4. Apps in MOSdesk

| App | Now | Next | Later |
| --- | --- | --- | --- |
| **Photos** | Slideshow, full screen | WebP | Crop, rotate, save |
| **Video** | Full screen, volume | Speed, resume where you stopped | Subtitles |
| **Code** | UTF-8 (drawn as `?` today) | Split view, rename in all files | Debugger |
| **Tasks** | Details for one process: its threads, start time, path | History graphs per process | Limits per process |
| **Edit** | UTF-8 (drawn as `?` today) | Files over 256 KB | Recover unsaved text after a crash |
| **Paint** | Shapes, text, any colour | Select and move, picture size | Layers |
| **Mxplorer** | Certificate details behind the padlock | POST forms, WebP and SVG pictures, web fonts | Canvas, WebSockets, `<audio>`, one process per tab |
| **Terminal** | Tabs | Search in the output | - |
| **New apps** | `.mpkg` in Archives | An app store on top of Deliver, **after** packages are signed | Mail, calendar |

Mxplorer should be the first app in a process of its own per tab: it runs code
from strangers, and a bug in its picture decoders or JavaScript engine reaches
everything the user can reach.

## Housekeeping

| Item | Why | Size |
| --- | --- | --- |
| CI for MOSdesk and the SDK | Neither has any; breakage shows only when Minimal-OS is built | S |
| Build and boot MOSdesk in Minimal-OS's CI | Today CI only waits for the kernel's terminal | M |
| Run `tools/debug/https_test.sh` in CI | It covers the whole path from `wget` to the certificate check | S |
| Stop tracking `mosWM/dist` in MOSdesk (37 MB, a copy of `mosWM/assets`) and `tools/debug/kernel.iso` here | Every clone downloads them | S |
| Decide the licence of the runtime files (H6) | Needed before others ship programs | S |
| Bring the README's "Usage" up to date | It uses a hand-written QEMU line where `make run` does it better | S |

## How to use this list

Take items from the top of "Now". Each item is one branch with a test that fails
before it and passes after it. When an item is done, delete its row here and add
a line to the release notes.
