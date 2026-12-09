; Interrupt/exception entry stubs: one per vector, all funnelled through isr_common (or isr_paranoid for NMI, #DF and #MC) into
; trap_handler(TrapFrame*).
;
; GS (SMP phase B, kernel/include/percpu.h): while the kernel runs, IA32_GS_BASE points at the CPU's own record; while a program runs it holds
; the program's GS base (0, or the Windows layer's TEB), and the kernel's pointer waits in IA32_KERNEL_GS_BASE. The entry swaps for a frame
; from ring 3. For an exception from kernel mode it asks IA32_GS_BASE (one kernel-mode case runs with the user's value: a fault on the iretq of
; isr_return) and swaps when it holds a user value: a sign test, because every record lives in the kernel half and a user GS base is always
; below USER_TOP. isr_return swaps back when the frame it returns to is ring 3's. NMI, #DF and #MC can arrive anywhere, even between
; SYSCALL and its SWAPGS or between isr_return's SWAPGS and its iretq, so they remember whether they swapped and undo exactly that
; (isr_paranoid); their handlers never schedule (trap.c), so the flag survives in a callee-saved register.
bits 64
default rel

extern trap_handler
extern g_smap_enabled

section .text

%macro ISR_NOERR 1
isr_stub_%+%1:
    push qword 0
    push qword %1
    jmp isr_common
%endmacro

%macro ISR_ERR 1
isr_stub_%+%1:
    push qword %1
    jmp isr_common
%endmacro

%macro ISR_PARANOID 1
isr_stub_%+%1:
%if %1 != 8
    push qword 0
%endif
    push qword %1
    jmp isr_paranoid
%endmacro

%macro PUSH_REGS 0
    push rax
    push rcx
    push rdx
    push rbx
    push rbp
    push rsi
    push rdi
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
%endmacro

%macro POP_REGS 0
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rbp
    pop rbx
    pop rdx
    pop rcx
    pop rax
%endmacro

; SMAP: clear EFLAGS.AC before any handler runs (Intel SDM vol. 3A, 4.6.1). The CPU does not clear it for an interrupt or an exception, so without
; this a program that sets AC in its own flags (any ring may) would have the kernel run with SMAP switched off, and an interrupt that arrives inside
; the copy window of uaccess.asm would run its handler with the window open. The interrupted code gets its own AC back from the saved flags at
; iretq. CLAC is #UD on a CPU without SMAP (or with "smap=off"): hence the flag. Only the flags register is touched, and the CPU has saved the
; interrupted one.
%macro CLAC_IF_SMAP 0
    cmp byte [g_smap_enabled], 0
    je %%done
    clac
%%done:
%endmacro

align 16
isr_common:
    CLAC_IF_SMAP
    PUSH_REGS
    test byte [rsp + 144], 3        ; the frame's CS (15 registers, vector, error, rip, then cs): from ring 3, the user's GS base is loaded
    jz .from_kernel
    swapgs
    jmp .gs_ok
.from_kernel:
    cmp qword [rsp + 120], 32       ; an interrupt from the kernel finds the kernel's base (IF is off wherever the user's is loaded there); an
    jae .gs_ok                      ; exception may not: a fault on isr_return's iretq comes with a kernel CS and the user's base, so ask the MSR
    mov ecx, 0xC0000101             ; IA32_GS_BASE: a user value (bit 63 clear) is the program's
    rdmsr
    test edx, edx
    js .gs_ok
    swapgs
.gs_ok:
    mov rdi, rsp
    cld
    call trap_handler
    global isr_return
isr_return:
    POP_REGS
    add rsp, 16             ; vector + error code
    test byte [rsp + 8], 3  ; the CS the frame returns to: ring 3 gets its own GS base back
    jz .to_kernel
    swapgs
.to_kernel:
    iretq

align 16
isr_paranoid:
    CLAC_IF_SMAP
    PUSH_REGS
    xor r12d, r12d
    mov ecx, 0xC0000101
    rdmsr
    test edx, edx
    js .gs_ok
    swapgs
    mov r12d, 1             ; swapped: undo it on the way out (r12 is callee-saved; the frame holds the interrupted r12)
.gs_ok:
    mov [rsp + 128], r12    ; the frame's error word (0 for NMI and #MC, and #DF's is always 0): tells trap.c whether a user GS base was loaded
    mov rdi, rsp
    cld
    call trap_handler
    test r12d, r12d
    jz .no_swap
    swapgs
.no_swap:
    POP_REGS
    add rsp, 16
    iretq

%assign i 0
%rep 256
%if i == 2 || i == 8 || i == 18
    ISR_PARANOID i
%elif (i >= 10 && i <= 14) || i == 17 || i == 21 || i == 29 || i == 30
    ISR_ERR i
%else
    ISR_NOERR i
%endif
%assign i i+1
%endrep

section .rodata
align 8
global isr_stub_table
isr_stub_table:
%assign i 0
%rep 256
    dq isr_stub_%+i
%assign i i+1
%endrep
