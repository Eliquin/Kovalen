/*
 * ec_sim.c - a simulated EC for the test SSDT. See ec_sim.h.
 *
 * The protocol is ACPI's (section 12.3): the command port (0x66) takes
 * READ (0x80), WRITE (0x81) and QUERY (0x84); the data port (0x62)
 * carries the address, the value or the answer. The status register's
 * OBF (bit 0) says an answer waits, SCI_EVT (bit 5) that an event does.
 * Each byte is there at once, so the driver never waits.
 */
#include "drivers/acpi/ec_sim.h"
#include "drivers/acpi/aml.h"
#include "sync/spinlock.h"
#include "lib/string.h"
#include "lib/errno.h"

static struct {
    struct spinlock lock;
    uint8_t ram[256];
    uint8_t status;
    enum { IDLE, READ_ADDRESS, WRITE_ADDRESS, WRITE_DATA } state;
    uint8_t address;
    uint8_t out;
    uint8_t pending_query;
    bool    attached;
    bool    stalled;            /* ec_sim_stall: IBF stuck on, nothing taken */
} sim = { .lock = SPINLOCK_INIT("ec sim") };

static uint8_t sim_read(void *context, uint16_t port)
{
    (void)context;
    uint64_t flags = spin_lock_irqsave(&sim.lock);
    uint8_t value;
    if (port == 0x66) {
        /* A stalled EC: busy forever (IBF), as a hung controller is. */
        value = sim.stalled ? (uint8_t)(sim.status | 0x02) : sim.status;
    } else {
        value = sim.out;
        sim.status &= (uint8_t)~0x01;
    }
    spin_unlock_irqrestore(&sim.lock, flags);
    return value;
}

static void sim_write(void *context, uint16_t port, uint8_t value)
{
    (void)context;
    uint64_t flags = spin_lock_irqsave(&sim.lock);
    if (sim.stalled) {
        spin_unlock_irqrestore(&sim.lock, flags);
        return;                         /* a hung EC takes nothing */
    }
    if (port == 0x66) {
        if (value == 0x80) {
            sim.state = READ_ADDRESS;
        } else if (value == 0x81) {
            sim.state = WRITE_ADDRESS;
        } else if (value == 0x84) {
            sim.out = sim.pending_query;
            sim.pending_query = 0;
            sim.status = (uint8_t)((sim.status | 0x01) & ~0x20);
            sim.state = IDLE;
        }
    } else if (sim.state == READ_ADDRESS) {
        sim.out = sim.ram[value];
        sim.status |= 0x01;
        sim.state = IDLE;
    } else if (sim.state == WRITE_ADDRESS) {
        sim.address = value;
        sim.state = WRITE_DATA;
    } else if (sim.state == WRITE_DATA) {
        sim.ram[sim.address] = value;
        sim.state = IDLE;
    }
    spin_unlock_irqrestore(&sim.lock, flags);
}

static const struct acpi_ec_io sim_io = { sim_read, sim_write, NULL };

void ec_sim_set8(uint8_t offset, uint8_t value)
{
    uint64_t flags = spin_lock_irqsave(&sim.lock);
    sim.ram[offset] = value;
    spin_unlock_irqrestore(&sim.lock, flags);
}

void ec_sim_set16(uint8_t offset, uint16_t value)
{
    uint64_t flags = spin_lock_irqsave(&sim.lock);
    sim.ram[offset] = (uint8_t)value;
    sim.ram[(uint8_t)(offset + 1)] = (uint8_t)(value >> 8);
    spin_unlock_irqrestore(&sim.lock, flags);
}

uint16_t ec_sim_get16(uint8_t offset)
{
    uint64_t flags = spin_lock_irqsave(&sim.lock);
    uint16_t v = (uint16_t)(sim.ram[offset] | sim.ram[(uint8_t)(offset + 1)] << 8);
    spin_unlock_irqrestore(&sim.lock, flags);
    return v;
}

int ec_sim_attach(void)
{
    if (sim.attached)
        return -EBUSY;
    uint64_t flags = spin_lock_irqsave(&sim.lock);
    memset(sim.ram, 0, sizeof sim.ram);
    sim.status = 0;
    sim.state = IDLE;
    sim.pending_query = 0;
    sim.stalled = false;
    sim.ram[EC_SIM_BSTS] = 1;
    sim.ram[EC_SIM_LIDS] = 1;
    spin_unlock_irqrestore(&sim.lock, flags);
    ec_sim_set16(EC_SIM_BRTE, 1500);
    ec_sim_set16(EC_SIM_BREM, 40000);
    ec_sim_set16(EC_SIM_BVLT, 11400);
    ec_sim_set16(EC_SIM_BFCC, 50000);
    /* Only the test SSDT's EC: refuse anything else. */
    struct aml_result r;
    int err = acpi_aml_evaluate("\\_SB.KEC0._HID", NULL, 0, &r);
    if (err == -ENODEV)
        return err;
    if (err != 0 || r.value.type != AML_STRING || strcmp(r.value.string, "KOV0C09") != 0)
        return -ENOENT;
    err = acpi_ec_test_attach("\\_SB.KEC0", &sim_io);
    if (err == 0)
        sim.attached = true;
    return err;
}

void ec_sim_detach(void)
{
    if (!sim.attached)
        return;
    acpi_ec_test_detach();
    sim.attached = false;
}

void ec_sim_stall(bool stalled)
{
    uint64_t flags = spin_lock_irqsave(&sim.lock);
    sim.stalled = stalled;
    sim.state = IDLE;
    spin_unlock_irqrestore(&sim.lock, flags);
}

bool ec_sim_attached(void)
{
    return sim.attached;
}

void ec_sim_event(uint8_t query)
{
    if (!sim.attached)
        return;
    uint64_t flags = spin_lock_irqsave(&sim.lock);
    sim.pending_query = query;
    sim.status |= 0x20;
    spin_unlock_irqrestore(&sim.lock, flags);
    acpi_ec_test_poll();
}

void ec_sim_battery_percent(uint32_t percent, bool ac)
{
    if (percent > 100)
        percent = 100;
    ec_sim_set16(EC_SIM_BREM, (uint16_t)(percent * 500));
    ec_sim_set16(EC_SIM_BFCC, 50000);
    ec_sim_set8(EC_SIM_ACIN, ac ? 1 : 0);
    if (ac && percent >= 100) {
        ec_sim_set8(EC_SIM_BSTS, 0);
        ec_sim_set16(EC_SIM_BRTE, 0);
    } else {
        ec_sim_set8(EC_SIM_BSTS, ac ? 2 : 1);
        ec_sim_set16(EC_SIM_BRTE, ac ? 30000 : 15000);
    }
    ec_sim_event(EC_SIM_Q_AC);
    ec_sim_event(EC_SIM_Q_BATTERY);
}

void ec_sim_lid(bool open)
{
    ec_sim_set8(EC_SIM_LIDS, open ? 1 : 0);
    ec_sim_event(EC_SIM_Q_LID);
}
