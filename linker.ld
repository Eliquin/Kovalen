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
     * lower part of memory free for user programs later on. The Limine
     * bootloader sets up the page tables so this address actually works.
     */
    . = 0xffffffff80000000;

    /* Our messages to the bootloader ("please give me a framebuffer..."). */
    .limine_requests : {
        KEEP(*(.limine_requests_start))
        KEEP(*(.limine_requests))
        KEEP(*(.limine_requests_end))
    } :limine_requests

    /* Each new permission type starts on a fresh 4 KiB page. */
    . = ALIGN(CONSTANT(MAXPAGESIZE));
    .text : {
        __kernel_text_start = .;    /* used by the stack trace code */
        *(.text .text.*)
        __kernel_text_end = .;
    } :text

    . = ALIGN(CONSTANT(MAXPAGESIZE));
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

    . = ALIGN(CONSTANT(MAXPAGESIZE));
    .data : { *(.data .data.*) } :data

    /* .bss takes no space in the file; the bootloader fills it with zeros. */
    .bss : {
        *(.bss .bss.*)
        *(COMMON)
    } :data

    /* Throw away sections we do not need. */
    /DISCARD/ : {
        *(.eh_frame*)
        *(.note .note.*)
    }
}
