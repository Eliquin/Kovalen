/*
 * fuzz_aml.c - ACPICA's AML interpreter (src/drivers/acpica, the same
 * files the kernel runs) under the fuzzer, with a host stand-in for
 * Kovalen's OS layer (src/drivers/acpi/acpi_os.c).
 *
 * Once: ACPICA is started on a small hardware-reduced machine made here
 * (RSDP -> XSDT -> FADT -> an empty DSDT), as the kernel starts it at
 * boot, with the kernel's settings (interpreter slack, the loop limit).
 *
 * Every input is the body of an SSDT (a whole table is accepted too: a
 * DSDT/SSDT header is skipped, so tests/acpi/ktest-ssdt.aml is a seed as
 * it is). The table is loaded (its module-level code runs), then every
 * method and named object it created is evaluated - methods with integer
 * arguments - as `acpi eval` and the battery code would, the deferred
 * work (Notify) is run, and the table is unloaded again.
 *
 * The hardware is fake and harmless: memory regions get fresh zeroed
 * memory, ports and PCI read as all ones, the EC reads zero. Time is fake
 * too: every timer read moves it 1 ms on and a Sleep moves it at once, so
 * the kernel's limits (a While gives up after AML_LOOP_LIMIT_S seconds,
 * waits are cut) end a runaway loop in milliseconds of real time; a hang
 * here is the driver's -timeout, a crash is the sanitizers'.
 */
#include "acpi.h"
#include "accommon.h"
#include "acnamesp.h"
#include "actables.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The kernel's own limit (src/drivers/acpi/aml_internal.h). */
#define FUZZ_LOOP_LIMIT_S   5
#define FUZZ_MAX_TABLE      (64 * 1024)
#define FUZZ_MAX_OBJECTS    128
#define FUZZ_MAX_MAP        (1024 * 1024)
#define FUZZ_DEFERRED       64

/* ---- fake time -------------------------------------------------------- */

static UINT64 fake_ns;

UINT64 AcpiOsGetTimer(void)
{
    fake_ns += 1000000;                 /* 1 ms per read */
    return fake_ns / 100;
}

void AcpiOsSleep(UINT64 Milliseconds)
{
    fake_ns += Milliseconds * 1000000;
}

void AcpiOsStall(UINT32 Microseconds)
{
    fake_ns += (UINT64)Microseconds * 1000;
}

/* ---- the machine's tables --------------------------------------------- */

static struct {
    ACPI_TABLE_RSDP rsdp;
    UINT8 xsdt[sizeof(ACPI_TABLE_HEADER) + 8];
    ACPI_TABLE_FADT fadt;
    ACPI_TABLE_HEADER dsdt;
} __attribute__((aligned(16))) machine;

static int started;

static UINT8 checksum(const void *p, size_t n)
{
    const UINT8 *b = p;
    UINT8 sum = 0;
    while (n--)
        sum += *b++;
    return (UINT8)-sum;
}

static void header(ACPI_TABLE_HEADER *h, const char *sig, UINT32 length, UINT8 revision)
{
    memcpy(h->Signature, sig, 4);
    h->Length = length;
    h->Revision = revision;
    memcpy(h->OemId, "KOVALN", 6);
    memcpy(h->OemTableId, "FUZZAML ", 8);
    h->OemRevision = 1;
    memcpy(h->AslCompilerId, "KOVL", 4);
    h->AslCompilerRevision = 1;
    h->Checksum = 0;
    h->Checksum = checksum(h, length);
}

