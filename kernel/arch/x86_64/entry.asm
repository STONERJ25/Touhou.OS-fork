; Kernel entry point. The loader jumps here with BootInfo* in rdi, interrupts off,
; running on the loader's page tables (HHDM + kernel image mapped), SysV ABI.
bits 64
default rel

section .text

global _start
extern kmain
extern g_percpu

_start:
    cli
    cld
    lea rsp, [boot_stack_top]
    xor ebp, ebp
    ; CPU 0's per-CPU record (kernel/include/percpu.h): its own address in its first word, and IA32_GS_BASE pointing at it, before kmain runs
    ; anything that reads gs: (irq_save, klog, `current`). IA32_KERNEL_GS_BASE is the user's GS base while the kernel runs: none yet.
    mov r8, rdi
    lea rax, [g_percpu]
    mov [rax], rax
    mov rdx, rax
    shr rdx, 32
    mov ecx, 0xC0000101             ; IA32_GS_BASE
    wrmsr
    xor eax, eax
    xor edx, edx
    mov ecx, 0xC0000102             ; IA32_KERNEL_GS_BASE
    wrmsr
    mov rdi, r8
    call kmain
.halt:
    cli
    hlt
    jmp .halt

section .bss
align 4096
global boot_stack_bottom
global boot_stack_top
boot_stack_bottom:
    resb 32768
boot_stack_top:
