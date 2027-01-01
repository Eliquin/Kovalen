/*
 * kernel.c - START READING HERE.
 *
 * WHAT HAPPENS WHEN YOU BOOT:
 *   1. The VM's firmware (BIOS or UEFI) starts and finds the Limine
 *      bootloader on the CD/ISO.
 *   2. Limine reads limine.conf, loads our kernel.elf into memory, switches
 *      the CPU into 64-bit mode, turns on paging (virtual memory), sets up
 *      a graphics mode, and answers our "requests" (see boot/boot_info.c).
 *   3. Limine jumps to kmain() - our code is now in full control of the
 *      computer. There is no Windows, no Linux, no C library: only us.
 *
 * kmain() starts each part of the kernel, in an order where every part only
 * depends on parts that are already running. Startup has two phases:
 *
 * PHASE 1 - kmain(), still on the bootloader's stack and page tables:
 *   serial port      -> so we can report problems from the very start
 *   boot info        -> copy what Limine told us, before we free its memory
 *   screen           -> so kprintf works; then the boot screen
 *                       (boot/boot_screen.c) and the CPU identification
 *   GDT + TSS, IDT   -> so CPU exceptions produce a report, not a reset
 *   physical memory  -> so we can get RAM
 *   virtual memory   -> our own page tables; switch to them
 *   our own stack    -> then jump to phase 2
 *
 * PHASE 2 - kmain_phase2(), entirely on our own memory:
 *   reclaim the bootloader's memory, kernel heap, scheduler (from here on
 *   we are thread "main"), PIC, timer, real-time clock, user mode,
 *   interrupts on, keyboard and mouse, ACPI, PCI, disks, files, then the
 *   session: the desktop or the shell (or, in test mode, the kernel tests)
 *
 * THE BOOT LOG
 * Every step reports what it found through klog (lib/klog.h): a line with
 * a status tag - [  OK  ], [ INFO ], [ WARN ] or [FAILED] - and indented
 * detail lines under it. The boot screen shows them as they come, with a
 * progress bar (the STEP lines below); the `log` command shows them again
 * later. Nothing here stops the boot unless the kernel truly cannot run:
 * missing devices are reported and skipped.
 *
 * Add "nopause" to the command line in limine.conf to skip the short
 * pause at the end of the boot screen.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "drivers/acpi/ec_sim_serial.h"
#include "kernel.h"
#include "boot/boot_log.h"
#include "boot/boot_info.h"
#include "sync/spinlock.h"
#include "boot/verified_boot.h"
#include "arch/x86_64/cpu.h"
#include "arch/x86_64/gdt.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/pic.h"
#include "drivers/serial.h"
#include "drivers/driver_list.h"
#include "drivers/screen.h"
#include "drivers/timer.h"
#include "drivers/usb/xhci.h"
#include "drivers/nvme.h"
#include "drivers/sensors/watchdog.h"
#include "drivers/net/netdev.h"      /* [net] */
#include "net/net.h"                  /* [net] */
#include "drivers/audio/audio.h"
#include "drivers/keyboard.h"
#include "drivers/mouse.h"
#include "drivers/ps2.h"
#include "drivers/vmmouse.h"
#include "input/input.h"
#include "lib/kprintf.h"
#include "lib/klog.h"
#include "boot/boot_screen.h"
#include "boot/boot_timing.h"
#include "boot/boot_stage.h"
#include "arch/x86_64/cpu_info.h"
#include "input/keymap.h"
#include "fs/logkeep.h"
#include "security/random_seed.h"
#include "fs/vfs.h"
#include "lib/panic.h"
#include "mm/memory.h"
#include "mm/pmm.h"
#include "mm/reclaim.h"
#include "mm/compressed.h"
#include "mm/vmm.h"
#include "mm/kheap.h"
#include "arch/x86_64/mce.h"
#include "session/session.h"
#include "lib/errno.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/random.h"
#include "abi/process.h"
#include "proc/process.h"
#include "security/security.h"
#include "lib/elf_symbols.h"
#include "mm/mem_stats.h"
#include "arch/x86_64/stack_switch.h"
#include "sched/thread.h"
#include "drivers/rtc.h"
#include "arch/x86_64/user_mode.h"
#include "lib/stack_protector.h"
#include "proc/programs.h"
#include "proc/syscall_display.h"
#include "drivers/pci.h"
#include "drivers/iommu/iommu.h"
#include "drivers/ahci.h"
#include "drivers/acpi.h"
#include "drivers/acpi/aml.h"
#include "block/block.h"
#include "fs/storage.h"
#include "fs/diskservice.h"
#include "session/homes.h"
#include "session/secure.h"
#include "security/agents.h"
#include "proc/accounts.h"
#include "fs/diskman.h"
#include "proc/signal.h"
#include "test/ktest.h"
#include "test/kbench.h"
#include "arch/x86_64/percpu.h"
#include "arch/x86_64/smp.h"
#include "arch/x86_64/lapic.h"
#include "arch/x86_64/cpu_idle.h"
#include "arch/x86_64/cpu_power.h"

/* Size of the kernel's main stack (allocated in phase 1). */
#define BOOT_STACK_PAGES 16             /* 64 KiB */

#define KIB(bytes) ((bytes) / 1024)

/* That stack, handed to the scheduler in phase 2. */
static uint8_t *boot_stack;

/*
 * Something essential is missing before the screen works: report it on the
 * serial port and stop. (panic() needs the console, which isn't ready.)
 */
__attribute__((noreturn)) static void early_fatal(const char *message)
{
    serial_write("\n[early boot] FATAL: ");
    serial_write(message);
    serial_write("\n");
    cpu_halt_forever();
}

/* Hand RAM to the physical memory manager: usable memory right away, the
 * bootloader's memory marked "reclaim later" (we're still using it). */
static void pmm_setup(void)
{
    const struct boot_info *boot = boot_info();
    /* static: 512 regions are 12 KiB, too much for the boot stack. */
    static struct pmm_region regions[BOOT_MAX_MEMORY_REGIONS];
    /* Every region the boot side keeps fits the allocator's table, so a
     * test image with many files loses no usable page (pmm_test checks
     * lost_pages == 0 after boot). */
    _Static_assert(PMM_MAX_REGIONS >= BOOT_MAX_MEMORY_REGIONS,
                   "the pmm's region table must hold every boot memory region");
    size_t count = 0;

    for (size_t i = 0; i < boot->memory_count; i++) {
        const struct boot_memory_region *r = &boot->memory[i];
        if (r->type == BOOT_MEMORY_USABLE || r->type == BOOT_MEMORY_BOOTLOADER_RECLAIMABLE) {
            regions[count].base = r->base;
            regions[count].length = r->length;
            regions[count].reclaim_later = r->type == BOOT_MEMORY_BOOTLOADER_RECLAIMABLE;
            count++;
        }
    }
    pmm_init(regions, count);
}

static size_t count_mounts(void)
{
    size_t n = 0;
    char path[FILE_PATH_MAX];
    struct filesystem *fs;
    while (vfs_mount_at_index(n, path, &fs))
        n++;
    return n;
}

/* --------------------------------------------------------------------------
 * Phase 2: everything here runs on our own stack and page tables.
 * -------------------------------------------------------------------------- */
/*
 * The input devices: the PS/2 controller, then the mouse and the keyboard
 * on it (each set up while the other's port is quiet), then interrupts on.
 * Missing devices are reported but never stop the boot.
 */
static void input_devices_init(void)
{
    input_init();
    if (!ps2_init()) {
        klog_info("No PS/2 controller: the keyboard and mouse can only be USB");
        return;
    }
    bool keyboard_port = ps2_port_exists(PS2_KEYBOARD), mouse_port = ps2_port_exists(PS2_MOUSE);
    if (!keyboard_port && !mouse_port)
        klog_warn("PS/2 controller: neither its keyboard nor its mouse port answers");
    else
        klog_ok("PS/2 controller: %s%s%s", keyboard_port ? "keyboard port" : "",
                keyboard_port && mouse_port ? " and " : "", mouse_port ? "mouse port" : "");
    bool have_mouse = mouse_init();
    bool have_keyboard = keyboard_init();
    ps2_start();

    if (have_keyboard)
        driver_attach(DRIVER_PS2_KEYBOARD, "PS/2 port 1");
    else if (ps2_port_exists(PS2_KEYBOARD))
        driver_fail(DRIVER_PS2_KEYBOARD, "PS/2 port 1", "no keyboard answered");
    if (have_mouse)
        driver_attach(DRIVER_PS2_MOUSE, "PS/2 port 2");
    else if (ps2_port_exists(PS2_MOUSE))
        driver_fail(DRIVER_PS2_MOUSE, "PS/2 port 2", "no mouse answered");
    if (have_mouse && vmmouse_active())
        driver_attach(DRIVER_VMMOUSE, "VMware backdoor");

    if (have_keyboard) {
        const struct keymap *map = input_layout();
        klog_ok("Keyboard: layout %s (%s)", keymap_name(map), keymap_description(map));
        klog_detail("%lu layouts built in; change it with the `keymap` command",
                    (uint64_t)keymap_count());
    } else {
        klog_warn("No keyboard found");
    }
    if (have_mouse) {
        int id = mouse_device_id();
        klog_ok("Mouse: PS/2, %s", id == MOUSE_ID_5BUTTONS ? "wheel and 5 buttons"
                                   : id == MOUSE_ID_WHEEL ? "wheel and 3 buttons" : "3 buttons");
        if (vmmouse_active())
            klog_detail("VMware absolute pointer: the mouse moves in and out of the "
                        "window freely, no capture needed");
    }
}

struct back_buffer_request {
    void  *memory;
    size_t size;
    bool   attached;
};

static void attach_back_buffer_locked(void *context)
{
    struct back_buffer_request *r = context;
    r->attached = screen_attach_back_buffer(r->memory, r->size);
}

static void attach_scrollback_locked(void *context)
{
    struct back_buffer_request *r = context;
    r->attached = screen_attach_scrollback(r->memory, r->size);
}

/* The text of lines that scroll off the screen, for Shift+Page Up
 * (drivers/screen.c). Without it the console just has no scrollback. */
static void attach_scrollback(void)
{
    size_t size = screen_scrollback_size();
    if (size == 0)
        return;
    struct back_buffer_request r = { NULL, size, false };
    size_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    r.memory = vmm_alloc(pages, VMM_WRITE);
    if (r.memory != NULL)
        console_locked(attach_scrollback_locked, &r);
    if (r.attached) {
        klog_ok("Console scrollback: %lu KiB of RAM for the last lines that scrolled away "
                "(Shift+Page Up)", (uint64_t)KIB(size));
    } else {
        if (r.memory != NULL)
            vmm_free(r.memory, pages);
        klog_warn("No memory for the console's scrollback: Shift+Page Up does nothing");
    }
}

static void attach_back_buffer(void)
{
    size_t size = screen_back_buffer_size();
    if (size == 0)
        return;                         /* no screen */
    struct back_buffer_request r = { NULL, size, false };
    size_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    r.memory = vmm_alloc(pages, VMM_WRITE);
    if (r.memory != NULL)
        console_locked(attach_back_buffer_locked, &r);
    if (r.attached) {
        klog_ok("Screen back buffer: %lu KiB of RAM for fast scrolling", (uint64_t)KIB(size));
    } else {
        if (r.memory != NULL)
            vmm_free(r.memory, pages);
        klog_warn("No memory for the screen's back buffer: scrolling will be slower");
        return;                         /* (scrollback needs it) */
    }
    attach_scrollback();
}

#define STEP(percent, task) boot_screen_progress((percent), (task))

static void start_process_one(void);
static void rescue_without_services(const char *reason);

/* ---- contained stages' work (boot/boot_stage.h: run in workers) ---- */

/*
 * Storage: one worker per disk controller driver, side by side - a SATA
 * controller that never answers no longer keeps the NVMe disk from
 * starting (G3b). Each driver keeps its own disks' names (sata0, nvme0)
 * in its own worker, so they stay what they were; what both share - PCI
 * configuration space, the IOMMU, interrupt vectors, the block layer's
 * device list, the driver list - has a lock of its own. (The block list
 * keeps SATA disks before NVMe ones, as when they started one after the
 * other: block_register.)
 *
 * What each found: static - a worker the boot stopped waiting for still
 * writes here; then nobody reads it.
 */
static size_t disks_sata, disks_nvme;

static void start_ahci(void *argument)
{
    *(size_t *)argument = ahci_init();
}

static void start_nvme(void *argument)
{
    *(size_t *)argument = nvme_init();
}

/*
 * Network: one worker per adapter (PCI network function), side by side,
 * up to NET_BOOT_WORKERS; past that, worker k takes every adapter whose
 * place among them is k modulo the workers (one after the other). The
 * adapter layer's shared parts are locked (drivers/net/netdev.h).
 */
#define NET_BOOT_WORKERS 8
_Static_assert(2 + NET_BOOT_WORKERS <= BOOT_STAGE_WORKERS_MAX,
               "the storage and network workers fit the boot stages' slots");
static size_t net_workers;              /* set before they start, then constant */
static char net_worker_name[NET_BOOT_WORKERS][BOOT_STAGE_WORKER_NAME];
static char net_worker_option[NET_BOOT_WORKERS][8];

static void start_adapters(void *argument)
{
    size_t worker = (size_t)(uintptr_t)argument, place = 0;
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *pci = pci_device_at(i);
        if (netdev_is_adapter(pci) && place++ % net_workers == worker)
            (void)netdev_start_adapter(pci);
    }
}

/* ---- a hung boot stage (boot/boot_stage.h, from the watchdog) ---- */

static char hang_reason[160];

/* Set once the file system is up (step_file_system): from then on the
 * rescue console has what it needs - the accounts, /bin, /tmp. */
static bool rescue_possible;            /* atomic */

static int mount_volumes_thread(void *argument)
{
    (void)argument;
    storage_automount();                /* no disk service: every volume */
    return 0;
}

static int hang_rescue_thread(void *argument)
{
    const char *reason = argument;
    boot_screen_finish(false);          /* the console, not the bar */
    /* The console first - it is the point; the volumes after, in a thread
     * of their own: the hung stage may hold what mounting needs. */
    session_rescue(reason);
    struct thread *t = thread_create("rescue volumes", mount_volumes_thread, NULL);
    if (t != NULL)
        thread_detach(t);
    else
        klog_warn("Rescue: no thread to mount the volumes (out of memory); the disks are not "
                  "mounted");
    session_console_thread();
}

/* Called once, in the watchdog's thread, in a release build (or with
 * bootstage.hang=act): the boot thread is stuck in `stage`. A fatal
 * stage's kernel can't be trusted to run, and before the file system is
 * up a rescue console has nothing to run with: stop with the report,
 * which names the stage and what the boot thread waits for. Later: the
 * rescue console, in a thread of its own, so the machine can be used and
 * the log read. Best effort - if the boot thread hangs holding what the
 * console needs, that waits too. Should the boot thread get going again,
 * it ends at the end of its stages (kmain_phase2) without starting the
 * services. */
static void boot_stage_hang_answer(enum boot_stage stage, const char *why)
{
    switch (boot_stage_hang_choose(stage, __atomic_load_n(&rescue_possible, __ATOMIC_ACQUIRE))) {
    case BOOT_HANG_STOP_FATAL:
        panic("%s", why);
    case BOOT_HANG_STOP_TOO_EARLY:
        panic("%s; too early for the rescue console (no file system yet)", why);
    case BOOT_HANG_RESCUE:
        break;
    }
    klog_fail("Boot stage: %s. The rescue console opens; no services start", why);
    strlcpy(hang_reason, why, sizeof hang_reason);
    struct thread *t = thread_create("rescue console", hang_rescue_thread, hang_reason);
    if (t == NULL)
        panic("%s; and no memory for the rescue console's thread", why);
    thread_detach(t);
}

/*
 * PHASE 2: the boot's steps after the switch to the kernel's own stack,
 * one named function each, in the order of the table below. Each step
 * names the stage it starts (or BOOT_STAGES: it is part of the stage
 * before) and the words on the progress bar; the bar's percentage comes
 * from the step's place in the table, from PHASE2_FIRST to PHASE2_LAST,
 * so a new step needs no renumbering. Steps run in the boot thread, on
 * this stack - sched_init makes it thread 1 ("main") in its step.
 */
#define PHASE2_FIRST 21
#define PHASE2_LAST  98

/* The handover step's answer, for the step after it. */
static bool processors_all_parked;

static void step_keep_symbols(void)
{
    /* Function names for crash reports come from kernel.elf's symbol
     * table, which the bootloader handed us (lib/elf_symbols.h). Keep a
     * copy NOW: the handover gives the bootloader's memory away. */
    size_t symbols = elf_symbols_keep_kernel();
    if (symbols > 0)
        klog_ok("Kernel symbols: %lu functions, so crash reports show names", symbols);
    else
        klog_warn("Kernel symbols: not available; crash reports show bare addresses");
}

static void step_check_boot_files(void)
{
    /* Every boot file once more against the list of hashes it came with
     * (boot/verified_boot.h): a file that does not match is left out.
     * Now, while the kernel's own file is still in the bootloader's
     * memory, and before anything uses a module. */
    verified_boot_check_files();
}

static void step_park_processors(void)
{
    /* The other processors wait in a loop the bootloader left them in -
     * in the bootloader's memory, which is about to be given back. Move
     * them into the kernel first (they wait there until the scheduler
     * runs; see smp.h). */
    uint32_t processors = 1;
    processors_all_parked = smp_park_others(&processors);
    smp_identify_topology(this_cpu());  /* the others did on their way in */
    if (processors > 1)
        klog_ok("Processors: %u found, %u waiting to start", processors, cpu_count() - 1);
    if (!processors_all_parked)
        klog_warn("A processor did not answer; the bootloader's memory is kept "
                  "(it may still be running code there)");
}

static void step_reclaim_bootloader_memory(void)
{
    /* Nothing uses the bootloader's memory any more: the boot info was
     * copied, the page tables and stack are ours. Give it back - unless
     * a processor may still run code in it. */
    if (!processors_all_parked)
        return;
    uint64_t reclaimed = pmm_reclaim();
    klog_ok("Bootloader memory given back: %lu KiB; %lu MiB free now",
            reclaimed * PAGE_SIZE / 1024, boot_log_free_mib());
}

static void step_kernel_heap(void)
{
    kheap_init();
    klog_ok("Kernel heap (kmalloc) ready");
    if (boot_cmdline_has("kheap_guard")) {
        kheap_set_medium_guard(true);
        klog_warn("Kernel heap: kheap_guard - blocks of 1-8 KiB get a guard page each "
                  "(slower; for chasing an overflow)");
    }
    klog_detail("Small objects share pages (slabs); big ones get whole pages");
}

static void step_scheduler(void)
{
    /* From here on, this code is thread 1 ("main"); later it becomes the
     * session. Nothing switches threads until the timer starts ticking. */
    sched_init(boot_stack, BOOT_STACK_PAGES);
    klog_ok("Scheduler: threads take turns every %d ms", SCHED_SLICE_MS);
    klog_detail("This code is now thread 1, \"main\"; it becomes the session");
}

static void step_interrupt_controller_and_timer(void)
{
    /* Interrupt controller, then the devices that use interrupts. */
    pic_init();
    klog_ok("Interrupt controller (8259 PIC): IRQ 0-15 on vectors 32-47");
    timer_init();
    klog_ok("Timer: %d ticks per second", TIMER_HZ);
    klog_detail("Ticks from the %s", timer_description());
    /* The spinlock deadlock limit (sync/spinlock.c): read now, with the
     * clock it is measured on, before any other CPU starts. */
    char spin_limit[16];
    spinlock_watchdog_configure(boot_cmdline_value(boot_info()->cmdline, "spinlock_timeout",
                                                   spin_limit, sizeof spin_limit)
                                ? spin_limit : NULL);
    /* Tickets or test-and-set (K864, sync/spinlock.h): before any other
     * CPU starts. */
    char spin_mode[16];
    spinlock_mode_configure(boot_cmdline_value(boot_info()->cmdline, "spinlock", spin_mode,
                                               sizeof spin_mode) ? spin_mode : NULL);
    boot_stage_clock_ready();           /* the stages so far get their times */
}

static void step_user_mode(void)
{
    /* User mode: the FPU, the SYSCALL instruction, and the CPU's own
     * protections against the kernel touching user memory by accident. */
    user_mode_init();
    klog_ok("User mode: system calls ready");
    /* Machine checks reported instead of a silent reset (K873). */
    mce_init_boot();
    /* The programs' FPU/vector registers (arch/x86_64/fpu.c). */
    char fpu[160];
    fpu_describe(fpu, sizeof fpu);
    klog_detail("CPU: %s; %lu bytes per program thread", fpu, (unsigned long)fpu_state_cost());
    klog_detail("SMEP (kernel never runs user code): %s",
                cpu_has_smep() ? "on" : "not supported by this CPU");
    klog_detail("SMAP (kernel never reads user memory by accident): %s",
                cpu_has_smap() ? "on" : "not supported by this CPU");
    klog_detail("UMIP (programs can't see where the kernel's tables are): %s",
                cpu_has_umip() ? "on" : "not supported by this CPU");
    boot_log_programs();
}

static void step_secure_boot(void)
{
    /* Was the boot loader's signature checked? Asked from the firmware
     * now: interrupts still off, no program and no other processor
     * running yet (boot/efi_vars.c). Read only. */
    verified_boot_read_secure_boot();
    verified_boot_log();
}

static void step_interrupts_and_watchdog(void)
{
    /* Everything is ready: let interrupts in! From now on the timer
     * ticks, and the scheduler can switch threads. */
    interrupts_enable();
    klog_ok("Interrupts enabled: multitasking is on");
    /* From here on interrupt handlers leave their printing to a thread
     * (K1067, lib/kprintf.c): never milliseconds with interrupts off. */
    console_worker_start();
    /* The watchdog: throttling, machine checks, lockups, hung threads,
     * interrupt storms, NVMe warnings. As soon as the scheduler and the
     * timer can carry it, so that a driver that hangs while it starts,
     * or a boot stage past its deadline, is reported too - and, in a
     * release, a hung stage acted on (boot/boot_stage.h). */
    boot_stage_on_hang(boot_stage_hang_answer);    /* before the watchdog that calls it */
    watchdog_start();
}

static void step_processors(void)
{
    /* The other processors: each gets its own local timer and idle
     * thread, and from then on takes threads from the run queue. */
    boot_log_processors();
    /* Idle states (CPUID's; the firmware's _CST comes with the AML
     * interpreter) and Speed Shift with the Balanced profile on every
     * processor (arch/x86_64/cpu_idle.h, cpu_power.h). Boot options
     * idle=halt and nohwp turn them off. */
    cpu_idle_init();
    cpu_power_init();
}

static void step_pci(void)
{
    boot_log_pci(pci_init());
}

static void step_usb(void)
{
    /* USB keyboards and mice: a thread per controller sets it up and
     * serves it, so the boot doesn't wait for the devices. */
    if (xhci_init() == 0)
        klog_info("No USB 3 (xHCI) controller: USB keyboards and mice won't work");
}

