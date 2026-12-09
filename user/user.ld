/*
 * user.ld - memory layout of a Kovalen user program.
 *
 * The kernel's ELF loader (src/proc/elf.c) is strict: every segment must be
 * either writable or executable, never both (W^X), and no two segments may
 * share a page (each page gets exactly one set of permissions). So each
 * part starts on its own 4 KiB page:
 *
 *   0x400000  .text            code               read + execute
 *   next page .rodata          constants          read only
 *             .note.kovalen    the Kovalen mark (PT_NOTE; abi/program.h)
 *   next page .data + .bss     variables          read + write
 *
 * Thread-local storage (`__thread` variables) sits at the start of the
 * data segment: .tdata holds the initial values each thread's copy
 * starts with, .tbss the part that starts as zero (it takes no room in
 * the file or in the loaded segment). The PT_TLS header describes both;
 * the kernel's loader ignores it, and the user library (user/lib/
 * thread.c) uses the symbols below to make each thread's copy.
 */
ENTRY(_start)

PHDRS
{
    text   PT_LOAD FLAGS(5);    /* R-X */
    rodata PT_LOAD FLAGS(4);    /* R-- */
    data   PT_LOAD FLAGS(6);    /* RW- */
    tls    PT_TLS;              /* the TLS template (inside data)  */
    note   PT_NOTE;             /* the Kovalen mark (inside rodata) */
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
    /* The Kovalen mark (src/abi/program.h, from crt0): the loader runs
     * only files that carry it. */
    .note.kovalen : {
        KEEP(*(.note.kovalen))
    } :rodata :note

    . = ALIGN(4096);
    .tdata : {
        __tls_start = .;
        *(.tdata .tdata.*)
        __tdata_end = .;
    } :data :tls
    .tbss : {
        *(.tbss .tbss.*)
        *(.tcommon)
        __tls_end = .;
    } :data :tls
    /* (An absolute symbol: its address IS the value.) */
    __tls_align = MAX(ALIGNOF(.tdata), ALIGNOF(.tbss));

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
