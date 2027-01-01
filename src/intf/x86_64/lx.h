#ifndef LX_H
#define LX_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "x86_64/syscall.h"

/*
 * Linux programs: x86-64 ELF files made for Linux, run as they are.
 *
 * Such a program calls the system with the `syscall` instruction and Linux's
 * numbers and structures. src/impl/lx answers those calls with what the
 * kernel has: processes and threads (proc.h), memory (uvm.h), wait queues
 * (waitq.h) and MinimaFS. Programs made for Minimal-OS keep using int 0x80
 * and are not affected; a Linux program can use int 0x80 as well.
 * docs/linux-programs.md describes what works.
 *
 *   lx_core.c    starting a program, threads, and the system call table
 *   lx_mem.c     mmap and its family
 *   lx_file.c    paths, open files, pipes, poll and epoll
 *   lx_virt.c    what /proc, /sys and /dev contain
 *   lx_signal.c  signals
 */

struct process;
struct lx_node;

// Boot flag "lxtrace": every system call of Linux programs to the serial log.
extern bool lx_boot_trace;

// ---- hooks
// Turns on the `syscall` instruction on this CPU (gdt.c, after its TSS is loaded).
void lx_cpu_init(uint32_t cpu_id);
// From the entry stubs: registers, the CPU's frame (RIP, CS, RFLAGS, RSP, SS)
// and the saved SIMD state, all of which may be changed.
void lx_syscall_entry(syscall_regs_t* regs, uint64_t* iret, void* simd);
void lx_irq_return(syscall_regs_t* regs, uint64_t* iret, void* simd);
// A CPU exception in a program. True when its own handler takes care of it.
bool lx_fault(uint64_t vector, uint64_t error, uint64_t address,
              syscall_regs_t* regs, uint64_t* iret, void* simd);

// ---- programs
typedef struct {
    const char* path;               // "0:/java/bin/java"
    uint32_t argc;
    const char* const* argv;
    const char* env;                // packed "A=1\0B=2\0"
    uint32_t env_len;
    uint64_t stack_base, stack_top; // mapped already
} lx_start_t;
// True when the program headers say that the file is a Linux program.
bool lx_is_linux_program(const void* elf_header, const void* segments,
                         uint32_t (*read)(void* ctx, uint64_t off, void* buf, uint32_t len), void* ctx);
// Gives a new, not yet started process its Linux side: maps the program and
// its loader, and prepares its first registers.
bool lx_setup(struct process* proc, const lx_start_t* start);
// The process's first step into its program (proc.c); does not return.
void lx_enter(struct process* self) __attribute__((__noreturn__));
// The program's threads are gone and it still runs: closes its files.
void lx_release(struct process* owner);
// It is being freed (scheduler lock held, no disk I/O).
void lx_reap(struct process* proc);
// Closes what ended programs left open. Process context only.
void lx_flush_orphans(void);
// True when the calling thread should stop waiting: a signal, or its program ends.
bool lx_interrupted(void);
// Asks a Linux program to end (SIGINT); false when it is not one.
bool lx_ask_to_end(struct process* owner);
// What a program writes to standard output (fd 1) or error (2): syscall.c.
uint64_t syscall_write_stdio(int fd, const char* buf, uint64_t len);
// A new thread's number is known, but it is not part of the program yet.
void lx_thread_born(struct process* owner, struct process* thread, void* lxt);

// ---- files behind memory (uvm.c)
void lx_node_get(struct lx_node* node);
void lx_node_put(struct lx_node* node);
void lx_node_put_noio(struct lx_node* node);
uint32_t lx_node_read(struct lx_node* node, uint64_t off, void* buf, uint32_t len);

#endif // LX_H