static void build_machine(void)
{
    header(&machine.dsdt, ACPI_SIG_DSDT, sizeof(machine.dsdt), 2);

    ACPI_TABLE_FADT *f = &machine.fadt;
    f->Flags = ACPI_FADT_HW_REDUCED;
    f->XDsdt = (UINT64)(uintptr_t)&machine.dsdt;
    f->MinorRevision = 5;
    header(&f->Header, ACPI_SIG_FADT, sizeof(*f), 6);

    ACPI_TABLE_HEADER *x = (ACPI_TABLE_HEADER *)machine.xsdt;
    UINT64 entry = (UINT64)(uintptr_t)&machine.fadt;
    memcpy(machine.xsdt + sizeof(*x), &entry, 8);
    header(x, ACPI_SIG_XSDT, sizeof(machine.xsdt), 1);

    ACPI_TABLE_RSDP *r = &machine.rsdp;
    memcpy(r->Signature, ACPI_SIG_RSDP, 8);
    memcpy(r->OemId, "KOVALN", 6);
    r->Revision = 2;
    r->Length = sizeof(*r);
    r->XsdtPhysicalAddress = (UINT64)(uintptr_t)machine.xsdt;
    r->Checksum = checksum(r, ACPI_RSDP_CHECKSUM_LENGTH);
    r->ExtendedChecksum = checksum(r, ACPI_RSDP_XCHECKSUM_LENGTH);
}

ACPI_PHYSICAL_ADDRESS AcpiOsGetRootPointer(void)
{
    return (ACPI_PHYSICAL_ADDRESS)(uintptr_t)&machine.rsdp;
}

/* ---- memory ------------------------------------------------------------ */

void *AcpiOsAllocate(ACPI_SIZE Size)
{
    return malloc(Size);
}

void AcpiOsFree(void *Memory)
{
    free(Memory);
}

static int in_machine(const void *p, ACPI_SIZE length)
{
    uintptr_t a = (uintptr_t)p, start = (uintptr_t)&machine;
    return a >= start && length <= sizeof(machine) && a - start <= sizeof(machine) - length;
}

/* The tables are mapped in place while ACPICA starts; everything after
 * (an AML SystemMemory region) gets fresh zeroed memory of its own. */
void *AcpiOsMapMemory(ACPI_PHYSICAL_ADDRESS Where, ACPI_SIZE Length)
{
    if (!started && in_machine((void *)(uintptr_t)Where, Length))
        return (void *)(uintptr_t)Where;
    if (Length == 0 || Length > FUZZ_MAX_MAP)
        return NULL;
    return calloc(1, Length);
}

void AcpiOsUnmapMemory(void *LogicalAddress, ACPI_SIZE Size)
{
    if (!in_machine(LogicalAddress, Size))
        free(LogicalAddress);
}

ACPI_STATUS AcpiOsGetPhysicalAddress(void *LogicalAddress, ACPI_PHYSICAL_ADDRESS *PhysicalAddress)
{
    *PhysicalAddress = (ACPI_PHYSICAL_ADDRESS)(uintptr_t)LogicalAddress;
    return AE_OK;
}

ACPI_STATUS AcpiOsReadMemory(ACPI_PHYSICAL_ADDRESS Address, UINT64 *Value, UINT32 Width)
{
    (void)Address;
    (void)Width;
    *Value = 0;
    return AE_OK;
}

ACPI_STATUS AcpiOsWriteMemory(ACPI_PHYSICAL_ADDRESS Address, UINT64 Value, UINT32 Width)
{
    (void)Address;
    (void)Value;
    (void)Width;
    return AE_OK;
}

/* ---- locks and semaphores (one thread) ---------------------------------- */

ACPI_STATUS AcpiOsCreateLock(ACPI_SPINLOCK *OutHandle)
{
    *OutHandle = malloc(1);
    return *OutHandle ? AE_OK : AE_NO_MEMORY;
}

void AcpiOsDeleteLock(ACPI_SPINLOCK Handle)
{
    free(Handle);
}

ACPI_CPU_FLAGS AcpiOsAcquireLock(ACPI_SPINLOCK Handle)
{
    (void)Handle;
    return 0;
}

void AcpiOsReleaseLock(ACPI_SPINLOCK Handle, ACPI_CPU_FLAGS Flags)
{
    (void)Handle;
    (void)Flags;
}

struct fuzz_semaphore {
    UINT32 units, max;
};

ACPI_STATUS AcpiOsCreateSemaphore(UINT32 MaxUnits, UINT32 InitialUnits, ACPI_SEMAPHORE *OutHandle)
{
    struct fuzz_semaphore *s = malloc(sizeof(*s));
    if (!s)
        return AE_NO_MEMORY;
    s->units = InitialUnits;
    s->max = MaxUnits;
    *OutHandle = s;
    return AE_OK;
}

ACPI_STATUS AcpiOsDeleteSemaphore(ACPI_SEMAPHORE Handle)
{
    free(Handle);
    return AE_OK;
}

/* Nobody else can signal it: a wait that can't be met at once times out
 * (after its time has passed, for the fake clock). */
ACPI_STATUS AcpiOsWaitSemaphore(ACPI_SEMAPHORE Handle, UINT32 Units, UINT16 Timeout)
{
    struct fuzz_semaphore *s = Handle;
    if (s->units >= Units) {
        s->units -= Units;
        return AE_OK;
    }
    if (Timeout != ACPI_WAIT_FOREVER)
        fake_ns += (UINT64)Timeout * 1000000;
    return AE_TIME;
}

ACPI_STATUS AcpiOsSignalSemaphore(ACPI_SEMAPHORE Handle, UINT32 Units)
{
    struct fuzz_semaphore *s = Handle;
    s->units += Units;
    return AE_OK;
}

ACPI_THREAD_ID AcpiOsGetThreadId(void)
{
    return 1;
}

/* ---- deferred work: run after each evaluation, as the kernel's threads would */

static struct {
    ACPI_OSD_EXEC_CALLBACK function;
    void *context;
} deferred[FUZZ_DEFERRED];
static unsigned deferred_count;

ACPI_STATUS AcpiOsExecute(ACPI_EXECUTE_TYPE Type, ACPI_OSD_EXEC_CALLBACK Function, void *Context)
{
    (void)Type;
    if (deferred_count == FUZZ_DEFERRED)
        return AE_NO_MEMORY;            /* the kernel's ring is full too */
    deferred[deferred_count].function = Function;
    deferred[deferred_count].context = Context;
    deferred_count++;
    return AE_OK;
}

static void run_deferred(void)
{
    /* Work may queue more work; the kernel's rings are bounded, so is this. */
    for (unsigned rounds = 0; deferred_count && rounds < 4; rounds++) {
        unsigned n = deferred_count;
        typeof(deferred) batch;
        memcpy(batch, deferred, sizeof(batch[0]) * n);
        deferred_count = 0;
        for (unsigned i = 0; i < n; i++)
            batch[i].function(batch[i].context);
    }
    deferred_count = 0;  /* a notify left over leaks its small info block; fine */
}

void AcpiOsWaitEventsComplete(void)
{
    run_deferred();
}

ACPI_STATUS AcpiOsInstallInterruptHandler(UINT32 InterruptNumber, ACPI_OSD_HANDLER ServiceRoutine,
                                          void *Context)
{
    (void)InterruptNumber;
    (void)ServiceRoutine;
    (void)Context;
    return AE_OK;
}

ACPI_STATUS AcpiOsRemoveInterruptHandler(UINT32 InterruptNumber, ACPI_OSD_HANDLER ServiceRoutine)
{
    (void)InterruptNumber;
    (void)ServiceRoutine;
    return AE_OK;
}

/* ---- ports and PCI: an empty machine ------------------------------------ */

ACPI_STATUS AcpiOsReadPort(ACPI_IO_ADDRESS Address, UINT32 *Value, UINT32 Width)
{
    (void)Address;
    *Value = Width >= 32 ? 0xFFFFFFFFu : (1u << Width) - 1;
    return AE_OK;
}

ACPI_STATUS AcpiOsWritePort(ACPI_IO_ADDRESS Address, UINT32 Value, UINT32 Width)
{
    (void)Address;
    (void)Value;
    (void)Width;
    return AE_OK;
}

ACPI_STATUS AcpiOsReadPciConfiguration(ACPI_PCI_ID *PciId, UINT32 Reg, UINT64 *Value, UINT32 Width)
{
    (void)PciId;
    (void)Reg;
    *Value = Width >= 64 ? ~0ull : (1ull << Width) - 1;
    return AE_OK;
}

ACPI_STATUS AcpiOsWritePciConfiguration(ACPI_PCI_ID *PciId, UINT32 Reg, UINT64 Value, UINT32 Width)
{
    (void)PciId;
    (void)Reg;
    (void)Value;
    (void)Width;
    return AE_OK;
}

/* ---- the rest of the OS layer -------------------------------------------- */

ACPI_STATUS AcpiOsInitialize(void)
{
    return AE_OK;
}

ACPI_STATUS AcpiOsTerminate(void)
{
    return AE_OK;
}

ACPI_STATUS AcpiOsPredefinedOverride(const ACPI_PREDEFINED_NAMES *InitVal, ACPI_STRING *NewVal)
{
    (void)InitVal;
    *NewVal = NULL;
    return AE_OK;
}

ACPI_STATUS AcpiOsTableOverride(ACPI_TABLE_HEADER *ExistingTable, ACPI_TABLE_HEADER **NewTable)
{
    (void)ExistingTable;
    *NewTable = NULL;
    return AE_OK;
}

ACPI_STATUS AcpiOsPhysicalTableOverride(ACPI_TABLE_HEADER *ExistingTable,
                                        ACPI_PHYSICAL_ADDRESS *NewAddress, UINT32 *NewTableLength)
{
    (void)ExistingTable;
    *NewAddress = 0;
    *NewTableLength = 0;
    return AE_OK;
}

static int verbose;

void AcpiOsVprintf(const char *Format, va_list Args)
{
    if (verbose)
        vfprintf(stderr, Format, Args);
}

void ACPI_INTERNAL_VAR_XFACE AcpiOsPrintf(const char *Format, ...)
{
    va_list args;
    va_start(args, Format);
    AcpiOsVprintf(Format, args);
    va_end(args);
}

ACPI_STATUS AcpiOsSignal(UINT32 Function, void *Info)
{
    (void)Function;
    (void)Info;
    return AE_OK;                       /* Fatal() logs in the kernel; no panic */
}

ACPI_STATUS AcpiOsEnterSleep(UINT8 SleepState, UINT32 RegaValue, UINT32 RegbValue)
{
    (void)SleepState;
    (void)RegaValue;
    (void)RegbValue;
    return AE_OK;
}

/* ---- handlers the kernel installs ---------------------------------------- */

static unsigned notifies;

static void notify_handler(ACPI_HANDLE Device, UINT32 Value, void *Context)
{
    (void)Device;
    (void)Value;
    (void)Context;
    notifies++;
}

/* The EC as AML sees it: reads zero, writes are dropped. */
static ACPI_STATUS ec_handler(UINT32 Function, ACPI_PHYSICAL_ADDRESS Address, UINT32 BitWidth,
                              UINT64 *Value, void *HandlerContext, void *RegionContext)
{
    (void)Address;
    (void)BitWidth;
    (void)HandlerContext;
    (void)RegionContext;
    if ((Function & ACPI_IO_MASK) == ACPI_READ)
        *Value = 0;
    return AE_OK;
}

static void start_acpica(void)
{
    build_machine();
    verbose = getenv("FUZZ_AML_VERBOSE") != NULL;
    AcpiGbl_MaxLoopIterations = FUZZ_LOOP_LIMIT_S;
    AcpiGbl_EnableInterpreterSlack = TRUE;
    if (ACPI_FAILURE(AcpiInitializeSubsystem()) ||
        ACPI_FAILURE(AcpiInitializeTables(NULL, 16, TRUE)) ||
        ACPI_FAILURE(AcpiLoadTables()) ||
        ACPI_FAILURE(AcpiInstallAddressSpaceHandler(ACPI_ROOT_OBJECT, ACPI_ADR_SPACE_EC,
                                                    ec_handler, NULL, NULL)) ||
        ACPI_FAILURE(AcpiEnableSubsystem(ACPI_FULL_INITIALIZATION)) ||
        ACPI_FAILURE(AcpiInitializeObjects(ACPI_FULL_INITIALIZATION)) ||
        ACPI_FAILURE(AcpiInstallNotifyHandler(ACPI_ROOT_OBJECT, ACPI_ALL_NOTIFY,
                                              notify_handler, NULL))) {
        fprintf(stderr, "fuzz_aml: ACPICA did not start\n");
        abort();
    }
    started = 1;
}

/* ---- one input ------------------------------------------------------------- */

static struct {
    char path[FUZZ_MAX_OBJECTS][256];
    UINT32 args[FUZZ_MAX_OBJECTS];
    unsigned count;
    ACPI_OWNER_ID owner;
} found;

static ACPI_STATUS collect(ACPI_HANDLE handle, UINT32 depth, void *context, void **ret)
{
    (void)depth;
    (void)context;
    (void)ret;
    ACPI_NAMESPACE_NODE *node = handle;
    if (node->OwnerId != found.owner || found.count == FUZZ_MAX_OBJECTS)
        return AE_OK;
    switch (node->Type) {
    case ACPI_TYPE_DEVICE: case ACPI_TYPE_PROCESSOR: case ACPI_TYPE_THERMAL:
    case ACPI_TYPE_POWER: case ACPI_TYPE_MUTEX: case ACPI_TYPE_EVENT:
    case ACPI_TYPE_REGION: case ACPI_TYPE_LOCAL_SCOPE: case ACPI_TYPE_ANY:
        return AE_OK;
    }
    ACPI_BUFFER name = { sizeof(found.path[0]), found.path[found.count] };
    if (ACPI_FAILURE(AcpiGetName(handle, ACPI_FULL_PATHNAME, &name)))
        return AE_OK;
    UINT32 args = 0;
    if (node->Type == ACPI_TYPE_METHOD) {
        ACPI_OPERAND_OBJECT *method = AcpiNsGetAttachedObject(node);
        if (method)
            args = method->Method.ParamCount;
    }
    found.args[found.count++] = args;
    return AE_OK;
}

static void evaluate(unsigned i, UINT64 value)
{
    ACPI_OBJECT args[ACPI_METHOD_NUM_ARGS];
    ACPI_OBJECT_LIST list = { found.args[i], args };
    for (UINT32 a = 0; a < found.args[i] && a < ACPI_METHOD_NUM_ARGS; a++) {
        args[a].Type = ACPI_TYPE_INTEGER;
        args[a].Integer.Value = value;
    }
    ACPI_BUFFER out = { ACPI_ALLOCATE_BUFFER, NULL };
    /* By name, not by handle: an earlier method may have unloaded the table. */
    AcpiEvaluateObject(NULL, found.path[i], found.args[i] ? &list : NULL, &out);
    if (out.Pointer)
        ACPI_FREE(out.Pointer);
    run_deferred();
}

static UINT8 table[FUZZ_MAX_TABLE];

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!started)
        start_acpica();

    ACPI_TABLE_HEADER *h = (ACPI_TABLE_HEADER *)table;
    if (size >= sizeof(*h) && (!memcmp(data, ACPI_SIG_SSDT, 4) || !memcmp(data, ACPI_SIG_DSDT, 4))) {
        data += sizeof(*h);
        size -= sizeof(*h);
    }
    if (size > sizeof(table) - sizeof(*h))
        size = sizeof(table) - sizeof(*h);
    memset(h, 0, sizeof(*h));
    memcpy(table + sizeof(*h), data, size);
    header(h, ACPI_SIG_SSDT, (UINT32)(sizeof(*h) + size), 2);

    UINT32 index;
    if (ACPI_FAILURE(AcpiLoadTable(h, &index))) {
        run_deferred();
        return 0;
    }
    run_deferred();

    found.count = 0;
    if (ACPI_SUCCESS(AcpiTbGetOwnerId(index, &found.owner)) && found.owner)
        AcpiWalkNamespace(ACPI_TYPE_ANY, ACPI_ROOT_OBJECT, ACPI_UINT32_MAX,
                          collect, NULL, NULL, NULL);
    for (unsigned i = 0; i < found.count; i++)
        evaluate(i, 1);
    for (unsigned i = 0; i < found.count; i++)
        if (found.args[i])
            evaluate(i, 0xFFFFFFFFull);

    AcpiUnloadTable(index);
    run_deferred();
    return 0;
}
