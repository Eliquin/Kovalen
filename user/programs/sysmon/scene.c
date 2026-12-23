/*
 * scene.c - a made-up machine for the System Monitor's reference
 * pictures (user/include/golden.h; PLAN.md TK7).
 *
 * The real sampler's numbers change with every run, so the pictures are
 * drawn from a fixed snapshot and inventory built here: an eight-thread
 * laptop processor with a minute of history, 16 GiB, one NVMe disk,
 * Wi-Fi, a battery that is discharging, two firmware temperature
 * sensors, six services, eight drivers and a few PCI devices. Every
 * value is fixed and every sparkline is drawn from a formula, so the
 * same build always draws the same pixels.
 *
 * scene_build() fills `app.snap` and `app.inv` with it (and runs the real
 * diagnose(), so the Summary's verdict and Diagnostics are what the
 * program would say about such a machine); scene_page() sets up a page
 * the way a person would leave it (a selected sensor, a selected
 * service, a device search).
 */
#include "sysmon.h"

bool scene_active;
static struct snapshot scene_snap;
static struct inventory scene_inv;

/* A minute of history from a formula: a slow wave around `mid`. */
static void spark(struct sensor *sen, int64_t mid, int64_t swing, uint32_t phase)
{
    static const int8_t wave[16] = { 0, 3, 6, 8, 9, 8, 6, 3, 0, -3, -6, -8, -9, -8, -6, -3 };
    sen->spark_count = SPARK_LENGTH;
    for (uint32_t i = 0; i < SPARK_LENGTH; i++)
        sen->spark[i] = mid + swing * wave[(i + phase) % 16] / 9;
}

static struct sensor *add(int group, const char *key, const char *name, enum unit u,
                          int64_t value)
{
    struct snapshot *s = &scene_snap;
    if (s->sensor_count == SENSORS_MAX)
        return &s->sensors[SENSORS_MAX - 1];
    struct sensor *sen = &s->sensors[s->sensor_count++];
    memset(sen, 0, sizeof *sen);
    strlcpy(sen->key, key, sizeof sen->key);
    strlcpy(sen->name, name, sizeof sen->name);
    sen->group = (uint8_t)group;
    sen->unit = (uint8_t)u;
    sen->valid = true;
    sen->has_stats = true;
    sen->value = value;
    sen->min = value - value / 8;
    sen->max = value + value / 6;
    sen->avg = value - value / 40;
    return sen;
}

static void na(struct sensor *sen, const char *reason)
{
    sen->valid = false;
    sen->has_stats = false;
    strlcpy(sen->reason, reason, sizeof sen->reason);
}

static void classify_all(void)
{
    for (uint32_t i = 0; i < scene_snap.sensor_count; i++) {
        struct sensor *sen = &scene_snap.sensors[i];
        sen->status = (uint8_t)classify(&sen->range, (enum unit)sen->unit, sen->valid,
                                        sen->value, 10);
    }
}

static int group(const char *name, const char *detail)
{
    struct snapshot *s = &scene_snap;
    struct group *g = &s->groups[s->group_count];
    strlcpy(g->name, name, sizeof g->name);
    strlcpy(g->detail, detail, sizeof g->detail);
    return (int)s->group_count++;
}

static void build_sensors(void)
{
    struct sensor *sen;
    int g = group("Processor", "Kovalen Test CPU @ 2.60GHz");
    sen = add(g, "cpu.pkg.temp", "Package temperature", UNIT_CELSIUS, 61000);
    range_set(&sen->range, RANGE_HIGH | RANGE_WARN_HIGH, 0, 100000, "TjMax 100 C (MSR 0x1A2)");
    spark(sen, 60000, 6000, 0);
    sen = add(g, "cpu.max.temp", "Hottest processor", UNIT_CELSIUS, 66000);
    range_set(&sen->range, RANGE_HIGH | RANGE_WARN_HIGH, 0, 100000, "TjMax 100 C (MSR 0x1A2)");
    spark(sen, 64000, 7000, 3);
    for (int c = 0; c < 4; c++) {
        char key[32], name[32];
        snprintf(key, sizeof key, "cpu.core%d.temp", c);
        snprintf(name, sizeof name, "Core %d", c);
        sen = add(g, key, name, UNIT_CELSIUS, 56000 + c * 3000);
        range_set(&sen->range, RANGE_HIGH | RANGE_WARN_HIGH, 0, 100000,
                  "TjMax 100 C (MSR 0x1A2)");
        spark(sen, 56000 + c * 3000, 5000, (uint32_t)c * 2);
    }
    sen = add(g, "cpu.clock.effective", "Average effective clock", UNIT_MHZ, 1840000);
    range_set(&sen->range, RANGE_HIGH, 0, 5000000, "turbo ratio 50 (MSR 0x1AD)");
    spark(sen, 1800000, 700000, 5);
    sen = add(g, "cpu.vid", "Core voltage (VID)", UNIT_VOLT, 1012);
    range_set(&sen->range, RANGE_LOW | RANGE_HIGH, 500, 1520, "table: Intel datasheet");
    spark(sen, 1000, 120, 7);
    g = group("Processor load", "share of the time each processor was busy");
    sen = add(g, "load.total", "All processors", UNIT_PERCENT, 23400);
    spark(sen, 22000, 15000, 1);
    for (int c = 0; c < 4; c++) {
        char key[32], name[32];
        snprintf(key, sizeof key, "load.cpu%d", c);
        snprintf(name, sizeof name, "Processor %d", c);
        sen = add(g, key, name, UNIT_PERCENT, 12000 + c * 9000);
        spark(sen, 12000 + c * 9000, 9000, (uint32_t)c * 4);
    }
    g = group("Memory", "16.0 GiB DDR4");
    sen = add(g, "mem.used", "RAM in use", UNIT_BYTES, 4ll * 1024 * 1024 * 1024 * 1000);
    spark(sen, 4ll * 1024 * 1024 * 1024 * 1000, 200ll * 1024 * 1024 * 1000, 2);
    sen = add(g, "mem.available", "RAM available", UNIT_BYTES, 11ll * 1024 * 1024 * 1024 * 1000);
    range_set(&sen->range, RANGE_LOW | RANGE_WARN_LOW, 512ll * 1024 * 1024 * 1000, 0,
              "below 512 MiB programs start to fail");
    g = group("nvme0", "TEST NVME SSD 512GB");
    sen = add(g, "nvme0.temp", "Composite temperature", UNIT_CELSIUS, 41000);
    range_set(&sen->range, RANGE_HIGH | RANGE_WARN_HIGH, 0, 84000, "WCTEMP 84 C (the disk)");
    spark(sen, 41000, 2000, 6);
    sen = add(g, "nvme0.used", "Life used", UNIT_PERCENT, 3000);
    sen->min = sen->max = sen->avg = 3000;
    range_set(&sen->range, RANGE_HIGH | RANGE_WARN_HIGH, 0, 100000, "the disk's own estimate");
    g = group("Cooling and power", "the firmware's view (ACPI)");
    sen = add(g, "acpi.fan", "Fan speed", UNIT_COUNT, 0);
    na(sen, "controlled by the firmware; Kovalen never drives them (K105)");
    sen = add(g, "acpi.battery", "Battery charge", UNIT_PERCENT, 72000);
    range_set(&sen->range, RANGE_LOW | RANGE_WARN_LOW, 10000, 0, "the firmware's warning level");
    spark(sen, 73000, 1000, 0);
    sen = add(g, "power.system", "System power (battery)", UNIT_WATT, 14200);
    spark(sen, 14000, 4000, 9);
    sen = add(g, "acpi.temp.0", "Zone TZ00", UNIT_CELSIUS, 48000);
    range_set(&sen->range, RANGE_HIGH | RANGE_WARN_HIGH, 0, 105000, "_CRT 105 C (the firmware)");
    spark(sen, 47000, 2000, 4);
    sen = add(g, "acpi.temp.1", "Charger", UNIT_CELSIUS, 39000);
    spark(sen, 39000, 1000, 8);
    g = group("Network", "traffic and errors per adapter");
    sen = add(g, "wifi.signal", "Wi-Fi signal", UNIT_DBM, -52000);
    range_set(&sen->range, RANGE_LOW | RANGE_WARN_LOW, -80000, 0, "below -80 dBm drops");
    spark(sen, -53000, 4000, 10);
    sen = add(g, "net.wlan0.rx", "wlan0 received", UNIT_BYTES_PER_SECOND, 125000ll * 1000);
    spark(sen, 100000ll * 1000, 90000ll * 1000, 12);
    sen = add(g, "pch.temp", "PCH temperature", UNIT_CELSIUS, 0);
    na(sen, "not read yet: no register that is reliable without ACPI (K106)");
    classify_all();
}

static void build_services(void)
{
    static const struct { const char *name; uint8_t state, flags, boot; uint32_t restarts; } list[] = {
        { "securityk", INIT_STATE_READY, INIT_SERVICE_CRITICAL | INIT_SERVICE_PROTECTED,
          INIT_BOOT_REQUIRED, 0 },
        { "sessionk", INIT_STATE_READY, INIT_SERVICE_CRITICAL | INIT_SERVICE_SESSION,
          INIT_BOOT_REQUIRED, 0 },
        { "accountk", INIT_STATE_READY, INIT_SERVICE_ACCOUNTS, INIT_BOOT_REQUIRED, 0 },
        { "netk", INIT_STATE_READY, INIT_SERVICE_NET, INIT_BOOT_ENABLED, 1 },
        { "diskk", INIT_STATE_STOPPED, 0, INIT_BOOT_DISABLED, 0 },
        { "printk", INIT_STATE_FAILED, 0, INIT_BOOT_ENABLED, 3 },
    };
    struct snapshot *s = &scene_snap;
    s->services_read = true;
    s->services_ms = 64000;
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) {
        struct init_service_brief *b = &s->services[s->service_count++];
        strlcpy(b->name, list[i].name, sizeof b->name);
        b->state = list[i].state;
        b->flags = list[i].flags | (list[i].state == INIT_STATE_READY ? INIT_SERVICE_WANTED : 0);
        b->boot = list[i].boot;
        b->restarts = list[i].restarts;
    }
    s->service_total = s->service_count;
    strlcpy(s->service_asked, "netk", sizeof s->service_asked);
    struct init_service_status *d = &s->service_detail;
    strlcpy(d->name, "netk", sizeof d->name);
    strlcpy(d->description, "The network: adapters, addresses, the firewall", sizeof d->description);
    strlcpy(d->why, "ready", sizeof d->why);
    strlcpy(d->user, "netk", sizeof d->user);
    d->pid = 103;
    d->since_ms = 3000;
    d->state = INIT_STATE_READY;
    d->flags = INIT_SERVICE_NET | INIT_SERVICE_WANTED;
    d->boot = INIT_BOOT_ENABLED;
    d->restarts = 1;
}

static void build_drivers(void)
{
    static const struct { const char *name, *what; uint8_t kind, state; uint16_t devices;
                          const char *device, *message; } list[] = {
        { "nvme", "NVMe disks", HWINFO_DRIVER_STORAGE, HWINFO_DRIVER_RUNNING, 1, "00:1d.0", "" },
        { "ahci", "SATA disks (AHCI)", HWINFO_DRIVER_STORAGE, HWINFO_DRIVER_UNUSED, 0, "", "" },
        { "xhci", "USB controllers", HWINFO_DRIVER_BUS, HWINFO_DRIVER_RUNNING, 1, "00:14.0", "" },
        { "i8042", "Keyboard and touchpad", HWINFO_DRIVER_INPUT, HWINFO_DRIVER_RUNNING, 2,
          "kbd0", "" },
        { "iwlwifi", "Intel Wi-Fi 6 AX201", HWINFO_DRIVER_NETWORK, HWINFO_DRIVER_RUNNING, 1,
          "00:14.3", "" },
        { "e1000e", "Intel Ethernet", HWINFO_DRIVER_NETWORK, HWINFO_DRIVER_UNUSED, 0, "", "" },
        { "hda", "Intel High Definition Audio", HWINFO_DRIVER_SOUND, HWINFO_DRIVER_FAILED, 0,
          "00:1f.3", "the codec did not answer (timeout)" },
        { "i915", "Intel display (backlight)", HWINFO_DRIVER_DISPLAY, HWINFO_DRIVER_RUNNING, 1,
          "00:02.0", "" },
    };
    struct snapshot *s = &scene_snap;
    s->drivers_valid = true;
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) {
        struct hwinfo_driver *d = &s->drivers[s->driver_count++];
        strlcpy(d->name, list[i].name, sizeof d->name);
        strlcpy(d->what, list[i].what, sizeof d->what);
        d->kind = list[i].kind;
        d->state = list[i].state;
        d->devices = list[i].devices;
        d->failures = list[i].state == HWINFO_DRIVER_FAILED ? 1 : 0;
        d->since_ms = list[i].devices > 0 ? 1200 + 100 * (uint64_t)i : 0;
        strlcpy(d->device[0], list[i].device, sizeof d->device[0]);
        strlcpy(d->message, list[i].message, sizeof d->message);
    }
}

static void build_power(void)
{
    struct snapshot *s = &scene_snap;
    s->power_valid = true;
    struct hwinfo_power *p = &s->power;
    p->flags = HWINFO_POWER_SERVICE;
    p->battery_count = 1;
    p->state = HWINFO_POWER_STATE_DISCHARGING;
    p->percent = 720;
    p->minutes = 214;
    p->warn_low = 10;
    p->warn_very_low = 5;
    p->shutdown_at = 2;
    struct hwinfo_battery *b = &p->batteries[0];
    b->flags = HWINFO_BAT_PRESENT;
    b->state = HWINFO_POWER_STATE_DISCHARGING;
    b->percent = 720;
    b->minutes = 214;
    b->remaining_mwh = 57600;
    b->full_mwh = 80000;
    b->design_mwh = 80000;
    b->warning_mwh = 8000;
    b->low_mwh = 4000;
    b->rate_mw = 14200;
    b->voltage_mv = 15600;
    b->design_voltage_mv = 15360;
    b->wear = 0;
    b->cycles = 37;
    strlcpy(b->path, "\\_SB.PCI0.LPCB.EC0.BAT0", sizeof b->path);
    strlcpy(b->model, "L19M4PC1", sizeof b->model);
    strlcpy(b->technology, "LION", sizeof b->technology);
    strlcpy(b->manufacturer, "Test", sizeof b->manufacturer);
    s->thermal_valid = true;
    struct hwinfo_thermal *t = &s->thermal;
    t->count = 2;
    t->poll_ms = 2000;
    static const char *const names[2] = { "Zone TZ00", "Charger" };
    static const uint32_t now[2] = { 3212, 3122 };
    for (uint32_t i = 0; i < 2; i++) {
        struct hwinfo_thermal_sensor *ts = &t->sensors[i];
        ts->flags = HWINFO_THERMAL_VALID;
        ts->kind = i == 0 ? HWINFO_THERMAL_ZONE : HWINFO_THERMAL_INT3403;
        ts->current_dk = now[i];
        ts->min_dk = now[i] - 40;
        ts->max_dk = now[i] + 60;
        ts->critical_dk = i == 0 ? 3782 : 0;
        ts->reads = 32;
        snprintf(ts->path, sizeof ts->path, "\\_TZ.TZ0%u", i);
        strlcpy(ts->name, names[i], sizeof ts->name);
    }
}

static void build_inventory(void)
{
    struct inventory *inv = &scene_inv;
    inv->generation = 1;
    inv->read_ms = 1500;
    struct hwinfo_smbios *sm = &inv->smbios;
    sm->flags = HWINFO_SMBIOS_PRESENT;
    strlcpy(sm->system_manufacturer, "Kovalen", sizeof sm->system_manufacturer);
    strlcpy(sm->system_product, "Test Laptop 15", sizeof sm->system_product);
    strlcpy(sm->bios_vendor, "Test Firmware", sizeof sm->bios_vendor);
    strlcpy(sm->bios_version, "1.23", sizeof sm->bios_version);
    strlcpy(sm->bios_date, "11/30/2026", sizeof sm->bios_date);
    sm->chassis_type = 0x0A;
    sm->cpu_cores = 4;
    sm->cpu_threads = 8;
    strlcpy(inv->system.kernel_name, "Helium-838", sizeof inv->system.kernel_name);
    strlcpy(inv->system.build_date, "2026-12-23", sizeof inv->system.build_date);
    strlcpy(inv->system.bootloader, "Limine", sizeof inv->system.bootloader);
    strlcpy(inv->system.bootloader_version, "8.0", sizeof inv->system.bootloader_version);
    inv->nvme_count = 1;
    struct hwinfo_nvme *n = &inv->nvme[0];
    strlcpy(n->name, "nvme0", sizeof n->name);
    strlcpy(n->model, "TEST NVME SSD 512GB", sizeof n->model);
    n->size_bytes = 512110190592ull;
    n->flags = HWINFO_NVME_HEALTH;
    n->available_spare = 100;
    n->spare_threshold = 10;
    n->composite_temp_k = 314;
    inv->display.width = 1920;
    inv->display.height = 1080;
    static const struct { uint8_t slot, fn, cls, sub; uint16_t vendor, device;
                          const char *name, *vendor_name, *driver; } pci[] = {
        { 0x00, 0, 0x06, 0x00, 0x8086, 0x9b54, "Host bridge", "Intel", "" },
        { 0x02, 0, 0x03, 0x00, 0x8086, 0x9bc4, "VGA controller", "Intel", "i915" },
        { 0x14, 0, 0x0C, 0x03, 0x8086, 0x06ed, "USB controller", "Intel", "xhci" },
        { 0x14, 3, 0x02, 0x80, 0x8086, 0x06f0, "Network controller", "Intel", "iwlwifi" },
        { 0x1d, 0, 0x01, 0x08, 0x144d, 0xa808, "NVMe controller", "Samsung", "nvme" },
        { 0x1f, 3, 0x04, 0x03, 0x8086, 0x06c8, "Audio device", "Intel", "hda" },
    };
    for (size_t i = 0; i < sizeof pci / sizeof pci[0]; i++) {
        struct hwinfo_pci_device *d = &inv->pci.devices[inv->pci.count++];
        d->slot = pci[i].slot;
        d->function = pci[i].fn;
        d->class_code = pci[i].cls;
        d->subclass = pci[i].sub;
        d->vendor = pci[i].vendor;
        d->device = pci[i].device;
        d->irq_line = 0xFF;
        strlcpy(d->class_name, pci[i].name, sizeof d->class_name);
        strlcpy(d->vendor_name, pci[i].vendor_name, sizeof d->vendor_name);
        strlcpy(d->driver, pci[i].driver, sizeof d->driver);
    }
}

/* Two sensors that left their range and came back, and one report from
 * the kernel watchdog: for the Events page only (after diagnose, so the
 * other pages stay as the old code's pictures have them). */
void scene_events(void)
{
    struct snapshot *s = &scene_snap;
    static const struct { uint64_t at; uint8_t from, to, unit; int64_t value; const char *name; }
        list[] = {
        { 21000, STATUS_OK, STATUS_WARN, UNIT_CELSIUS, 91000, "Processor: Core 3" },
        { 24000, STATUS_WARN, STATUS_OK, UNIT_CELSIUS, 78000, "Processor: Core 3" },
        { 52000, STATUS_OK, STATUS_BAD, UNIT_PERCENT, 2000, "Battery: Charge" },
    };
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) {
        struct event *e = &s->events[s->event_count++];
        e->uptime_ms = list[i].at;
        e->unix_time = s->unix_time - (int64_t)((s->uptime_ms - list[i].at) / 1000);
        e->from = list[i].from;
        e->to = list[i].to;
        e->unit = list[i].unit;
        e->value = list[i].value;
        strlcpy(e->name, list[i].name, sizeof e->name);
    }
    s->events_total = s->event_count;
    s->wd_valid = true;
    struct wd_event *w = &s->wd_events[s->wd_count++];
    w->uptime_ms = 40000;
    w->kind = HWINFO_WD_STORM;
    w->cpu = 2;
    w->value = 18000;
    strlcpy(w->text, "IRQ 9 (ACPI SCI): 18000 a second for 2 s", sizeof w->text);
}

void scene_build(void)
{
    memset(&scene_snap, 0, sizeof scene_snap);
    memset(&scene_inv, 0, sizeof scene_inv);
    struct snapshot *s = &scene_snap;
    s->seq = 60;
    s->uptime_ms = 65000;
    s->unix_time = 1798070400;          /* 2026-12-24 00:00:00 UTC */
    s->interval_ms = 1000;
    s->sample_cost_us = 3000;
    s->root = false;
    strlcpy(s->cpu_brand, "Kovalen Test CPU @ 2.60GHz", sizeof s->cpu_brand);
    strlcpy(s->cpu_vendor, "GenuineIntel", sizeof s->cpu_vendor);
    s->cpus = 8;
    strlcpy(s->cpu_layout, "4 cores, 8 threads", sizeof s->cpu_layout);
    s->ratio_base = 26;
    s->ratio_min = 8;
    s->ratio_turbo = 50;
    s->tjmax = 100;
    s->tdp_mw = 45000;
    s->pl1_mw = 45000;
    s->pl2_mw = 107000;
    s->microcode = 0xF8;
    s->microcode_valid = true;
    s->ram_total = 16ull * 1024 * 1024 * 1024;
    s->ram_available = 11ull * 1024 * 1024 * 1024;
    s->uptime_system_ms = 65000;
    build_sensors();
    build_services();
    build_drivers();
    build_power();
    build_inventory();
    struct diag_input in = { .snap = s, .irq_storm_line = 0xFF,
                             .system = &scene_inv.system, .system_valid = true,
                             .nvme = scene_inv.nvme, .nvme_count = scene_inv.nvme_count,
                             .ram_total = s->ram_total, .ram_available = s->ram_available };
    diagnose(&in, s);
    scene_active = true;
    app.snap = s;
    app.inv = &scene_inv;
}

/* Two minutes of a sensor's history: its sparkline's wave, stretched,
 * ending at its value; none for a sensor without a reading. */
uint32_t scene_history(const char *key, int64_t *out, uint32_t max)
{
    const struct sensor *sen = NULL;
    for (uint32_t i = 0; i < scene_snap.sensor_count; i++)
        if (strcmp(scene_snap.sensors[i].key, key) == 0)
            sen = &scene_snap.sensors[i];
    if (strcmp(key, "acpi.battery.rate") == 0) {
        static struct sensor rate;          /* the Power page's graph */
        rate.valid = true;
        rate.value = 14200;
        rate.spark_count = SPARK_LENGTH;
        static const int8_t w[8] = { 0, 4, 9, 4, 0, -4, -9, -4 };
        for (uint32_t i = 0; i < SPARK_LENGTH; i++)
            rate.spark[i] = 14200 + 3000 * w[i % 8] / 9;
        sen = &rate;
    }
    if (sen == NULL || !sen->valid || sen->spark_count < 2)
        return 0;
    uint32_t n = 120 < max ? 120 : max;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t k = i * (sen->spark_count - 1) / (n > 1 ? n - 1 : 1);
        out[i] = sen->spark[k];
    }
    return n;
}
