BITS 64

%include "simd_save.inc"

extern isr_generic_handler

global isr_spurious
global isr_common_stub

%macro ISR_NOERR 1
global isr%1
isr%1:
    push qword 0          ; dummy error code (CPU doesn't push one for this vector)
    push qword %1         ; vector number
    jmp isr_common_stub
%endmacro

%macro ISR_ERR 1
global isr%1
isr%1:
    push qword %1          ; vector number (CPU already pushed a real error code below this)
    jmp isr_common_stub
%endmacro

ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_ERR   8
ISR_NOERR 9
ISR_ERR   10
ISR_ERR   11
ISR_ERR   12
ISR_ERR   13
ISR_ERR   14
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR   17
ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
ISR_ERR   21
ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_NOERR 28
ISR_ERR   29
ISR_ERR   30
ISR_NOERR 31

; On entry: [rsp+0]=vector, [rsp+8]=error_code, [rsp+16]=saved RIP.
; Every register the C handler may change is saved: a page fault that the
; handler resolves (uvm_handle_fault) returns to the faulting instruction.
isr_common_stub:
    ; All registers, in the order of syscall_regs_t: a Linux program's signal
    ; handler (src/impl/lx) sees them and may change them.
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

    ; Save the SIMD state first: it needs rax/rcx/rdx, which are free (pushed
    ; above). The frame is addressed through rbp, which SIMD_SAVE sets to the
    ; rsp of this point.
    SIMD_SAVE
    mov rdi, [rbp + 120]       ; arg1 = vector
    mov rsi, [rbp + 128]       ; arg2 = error_code
    lea rdx, [rbp + 136]       ; arg3 = the CPU's frame: RIP, CS, RFLAGS, RSP, SS
    mov rcx, rbp               ; arg4 = syscall_regs_t*
    mov r8, rsp                ; arg5 = the saved SIMD state
    cld
    call isr_generic_handler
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

    add rsp, 16             ; drop vector + error_code
    iretq

; Spurious LAPIC interrupt (vector 0xFF). Per the SDM this must NOT be
; EOI'd - the APIC didn't actually deliver a real interrupt, so there's
; nothing to acknowledge. Just return.
isr_spurious:
    iretq