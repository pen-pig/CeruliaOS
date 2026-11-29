; Flat Ring-3 ELF for the native anonymous-memory syscall ABI.
bits 32
org 0x00400000
db 0x7f, "ELF", 1, 1, 1
times 9 db 0
dw 2, 3
dd 1, entry, ph - $$, 0, 0
dw ph - $$, entry - ph, 1, 0, 0, 0
ph:
dd 1, 0, $$, $$, end - $$, end - $$, 5, 4096

%macro call_sys 4
    mov eax, %1
    mov ebx, %2
    mov ecx, %3
    mov edx, %4
    int 0x80
%endmacro
%macro print 1
    call_sys 1, 1, %1, %1.len
%endmacro
%macro exit 1
    call_sys 2, %1, 0, 0
%endmacro

entry:
    sub esp, 16
%if VM_CASE = 4
    call_sys 49, 0xc00000, 0, 0   ; 12 MiB: larger than the old PMM and one PDE
    test eax, eax
    jle fail
    mov esi, eax
    cmp dword [esi+0xbffffc], 0
    jne fail
    mov dword [esi+0x3ffffc], 111
    mov dword [esi+0x400000], 222
    mov dword [esi+0x800000], 333
    mov dword [esi+0xbffffc], 444
    call_sys 43, 0, 0, 0
    test eax, eax
    js fail
    jz large_child
    mov edi, eax
    call_sys 44, edi, esp, 0
    cmp eax, edi
    jne fail
    cmp dword [esp], 0
    jne fail
    cmp dword [esi+0x400000], 222
    jne fail
    cmp dword [esi+0xbffffc], 444
    jne fail
    call_sys 50, esi, 0, 0
    test eax, eax
    jne fail
    ; With 128 MiB BIOS RAM no admitted span is a whole 64 MiB:
    ; extended RAM starts at 64 MiB and the top ends in a firmware hole.
    ; The arena can still be filled using the 42-48 MiB pool as well.
    call_sys 49, 0x4000000, 0, 0
    cmp eax, 0x40000000
    jne fail
    mov esi, eax
    cmp dword [esi], 0
    jne fail
    cmp dword [esi+0x3fffffc], 0
    jne fail
    mov dword [esi], 999
    mov dword [esi+0x3fffffc], 123
    ; Duplicating 64 MiB with less than 128 MiB PMM must fail and
    ; unwind the partially copied address space without changing ours.
    call_sys 43, 0, 0, 0
    cmp eax, -1
    jne fail
    cmp dword [esi], 999
    jne fail
    cmp dword [esi+0x3fffffc], 123
    jne fail
    call_sys 50, esi, 0, 0
    test eax, eax
    jne fail
    print scatter_success
    print success
    exit 0
large_child:
    cmp dword [esi+0x3ffffc], 111
    jne fail
    cmp dword [esi+0x400000], 222
    jne fail
    cmp dword [esi+0x800000], 333
    jne fail
    cmp dword [esi+0xbffffc], 444
    jne fail
    mov dword [esi+0x400000], 777
    mov dword [esi+0xbffffc], 888
    exit 0
%elif VM_CASE = 3
    call_sys 49, 0x100000, 0, 0
    test eax, eax
    jle fail
    mov dword [eax + 0xffffc], 123  ; count last page as reachable
    print success
    exit 0                         ; task exit, without explicit release
%else
    call_sys 49, 0xffffffff, 0, 0
    cmp eax, -1
    jne fail
    call_sys 49, 4100, 0, 0
    test eax, eax
    jle fail
    mov esi, eax
    test esi, 4095
    jnz fail
    cmp dword [esi], 0
    jne fail
    cmp dword [esi+4096], 0
    jne fail
    mov dword [esi], 1234
    mov dword [esi+4096], 5678
%if VM_CASE = 1
    call_sys 51, esi, 1, 0
    test eax, eax
    jne fail
    cmp dword [esi], 1234
    jne fail
    print fault_ready
    mov dword [esi], 33           ; must fault on a read-only page
    jmp fail
%elif VM_CASE = 2
    call_sys 50, esi, 0, 0
    test eax, eax
    jne fail
    print fault_ready
    mov eax, [esi]                ; must fault, no stale TLB access
    jmp fail
%else
    lea edi, [esi+4096]
    call_sys 50, edi, 0, 0       ; an interior pointer is not an allocation
    cmp eax, -1
    jne fail
    call_sys 51, esi, 1, 0
    test eax, eax
    jne fail
    call_sys 43, 0, 0, 0
    test eax, eax
    js fail
    jz child
    mov edi, eax
    call_sys 44, edi, esp, 0
    cmp eax, edi
    jne fail
    cmp dword [esp], 0
    jne fail
    cmp dword [esi], 1234
    jne fail
    cmp dword [esi+4096], 5678
    jne fail
    call_sys 50, esi, 0, 0
    test eax, eax
    jne fail
    call_sys 49, 4100, 0, 0
    cmp eax, esi                   ; reuse a freed VA, never its old contents
    jne fail
    cmp dword [esi], 0
    jne fail
    cmp dword [esi+4096], 0
    jne fail
    print success
    exit 0
child:
    cmp dword [esi+4096], 5678    ; exact parent map/content at fork
    jne fail
    call_sys 51, esi, 0, 0        ; only change permissions in the child
    test eax, eax
    jne fail
    mov dword [esi], -1
    mov dword [esi+4096], -1
    call_sys 50, esi, 0, 0        ; only release the child mapping
    test eax, eax
    jne fail
    exit 0
%endif
%endif

fail:
    print failure
    exit 1
success: db "VM RUNTIME PASS", 10
success.len equ $ - success
failure: db "VM RUNTIME FAIL", 10
failure.len equ $ - failure
fault_ready: db "VM FAULT READY", 10
fault_ready.len equ $ - fault_ready
scatter_success: db "VM SCATTER PASS", 10
scatter_success.len equ $ - scatter_success
end:
