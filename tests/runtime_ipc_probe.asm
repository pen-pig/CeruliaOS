; Native Ring-3 TLS and shared-memory/wait-word ABI regression.
bits 32
org 0x00400000
%define SHARED_BYTES 0x500000
%define SHARED_WORD  (SHARED_BYTES - 4096)  ; beyond one physical-frame list page
db 0x7f, "ELF", 1, 1, 1
times 9 db 0
dw 2, 3
dd 1, entry, ph - $$, 0, 0
dw ph - $$, entry - ph, 1, 0, 0, 0
ph:
dd 1, 0, $$, $$, end - $$, end - $$, 5, 4096

%macro sys 4
    mov ebx, %2
    mov ecx, %3
    mov edx, %4
    mov eax, %1
    int 0x80
%endmacro
%macro equals 1
    cmp eax, %1
    jne fail
%endmacro
%macro say 1
    sys 1, 1, %1, %1.len
%endmacro

entry:
    sub esp, 16
    sys 49, 8192, 0, 0          ; private TLS storage
    test eax, eax
    jle fail
    mov ebp, eax
    mov dword [ebp], 0x10203
    mov dword [ebp+4096], 0x40506
    sys 49, SHARED_BYTES, 2, 0  ; inherited shared data, spans page tables
    test eax, eax
    jle fail
    mov esi, eax
    sys 49, 4096, 2, 0          ; independent shared control word
    test eax, eax
    jle fail
    mov edi, eax
    lea eax, [esi+SHARED_WORD]
    mov [esp+8], eax
    cmp dword [eax], 0
    jne fail

    sys 52, 0x00200000, 16, 0  ; kernel address must not become TLS
    equals -1
    sys 52, ebp, 16, 0
    equals 0x33
    mov gs, ax
    sys 45, 0, 0, 0            ; general trap must preserve GS
    cmp dword [gs:0], 0x10203
    jne fail
    sys 53, ebp, 0, 1          ; private word is not an IPC key
    equals -1
    lea eax, [esi+1]
    sys 54, eax, 0, 0          ; unaligned word
    equals -1
    sys 53, esi, 1, 300
    equals 1                   ; mismatch does not sleep
    sys 53, esi, 0, 20
    equals 2                   ; no sender, must time out

    sys 43, 0, 0, 0
    test eax, eax
    js fail
    jz child
    mov [esp+4], eax             ; child PID
    sys 51, esi, 1, 0           ; only the parent's mapping becomes read only
    equals 0
    sys 53, [esp+8], 0, 1500     ; child wakes this exact word
    equals 0
    cmp dword [esi+SHARED_WORD], 0xaabbccdd
    jne fail
    cmp dword [gs:0], 0x10203    ; child's TLS base must not leak
    jne fail
    sys 50, esi, 0, 0           ; release before child completes
    equals 0
    sys 49, SHARED_BYTES, 0, 0
    equals esi                  ; reuse the VA with unrelated private memory
    mov dword [esi+SHARED_WORD], 0x1234
    mov dword [edi], 1
    sys 54, edi, 0, 0
    equals 0
    sys 44, [esp+4], esp, 0
    cmp eax, [esp+4]
    jne fail
%ifdef CHILD_FAULT
    cmp dword [esp], 134
%else
    cmp dword [esp], 0
%endif
    jne fail
    cmp dword [esi+SHARED_WORD], 0x1234
    jne fail
    sys 52, 0, 0, 0
    equals 0x23
    mov gs, ax
    say passed
    sys 2, 0, 0, 0

child:
    cmp dword [gs:0], 0x10203    ; inherited descriptor and selector
    jne fail
    lea eax, [ebp+4096]
    sys 52, eax, 16, 0
    equals 0x33
    mov gs, ax
    ; Yield while the parent enters its wait. No spin-loop timing contract.
    sys 53, [esp+8], 0, 25
    equals 2
    mov dword [esi+SHARED_WORD], 0xaabbccdd
    sys 54, [esp+8], 0, 0
    equals 0
    sys 53, edi, 0, 1500
    cmp eax, 0
    je .acked
    equals 1                    ; parent already published its ACK
.acked:
    cmp dword [edi], 1
    jne fail
    cmp dword [esi+SHARED_WORD], 0xaabbccdd
    jne fail                     ; releasing/replacing parent VA didn't free our backing
    cmp dword [gs:0], 0x40506
    jne fail
    say child_passed
%ifdef CHILD_FAULT
    ud2                          ; cleanup must drop inherited references too
%else
    sys 2, 0, 0, 0
%endif

fail:
    say failed
    sys 2, 1, 0, 0

passed: db "IPC TLS PASS", 10
passed.len equ $ - passed
child_passed: db "IPC CHILD PASS", 10
child_passed.len equ $ - child_passed
failed: db "IPC TLS FAIL", 10
failed.len equ $ - failed
end:
