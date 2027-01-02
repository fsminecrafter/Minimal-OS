# Build Targets

The default Make target is `build-x86_64`. The build uses the
`x86_64-elf` cross-compiler at `$HOME/cross/bin` and host tools including Make,
NASM, Python 3, GRUB utilities, and xorriso.

## Common targets

| Command | Result |
| --- | --- |
| `make` or `make build-x86_64` | Build and link the kernel, package resources, and produce `dist/x86_64/kernel.iso` |
| `make minimaSSL-slib` | Build the SDK minimaSSL library used by the package build |
| `make test-host` | Compile and run the host-side C tests without booting the OS |
| `make ci-test` | Build the ISO and boot a headless QEMU smoke test |
| `make ci-interact` | Build and run the scripted serial-console test |
| `make run` | Build the ISO, create the install target image if needed, and boot the ISO in QEMU |
| `make mosdesk` | Build the ISO with MOSdesk included |
| `make run-mosdesk` | Build and run the MOSdesk ISO in QEMU |
| `make mosdesk-doom` | Build the MOSdesk ISO with Doom (1993) included |
| `make run-mosdesk-doom` | Build and run the MOSdesk ISO with Doom in QEMU |
| `make mosdesk-fe` | Build the MOSdesk ISO with the Farcade editor and the game player |
| `make mosdesk-fe TESTMAP=lite` | The same with a test map: the engine's example world (Are Valley, 4 x 4 km, about 65 MB) in `0:/projects`. `TESTMAP=full` is the 8 x 8 km one (about 460 MB). See [Test map](#test-map) |
| `make all` | Build the MOSdesk ISO with everything: Doom and the Farcade editor (`make mosdesk-fe DOOM=1`) |
| `make toolchain` | Build the C and C++ compiler that goes on the ISO, or find it in the cache. See [The compiler on the ISO](#the-compiler-on-the-iso) |
| `make packages` | Build Deliver install packages in `build/dlrpackages`: `MOSdesk.mpkg`, `Doom.mpkg`, `Farcade.mpkg`, each with its folder and `.pkg` manifest. Copy them into `0:/var/dlrd/packages` and `dlr serve` offers them (`dlr install Doom`). `DLR_PACKAGES_DIR=` puts them elsewhere |
| `make netboot` | Serve the built ISO for PXE boot on the LAN; requires elevated network setup |
| `make run-installed` | Boot `INSTALL_DISK` as a BIOS-installed system |
| `make run-installed-uefi` | Boot `INSTALL_DISK` with OVMF UEFI firmware |
| `make run-hyperv` | Run the Hyper-V-oriented QEMU test environment |
| `make clean` | Remove build outputs and all files ending in `.run` under the repository |

The full build and debugging overview is in
[Build and Debugging](build-and-debugging.md). The host and QEMU test coverage
is detailed in [Testing](testing.md).

## Build menu

`./build.sh` is a text menu for the same choices: GPU firmware, MOSdesk and its
apps, the test map (MOSdesk > Test map: none, lite or full) and the kernel
modules. It shows the `make` command it will run; `./build.sh --dry-run` only
prints it.

## The compiler on the ISO

Every ISO has `gcc` and `g++` for Minimal-OS on it, which setup puts in `0:/gcc`.
[Compiling on Minimal-OS](https://github.com/fsminecrafter/Minimal-OS-SDK/blob/main/docs/compiler.md)
says how to use them.

| Setting | What it does |
| --- | --- |
| `TOOLS=1` | The default: the compiler is on the ISO |
| `TOOLS=0` | Leaves it out: a smaller ISO, and nothing to build first |
| `SDK=1` | Adds the SDK in `0:/sdk` (headers, guides, examples) and `msdk` |
| `JAVA=1` | Adds Java 25, downloaded ready-made: about 80 MB more on the ISO and 211 MB on the drive. Works with `TOOLS=0` too. See [linux-programs.md](linux-programs.md) |
| `TOOLS_ADD="work/a.c=/path/a.c"` | Puts files or folders of your own on the drive |
| `make pz PZ_USER=name` | Gets Project Zomboid from your Steam account and makes the drive `pz.img`. `make run-pz` starts it in QEMU. See [linux-programs.md](linux-programs.md#project-zomboid) |
| `TOOLCHAIN_CACHE=` | Where the finished compiler is kept: `~/.cache/minimal-os/toolchain` |

The first build makes the compiler from source with the SDK's
`toolchain/build.sh`. It downloads about 130 MB and takes 15 to 40 minutes. Later
builds take it from the cache. It is only built again when the files in that
folder change.

On the ISO it is one compressed file that GRUB loads into memory, like the kernel.
It adds 57 MB to the ISO and 157 MB to the drive, and while the ISO starts it needs
about that much memory: give a virtual machine 1 GB or more. `TOOLS=0` needs neither.

## Test map

`TESTMAP=lite` or `TESTMAP=full` builds the Farcade Engine's example world with
the engine's own tools and puts it on the ISO as an ordinary project. Open it
in the editor with File > Open project (it is in `0:/projects`), or:

```
run 0:/programs/FarcadeEditor.run --project 0:/projects/are-valley-lite
```

The editor's camera starts at the origin, inside the valley, so the view looks
empty at first: press Play to fly over the map, or select Terrain and press F.
Trees and textures need the FarcadeGL renderer (the button at the top right
switches from "CPU preview").

| | lite | full |
| --- | --- | --- |
| Folder in `0:/projects` | `are-valley-lite` | `are-valley` |
| Size on the ISO and the disk | about 65 MB | about 460 MB |
| Download, the first time | about 100 MB | about 1.5 GB |

- The downloads (free assets and elevation data) stay in
  `~/.cache/minimal-os-testmap` (`TESTMAP_CACHE=`), which `make clean` does not
  touch. The world is built again only when the engine's commit changed.
- The full map does not fit the 256 MB disk image `make run` uses. Install to a
  larger disk, or boot RamFS with 4 GB of memory or more: the RAM disk grows to
  what the ISO carries. `make run-mosdesk-fe TESTMAP=...` gives QEMU 4 GB (lite)
  or 8 GB (full) unless `QEMU_MEM` is set.
- The installer lists the map as an app of its own, so it can be left out.

## Build products

The kernel link output is `dist/x86_64/kernel.bin`. The build copies it into
`targets/x86_64/iso/boot/kernel.bin`, embeds the install and firmware packages,
then writes the bootable ISO to `dist/x86_64/kernel.iso`.

The resource package inputs are:

```text
src/resources/install1 -> 0:/etc
src/resources/install2 -> 0:/programs
src/resources/install3 -> 0:/services
```

The source resources are not build output. Edit them in place; the Makefile
repackages them as part of the kernel build.

## QEMU disk images

The default `make run` expects `sata256.img` to exist for the guest's primary
disk. Create a blank image if you do not already have one:

```sh
fallocate -l 256M sata256.img
```

The second disk for the installer is `install-target.img`. It is created
sparsely by Make when needed and defaults to 8 GiB. It is separate from the
primary disk image.

Useful overrides include:

```sh
make run INSTALL_DISK=install-target.img INSTALL_DISK_SIZE=16G
make run QEMU_SOUND=hda
make run-two QEMU_TWO_MCAST=230.0.0.1:12345
```

`run-two` needs `sata256.img`; if `sata256-2.img` does not exist, the target
copies the first image as its starting point. Use disposable test images for
filesystem and installer experiments.

## MOSdesk build

`make mosdesk` builds the desktop ISO; `make run-mosdesk` builds and launches
it. The targets build MOSdesk programs against this checkout's SDK. The
`MOSDESK_DIR` variable can point to another MOSdesk checkout, and
`MOSDESK_USE_LOCAL=1` tells the build to use already checked-out submodule
contents without fetching pinned revisions.

`make mosdesk-doom` builds the same desktop ISO with Doom on it: id
Software's GPL Doom engine, ported in `Minimal-OS-SDK/programs/doom` (its
README has the controls and details), drawing through FarcadeGL. The game
data is Freedoom: Phase 1, which the build downloads once and checks against
its SHA-256; `make mosdesk-doom DOOM_WAD=/path/to/DOOM.WAD` uses your own copy
of Doom instead (id's WADs are not free to redistribute, so none is bundled).
Doom and its data go on the ISO as the `mosgames` boot module, which setup
(`format`, `install`, RamFS) unpacks into `0:/programs`; the launcher then
lists Doom. RamFS boots get a larger RAM disk when the module is there. A
plain `make mosdesk` afterwards leaves Doom out again.

NVIDIA firmware is an optional build input. `make gpu-setup` downloads firmware
for the default supported card; choose another supported model with, for
example, `make gpu-setup GPU="GTX 1660 Ti"`. See
[GPU documentation](gpu.md#firmware-files) before distributing an image that
contains firmware.

## QEMU variants

The Makefile has additional targets for hardware and debugging scenarios:

| Target | Use |
| --- | --- |
| `run-audio` | Capture QEMU audio to WAV files |
| `run-sdl` | Use QEMU's SDL audio backend |
| `run-alsa` | Use QEMU's ALSA audio backend |
| `run-ps2` | Boot with PS/2 input instead of the configured USB devices |
| `run-int` | Log interrupt activity |
| `run-de` | Keep QEMU running after guest errors for debugging |
| `run-dex` | Start QEMU paused with the GDB stub enabled |
| `run-two` | Start two guests on a multicast network |

Some audio and network variants assume host audio devices, tap interfaces, or
other local setup. Check the target command in the root Makefile before using
one on a host with different devices.

## Cleanup

`make clean` removes `build/`, `dist/`, `Minimal-OS-SDK/build`, and generated
minimaSSL bundles. It also executes `find . -type f -name '*.run' -delete`,
which removes every `.run` file beneath the repository, including any
hand-authored or otherwise valuable bundle. Back up or move `.run` files you
need before running `make clean`.

The clean target does not remove disk images such as `sata256.img` or
`install-target.img`.
