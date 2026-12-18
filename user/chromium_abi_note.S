/* Link this note only into a real Cerulia/i686 Chromium target.
 * The native Chromium linker must expose the section in a PT_NOTE. */
.section .note.cerulia.chromium,"a",@note
.balign 4
.long 8, 17, 0x43524301
.asciz "Cerulia"
.balign 4
.asciz "Chromium-i686-v1"
.balign 4
.section .note.GNU-stack,"",@progbits
