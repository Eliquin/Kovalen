/*
 * ec.c - the ACPI embedded controller (EC), for AML.
 *
 * A laptop's EC is a small microcontroller beside the chipset: it runs
 * the battery charger, the fans, the lid switch and the keyboard's
 * special keys. The firmware's AML reads it through "EmbeddedControl"
 * operation regions - 256 one-byte registers whose meaning only the
 * firmware knows (\_SB...BAT0._BST reads the charge from some of them).
 * ACPICA calls our handler for every such access; this file performs it
 * with the EC protocol of the ACPI specification (6.5 section 12):
 *
 *   two I/O ports: data (usually 0x62) and command/status (0x66);
 *   status bits: OBF (output full: a byte to read), IBF (input full: the
 *   EC has not taken our last byte yet), SCI_EVT (the EC has an event);
 *   read  = wait !IBF, command 0x80, wait !IBF, address, wait OBF, data;
 *   write = wait !IBF, command 0x81, wait !IBF, address, wait !IBF, data;
 *   query = command 0x84, wait OBF, read the event number xx, then run
 *           the EC device's _Qxx method (it says what happened: usually
 *           a Notify to the battery or the AC adapter).
 *
 * Choices (the owner's laptop comes first):
 *   - polled, never interrupt-driven transactions: each step waits at
 *     most EC_STEP_TIMEOUT_MS, then the access fails with AE_TIME (the
 *     AML method gets an error; nothing hangs);
 *   - a CIRCUIT BREAKER (G6): an EC that times out EC_BREAKER_TIMEOUTS
 *     transactions in a row is taken for hung. For EC_BREAKER_MS every
 *     access then fails at once with AE_TIME, without touching the ports
 *     - a battery method reading twenty EC fields would otherwise cost
 *     20 x 0.5 s on every poll, holding the EC's lock and the AML
 *     interpreter all that time. After the pause the next transaction is
 *     a probe: if it works the EC is back (logged), if it times out the
 *     pause starts again (logged only the first time). Events are not
 *     polled while it is paused;
 *   - burst mode is never used (command 0x82): plain byte transactions;
 *   - the Global Lock around each transaction when the EC's _GLK says so;
 *   - the EC's GPE only queues a query (interrupt context does nothing
 *     else); the event worker also looks at SCI_EVT, in case the GPE never
 *     arrives: twice a second at first, then less and less often (up to
 *     every EC_POLL_MAX_MS) while every event comes by its GPE - each look
 *     is a wake-up of an idle CPU (G6). An event the GPE did not announce
 *     brings it back to twice a second; without a GPE it stays there;
 *   - Kovalen itself never reads or writes an EC register: only AML does,
 *     through this handler.
 *
 * Where the EC is: the ECDT table (an early description, so _INI methods
 * can use the EC) and the PNP0C09 device of the namespace, whose _CRS
 * gives the ports and _GPE the event line. With both, the namespace wins
 * if they disagree (as Linux does).
 */
#include "drivers/acpi/aml_internal.h"
#include "drivers/timer.h"
#include "sync/mutex.h"
#include "sched/thread.h"
#include "arch/x86_64/io.h"
#include "arch/x86_64/idt.h"
#include "lib/klog.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/errno.h"

#define EC_STATUS_OBF     0x01
#define EC_STATUS_IBF     0x02
#define EC_STATUS_SCI_EVT 0x20

#define EC_COMMAND_READ   0x80
#define EC_COMMAND_WRITE  0x81
#define EC_COMMAND_QUERY  0x84

#define EC_STEP_TIMEOUT_MS  500
#define EC_GLK_TIMEOUT_MS   1000
#define EC_QUERIES_AT_ONCE  8
#define EC_POLL_MIN_MS      500         /* the event poll, at its most often  */
#define EC_POLL_MAX_MS      8000        /* ... and its least, the GPE working  */
#define EC_BREAKER_TIMEOUTS 3           /* timeouts in a row: the EC is hung  */
#define EC_BREAKER_MS       30000       /* then fail at once this long        */

struct ec {
    bool        present;
    bool        from_ecdt;
    ACPI_HANDLE device;             /* the EC device (NULL: only the ECDT's root) */
    ACPI_HANDLE handlers[2];        /* where our space handler is installed     */
    unsigned    handler_count;
    uint16_t    data_port, command_port;
    bool        has_gpe;
    uint32_t    gpe;
    bool        global_lock;        /* _GLK = 1                                 */
    const struct acpi_ec_io *io;
    struct mutex lock;              /* one transaction at a time                */
    volatile bool query_queued;
    char        path[48];
    /* The circuit breaker (under `lock`; `paused_until` also read without
     * it by the event poll, a hint only). */
    uint32_t    timeouts_in_row;
    uint64_t    paused_until;       /* uptime ms; 0: not paused              */
    bool        pause_logged;       /* this outage's line is in the log      */
};

static struct ec boot_ec = { .lock = MUTEX_INIT(boot_ec.lock, "acpi ec") };
static struct ec test_ec = { .lock = MUTEX_INIT(test_ec.lock, "acpi test ec") };
static uint64_t timeouts;
static uint64_t breaker_trips, fast_failures;
static uint64_t breaker_ms = EC_BREAKER_MS;     /* acpi_ec_test_breaker_ms */

uint64_t acpi_ec_timeouts(void)
{
    return __atomic_load_n(&timeouts, __ATOMIC_RELAXED);
}

void acpi_ec_breaker_stats(uint64_t *trips, uint64_t *failed_fast)
{
    *trips = __atomic_load_n(&breaker_trips, __ATOMIC_RELAXED);
    *failed_fast = __atomic_load_n(&fast_failures, __ATOMIC_RELAXED);
}

/* ---- the ports ---------------------------------------------------------------- */

static uint8_t port_read(void *context, uint16_t port)
{
    (void)context;
    return inb(port);
}

static void port_write(void *context, uint16_t port, uint8_t value)
{
    (void)context;
    outb(port, value);
}

static const struct acpi_ec_io real_io = { port_read, port_write, NULL };

static uint8_t ec_status(struct ec *ec)
{
    return ec->io->read(ec->io->context, ec->command_port);
}

/* Wait until (status & mask) == want; false after EC_STEP_TIMEOUT_MS. The
 * EC answers in microseconds normally: spin for 1 ms, then sleep. */
static bool ec_wait(struct ec *ec, uint8_t mask, uint8_t want)
{
    uint64_t start = timer_uptime_ns();
    for (;;) {
        if ((ec_status(ec) & mask) == want)
            return true;
        uint64_t elapsed = timer_uptime_ns() - start;
        if (elapsed >= (uint64_t)EC_STEP_TIMEOUT_MS * 1000000)
            return false;
        if (elapsed < 1000000)
            AcpiOsStall(5);
        else
            thread_sleep_ms(1);
    }
}

/*
 * One transaction: `command`, then `out` bytes written, then `in` bytes
 * read. With the EC's lock (and the Global Lock if _GLK asks for it).
 */
static ACPI_STATUS ec_transaction(struct ec *ec, uint8_t command, const uint8_t *out,
                                  unsigned out_count, uint8_t *in, unsigned in_count)
{
    if (!ec->present || in_interrupt())
        return AE_NOT_EXIST;
    mutex_lock(&ec->lock);
    /* Paused by the breaker: fail now, without the ports. */
    uint64_t now = timer_uptime_ms();
    if (ec->paused_until != 0 && now < ec->paused_until) {
        mutex_unlock(&ec->lock);
        __atomic_add_fetch(&fast_failures, 1, __ATOMIC_RELAXED);
        return AE_TIME;
    }
    bool probe = ec->paused_until != 0;     /* the first try after a pause */
    UINT32 glk = 0;
    if (ec->global_lock && ACPI_FAILURE(AcpiAcquireGlobalLock(EC_GLK_TIMEOUT_MS, &glk))) {
        mutex_unlock(&ec->lock);
        aml_count_error();
        return AE_TIME;
    }
    ACPI_STATUS status = AE_OK;
    /* A byte left over (a query the firmware answered late): read it, so
     * it isn't taken for our answer. */
    for (int i = 0; i < 16 && (ec_status(ec) & EC_STATUS_OBF); i++)
        (void)ec->io->read(ec->io->context, ec->data_port);
    if (!ec_wait(ec, EC_STATUS_IBF, 0)) {
        status = AE_TIME;
        goto done;
    }
    ec->io->write(ec->io->context, ec->command_port, command);
    for (unsigned i = 0; i < out_count; i++) {
        if (!ec_wait(ec, EC_STATUS_IBF, 0)) {
            status = AE_TIME;
            goto done;
        }
        ec->io->write(ec->io->context, ec->data_port, out[i]);
    }
    for (unsigned i = 0; i < in_count; i++) {
        if (!ec_wait(ec, EC_STATUS_OBF, EC_STATUS_OBF)) {
            status = AE_TIME;
            goto done;
        }
        in[i] = ec->io->read(ec->io->context, ec->data_port);
    }
    /* A write is complete once the EC has taken the last byte. */
    if (in_count == 0 && !ec_wait(ec, EC_STATUS_IBF, 0))
        status = AE_TIME;
done:
    if (ec->global_lock)
        AcpiReleaseGlobalLock(glk);
    /* The breaker, still under the EC's lock (one transaction at a time
     * decides). */
    bool tripped = false, recovered = false, log_trip = false;
    if (status == AE_TIME) {
        if (++ec->timeouts_in_row >= EC_BREAKER_TIMEOUTS || probe) {
            ec->paused_until = timer_uptime_ms() + breaker_ms;
            tripped = true;
            log_trip = !ec->pause_logged;
            ec->pause_logged = true;
        }
    } else {
        recovered = probe;
        ec->timeouts_in_row = 0;
        ec->paused_until = 0;
        ec->pause_logged = false;
    }
    uint32_t in_row = ec->timeouts_in_row;
    mutex_unlock(&ec->lock);
    if (status == AE_TIME) {
        uint64_t n = __atomic_add_fetch(&timeouts, 1, __ATOMIC_RELAXED);
        aml_count_error();
        if (n <= 10 && !probe)
            klog_warn("ACPI EC %s: command 0x%x timed out (status 0x%x)", ec->path, command,
                      ec_status(ec));
    }
    if (tripped)
        __atomic_add_fetch(&breaker_trips, 1, __ATOMIC_RELAXED);
    if (log_trip)
        klog_warn("ACPI EC %s: %u transactions in a row timed out - taken for hung: for %lu s "
                  "every access fails at once, then it is tried again", ec->path, in_row,
                  breaker_ms / 1000);
    if (recovered)
        klog_info("ACPI EC %s: it answers again; transactions as before", ec->path);
    return status;
}

/* ---- the address space handler ------------------------------------------------- */

static ACPI_STATUS ec_space_handler(UINT32 Function, ACPI_PHYSICAL_ADDRESS Address,
                                    UINT32 BitWidth, UINT64 *Value, void *HandlerContext,
                                    void *RegionContext)
{
    (void)RegionContext;
    struct ec *ec = HandlerContext;
    if (Value == NULL || BitWidth == 0 || BitWidth % 8 != 0 || BitWidth > 64 ||
        Address + BitWidth / 8 > 0x100)
        return AE_BAD_PARAMETER;
    bool read = (Function & ACPI_IO_MASK) == ACPI_READ;
    if (read)
        *Value = 0;
    for (UINT32 i = 0; i < BitWidth / 8; i++) {
        uint8_t address = (uint8_t)(Address + i);
        ACPI_STATUS status;
        if (read) {
            uint8_t byte = 0;
            status = ec_transaction(ec, EC_COMMAND_READ, &address, 1, &byte, 1);
            *Value |= (UINT64)byte << (8 * i);
        } else {
            uint8_t bytes[2] = { address, (uint8_t)(*Value >> (8 * i)) };
            status = ec_transaction(ec, EC_COMMAND_WRITE, bytes, 2, NULL, 0);
        }
        if (ACPI_FAILURE(status))
            return status;
    }
    return AE_OK;
}

/* ---- events: the query and _Qxx -------------------------------------------------- */

