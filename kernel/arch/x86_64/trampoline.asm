; The first instructions of an application processor (SMP phase A, docs/SMP.md).
;
; Written from the Intel SDM vol. 3A: 8.4.4 (MP initialization: a start-up IPI with vector VV starts the processor in real mode at
; CS:IP = VV00:0000, that is at physical address VV000h), 9.9.1 (switching to protected mode: a GDT, CR0.PE, a far jump), 9.8.5
; (initializing IA-32e mode: CR4.PAE, CR3, IA32_EFER.LME, then CR0.PG, then a far jump into a 64-bit code segment).
;
; The boot processor (smp.c) copies everything from ap_tramp_start to ap_tramp_end into a page below 1 MiB and fills in the data block at
; the end of it: the page's own physical address where the code needs one (the GDT's base and the two far jumps), a temporary PML4 below
; 4 GiB (a 32-bit `mov cr3` cannot load more, and the kernel's own PML4 may live higher) that maps this page 1:1 and shares the kernel's
; upper half, the EFER bits the boot processor runs with, and per processor its stack, its index, the kernel's PML4 and the address of
; ap_entry. Only label differences are used inside the copy, so the code runs wherever the page is. The processors use it in turn, never two at once.
bits 16

section .rodata
align 16
global ap_tramp_start
global ap_tramp_pm
global ap_tramp_lm
global ap_tramp_data
global ap_tramp_end

ap_tramp_start:
    cli
    wbinvd                                      ; an INIT leaves CR0.CD and NW set, and in that mode a snoop does not invalidate (SDM 11.5.3, table 11-5): lines
                                                ; this processor cached under the firmware may be stale by now, so they go first thing; until ap_main
                                                ; restores CPU 0's CR0 nothing new is cached.
    cld
    xor ebx, ebx
    mov bx, cs
    mov ds, bx
    shl ebx, 4                                  ; ebx = the physical address of this page, kept through the mode switches
    mov dword [td_started - ap_tramp_start], 1  ; the boot processor sends no second start-up IPI once it sees this
    o32 lgdt [td_gdtr - ap_tramp_start]
    mov eax, cr0
    or eax, 1                                   ; PE
    mov cr0, eax
    jmp far dword [td_pm_jump - ap_tramp_start] ; CS = 0x08, the 32-bit code segment

bits 32
ap_tramp_pm:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov eax, cr4
    or eax, 1 << 5                              ; PAE
    mov cr4, eax
    mov eax, [ebx + (td_cr3 - ap_tramp_start)]
    mov cr3, eax
    mov ecx, 0xC0000080                         ; IA32_EFER
    rdmsr
    or eax, [ebx + (td_efer - ap_tramp_start)]  ; LME, and NXE and SCE as the boot processor has them (the kernel's tables use the NX bit)
    wrmsr
    mov eax, cr0
    or eax, 0x80000001                          ; PG and PE: IA-32e mode, in compatibility mode until the far jump
    mov cr0, eax
    jmp far [ebx + (td_lm_jump - ap_tramp_start)]   ; CS = 0x18, the 64-bit code segment

bits 64
ap_tramp_lm:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov ebx, ebx                                ; the upper half of rbx is undefined after the switch
    mov rsp, [rbx + (td_stack - ap_tramp_start)]
    mov rdi, [rbx + (td_arg - ap_tramp_start)]
    mov rsi, [rbx + (td_kernel_cr3 - ap_tramp_start)]
    mov rax, [rbx + (td_entry - ap_tramp_start)]
    jmp rax                                     ; ap_entry, in the kernel's half of the address space

; The data block. smp.c has the same layout (TrampData); the boot processor writes the fields marked "patched".
align 8
ap_tramp_data:
td_gdt:         dq 0
                dq 0x00CF9A000000FFFF           ; 0x08: 32-bit code, flat
                dq 0x00CF92000000FFFF           ; 0x10: data, flat
                dq 0x00AF9A000000FFFF           ; 0x18: 64-bit code
td_gdtr:        dw 31
                dd 0                            ; patched: the physical address of td_gdt
                dw 0
td_pm_jump:     dd 0                            ; patched: the physical address of ap_tramp_pm
                dw 0x08
                dw 0
td_lm_jump:     dd 0                            ; patched: the physical address of ap_tramp_lm
                dw 0x18
                dw 0
td_started:     dd 0                            ; written by the processor that starts
td_cr3:         dd 0                            ; patched: the temporary PML4
td_efer:        dd 0                            ; patched: the IA32_EFER bits to set
                dd 0
td_stack:       dq 0                            ; patched per processor: its stack top (kernel address)
td_arg:         dq 0                            ; patched per processor: its CPU index (ap_main's argument)
td_kernel_cr3:  dq 0                            ; patched: the kernel's PML4
td_entry:       dq 0                            ; patched: ap_entry
ap_tramp_end:

; Where the trampoline leaves off, in the kernel's own text: the kernel's page tables (the identity map of the trampoline page goes with the
; temporary ones), then C. rdi = the CPU index, rsi = the kernel's PML4, rsp = this processor's stack.
section .text
global ap_entry
extern ap_main

ap_entry:
    mov cr3, rsi
    xor ebp, ebp
    call ap_main
.stop:
    cli
    hlt
    jmp .stop
