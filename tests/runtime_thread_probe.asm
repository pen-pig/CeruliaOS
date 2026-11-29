; Ring-3 ELF: same-address-space native worker and lifetime regressions.
bits 32
org 0x00400000
%ifndef END_GROUP
    %define END_GROUP 0
%endif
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
    sys 49, 4096, 0, 0
    test eax, eax
    jle fail
    mov esi, eax             ; private anonymous data, not a fork-shared region
    sys 49, 0x4000, 0, 0
    test eax, eax
    jle fail
    mov edi, eax             ; first worker stack
    sys 49, 0x4000, 0, 0
    test eax, eax
    jle fail
    mov [esp+12], eax        ; second worker stack
    sys 45, 0, 0, 0
    mov [esi+4], eax         ; group PID
    lea ebp, [esi+32]
    mov dword [ebp], 0x11223344
    mov dword [ebp+8], 0x55667788
    sys 52, ebp, 4, 0
    equals 0x33
    mov gs, ax

    sys 55, 0x00200000, edi, esi
    equals -1                ; kernel entry must not be accepted
    sys 55, worker, esi, esi
    equals -1                ; too small to be a worker stack
    sys 55, worker, edi, esi
    test eax, eax
    jle fail
    mov [esp+4], eax
    sys 48, 0, 0, 0
    test eax, 0x80
    jz fail
    sys 58, 0, 0, 0
    equals [esi+4]
    sys 55, worker, edi, esi
    equals -1                ; already in use
.await_worker:
    cmp dword [esi], 1
    je .started
    sys 53, esi, 0, 1500
    cmp eax, 1
    ja fail                  ; accepts wake and comparison mismatch
    jmp .await_worker
.started:
    mov eax, [esp+4]
    cmp eax, [esi+8]
    jne fail
%if END_GROUP != 0
    ; Leave one worker blocked in WAIT_WORD and one runnable in userspace.
    sys 55, spin_worker, [esp+12], esi
    test eax, eax
    jle fail
.await_spinner:
    cmp dword [esi+16], 1
    je .group_ready
    lea eax, [esi+16]
    sys 53, eax, 0, 1500
    cmp eax, 1
    ja fail
    jmp .await_spinner
.group_ready:
    say group_ready
%if END_GROUP = 2
    ud2
%else
    sys 2, 0, 0, 0
%endif
%else
    sys 50, edi, 0, 0
    equals -1                ; pinned until workers exit
    sys 51, edi, 1, 0
    equals -1
    sys 49, 4096, 0, 0
    test eax, eax            ; adding mappings doesn't invalidate pinned regions
    jle fail
    mov [esp], eax
    mov dword [eax], 0x1234
    sys 50, [esp], 0, 0
    equals -1
    sys 43, 0, 0, 0
    equals -1                ; cannot fork while a worker can mutate memory
    sys 44, [esp+4], esp, 1
    equals -1                ; worker isn't a waitpid child
    sys 56, [esp+4], 0x00200000, 0
    equals -1                ; invalid join output does not consume entry

    sys 55, fault_worker, [esp+12], esi
    test eax, eax
    jle fail
    mov [esp+8], eax
    sys 56, [esp+8], esp, 0
    equals [esp+8]
    cmp dword [esp], 134
    jne fail

    mov eax, [esi+4]
    and eax, 255
    lea edx, [esi+1024+eax*4]
    mov dword [edx], 1
    sys 54, edx, 0, 0
    equals 0
    sys 56, [esp+4], esp, 0
    equals [esp+4]
    cmp dword [esp], 37
    jne fail
    sys 56, [esp+4], 0, 0
    equals -1                ; join consumes a TID
    cmp dword [esi+12], 0xabcdef
    jne fail
    cmp dword [gs:0], 0x11223344
    jne fail
    sys 50, edi, 0, 0
    equals 0
    sys 50, [esp+12], 0, 0
    equals 0
    say passed
    sys 2, 0, 0, 0
%endif

worker:
    lea eax, [esp+4]
    test eax, 15
    jnz worker_fail
    mov ax, gs
    cmp ax, 0x23             ; workers do not inherit the owner's loaded GS
    jne worker_fail
    mov esi, [esp+4]
    sys 45, 0, 0, 0
    cmp eax, [esi+4]         ; same PID
    jne worker_fail
    sys 58, 0, 0, 0
    cmp eax, [esi+4]
    je worker_fail           ; different TID
    mov [esi+8], eax
    sys 1, 1, forbidden, forbidden.len
    cmp eax, -1              ; no fd or other blocking syscall access
    jne worker_fail
    lea ebp, [esi+40]
    sys 52, ebp, 4, 0
    cmp eax, 0x33
    jne worker_fail
    mov gs, ax
    mov dword [esi], 1
    sys 54, esi, 0, 0
    mov eax, [esi+4]         ; unique key offsets across group-exit repeats
    and eax, 255
    lea edi, [esi+1024+eax*4]
.await_command:
    cmp dword [edi], 1
    je .work_done
    sys 53, edi, 0, 0
    cmp eax, 1
    ja worker_fail
    jmp .await_command
.work_done:
    cmp dword [gs:0], 0x55667788
    jne worker_fail
    mov dword [esi+12], 0xabcdef
    sys 57, 37, 0, 0

worker_fail:
    sys 57, 99, 0, 0
    ud2

fault_worker:
    ud2

spin_worker:
    mov esi, [esp+4]
    lea edi, [esi+16]
    mov dword [edi], 1
    sys 54, edi, 0, 0
    jmp $

fail:
    say failed
    sys 2, 1, 0, 0

passed: db "THREAD PASS", 10
passed.len equ $ - passed
group_ready: db "THREAD GROUP READY", 10
group_ready.len equ $ - group_ready
failed: db "THREAD FAIL", 10
failed.len equ $ - failed
forbidden: db "THREAD FORBIDDEN IO", 10
forbidden.len equ $ - forbidden
end:
