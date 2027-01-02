# Linux programs and Java

Minimal-OS runs programs that were made for Linux, as they are: 64-bit x86 (ELF)
files, with the C library they were built for. That is how Java runs here: it is the
official Java for Linux.

There is no virtual machine and no translation. A Linux program asks the system for
things in Linux's way, and the kernel answers it directly (`src/impl/lx`).

## Java

Build the ISO with Java:

```bash
make JAVA=1 MOSDESK=1 build-x86_64
```

or tick **Java 25** in `./build.sh`. The first build downloads Java (about 140 MB) and
keeps it in `~/.cache/minimal-os/java`. It needs `curl`, `xz` and `ar`.

In the Terminal:

```text
javac Main.java
java Main
```

In Code, **Ctrl+Shift+N** has the type *Java program*, and **F5** builds and runs the
open `.java` file. Give a virtual machine 2 GB of memory or more.

| Included | Not included yet |
| --- | --- |
| `java`, `javac`, `jar` and the class library | Swing, AWT and JavaFX |
| Windows and OpenGL with LWJGL 3, as Java games use them | |
| Threads, virtual threads, files, zip | The network: `Socket`, `HttpClient` |
| | Starting other programs (`ProcessBuilder`), so also `jshell` |

## Windows and OpenGL

Linux and Java programs open windows on the desktop, and draw in them with OpenGL.
Two libraries of ours stand in for Linux's:

