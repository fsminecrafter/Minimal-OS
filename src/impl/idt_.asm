BITS 64

%include "simd_save.inc"

extern lx_irq_return
extern idt_handler_keyboard
extern idt_handler_pit
extern idt_handler_doublefault
extern lapic_timer_irq_handler
extern idt_handler_stray_vector
extern smp_par_ipi_handler
extern tlb_ipi_handler
extern resched_ipi_handler
%assign irq 2
%rep 14
extern idt_handler_pic_irq %+ irq
%assign irq irq+1
%endrep

global idt_load

idt_load:
    lidt [rdi]
    ret

%macro WRAPPED_HANDLER 1
global %1_wrapped

%1_wrapped:
    ; In the order of syscall_regs_t (syscall.h).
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

    ; Save the interrupted code's x87/SSE/AVX state (C code here may use
    ; SSE); the area is 64-byte aligned, so the ABI's 16 holds too.
    SIMD_SAVE
    ; The program may have been copying backwards (std): C code, and memcpy
    ; above all, counts on the direction flag being clear.
    cld
    call %1
    ; Back to a program: a Linux one may have a signal waiting, or may have
    ; to end (src/impl/lx).
    test byte [rbp + 15*8 + 8], 3
    jz %%kernel
    mov rdi, rbp                ; syscall_regs_t*
    lea rsi, [rbp + 15*8]       ; RIP, CS, RFLAGS, RSP, SS
    mov rdx, rsp                ; the saved SIMD state
    call lx_irq_return
%%kernel:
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
%endmacro

WRAPPED_HANDLER idt_handler_keyboard
WRAPPED_HANDLER idt_handler_pit
WRAPPED_HANDLER idt_handler_doublefault
WRAPPED_HANDLER lapic_timer_irq_handler
WRAPPED_HANDLER idt_handler_stray_vector
WRAPPED_HANDLER smp_par_ipi_handler
WRAPPED_HANDLER tlb_ipi_handler
WRAPPED_HANDLER resched_ipi_handler

; IRQ2-15 on the legacy PIC (vectors 0x22-0x2F). They are masked, but the
; PIC still raises spurious IRQ7/IRQ15 and the CPU needs a gate for them.
%assign irq 2
%rep 14
WRAPPED_HANDLER idt_handler_pic_irq %+ irq
%assign irq irq+1
%endrep
