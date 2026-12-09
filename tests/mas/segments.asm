; segment overrides (2026-12-08: SMP phase B reaches the per-CPU record through gs:); NASM's order is segment, lock/rep, 66, REX, opcode, and an fs: or gs:
; address is absolute even under default rel
bits 64
default rel
CPU_USER_RSP equ 0x10
CPU_KSTACK equ 0x18
section .data
sym: dq 0
section .text
    mov [gs:CPU_USER_RSP], rsp
    mov rsp, [gs:CPU_KSTACK]
    push qword [gs:CPU_USER_RSP]
    pop qword [gs:0x20]
    mov word [gs:8], ax
    mov byte [gs:9], 1
    mov r9, [fs:rax+8]
    mov eax, [gs:rbx*4+16]
    mov rax, [gs:sym]
    mov rax, [fs:0x28]
    add qword [gs:0x30], 1
    lock inc qword [gs:0x30]
    lock add dword [fs:rax], 1
    cmp qword [gs:r12+0x40], 0
