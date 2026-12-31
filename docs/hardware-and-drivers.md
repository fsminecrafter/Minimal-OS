# Hardware And Drivers

## Driver Manager Pattern

Hardware support is registered during kernel startup through manager APIs. A
manager selects an available driver, initializes it, and exposes a stable
subsystem interface to the rest of the kernel. This keeps device-specific code
out of terminal commands and protocol implementations.

Relevant interfaces are in `src/intf/x86_64` and implementations are in
`src/modules`:

- `network_manager.h` / network drivers;
- `gpu_manager.h` / framebuffer drivers;
- `usb_manager.h` / host-controller and device drivers;
- audio manager interfaces;
- storage manager and AHCI interfaces.

A missing device is normally a supported degraded state. Graphics can continue
headless, USB can fall back to PS/2, and audio can report that no compatible
controller exists.

## PCI And MMIO

PCI enumeration discovers devices by bus, device, and function. Driver code
reads vendor/device IDs and maps BARs through the kernel MMIO allocator rather
than using arbitrary virtual addresses.

Enabling a device for a driver (`pci_enable_io_busmaster`) also brings it
to full power (D0) if the firmware or a previous OS left it in a sleep
state; until then its registers read as all ones.

The MMIO subsystem reserves a high virtual range, creates page-table entries,
and maps device registers or framebuffer memory. Device mappings must remain
page aligned and should use the mapping helpers rather than direct identity
assumptions.

## Graphics

The display itself still comes from the linear framebuffer the bootloader
set up (VBE on BIOS, GOP on UEFI); the Bochs/VBE driver can also set modes
on QEMU's `1234:1111` device, and `nv_disp.c` those of NVIDIA's Turing cards
(new, off until it is tried with `gpu nvidia display`; see
[the display driver](gpu.md#the-display-driver)). With several displays there is
one desktop over all of them, and the kernel sends each its part. Framebuffers are mapped write-combining (PAT
entry 1), which makes pixel writes to a real graphics card much faster.

On top of that, `gpucore.c` turns each display-class PCI device into a GPU
adapter with video memory: total VRAM, the PCI BAR that is the CPU's window
onto it, where the visible framebuffer sits in VRAM, and a VRAM allocator
for the rest. Drivers:

| Driver | Devices | What it knows |
| --- | --- | --- |
| `gpu_nvidia.c` | NVIDIA, tuned for GTX 10 (Pascal) and RTX 20 / GTX 16 (Turing) | chip and board name, VRAM size from the memory controller, BAR1 window, temperature; with GSP-RM running also 3D, video and the displays |
| `gpu_bochs.c` | QEMU/Bochs standard VGA, one or several | VRAM size, modes, page flipping |
| `gpu_generic.c` | everything else | the framebuffer's BAR as VRAM window |

Drawing commands go through the FGPU command processor (`SYS_GPU`,
`fgpu.c`), whose current backend renders 3D on the CPU. See
[GPU and 3D](gpu.md).

## USB

UHCI and OHCI (USB 1.1) and xHCI (USB 3, every recent PC) controllers are
driven. Directly attached HID boot keyboards and mice work on all three;
hubs, EHCI, and USB storage are not supported yet. On xHCI the kernel takes
the controller over from the firmware (legacy hand-off) and polls its event
ring from the timer interrupt.

PS/2 keyboards work too: the 8042 controller is initialised at boot and its
scan codes are converted to the same HID reports, so layouts and key repeat
behave the same as with USB.

User programs use `SYS_USB` wrappers for initialization, polling, keyboard
presence, key translation, and keyboard metadata.

## Network

Network drivers register with the network manager, which uses the first one
whose card is present: RTL8139 (`rtl8139.c`, QEMU's default) and
RTL8111/8168 (`rtl8168.c`, PCI Express gigabit, `10ec:8168`/`10ec:8161`).
Both are polled from the PIT tick. See [Networking](networking.md).

## Audio

Audio drivers register with the audio manager, which uses the first one whose
hardware is present: Intel HD Audio (`hda_driver.c`, any PCI class 04:03
controller and its codecs), then AC'97 (`ac97_driver.c`). Both are polled
from the PIT tick: they refill the DMA buffers the card has played with
samples pulled from the mixer. The HD Audio driver walks each codec from its
speaker, line-out and headphone pins to a DAC, and resamples when the codec
cannot play a file's rate.

The `kernelaudio` process decodes `.adi` files ahead of the card. Playback is
controlled by the terminal's `play`, `pause`, `stop`, `volume` and `seek`
commands, and by programs through `SYS_AUDIO` ([Playing audio](audio.md)).
Programs that make their own sound (games) use `SYS_AUDIO_STREAM`: up to 8
streams, each with its own rate and channel count, are resampled to the
card's rate and mixed on top of the file player in the mixer
(`audio_streams.c`). A stream's queue is filled by its program and drained
by the driver's refill without a lock, and is closed when its program exits.
`make run QEMU_SOUND=hda` boots QEMU with an HD Audio card instead of AC'97.

If no compatible audio controller is present, initialization reports that state
and the rest of the system continues.

## Storage

Disks are block devices (`blockdev.c`): every SATA disk on every AHCI
controller (`sata0`, `sata1`, ...) and every NVMe namespace (`nvme0`, ...).
MBR and GPT partitions become child devices (`sata0p1`, `nvme0p2`).
MinimaFS works on any block device, so a volume can be a whole disk (the
original layout) or a partition. See [Storage and packages](storage-and-packages.md).

The filesystem uses a DMA bounce buffer for block I/O; the NVMe driver
builds PRP lists and is polled.

## Adding A Driver

A new driver normally needs:

1. a hardware-facing interface structure and callbacks;
2. a manager registration call during `kernel_main()`;
3. PCI/device detection and resource mapping;
4. an implementation under `src/modules` or the relevant subsystem;
5. a fallback behavior when the device is absent;
6. build configuration in `config.mk` if the module is optional.

Keep interrupt handlers short, protect shared state with the appropriate local
interrupt and SMP locking rules, and expose only subsystem-level operations to
commands and user syscalls.
