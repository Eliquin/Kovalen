/*
 * user.ld - memory layout of a LearnOS user program.
 *
 * The kernel's ELF loader (src/proc/elf.c) is strict: every segment must be
 * either writable or executable, never both (W^X), and no two segments may
 * share a page (each page gets exactly one set of permissions). So each
 * part starts on its own 4 KiB page:
 *
 *   0x400000  .text            code               read + execute
 *   next page .rodata          constants          read only
 *   next page .data + .bss     variables          read + write
 */
ENTRY(_start)

PHDRS
{
    text   PT_LOAD FLAGS(5);    /* R-X */
    rodata PT_LOAD FLAGS(4);    /* R-- */
    data   PT_LOAD FLAGS(6);    /* RW- */
}

SECTIONS
{
    . = 0x400000;

    .text : {
        *(.text .text.*)
    } :text

    . = ALIGN(4096);
    .rodata : {
        *(.rodata .rodata.*)
    } :rodata

    . = ALIGN(4096);
    .data : {
        *(.data .data.*)
    } :data

    .bss : {
        *(.bss .bss.*)
        *(COMMON)
    } :data

    /* Not loaded: notes, exception tables for C++, compiler comments. */
    /DISCARD/ : {
        *(.eh_frame*) *(.note*) *(.comment)
    }
}
