BITS 64

%include "simd_save.inc"

extern syscall_dispatch
global isr_syscall_wrapped

; int 0x80 entry point (no CPU error code for this vector).
; Push order below, top-of-stack first = rax, matches syscall_regs_t
; in x86_64/syscall.h field-for-field.
isr_syscall_wrapped:
    push r15
    push r14
    push r13
    push r12
    push r11
    push r10
    push r9
    push r8
    push rbp
    push rdi
    push rsi
    push rdx
    push rcx
    push rbx
    push rax

    ; User code expects its SSE/AVX registers to survive the int 0x80 (the
    ; SDK's inline asm does not list them as clobbered), so save them.
    SIMD_SAVE
    cld                 ; the program's direction flag must not reach C code
    mov rdi, rbp        ; syscall_regs_t* (SIMD_SAVE left rbp = the frame)
    call syscall_dispatch
    SIMD_RESTORE

    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rbp
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15

    iretq

; `syscall`: how Linux programs call the system (src/impl/lx). The number is in
; rax and the arguments in rdi, rsi, rdx, r10, r8, r9; the CPU has put the
; program's rip into rcx and its rflags into r11, and turned interrupts off
; (SFMASK), but rsp is still the program's. KERNEL_GS_BASE holds the address
; of this CPU's TSS (lx_cpu_init): rsp0 is at offset 4, and rsp2, which the
; CPU never uses here, at offset 20 keeps the program's rsp for a moment.
; The return is an iretq, so that a signal can change every register.
extern lx_syscall_entry
global lx_syscall_stub
lx_syscall_stub:
    swapgs
    mov [gs:20], rsp
    mov rsp, [gs:4]
    push qword 0x23             ; SS
    push qword [gs:20]          ; RSP
    swapgs
    push r11                    ; RFLAGS
    push qword 0x1B             ; CS
    push rcx                    ; RIP
    push r15
    push r14
    push r13
    push r12
    push r11
    push r10
    push r9
    push r8
    push rbp
    push rdi
    push rsi
    push rdx
    push rcx
    push rbx
    push rax
    cld
    SIMD_SAVE
    mov rdi, rbp                ; syscall_regs_t*
    lea rsi, [rbp + 15*8]       ; RIP, CS, RFLAGS, RSP, SS
    mov rdx, rsp                ; the saved SIMD state
    call lx_syscall_entry
lx_return_to_program:
    SIMD_RESTORE
    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rbp
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    iretq

; void lx_enter_program(const uint64_t frame[20]): starts a program or thread
; with the given registers (syscall_regs_t, then RIP, CS, RFLAGS, RSP, SS).
global lx_enter_program
lx_enter_program:
    cli
    sub rsp, 8
    mov dword [rsp], 0x1F80     ; the SSE control word programs start with
    ldmxcsr [rsp]
    fninit
    mov rsp, rdi
    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rbp
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    iretq