; Optional freestanding C/C++ entry. Legacy umain binaries use crt0.asm.
BITS 32
section .text
global _start
extern cerulia_crt_start
_start:
    cld
    xor ebp, ebp
    mov eax, [esp]            ; argc
    lea edx, [esp + 4]        ; argv terminated by NULL
    and esp, -16
    sub esp, 8
    push edx
    push eax
    call cerulia_crt_start
    ud2

section .note.GNU-stack noalloc noexec nowrite progbits
