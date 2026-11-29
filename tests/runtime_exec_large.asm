; Real 96+ KiB PT_LOAD read from disk, not a tiny ELF with a large BSS.
bits 32
%ifdef NO_FAT_CHAIN
org 0x10000000
%else
org 0x00400000
%endif
db 0x7f, "ELF", 1, 1, 1
times 9 db 0
dw 2, 3
dd 1, entry, ph - $$, 0, 0
dw ph - $$, entry - ph, 1, 0, 0, 0
ph:
dd 1, 0, $$, $$, end - $$, end - $$, 5, 4096

entry:
    cmp byte [payload], 0x6d
    jne fail
    cmp byte [payload + 65536], 0x6d
    jne fail
    cmp dword [sentinel], 0x12349876
    jne fail
%ifdef NO_FAT_CHAIN
    cmp byte [payload + 0x400000], 0x6d
    jne fail
    cmp dword [uninitialized], 0
    jne fail
%endif
    mov ebx, 1
    mov ecx, passed
    mov edx, passed.len
    mov eax, 1
    int 0x80
    xor ebx, ebx
    jmp do_exit
fail:
    mov ebx, 1
do_exit:
    mov eax, 2
    int 0x80
    ud2

passed: db "LARGE EXEC PASS", 10
passed.len equ $ - passed
payload:
%ifdef NO_FAT_CHAIN
    times (5 * 1024 * 1024) db 0x6d
%else
    times 98304 db 0x6d
%endif
sentinel: dd 0x12349876
%ifdef NO_FAT_CHAIN
uninitialized: dd 0xfeedface ; present on disk but beyond ValidDataLength
%endif
end:
