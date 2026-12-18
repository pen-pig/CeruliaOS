/*
 * user/user.ld - 用户程序链接脚本（步骤 5c）
 *
 * 默认入口仍在 4 MiB。更大的原生程序可用
 * --defsym=__cerulia_image_base=0x10000000 选择高地址映像区。
 *
 * 给 ELF 头留出页内空间，但不要把头映射成单独的 PT_LOAD，否则 Linux ld
 * 的 separate-code 模式会让两个段重叠在第一页，和来宾逐段映射不兼容。
 * text/rodata 只读，data/bss 可写，物理页边界对齐。
 */
ENTRY(_start)

PHDRS
{
    code PT_LOAD FLAGS(5);  /* PF_R | PF_X */
    data PT_LOAD FLAGS(6);  /* PF_R | PF_W */
    tls  PT_TLS  FLAGS(4);
    note PT_NOTE FLAGS(4);
}

SECTIONS
{
    PROVIDE(__cerulia_image_base = 0x00400000);
    . = __cerulia_image_base + SIZEOF_HEADERS;

    .text   : { *(.text*) } :code
    /* Keep data in the same read-only segment without letting CPU guards
     * mistake Unicode or math tables for executable machine code. */
    .rodata : { *(.rodata*) } :code
    /* Only the Chromium target emits this section. Keep it even with
     * --gc-sections and also expose it to the build/test packager. */
    .note.cerulia.chromium : ALIGN(4) {
        KEEP(*(.note.cerulia.chromium))
    } :code :note
    .preinit_array : ALIGN(4) {
        PROVIDE_HIDDEN(__preinit_array_start = .);
        KEEP(*(.preinit_array))
        PROVIDE_HIDDEN(__preinit_array_end = .);
    } :code
    .init_array : ALIGN(4) {
        PROVIDE_HIDDEN(__init_array_start = .);
        /* GCC bare-metal builds may still emit the legacy names.
         * SORT_BY_INIT_PRIORITY interprets their 65535-priority suffix. */
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*) SORT_BY_INIT_PRIORITY(.ctors.*)))
        KEEP(*(.init_array EXCLUDE_FILE (*crtbegin*.o *crtend*.o) .ctors))
        PROVIDE_HIDDEN(__init_array_end = .);
    } :code
    .fini_array : ALIGN(4) {
        PROVIDE_HIDDEN(__fini_array_start = .);
        KEEP(*(SORT_BY_INIT_PRIORITY(.fini_array.*) SORT_BY_INIT_PRIORITY(.dtors.*)))
        KEEP(*(.fini_array EXCLUDE_FILE (*crtbegin*.o *crtend*.o) .dtors))
        PROVIDE_HIDDEN(__fini_array_end = .);
    } :code
    . = ALIGN(0x1000);
    .tdata : { *(.tdata .tdata.* .gnu.linkonce.td.*) } :data :tls
    .tbss  : { *(.tbss .tbss.* .gnu.linkonce.tb.*) *(.tcommon) } :data :tls
    .data   : ALIGN(0x1000) { *(.data*) } :data
    /* If .data is absent, .bss must still start on a new page. */
    .bss    : ALIGN(0x1000) { *(.bss*) *(COMMON) } :data

    /DISCARD/ : { *(.comment) *(.eh_frame*) *(.note*) }
}