static void step_storage(void)
{
    /* The disk controllers start in workers the boot waits for only
     * until their deadline (a contained stage, boot_stage.h): a
     * controller that never answers costs 30 s, not the boot, and not
     * the other controllers. The block layer itself is ours and can't
     * hang, so it starts here. */
    block_init();
    /* From now on, RAM short means the page cache's and the block cache's
     * clean pages are given back first (mm/reclaim.h). */
    reclaim_init();
    /* And the compressed pool's bookkeeping exists before RAM is short
     * (K1175): its first use comes exactly then. */
    compressed_init();
    static const struct boot_stage_work works[] = {
        { "ahci", "ahci", start_ahci, &disks_sata, 0 },
        { "nvme", "nvme", start_nvme, &disks_nvme, 0 },
    };
    size_t n = sizeof works / sizeof works[0];
    /* (Only when both finished are the counts theirs to read.) */
    if (boot_stage_run_workers(works, n, NULL) == n && disks_sata == 0 && disks_nvme == 0)
        klog_info("No SATA (AHCI) or NVMe disk: only the RAM file systems are available");
}

static void step_network(void)
{
    /* [net] The stack that asks for an address (DHCP) in the background
     * is ours (here); the adapters are contained, as the disks are, each
     * in a worker of its own. */
    net_init();
    size_t adapters = 0;
    for (size_t i = 0; i < pci_device_count(); i++) {
        const struct pci_device *pci = pci_device_at(i);
        if (!netdev_is_adapter(pci))
            continue;
        if (adapters < NET_BOOT_WORKERS) {
            /* Named after the first adapter it starts: "net0 00:03.0". */
            ksnprintf(net_worker_name[adapters], sizeof net_worker_name[adapters],
                      "net%lu %02x:%02x.%u", (unsigned long)adapters, pci->bus, pci->slot,
                      pci->function);
            ksnprintf(net_worker_option[adapters], sizeof net_worker_option[adapters], "net%lu",
                      (unsigned long)adapters);
        }
        adapters++;
    }
    net_workers = adapters < NET_BOOT_WORKERS ? adapters : NET_BOOT_WORKERS;
    if (adapters > NET_BOOT_WORKERS)
        klog_info("Network: %lu adapters, more than %u workers: some start one after another",
                  (unsigned long)adapters, NET_BOOT_WORKERS);
    static struct boot_stage_work works[NET_BOOT_WORKERS];
    for (size_t k = 0; k < net_workers; k++)
        works[k] = (struct boot_stage_work){ net_worker_name[k], net_worker_option[k],
                                             start_adapters, (void *)(uintptr_t)k, 0 };
    size_t in_time = boot_stage_run_workers(works, net_workers, NULL);
    netdev_start_finish(in_time == net_workers);
}

static void step_file_system(void)
{
    /* Files: /, /bin and /tmp, then the FAT32 volumes on the disks. */
    accounts_init();                    /* root, until the disk has more */
    signal_init();                      /* polite stops that turn into kills */
    vfs_init();
    /* From now on the disk flusher also syncs the filesystems (FAT keeps
     * state of its own in memory; see block_set_sync_hook) - passing by
     * those on a disk that is away for a moment (K710). */
    block_set_sync_hook(vfs_sync_background);
    if (block_add_change_hook(disk_service_changed) < 0)
        panic("step_file_system: no room for the disk service's change hook");
    klog_ok("File system: / and /tmp in RAM, programs in /bin");
    __atomic_store_n(&rescue_possible, true, __ATOMIC_RELEASE);  /* a hang may rescue now */
}

static void step_mount_disks(void)
{
    size_t mounts_before = count_mounts();
    /* Only the system disk now: the rest is the disk service's, or -
     * without one (tests, the rescue console) - mounted below. */
    storage_mount_system_disk();
    if (count_mounts() == mounts_before)
        klog_info("No FAT32 volume found on the disks (see `disks`, `format`)");
    homes_init();                       /* /home and the accounts: disk or RAM */
    diskman_init();                     /* the Disks app's describer and worker */
}

static void step_dma_lockdown(void)
{
    /* Every driver has had its chance to claim its device: the devices
     * nobody claimed lose their access to memory. One that could not be
     * blocked keeps reaching all of it: the security stage failed, and
     * its answer is the rescue console, not the services beside an open
     * device (the outside audit of src/boot: this only warned). */
    size_t open_devices = iommu_lockdown();
    if (open_devices > 0)
        boot_stage_fail("%zu device(s) without a driver could not be blocked from memory",
                        open_devices);
}

static const struct {
    enum boot_stage stage;              /* BOOT_STAGES: the stage goes on */
    const char *task;                   /* on the progress bar */
    void (*run)(void);
} phase2_steps[] = {
    { BOOT_STAGE_BOOT_FILES, "Keeping the kernel's symbols", step_keep_symbols },
    { BOOT_STAGES, "Checking the boot files' hashes", step_check_boot_files },
    { BOOT_STAGE_HANDOVER, "Taking over the other processors", step_park_processors },
    { BOOT_STAGES, "Reclaiming the bootloader's memory", step_reclaim_bootloader_memory },
    /* A copy of the screen in RAM, so scrolling never reads the (slow,
     * uncached) video memory. Without it everything still works. */
    { BOOT_STAGES, "Setting up the screen's back buffer", attach_back_buffer },
    { BOOT_STAGES, "Starting the kernel heap", step_kernel_heap },
    { BOOT_STAGE_SCHEDULER, "Starting the scheduler", step_scheduler },
    { BOOT_STAGES, "Starting the interrupt controller and the timer",
      step_interrupt_controller_and_timer },
    /* Keys, salts and SOCKET_RANDOM need it seeded (lib/random.h): the
     * CPU's source, else timing jitter - which needs the timer. */
    { BOOT_STAGES, "Seeding the random generator", random_init },
    { BOOT_STAGES, "Reading the real-time clock", rtc_init },
    { BOOT_STAGES, "Preparing user mode", step_user_mode },
    { BOOT_STAGES, "Asking the firmware about Secure Boot", step_secure_boot },
    { BOOT_STAGES, "Enabling interrupts", step_interrupts_and_watchdog },
    { BOOT_STAGE_PROCESSORS, "Starting the other processors", step_processors },
    /* Keyboard and mouse: their setup waits for the devices' answers
     * (with time limits), so it needs the timer ticking. */
    { BOOT_STAGE_CORE_DRIVERS, "Detecting the keyboard and mouse", input_devices_init },
    /* The screen for graphical programs (needs the scheduler and input). */
    { BOOT_STAGES, "Preparing the display for graphical programs", display_init },
    /* The firmware's power-management tables (for shutting down). */
    { BOOT_STAGES, "Reading the ACPI tables", acpi_init },
    { BOOT_STAGES, "Scanning the PCI bus", step_pci },
    /* The IOMMU (VT-d), before any driver gives a device DMA memory:
     * from here on each driver's device reaches only what it is given. */
    { BOOT_STAGES, "Setting up DMA isolation", iommu_init },
    /* The firmware's AML (ACPICA): the EC, the battery, the lid, events.
     * After the tables and PCI (AML reaches PCI configuration space);
     * before the drivers, as on other systems. acpi=noaml: not at all. */
    { BOOT_STAGES, "Starting ACPI's AML interpreter", acpi_aml_init },
    { BOOT_STAGE_DEVICES, "Starting the USB controllers", step_usb },
    /* Sound (drivers/audio/): its own thread finds the HD Audio
     * controller and codec, so the boot doesn't wait for them either. */
    { BOOT_STAGES, "Starting the sound card", audio_init },
    { BOOT_STAGE_STORAGE, "Starting the disk controllers", step_storage },
    { BOOT_STAGE_NETWORK, "Starting the network adapters", step_network },
    { BOOT_STAGE_FILE_SYSTEMS, "Setting up the file system", step_file_system },
    { BOOT_STAGES, "Mounting the disks", step_mount_disks },
    { BOOT_STAGE_SECURITY, "Locking down DMA", step_dma_lockdown },
};
#define PHASE2_STEPS (sizeof phase2_steps / sizeof phase2_steps[0])
_Static_assert(PHASE2_STEPS >= 2, "the percentages divide by the steps less one");

__attribute__((noreturn)) static void kmain_phase2(void)
{
    klog_ok("Kernel stack: %d KiB, with a guard page below it",
            BOOT_STACK_PAGES * (int)PAGE_SIZE / 1024);

    for (size_t i = 0; i < PHASE2_STEPS; i++) {
        if (phase2_steps[i].stage != BOOT_STAGES)
            boot_stage_begin(phase2_steps[i].stage);
        STEP(PHASE2_FIRST + (unsigned)((PHASE2_LAST - PHASE2_FIRST) * i / (PHASE2_STEPS - 1)),
             phase2_steps[i].task);
        phase2_steps[i].run();
    }
    boot_stage_begin(BOOT_STAGES);              /* the kernel's part is done */

    /* A stage hung and was acted on (boot_stage_hang_answer above): the
     * rescue console has the machine. Late as it is, this thread has nothing
     * left to do - least of all start the services. */
    if (boot_stage_hang_acted()) {
        klog_warn("Boot: the boot thread got past its hung stage, %lu ms after the start; the "
                  "rescue console already runs, so it stops here", timer_uptime_ms());
        thread_exit(0);
    }

    rtc_align_start();                          /* K104 */

    /* The honest total first: from the kernel's first instruction (the
     * stages' clock). The timer's uptime starts only when the timer does.
     * Then the three slowest stages - where a slow boot's time went. */
    uint64_t since_start = boot_stage_total_ms();
    if (since_start > 0) {
        char slowest[96];
        boot_stage_slowest(3, slowest, sizeof slowest);
        /* Under 160 characters: the `log` command's history keeps that. */
        klog_ok("Boot complete in %lu ms from the kernel's first instruction (timer: %lu ms); "
                "slowest: %s", since_start, timer_uptime_ms(), slowest);
    } else {
        klog_ok("Boot complete in %lu ms (since the timer started)", timer_uptime_ms());
    }
    boot_step_reached(BOOT_STEP_KERNEL_READY);

    /* The summary stays on the console for the shell. */
    struct klog_counts counts;
    klog_get_counts(&counts);
    bool selftest = boot_cmdline_has("selftest");
    if (selftest && boot_policy_built() == BOOT_POLICY_RELEASE) {
        /* The tests run programs as root and make a test account with a
         * known password: never on a release kernel. */
        klog_warn("Tests: 'selftest' ignored - a release build does not run the kernel tests");
        selftest = false;
    }
    boot_screen_choose_pause();         /* root's setting is readable now */
    boot_screen_finish(!selftest);

    screen_set_color(COLOR_WHITE);
    kprintf("Kovalen %s is ready: ", KOVALEN_VERSION);
    screen_set_color(COLOR_GRAY);
    kprintf("\x1b[92m%lu OK\x1b[0m", counts.ok);
    if (counts.warn > 0)
        kprintf(", \x1b[93m%lu warning(s)\x1b[0m", counts.warn);
    if (counts.fail > 0)
        kprintf(", \x1b[91m%lu failure(s)\x1b[0m", counts.fail);
    if (counts.warn + counts.fail == 0)
        kprintf(", no problems");
    kprintf(".\nType 'log' to see the boot messages again");
    if (counts.warn + counts.fail > 0)
        kprintf(", 'log problems' for just the problems");
    kprintf(".\n");

    /* Test mode: run every kernel test, then stop. */
    if (selftest) {
        /* The tests run in root's session: /config is root's settings. */
        char home[FILE_PATH_MAX];
        if (homes_session_begin("root", UID_ROOT, home) < 0)
            klog_warn("Tests: no session for root");
        /* ...and know one more account: "ktuser", uid 1000 (CRED_USER).
         * Test mode: quick password hashes, no delays after a wrong one. */
        accounts_test_mode(true);
        /* The accounts are accountk's (docs/SERVICES.md section 13): it
         * runs for the whole test run, started by the kernel. */
        int started = accounts_service_start(false, 5000);
        if (started < 0)
            klog_fail("Tests: the account service did not start (%s)", error_name(started));
        uint32_t uid = 0;
        struct account_entry who;
        if (account_by_name("ktuser", &who))
            uid = who.uid;
        else if (account_create("ktuser", KTUSER_PASSWORD, &uid) == 0)
            homes_create("ktuser", uid);
        if (uid != UID_USER)
            klog_warn("Tests: ktuser is uid %u, not %u", uid, UID_USER);
        storage_automount();            /* no disk service: every volume */
        /* "kbench": the benchmarks instead of the tests (src/test/kbench.h,
         * `make bench`). Same set-up, so they measure the same kernel. */
        if (boot_cmdline_has("kbench"))
            kbench_run_all();
        else
            ktest_run_all();
        /* In QEMU the runner has ended the machine already (its exit
         * port); on real hardware or VMware switch it off - the disks
         * were shut down by the runner - and halt only if that fails. */
        kprintf("Test run finished. Switching off.\n");
        interrupts_disable();
        acpi_power_off();
        kprintf("Could not switch off: you can turn off the machine.\n");
        cpu_halt_forever();
    }

    /* Normal mode: process 1 (initk) starts the services - securityk,
     * then sessionk, which brings up the login screen or the console
     * (docs/SERVICES.md). This thread becomes the console thread. */
    logkeep_start();                    /* the log on the system disk too */
    random_seed_start();                /* the saved random seed (security/random_seed.h) */
    security_service_init();
    session_secure_start();             /* Ctrl+Alt+Del and the lock */
    agents_stop_key_start();            /* Ctrl+Alt+Pause: every agent paused */
    ec_sim_serial_start();              /* the test kernel only; empty elsewhere */
    start_process_one();
    session_console_thread();
}

/*
 * Process 1: /bin/initk as root, in a group of its own (docs/SERVICES.md
 * section 2). If it can't start - or the boot menu said initk=off, or
 * the release boot policy was not met - the rescue console takes over: the computer is still usable at the
 * console, without services.
 */
#define INIT_PROGRAM "initk"

/* Without process 1 there is no disk service: the kernel mounts every
 * volume itself, as it always did (docs/SERVICES.md section 15). */
static void rescue_without_services(const char *reason)
{
    storage_automount();
    session_rescue(reason);
}

static void start_process_one(void)
{
    char reason[INIT_RESCUE_REASON_MAX];
    /* The release boot policy failed closed (boot/boot_policy.h): a
     * critical boot file is changed or missing, or the list of hashes is.
     * Nothing from the stick is trusted enough to run as a service. */
    const char *policy = verified_boot_rescue_reason();
    if (policy != NULL) {
        klog_fail("Init: not started - the release boot policy was not met");
        ksnprintf(reason, sizeof reason, "release boot policy: %s", policy);
        rescue_without_services(reason);
        return;
    }
    /* A recoverable boot stage failed (boot/boot_stage.h): the kernel
     * runs, but not well enough to hand the machine to the services. */
    const char *stage = boot_stage_rescue_reason();
    if (stage != NULL) {
        klog_fail("Init: not started - a boot stage failed");
        rescue_without_services(stage);
        return;
    }
    /* The boot menu's rescue entry: no services, the console for repairs
     * (root's password still asked: it weakens nothing). */
    if (boot_cmdline_has("rescue")) {
        klog_info("Init: not started - the boot menu's rescue entry was chosen");
        rescue_without_services("chosen from the boot menu (Kovalen - rescue console): no services "
                       "were started");
        return;
    }
    if (boot_cmdline_has("initk=off")) {
        klog_warn("Init: initk=off: no services this boot");
        rescue_without_services("the boot menu said initk=off: no services were started");
        return;
    }
    const char *argv[] = { INIT_PROGRAM };
    struct cred root = CRED_ROOT;
    storage_service_mode();             /* diskk mounts the other volumes */
    struct process *p;
    int err = process_spawn_as(INIT_PROGRAM, argv, 1, NULL, "/", SPAWN_INIT | SPAWN_NEW_GROUP,
                               &root, &p);
    if (err < 0) {
        klog_fail("Init: can't start /bin/%s: %s", INIT_PROGRAM, error_name(err));
        ksnprintf(reason, sizeof reason, "process 1 (/bin/%s) could not be started: %s",
                  INIT_PROGRAM, error_name(err));
        rescue_without_services(reason);
        return;
    }
    /* Our reference stays: process 1 never ends (if it does, the kernel
     * stops - process.c). */
    if (process_pid(p) != 1)
        klog_warn("Init: %s is process %ld, not 1 (something started before it)",
                  INIT_PROGRAM, process_pid(p));
    klog_ok("Init: %s started as process %ld", INIT_PROGRAM, process_pid(p));
}

/* One of make test's crash checks (early_fault_test, nested_crash_test)
 * asked on the command line, with selftest. Never on a release kernel: a
 * boot menu edit must not be able to crash it on purpose (review of
 * K887); said in the log instead (tests/boot-policy-test.sh's
 * release-crashtest case). */
static bool crash_test_asked(const char *word)
{
    if (!boot_cmdline_has("selftest") || !boot_cmdline_has(word))
        return false;
    if (boot_policy_built() == BOOT_POLICY_RELEASE) {
        klog_warn("Tests: '%s' ignored - a release build does not crash on purpose", word);
        return false;
    }
    return true;
}

/* --------------------------------------------------------------------------
 * The entry point. Limine jumps here. It must never return - there is
 * nothing to return TO.
 * -------------------------------------------------------------------------- */
__attribute__((no_stack_protector))     /* it sets the canary: see below */
void kmain(void)
{
    /* Before anything else: the secret stack canary (lib/stack_protector.c).
     * Every function that returns after this checks it. */
    stack_protector_init();

    /* 0. This CPU's own data (percpu.h) - before anything takes a lock:
     *    every spinlock records which CPU holds it, and the preemption
     *    counter lives there. */
    percpu_install(&boot_cpu);
    /* Before anything can fault (K139): Limine leaves the interrupt table
     * undefined, and a fault without one is a silent black screen. */
    idt_init_early();
    boot_stage_begin(BOOT_STAGE_EARLY);         /* the stages' time starts here */

    /* 1. Serial port first: our debug output, even if the screen fails. */
    serial_init();
    serial_write("\n[early boot] Kovalen kernel started\n");

    /* 2. The processor first, by CPUID alone (no memory, no lock, no
     *    fault): its physical address width is the limit every check of
     *    the bootloader's answers below uses (K467). Logged at step 5.
     *    Then copy those answers before anything can overwrite them. */
    cpu_info_collect();
    const char *problem = boot_info_collect();
    if (problem != NULL)
        early_fatal(problem);
    const struct boot_info *boot = boot_info();
    hhdm_offset = boot->hhdm_offset;
    /* make test's early-fault check (K139): a fault where the Legion's
     * was - before the screen and the interrupt table - must be reported. */
    if (crash_test_asked("early_fault_test"))
        (void)*(volatile uint64_t *)0x8000000000000000ull;      /* non-canonical: #GP */

    /* 3. The screen. Without one we keep running with serial output only:
     *    a missing display is no reason to stop the whole OS. The address
     *    is in the direct map, which our own page tables keep identical. */
    bool have_screen = false;
    if (boot->framebuffer_present)
        have_screen = screen_init(phys_to_virt(boot->framebuffer_physical),
                                  boot->framebuffer_width, boot->framebuffer_height,
                                  boot->framebuffer_pitch);
    if (boot->framebuffer_present && !have_screen)
        boot_info_set_screen_problem("the screen driver refused the graphics mode "
                                     "(too small for the text console?)");
    if (have_screen) {
        char mode[24];
        ksnprintf(mode, sizeof mode, "%lu x %lu", boot->framebuffer_width,
                  boot->framebuffer_height);
        driver_attach(DRIVER_SCREEN, mode);
    } else if (boot->framebuffer_present) {
        driver_fail(DRIVER_SCREEN, "framebuffer", "the graphics mode is too small");
    }
    if (!have_screen) {
        serial_write("[early boot] no usable screen: ");
        serial_write(boot->framebuffer_problem);
        serial_write("; serial console only\n");
    }

    /* From here on kprintf, klog (and panic) work. The boot screen takes
     * over the display; every step below reports through klog. */
    boot_screen_start();
    /* Which build this is, first: a log from the wrong stick is then
     * plain from its first line. */
    klog_info("Kovalen %s, kernel %s, %s%s%s%s", boot_policy_built() == BOOT_POLICY_RELEASE
              ? "release" : "development", kovalen_kernel_name,
              kovalen_build_commit[0] ? "commit " : "", kovalen_build_commit,
              kovalen_build_commit[0] ? ", built " : "built ", kovalen_build_date);
    STEP(2, "Reading the bootloader's information");
    boot_log_bootloader();
    if (have_screen)
        boot_log_screen();
    else
        klog_warn("Display: none usable - %s. Messages go to the serial port only",
                  boot->framebuffer_problem);

    STEP(5, "Identifying the processor");
    boot_log_cpu();                     /* collected at step 2 (K467) */

    /* 4. CPU tables: segments, emergency stacks and interrupts. */
    STEP(8, "Loading the CPU tables");
    gdt_init();
    idt_init();
    boot_log_cpu_tables();
    /* make test's nested-crash check (K887): a panic whose report faults
     * must still end with the end marker and the test runner's exit,
     * never a silent halt that waits out the hang guard. */
    if (crash_test_asked("nested_crash_test")) {
        ktest_mark_running(true);
        panic_test_fault_in_report();
        panic("nested crash test: this report faults on purpose");
    }

    /* 5. Memory. */
    boot_stage_begin(BOOT_STAGE_MEMORY);
    STEP(12, "Setting up physical memory");
    pmm_setup();
    boot_log_physical_memory();

    STEP(16, "Setting up virtual memory");
    vmm_init();
    boot_log_virtual_memory();
    /* The boot CPU's emergency stacks, behind guard pages now (K876). */
    gdt_guard_boot_stacks();

    /* The firmware's runtime regions: now a fault in reading them is
     * caught, and memory outside the direct map can be mapped (K139: on
     * the Legion it was a black screen, then a map that couldn't be read). */
    boot_info_collect_efi_runtime();
    if (boot->efi_map_problem[0] != '\0')
        klog_warn("UEFI memory map: %s; Secure Boot will show as unknown",
                  boot->efi_map_problem);
    if (boot->efi_runtime_invalid > 0)
        klog_warn("UEFI memory map: %lu runtime region(s) left out, the first: %s",
                  boot->efi_runtime_invalid, boot->efi_runtime_invalid_first);
    if (boot->efi_map_leftover > 0)
        klog_warn("UEFI memory map: %lu byte(s) after its last whole descriptor, not read",
                  boot->efi_map_leftover);

    /*
     * 6. Our own stack. Limine's stack is in memory we want to reclaim, so
     *    we allocate a new one (with a guard page below it, so an overflow
     *    is caught) and move onto it. A stack grows DOWN, so we start at
     *    its top. rbp = 0 marks the end of the stack trace chain.
     *    We CALL phase 2 and it never returns, so nothing ever touches the
     *    old stack again. The top is page-aligned, so also 16-byte aligned
     *    as the calling convention requires (checked by the switch).
     */
    STEP(20, "Switching to the kernel's own stack");
    boot_stack = vmm_alloc(BOOT_STACK_PAGES, VMM_WRITE);
    if (boot_stack == NULL)
        panic("could not allocate the kernel stack");
    uint64_t stack_top = (uint64_t)(boot_stack + BOOT_STACK_PAGES * PAGE_SIZE);

    /* The switch itself is a small assembly routine (stack_switch.asm):
     * changing rsp inside a C function would break the compiler's own
     * assumptions about its stack frame. */
    stack_switch_and_call(stack_top, kmain_phase2);
}
