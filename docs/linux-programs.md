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
| `java`, `javac`, `jar` and the class library | Windows: Swing, AWT and JavaFX |
| Threads, virtual threads, files, zip | The network: `Socket`, `HttpClient` |
| | Starting other programs (`ProcessBuilder`), so also `jshell` |

## Running other Linux programs

`run 0:/path/program` starts any of them; the system looks at the file and sees what it
is. Most need libraries. The ones in `0:/linux` come with `JAVA=1`: the C and C++
libraries of Debian 13 (glibc 2.41) and zlib. Others go in
`0:/linux/lib/x86_64-linux-gnu`.

A Linux program sees these places:

| Path | What it is |
| --- | --- |
| `/` | Drive `0:/`. `0:/linux` is looked in first, so `/lib64` is `0:/linux/lib64` |
| `/mnt/1` | Drive `1:/`, and so on |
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
| | Windows, sound and the graphics card |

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
With `--java` it also compiles and runs `tests/linux/JTest.java` on Minimal-OS.

## For kernel developers

| File | What it does |
| --- | --- |
| `src/impl/lx/lx_core.c` | Loads and starts programs, threads, the table of system calls |
| `src/impl/lx/lx_mem.c` | `mmap` and its family, on top of `uvm.c` |
| `src/impl/lx/lx_file.c` | Paths, open files, pipes, `poll` and `epoll` |
| `src/impl/lx/lx_virt.c` | What `/proc`, `/sys` and `/dev` contain |
| `src/impl/lx/lx_signal.c` | Signals |
| `tools/java/build.sh` | Downloads Java and the C library, each checked against a fixed SHA-256 |

Linux programs enter the kernel with the `syscall` instruction, programs made for
Minimal-OS with `int 0x80`, so neither gets in the way of the other.
