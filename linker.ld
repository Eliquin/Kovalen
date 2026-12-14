/*
 * linker.ld - tells the linker WHERE in memory each part of the kernel goes.
 *
 * A normal program on Windows or Linux never has to think about this, because
 * the operating system decides. We ARE the operating system, so we decide.
 *
 * Our kernel is split into "sections":
 *   .text    the machine code (instructions)           -> read + execute
 *   .rodata  constants, e.g. string literals, the font -> read only
 *   .data    global variables with a starting value    -> read + write
 *   .bss     global variables that start as zero       -> read + write
 *
 * Each group starts on a new 4 KiB page, because page-table permissions
 * work per page. mm/vmm.c uses the __kernel_*_start/end symbols defined
 * here to give each group exactly its permissions ("W^X": memory is either
 * writable or executable, never both - this blocks many kinds of attack
 * and catches bugs that write over code).
 */

OUTPUT_FORMAT(elf64-x86-64)

/* The first function that runs. It is defined in kernel.c. */
ENTRY(kmain)

/*
 * Program headers = how the bootloader should load us. Each one gets its own
 * memory permissions (R = read, W = write, X = execute).
 */
PHDRS
{
    limine_requests PT_LOAD;
    text            PT_LOAD;
    rodata          PT_LOAD;
    data            PT_LOAD;
}

SECTIONS
{
    /*
     * Put the kernel at the very top of the 64-bit address space, in the
     * last 2 GiB. This is called a "higher half" kernel. It leaves the whole
     * lower part of memory free for user programs later on.
     */
    . = 0xffffffff80000000;
    __kernel_start = .;

    /* Our messages to the bootloader ("please give me a framebuffer..."). */
    __kernel_requests_start = .;
    .limine_requests : {
        KEEP(*(.limine_requests_start))
        KEEP(*(.limine_requests))
        KEEP(*(.limine_requests_end))
    } :limine_requests
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    __kernel_requests_end = .;

    /* Machine code: read + execute. */
    __kernel_text_start = .;
    .text : { *(.text .text.*) } :text
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    __kernel_text_end = .;

    /* Constants: read only. */
    __kernel_rodata_start = .;
    .rodata : { *(.rodata .rodata.*) } :rodata

    /*
     * The list of kernel tests. Every KTEST(...) in the source code puts a
     * pointer to its test here, so the test runner finds all tests without
     * anyone keeping a list by hand (see src/test/ktest.h).
     */
    .kernel_tests : {
        __kernel_tests_start = .;
        KEEP(*(.kernel_tests))
        __kernel_tests_end = .;
    } :rodata

    /* The list of benchmarks, the same way (src/test/kbench.h). */
    .kernel_benches : {
        __kernel_benches_start = .;
        KEEP(*(.kernel_benches))
        __kernel_benches_end = .;
    } :rodata

    /* The exception table: instructions allowed to fault (see probe.asm). */
    .extable : ALIGN(8) {
        __extable_start = .;
        KEEP(*(.extable))
        __extable_end = .;
    } :rodata
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    __kernel_rodata_end = .;

    /* Variables: read + write. */
    __kernel_data_start = .;
    .data : { *(.data .data.*) } :data

    /* .bss takes no space in the file; the bootloader fills it with zeros. */
    .bss : {
        *(.bss .bss.*)
        *(COMMON)
    } :data
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    __kernel_data_end = .;

    __kernel_end = .;

    /* Throw away sections we do not need. */
    /DISCARD/ : {
        *(.eh_frame*)
        *(.note .note.*)
    }
}
