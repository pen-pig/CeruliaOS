; Ring-3 native ABI test. NASM flat output with a single read-only ELF PT_LOAD.
bits 32
org 0x00400000

db 0x7f, "ELF", 1, 1, 1
times 9 db 0
dw 2, 3
dd 1, entry, ph - $$, 0, 0
dw ph - $$, entry - ph, 1, 0, 0, 0
ph:
dd 1, 0, $$, $$, end - $$, end - $$, 5, 4096

%define SYS_WRITE 1
%define SYS_EXIT 2
%define SYS_FORK 43
%define SYS_WAITPID 44
%define SYS_RUNTIME_CAPS 48

%macro print 1
    mov eax, SYS_WRITE
    mov ebx, 1
    mov ecx, %1
    mov edx, %1.len
    int 0x80
%endmacro

%macro message 2
%1: db %2, 10
%1.len equ $ - %1
%endmacro

%macro exit 1
    mov ebx, %1
    mov eax, SYS_EXIT
    int 0x80
%endmacro

%macro verify 3
    fist dword [esp]
    cmp dword [esp], %1
    jne failure
%if EXPECT_CAPS & 2
    stmxcsr [esp]
    mov eax, [%2]
    cmp [esp], eax
    jne failure
    movups [esp+16], xmm0
    movups [esp+32], xmm7
    %assign slot 0
    %rep 4
        mov eax, [%3+slot]
        cmp [esp+16+slot], eax
        jne failure
        cmp [esp+32+slot], eax
        jne failure
        %assign slot slot+4
    %endrep
%endif
%endmacro

entry:
    sub esp, 64
    mov eax, SYS_RUNTIME_CAPS
    int 0x80
    and eax, 0x1FFFF  ; ignore future ABI additions, still check CPU bits exactly
    cmp eax, (EXPECT_CAPS | 0x1FFF8)
    jne failure
%ifdef SIMD_FAULT
    ; Leave live SIMD state when the user process is killed. This checks
    ; task cleanup/reset without relying on TCG's arithmetic #XM emulation.
    movups xmm0, [child_vec]
    movups xmm7, [child_vec]
    ldmxcsr [mx_child]
    ud2
    jmp failure
%else
    fnstcw [esp]
    cmp word [esp], 0x037f
    jne failure
%if EXPECT_CAPS & 2
    stmxcsr [esp]
    cmp dword [esp], 0x1f80
    jne failure
    movups [esp+16], xmm0
    movups [esp+32], xmm7
    %assign i 16
    %rep 8
        cmp dword [esp+i], 0
        jne failure
        %assign i i+4
    %endrep
%endif
%if EXPECT_CAPS & 4
    paddd xmm0, xmm0             ; exercise SSE2, not just the advertised bit
%endif
    print started
    fild dword [parent_x87]
%if EXPECT_CAPS & 2
    movups xmm0, [parent_vec]
    movups xmm7, [parent_vec]
    ldmxcsr [mx_parent]
%endif
    mov eax, SYS_FORK
    int 0x80
    mov edi, eax
    test eax, eax
    js failure
    verify 1234, mx_parent, parent_vec
    test edi, edi
    jz child

    ; No yielding/blocking syscall on this path before reporting. The host
    ; asserts CHILD RAN occurs before PARENT RESUMED: real PIT preemption.
    mov ecx, 24000000
.spin:
    dec ecx
    jnz .spin
    verify 1234, mx_parent, parent_vec
    print parent_ok
    mov ebx, edi
    lea ecx, [esp+4]
    xor edx, edx
    mov eax, SYS_WAITPID
    int 0x80
    cmp eax, edi
    jne failure
    cmp dword [esp+4], 0
    jne failure
    print success
    exit 0

child:
    fstp st0
    fild dword [child_x87]
%if EXPECT_CAPS & 2
    movups xmm0, [child_vec]
    movups xmm7, [child_vec]
    ldmxcsr [mx_child]
%endif
    print child_ran
    mov ecx, 24000000
.spin:
    dec ecx
    jnz .spin
    verify -5321, mx_child, child_vec
    print child_ok
    exit 0
%endif

failure:
    print failed
    exit 1

parent_x87: dd 1234
child_x87: dd -5321
parent_vec: dd 0x03214050,0x06789abc,0x03456789,0x00fedcba
child_vec: dd 0x63edcba0,0x50987654,0x0123456f,0x0abc0001
mx_parent: dd 0x3f80
mx_child: dd 0x5f80
message started, "FPU PARENT STARTED"
message child_ran, "FPU CHILD RAN"
message parent_ok, "FPU PARENT RESUMED"
message child_ok, "FPU CHILD RESUMED"
message success, "FPU RUNTIME PASS"
message failed, "FPU RUNTIME FAIL"
end:
