; Not Chromium. A static guest ELF used only to prove the shortcut calls exec.
bits 32
org 0x00400000

db 0x7f, "ELF", 1, 1, 1
times 9 db 0
dw 2, 3
dd 1, entry, ph - $$, 0, 0
dw ph - $$, entry - ph, 1, 0, 0, 0
ph:
dd 1, 0, $$, $$, finish - $$, finish - $$, 5, 4096

entry:
    mov eax, 5                       ; SYS_OPEN
    mov ebx, marker
    mov ecx, 0x241                   ; O_WRONLY | O_CREAT | O_TRUNC
    int 0x80
    test eax, eax
    js fail
    mov ebx, eax
    mov eax, 1                       ; SYS_WRITE
    mov ecx, contents
    mov edx, contents_size
    int 0x80
    cmp eax, contents_size
    jne fail
    mov eax, 6                       ; SYS_CLOSE (commit to exFAT)
    int 0x80
    mov ebx, eax
    jmp exit
fail:
    mov ebx, 1
exit:
    mov eax, 2                       ; SYS_EXIT
    int 0x80

marker db "CHROM.OK", 0
contents db "Native shortcut executed a test ELF."
contents_size equ $ - contents
finish:
