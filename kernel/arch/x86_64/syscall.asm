; SYSCALL entry, jump into user mode, and the first instructions of a forked child.
; The syscall path builds the same TrapFrame as an interrupt so fork/exec/signals can edit it and everything
; returns through isr_return (iretq), which swaps the GS bases back for a frame that returns to ring 3.
;
; SYSCALL always comes from ring 3 and switches neither the stack nor GS: the first instruction is SWAPGS (the CPU's own record in
; IA32_GS_BASE, the user's GS base, the Windows TEB, into IA32_KERNEL_GS_BASE), then the user stack pointer goes to the record's scratch word
; and the kernel stack comes from it (kernel/include/percpu.h). Interrupts stay off (IA32_FMASK) until syscall_dispatch turns them on; only an
; NMI or a machine check can come in between, and their entry looks at the GS base itself (isr.asm).
bits 64
default rel

USER_DS equ 0x1B
USER_CS equ 0x23
CPU_KSTACK   equ 0x10           ; kernel/include/percpu.h
CPU_USER_RSP equ 0x18

extern syscall_dispatch
extern isr_return
extern task_first_run

section .text

global syscall_entry
syscall_entry:
    ; rcx = user rip, r11 = user rflags, rsp = user rsp. IF is masked by IA32_FMASK until the stack is switched.
    swapgs
    mov [gs:CPU_USER_RSP], rsp
    mov rsp, [gs:CPU_KSTACK]
    push qword USER_DS
    push qword [gs:CPU_USER_RSP]
    push r11
    push qword USER_CS
    push rcx
    push qword 0                ; error code
    push qword 0x80             ; vector: software "interrupt" from the SYSCALL gate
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
    mov rdi, rsp
    cld
    call syscall_dispatch
    cli
    jmp isr_return

; void enter_user(TrapFrame *tf): never returns; the frame is already built on this kernel stack. Interrupts off first: isr_return swaps the GS
; bases before its iretq, and an interrupt in between would come in with the program's GS base and a kernel CS (its own return would not swap back).
global enter_user
enter_user:
    cli
    mov rsp, rdi
    jmp isr_return

; New forked tasks arrive here from context_switch with r12 = pointer to their TrapFrame.
global fork_child_start
fork_child_start:
    call task_first_run
    mov rsp, r12
    jmp isr_return