/* Ask the EC what happened, and run its _Qxx for each answer. */
static void ec_run_queries(struct ec *ec)
{
    /* Paused (the breaker): the query would fail at once anyway. */
    uint64_t paused = __atomic_load_n(&ec->paused_until, __ATOMIC_RELAXED);
    if (paused != 0 && timer_uptime_ms() < paused)
        return;
    for (int round = 0; round < EC_QUERIES_AT_ONCE; round++) {
        if (!(ec_status(ec) & EC_STATUS_SCI_EVT))
            break;
        uint8_t q = 0;
        if (ACPI_FAILURE(ec_transaction(ec, EC_COMMAND_QUERY, NULL, 0, &q, 1)) || q == 0)
            break;
        static const char hex[] = "0123456789ABCDEF";
        char method[5] = { '_', 'Q', hex[q >> 4], hex[q & 15], '\0' };
        aml_event_record(AML_EVENT_EC_QUERY, q, ec->path);
        ACPI_HANDLE handle = ec->device;
        ACPI_STATUS status = handle != NULL ? AcpiEvaluateObject(handle, method, NULL, NULL)
                                            : AE_NOT_FOUND;
        if (status == AE_NOT_FOUND)
            klog_detail("ACPI EC %s: event 0x%x has no %s method", ec->path, q, method);
        else if (ACPI_FAILURE(status))
            klog_warn("ACPI EC %s: %s failed (%s)", ec->path, method,
                      AcpiFormatException(status));
    }
}

static void ec_query_work(void *context)
{
    struct ec *ec = context;
    ec_run_queries(ec);
    __atomic_store_n(&ec->query_queued, false, __ATOMIC_RELEASE);
}

/* The EC's GPE (interrupt context): queue the query, nothing more. */
static UINT32 ec_gpe_handler(ACPI_HANDLE GpeDevice, UINT32 GpeNumber, void *Context)
{
    (void)GpeDevice;
    (void)GpeNumber;
    struct ec *ec = Context;
    if ((ec_status(ec) & EC_STATUS_SCI_EVT) &&
        !__atomic_exchange_n(&ec->query_queued, true, __ATOMIC_ACQ_REL)) {
        if (ACPI_FAILURE(AcpiOsExecute(OSL_GPE_HANDLER, ec_query_work, ec)))
            __atomic_store_n(&ec->query_queued, false, __ATOMIC_RELEASE);
    }
    return ACPI_INTERRUPT_HANDLED | ACPI_REENABLE_GPE;
}

uint32_t acpi_ec_poll_interval(uint32_t current_ms, bool has_gpe, bool missed)
{
    if (!has_gpe || missed || current_ms < EC_POLL_MIN_MS)
        return EC_POLL_MIN_MS;
    uint32_t next = current_ms * 2;
    return next > EC_POLL_MAX_MS ? EC_POLL_MAX_MS : next;
}

static uint32_t poll_ms = EC_POLL_MIN_MS;   /* the event worker's only */

uint32_t aml_ec_poll(void)
{
    struct ec *ec = &boot_ec;
    if (!ec->present)
        return EC_POLL_MAX_MS;              /* nothing to look at: the worker's other work */
    if (__atomic_load_n(&ec->query_queued, __ATOMIC_ACQUIRE))
        return poll_ms;                     /* the GPE's query is on its way */
    bool missed = (ec_status(ec) & EC_STATUS_SCI_EVT) != 0;
    poll_ms = acpi_ec_poll_interval(poll_ms, ec->has_gpe, missed);
    if (missed)
        ec_run_queries(ec);
    return poll_ms;
}

/* ---- finding it ---------------------------------------------------------------------- */

static bool install_handler(struct ec *ec, ACPI_HANDLE where)
{
    for (unsigned i = 0; i < ec->handler_count; i++)
        if (ec->handlers[i] == where)
            return true;
    if (ec->handler_count == 2)
        return false;
    ACPI_STATUS status = AcpiInstallAddressSpaceHandler(where, ACPI_ADR_SPACE_EC,
                                                        ec_space_handler, NULL, ec);
    if (ACPI_FAILURE(status)) {
        klog_warn("ACPI EC %s: its handler was refused (%s)", ec->path,
                  AcpiFormatException(status));
        aml_count_error();
        return false;
    }
    ec->handlers[ec->handler_count++] = where;
    return true;
}

static void remove_handlers(struct ec *ec)
{
    for (unsigned i = 0; i < ec->handler_count; i++)
        AcpiRemoveAddressSpaceHandler(ec->handlers[i], ACPI_ADR_SPACE_EC, ec_space_handler);
    ec->handler_count = 0;
}

void aml_ec_probe_ecdt(void)
{
    ACPI_TABLE_HEADER *header;
    if (ACPI_FAILURE(AcpiGetTable(ACPI_SIG_ECDT, 1, &header)))
        return;
    ACPI_TABLE_ECDT *ecdt = (ACPI_TABLE_ECDT *)header;
    if (header->Length < sizeof *ecdt ||
        ecdt->Control.SpaceId != ACPI_ADR_SPACE_SYSTEM_IO ||
        ecdt->Data.SpaceId != ACPI_ADR_SPACE_SYSTEM_IO ||
        ecdt->Control.Address == 0 || ecdt->Control.Address > 0xFFFF ||
        ecdt->Data.Address == 0 || ecdt->Data.Address > 0xFFFF) {
        klog_info("ACPI: the ECDT is unusable (not I/O ports); the EC device is used instead");
        AcpiPutTable(header);
        return;
    }
    struct ec *ec = &boot_ec;
    ec->command_port = (uint16_t)ecdt->Control.Address;
    ec->data_port = (uint16_t)ecdt->Data.Address;
    ec->gpe = ecdt->Gpe;
    ec->has_gpe = true;
    ec->io = &real_io;
    ec->from_ecdt = true;
    /* Its path, as text in the table (not necessarily terminated). */
    size_t id_max = header->Length - sizeof *ecdt;
    size_t n = 0;
    while (n < id_max && n + 1 < sizeof ec->path && ecdt->Id[n] != 0)
        n++;
    memcpy(ec->path, ecdt->Id, n);
    ec->path[n] = '\0';
    ACPI_HANDLE where = ACPI_ROOT_OBJECT, device;
    if (n > 0 && ACPI_SUCCESS(AcpiGetHandle(NULL, ec->path, &device))) {
        ec->device = device;
        where = device;
    }
    if (n == 0)
        strlcpy(ec->path, "(ECDT)", sizeof ec->path);
    AcpiPutTable(header);
    ec->present = true;
    if (!install_handler(ec, where))
        ec->present = false;
    else
        klog_detail("ACPI EC from the ECDT: %s, ports 0x%x/0x%x", ec->path, ec->data_port,
                    ec->command_port);
}

struct crs_ports {
    unsigned count;
    uint16_t port[2];
};

static ACPI_STATUS crs_port(ACPI_RESOURCE *resource, void *context)
{
    struct crs_ports *p = context;
    uint32_t port;
    if (resource->Type == ACPI_RESOURCE_TYPE_IO)
        port = resource->Data.Io.Minimum;
    else if (resource->Type == ACPI_RESOURCE_TYPE_FIXED_IO)
        port = resource->Data.FixedIo.Address;
    else
        return AE_OK;
    if (p->count < 2)
        p->port[p->count++] = (uint16_t)port;
    return AE_OK;
}

static bool evaluate_integer(ACPI_HANDLE handle, const char *name, UINT64 *value)
{
    ACPI_OBJECT object;
    ACPI_BUFFER buffer = { sizeof object, &object };
    if (ACPI_FAILURE(AcpiEvaluateObjectTyped(handle, (char *)name, NULL, &buffer,
                                             ACPI_TYPE_INTEGER)))
        return false;
    *value = object.Integer.Value;
    return true;
}

static ACPI_HANDLE found_device;

static ACPI_STATUS found_ec(ACPI_HANDLE handle, UINT32 level, void *context, void **ret)
{
    (void)level;
    (void)context;
    (void)ret;
    if (found_device == NULL)
        found_device = handle;
    else
        klog_info("ACPI: a second EC device; only the first is used");
    return AE_OK;
}

void aml_ec_probe_namespace(void)
{
    struct ec *ec = &boot_ec;
    found_device = NULL;
    AcpiGetDevices("PNP0C09", found_ec, NULL, NULL);    /* present ones only */
    ACPI_HANDLE device = found_device;
    if (device != NULL) {
        struct crs_ports ports = { 0 };
        AcpiWalkResources(device, METHOD_NAME__CRS, crs_port, &ports);
        UINT64 gpe = 0, glk = 0;
        bool has_gpe = evaluate_integer(device, "_GPE", &gpe);
        if (evaluate_integer(device, "_GLK", &glk))
            ec->global_lock = glk != 0;
        if (ports.count < 2) {
            klog_warn("ACPI: the EC device has no ports in _CRS; not used");
            aml_count_error();
        } else if (ec->present && (ec->data_port != ports.port[0] ||
                                   ec->command_port != ports.port[1])) {
            /* The ECDT said otherwise: the device is the firmware's
             * description of record. */
            klog_warn("ACPI: the ECDT's EC ports (0x%x/0x%x) are not the device's (0x%x/0x%x); "
                      "using the device's", ec->data_port, ec->command_port, ports.port[0],
                      ports.port[1]);
            mutex_lock(&ec->lock);
            ec->data_port = ports.port[0];
            ec->command_port = ports.port[1];
            mutex_unlock(&ec->lock);
        } else if (!ec->present) {
            ec->data_port = ports.port[0];
            ec->command_port = ports.port[1];
            ec->io = &real_io;
        }
        if (ports.count >= 2) {
            ec->device = device;
            aml_node_path(device, ec->path, sizeof ec->path);
            if (has_gpe && gpe <= 0xFF) {
                ec->gpe = (uint32_t)gpe;
                ec->has_gpe = true;
            }
            ec->present = true;
            if (!install_handler(ec, device) && ec->handler_count == 0)
                ec->present = false;
        }
    }
    if (!ec->present)
        return;
    if (ec->has_gpe) {
        ACPI_STATUS status = AcpiInstallGpeHandler(NULL, ec->gpe, ACPI_GPE_EDGE_TRIGGERED,
                                                   ec_gpe_handler, ec);
        if (ACPI_SUCCESS(status))
            status = AcpiEnableGpe(NULL, ec->gpe);
        if (ACPI_FAILURE(status)) {
            klog_warn("ACPI EC %s: GPE 0x%x not usable (%s); events are polled", ec->path,
                      ec->gpe, AcpiFormatException(status));
            ec->has_gpe = false;
        }
    }
    char text[96];
    aml_ec_describe(text, sizeof text);
    klog_detail("ACPI EC: %s%s%s", text, ec->global_lock ? ", with the Global Lock" : "",
                ", burst mode off");
    /* Anything it was waiting to tell. */
    aml_ec_poll();
}

void aml_ec_describe(char *out, size_t size)
{
    struct ec *ec = &boot_ec;
    if (!ec->present) {
        out[0] = '\0';
        return;
    }
    if (ec->has_gpe)
        ksnprintf(out, size, "%s ports 0x%x/0x%x GPE 0x%x", ec->path, ec->data_port,
                  ec->command_port, ec->gpe);
    else
        ksnprintf(out, size, "%s ports 0x%x/0x%x (polled)", ec->path, ec->data_port,
                  ec->command_port);
}

/* ---- the test EC ------------------------------------------------------------------- */

int acpi_ec_test_attach(const char *path, const struct acpi_ec_io *io)
{
    if (!acpi_aml_running())
        return -ENODEV;
    struct ec *ec = &test_ec;
    if (ec->present)
        return -EBUSY;
    ACPI_HANDLE device;
    if (ACPI_FAILURE(AcpiGetHandle(NULL, (char *)path, &device)))
        return -ENOENT;
    ec->device = device;
    ec->io = io;
    ec->data_port = 0x62;
    ec->command_port = 0x66;
    ec->global_lock = false;
    ec->has_gpe = false;
    ec->timeouts_in_row = 0;
    ec->paused_until = 0;
    ec->pause_logged = false;
    strlcpy(ec->path, path, sizeof ec->path);
    ec->present = true;
    if (!install_handler(ec, device)) {
        ec->present = false;
        return -EIO;
    }
    return 0;
}

uint64_t acpi_ec_test_breaker_ms(uint64_t ms)
{
    uint64_t was = breaker_ms;
    breaker_ms = ms != 0 ? ms : EC_BREAKER_MS;
    return was;
}

void acpi_ec_test_poll(void)
{
    if (test_ec.present)
        ec_run_queries(&test_ec);
}

void acpi_ec_test_detach(void)
{
    struct ec *ec = &test_ec;
    if (!ec->present)
        return;
    remove_handlers(ec);
    ec->present = false;
    ec->device = NULL;
}