| Library | What it does |
| --- | --- |
| `libglfw.so.3` | [GLFW](https://www.glfw.org) 3.4: windows, keyboard, mouse, clipboard, full screen |
| `libGL.so.1` | OpenGL 3.3 and the older fixed functions, translated to FarcadeGL. It contains a compiler for GLSL shaders |

`JAVA=1` puts both on the drive. Nothing has to be set up: a program that is linked with
GLFW and OpenGL gets them, and so does a game that brings its own GLFW, because the system
gives the loader ours instead. Windows need the desktop: without mosWM a program runs, but
nothing of it is on the screen.

A Java program with [LWJGL 3](https://www.lwjgl.org) runs as it is:

```text
java -cp "/game/*" Main
```

| Works | Does not yet |
| --- | --- |
| Vertex and index buffers, vertex arrays, `glBegin`, matrices, lights, fog | Display lists, `glDrawPixels`, `glBitmap` |
| GLSL 1.10 to 3.30: vertex and fragment shaders | Geometry shaders |
| 2D textures, mipmaps, drawing into textures, depth textures | Cube, 3D and array textures; drawing into several textures at once |
| Blending, depth, stencil and alpha tests, scissor | Multisampling (asking for it is allowed, edges stay as they are) |
| Instancing, points, lines | Line and polygon stipple |
| Several windows, full screen (a smaller size than the desktop's is enlarged to fit), mouse lock | Game controllers, cursor pictures, window icons, Vulkan |

The processor draws everything for now, also on a PC with an NVIDIA card. It uses all its
cores, and with AVX2 eight pixels at a time, so 2D games and simple 3D are fine and large
3D scenes are slow.

Textures that are not being drawn are kept packed in the program's own memory, so a game can
load more of them than would fit unpacked. The ones in use may take a sixth of the computer's
memory; `MOS_GL_TEXTURES_MB=1024` sets another limit.

`tests/linux/glcube.c` and `tests/linux/GlTest.java` are small complete examples. To build
a C program on Linux for Minimal-OS:

```bash
linuxlibs/build.sh /tmp/mos
gcc game.c -Ilinuxlibs/glfw -Ilinuxlibs/gl /tmp/mos/libglfw.so.3 /tmp/mos/libGL.so.1 -lm -o game
```

## Sound

Programs that use ALSA (`libasound.so.2`) play sound, and so does what is built on it, such
as OpenAL. Our `libasound` comes with `JAVA=1`. It has one output, `default`, for 8, 16, 24 and
32-bit and floating-point sound with up to eight channels (surround sound is mixed down to stereo), from 8000 to 96000 Hz. Programs play
at the same time, also next to those of Minimal-OS.

It has no recording, no mixer (`snd_mixer_*`), and no `mmap` access: programs are told so and
write their sound with `snd_pcm_writei`.

## Project Zomboid

Work in progress: the menu, saved games and walking around work, slowly and without the
graphics card. You need to own the game on Steam.

Tick **Project Zomboid** in `./build.sh`, or:

```bash
make pz PZ_USER=your-steam-name
```

This downloads Steam's own `steamcmd`, which asks for your password, and for a Steam Guard
code if you use that. Our script never sees them. Steam usually remembers the sign-in for the
next time. Then it gets the Linux version of the game and makes the drive `pz.img` of it.

- It needs Linux (or WSL), the package `lib32gcc-s1`, and about 25 GB of free space.
- All it downloads is in `~/.cache/minimal-os/pz`, with Steam's sign-in. Delete the folder to
  forget both.
- An existing `pz.img` is never written again, because your saved games are on it. Move it away
  to make one with a newer version of the game.

Start it with `make run-pz`, or give the drive to a virtual machine with 7 GB of memory:
[storage](storage-and-packages.md#a-drive-made-on-another-computer). In the Terminal:

```text
cd 1:/
java @play
```

On a Minimal-OS that is not installed, `root mount sata0 1` first (the name is in `disks`). The
file `play` on the drive has the options, such as how much memory the game may use. Saved games
go to `1:/home`. The game runs without a connection to Steam.

## Running other Linux programs

`run 0:/path/program` starts any of them; the system looks at the file and sees what it
is. Most need libraries. The ones in `0:/linux` come with `JAVA=1`: the C and C++
libraries of Debian 13 (glibc 2.41) and zlib. Others go in
`0:/linux/lib/x86_64-linux-gnu`.

A Linux program sees these places:

| Path | What it is |
| --- | --- |
| `/` | Drive `0:/`. `0:/linux` is looked in first, so `/lib64` is `0:/linux/lib64` |
| `/mnt/1` | Drive `1:/`, and so on. `tools/mkdisk` makes a drive of a folder, for large programs: [storage](storage-and-packages.md#a-drive-made-on-another-computer) |
| `/proc`, `/sys`, `/dev` | The parts that programs commonly read |
| `/tmp` | `0:/linux/tmp` |

## What works and what does not

| Works | Does not |
| --- | --- |
| Threads, futexes, thread-local storage | Starting another program (`fork`, `execve`) |
| Memory: `mmap`, `mprotect`, `mremap`, files in memory | Writing to a file through shared memory: the changes stay in memory |
| Signals with handlers, Ctrl+C | Signals to other programs |
| Files, folders, pipes, `poll`, `epoll`, `eventfd` | Symbolic links, file owners and permissions |
| Clocks, timers, sleeping | The network; only pairs of local sockets |
| | Programs linked for a fixed address (`-no-pie`), 32-bit programs |
| Windows, OpenGL and sound, see above | X11 and Wayland, recording sound, the graphics card |

A system call that does not exist here gives the program the usual answer for that
(`ENOSYS`), and the serial log says so once: `linux: no system call 334`. That one is
harmless, the C library tries it and goes on without.

## Finding out what a program does

- The boot flag `lxtrace`, or `LX_TRACE=1` in the program's environment, writes every
  system call with its result to the serial log.
- When a program crashes, the signal and the address are in the serial log.

## Tests

```bash
make ci-linux CI_LINUX=--java
```

builds `tests/linux/lxtest.c`, an ordinary Linux program with 187 checks, and runs it in
QEMU with 1 and with 4 CPUs. It passes on Linux too, which shows that the checks are right.
`glcube.c` opens a window there, draws with OpenGL from two threads and reads the picture
back. `sndtest.c` plays two tones at once, and the script listens for them in what QEMU's sound
card played. `drvtest.c` reads a second drive with 12,000 files in one folder. With `--java` it
also compiles and runs `tests/linux/JTest.java` on Minimal-OS, and with LWJGL 3.3.6
(downloaded once) `GlTest.java` and `AlTest.java`, which plays a tone with OpenAL.

Without KVM, QEMU breaks Java in two ways. Both happen on real Linux as well (Ubuntu's kernel 6.8
in the same QEMU), and neither on a real processor:

| QEMU | What goes wrong | What helps |
| --- | --- | --- |
| 8.2.2, always | An instruction that starts in the last two bytes of a page keeps its old constant after the constant, on the next page, was changed. Java then uses the address an object had before the garbage collector moved it | A newer QEMU: 10.1.2 does not do it |
| 10.1.2 too, with `-accel tcg,thread=multi`, which is the default | Java replaces instructions while other processors run them, and QEMU can read half of each. 7 of 20 starts of Java failed on Linux with 4 processors | `-accel tcg,thread=single`, which is slower |

For a long run of a Java program, use the newer QEMU with `thread=single`. `ci-linux` keeps the
parallel processors, because they find mistakes in the kernel, runs a Java test again when it
ended this way, and says so. `QEMU=/path/to/qemu-system-x86_64` chooses the QEMU it uses.

```bash
bash tests/host/gl/run.sh
```

draws 39 scenes with our OpenGL on your own computer and compares them with pictures that
Mesa made. `make test-host` does it too.

## For kernel developers

| File | What it does |
| --- | --- |
| `src/impl/lx/lx_core.c` | Loads and starts programs, threads, the table of system calls |
| `src/impl/lx/lx_mem.c` | `mmap` and its family, on top of `uvm.c` |
| `src/impl/lx/lx_file.c` | Paths, open files, pipes, `poll` and `epoll` |
| `src/impl/lx/lx_virt.c` | What `/proc`, `/sys` and `/dev` contain |
| `src/impl/lx/lx_signal.c` | Signals |
| `linuxlibs/alsa/asound.c` | `libasound.so.2`, on top of `SYS_AUDIO_STREAM` |
| `linuxlibs/glfw/glfw.c` | `libglfw.so.3`, on top of mosWM's windows |
| `linuxlibs/gl/` | `libGL.so.1`: `gl_*.c` is OpenGL, `glsl_*.c` the shader compiler. `gen_api.py` makes `gl_api.h` from Khronos's list of functions |
| `tools/java/build.sh` | Downloads Java and the C library, each checked against a fixed SHA-256 |

Linux programs enter the kernel with the `syscall` instruction, programs made for
Minimal-OS with `int 0x80`, so neither gets in the way of the other. A Linux program can use
`int 0x80` as well: our `libglfw` and `libGL` do, which is how they reach mosWM and FarcadeGL.
A window belongs to the whole program, so any of its threads may use it.

Licences: `linuxlibs/glfw/glfw3.h` is GLFW's own header (zlib licence), and `gl_api.h` is made
from the Khronos OpenGL registry (Apache 2.0). The rest is ours.
