/*
 * v1.ld - the memory layout of a version 1 program, as user/user.ld had
 * it when version 1 was frozen (pinned: tests/abi-v1/abiv1.h). Each part
 * on its own page, never writable and executable both (W^X), the Kovalen
 * mark in a PT_NOTE inside the read-only data.
 */
ENTRY(_start)

PHDRS
{
    text   PT_LOAD FLAGS(5);
    rodata PT_LOAD FLAGS(4);
    data   PT_LOAD FLAGS(6);
    note   PT_NOTE;
}

SECTIONS
{
    . = 0x400000;
    .text : { *(.text .text.*) } :text
    . = ALIGN(4096);
    .rodata : { *(.rodata .rodata.*) } :rodata
    .note.kovalen : { KEEP(*(.note.kovalen)) } :rodata :note
    . = ALIGN(4096);
    .data : { *(.data .data.*) } :data
    .bss : { *(.bss .bss.*) *(COMMON) } :data
    /DISCARD/ : { *(.eh_frame*) *(.note*) *(.comment) }
}
