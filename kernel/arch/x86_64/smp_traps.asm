; Interrupt and exception entry of a parked application processor (SMP phase A, docs/SMP.md), and two guarded MSR accesses for it.
;
; In phase A an application processor never runs the kernel's scheduler, so it must not enter trap_handler (trap.c), which works on the
; boot processor's current task. Its IDT (built in smp.c) points every vector here instead: exceptions 0-31 each have a stub that pushes
; its number, every vector from 32 up shares stub 32. The frame is the TrapFrame of isr.asm, so ap_trap() reads it with the same type.
; NMI, #DF and #MC arrive on stacks of their own (the IST entries of the processor's TSS).
bits 64
default rel

extern ap_trap

section .text

%macro AP_NOERR 1
ap_trap_stub_%+%1:
    push qword 0
    push qword %1
    jmp ap_trap_common
%endmacro

%macro AP_ERR 1
ap_trap_stub_%+%1:
    push qword %1
    jmp ap_trap_common
%endmacro

align 16
ap_trap_common:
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
    call ap_trap                ; returns for an NMI, a machine check the processor can resume from, a guarded MSR access and a stray interrupt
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
    add rsp, 16                 ; vector + error code
    iretq

%assign i 0
%rep 33
%if i == 8 || (i >= 10 && i <= 14) || i == 17 || i == 21 || i == 29 || i == 30
    AP_ERR i
%else
    AP_NOERR i
%endif
%assign i i+1
%endrep

; int ap_rdmsr_safe(u32 msr /* edi */, u64 *out /* rsi */)  ->  0, or -1 when the processor raised #GP (ap_trap moves rip to the fixup)
global ap_rdmsr_safe
ap_rdmsr_safe:
    mov ecx, edi
ap_rdmsr_insn:
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov [rsi], rax
    xor eax, eax
    ret
ap_rdmsr_fixup:
    mov eax, -1
    ret

; int ap_wrmsr_safe(u32 msr /* edi */, u64 value /* rsi */)  ->  0, or -1 on #GP
global ap_wrmsr_safe
ap_wrmsr_safe:
    mov ecx, edi
    mov eax, esi
    mov rdx, rsi
    shr rdx, 32
ap_wrmsr_insn:
    wrmsr
    xor eax, eax
    ret
ap_wrmsr_fixup:
    mov eax, -1
    ret

section .rodata
align 8
global ap_trap_stubs
ap_trap_stubs:
%assign i 0
%rep 33
    dq ap_trap_stub_%+i
%assign i i+1
%endrep

global ap_msr_fixups
ap_msr_fixups:                  ; (instruction that may fault, where to carry on), ended by a zero pair
    dq ap_rdmsr_insn, ap_rdmsr_fixup
    dq ap_wrmsr_insn, ap_wrmsr_fixup
    dq 0, 0
