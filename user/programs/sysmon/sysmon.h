/*
 * sysmon.h - the System Monitor: what its parts share.
 *
 * The System Monitor shows everything the machine says about itself:
 * every sensor (temperatures, clocks, voltage, power, disk health, ...)
 * with its current, lowest, highest and average value, the range it is
 * expected to stay in and a colour for how it is doing; an inventory of
 * the hardware; a list of diagnostics; the system services as initk
 * (process 1) runs them; and a text report to save or copy.
 *
 *   model.c      pure arithmetic: units and formatting, ranges and the
 *                status colours, statistics, ring buffers, turning the
 *                kernel's raw register values into degrees, volts,
 *                megahertz and watts, checking the kernel's answers.
 *                No system calls, no drawing: `sysmon --selftest`
 *                (selftest.c) feeds it made-up values.
 *   sample.c     the SAMPLER THREAD: asks the kernel (SYS_HWINFO and the
 *                ordinary statistics calls) at the refresh rate, and
 *                initk for the services (at most once a second), keeps
 *                the statistics and the 10-minute histories, and
 *                PUBLISHES a finished, immutable snapshot for the window
 *                to draw (three buffers: one being written, the latest,
 *                and the one the window is reading - never the same).
 *                Also the inventory (read once, on demand).
 *   diagnose.c   the diagnostics and the verdict, from a sample.
 *   report.c     the text report (Save, Copy, `sysmon --report PATH`).
 *   sensorlog.c  logging chosen sensors to a CSV file over time (K567).
 *   ui.c         drawing pieces: icons, status dots, sparklines, graphs.
 *   main.c       the window, the navigation rail, the top bar, settings,
 *                and the event loop of the UI THREAD, which only draws.
 *   view_*.c     the pages: Summary, Sensors, Thermal, Power, Devices, Firmware,
 *                Diagnostics, Events, Drivers, Services.
 *
 * VALUES
 * Every value is an int64_t in thousandths of its unit ("milli"): 54.5
 * degrees is 54500, 1.234 V is 1234, 2600 MHz is 2600000. No floating
 * point in the arithmetic, so the self-test's answers are exact.
 *
 * WHAT IS NOT HERE, AND WHY
 * The battery and the AC adapter come from the kernel's power service
 * (HWINFO_POWER), which reads the firmware's _BST, _BIX/_BIF and _PSR
 * through the AML interpreter; the firmware's own temperature sensors
 * (ACPI thermal zones, Intel INT3403) from its thermal reader
 * (HWINFO_THERMAL); the AML interpreter's counts, its device list, its
 * events and the backlight's levels from HWINFO_FIRMWARE. Without the
 * interpreter (acpi=noaml) they show as unavailable. Fan speeds are not
 * read: laptops like the Legion 5 leave the fans to the embedded
 * controller and show no fan in ACPI - never guessed (K105). The
 * chipset's (PCH) temperature has no register that is reliable without
 * ACPI either (K106).
 */
#ifndef SYSMON_H
#define SYSMON_H

#include "system_prefs.h"
#include "kovalen.h"
#include "clipboard.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "wm/wm.h"
#include "settings.h"
#include "kui/kui.h"
#include "lib/time.h"
#include "init_client.h"

/* ------------------------------------------------------------- model.c -- */

#define RING_LENGTH     600         /* history per sensor: 10 min at 1 s     */
#define SPARK_LENGTH    48          /* the newest samples, for a sparkline   */
#define SENSORS_MAX     192
#define SERVICES_MAX    64          /* initk's limit (docs/SERVICES.md 4)    */
#define GROUPS_MAX      24
#define VALUE_INVALID   INT64_MIN   /* "no reading" in a ring                */

enum unit {
    UNIT_NONE,
    UNIT_CELSIUS,
    UNIT_MHZ,
    UNIT_VOLT,
    UNIT_WATT,
    UNIT_PERCENT,
    UNIT_COUNT,
    UNIT_PER_SECOND,
    UNIT_HOURS,
    UNIT_MINUTES,
    UNIT_BYTES,
    UNIT_BYTES_PER_SECOND,
    UNIT_DBM,
    UNIT_FLAG,                      /* 0 no, 1 earlier (logged), 2 now      */
    UNIT_MILLISECONDS,
    UNIT_COUNT_
};
/* The unit's symbol ("°C"), "" for counts. */
const char *unit_symbol(enum unit u);
/* The person's temperature unit (system_prefs.h: SYSTEM_TEMP_CELSIUS or
 * _FAHRENHEIT), for every temperature shown from now on. */
void units_set_temperature(unsigned unit);
unsigned units_temperature(void);
/* Whole degrees Celsius as "45 °C" or "113 °F"; `difference`: a span
 * ("12 degrees of headroom"), which has no 32 added. */
void format_temperature(int64_t celsius, bool difference, char *out, size_t size);
/* "54.5 °C", "1.234 V", "2600 MHz", "12.3 MB/s"; always with its unit. */
void format_value(enum unit u, int64_t milli, char *out, size_t size);

/* The status colours. */
enum status { STATUS_NONE, STATUS_OK, STATUS_WARN, STATUS_BAD };
const char *status_name(enum status s);     /* "OK", "Near limit", ... */
/* The stable, lower-case words of `sysmon --json` (audit 17, J1): a
 * contract for programs and agents, never changed for the look. */
const char *status_key(enum status s);      /* "ok", "near_limit", ... */

/*
 * Where a value is expected to be. low/high are present only with their
 * flag; WARN_LOW/WARN_HIGH make the last `margin` per cent of the range
 * before that bound amber (a temperature near its limit), without them
 * only leaving the range counts (a clock at its maximum is fine). The
 * source says where the numbers come from: the hardware itself (TjMax,
 * PL2, WCTEMP...) or a commented table.
 */
#define RANGE_LOW       (1u << 0)
#define RANGE_HIGH      (1u << 1)
#define RANGE_WARN_LOW  (1u << 2)
#define RANGE_WARN_HIGH (1u << 3)
struct range {
    int64_t  low, high;
    uint32_t flags;
    char     source[80];
};
void range_set(struct range *r, uint32_t flags, int64_t low, int64_t high, const char *source);
/* "up to 100.0 °C", "0.500 - 1.520 V", "at least 10.0 %", "" if none. */
void format_range(const struct range *r, enum unit u, char *out, size_t size);
enum status classify(const struct range *r, enum unit u, bool valid, int64_t value,
                     unsigned margin_percent);

/* Statistics since the start or the last reset. */
struct stats {
    int64_t  min, max;
    double   sum;
    uint64_t count;
};
void    stats_reset(struct stats *s);
void    stats_add(struct stats *s, int64_t value);
int64_t stats_average(const struct stats *s);

/* A sensor's history: the last RING_LENGTH values, VALUE_INVALID for a
 * sample without a reading. */
struct ring {
    int64_t  values[RING_LENGTH];
    uint32_t next, count;
};
void     ring_clear(struct ring *r);
void     ring_push(struct ring *r, int64_t value);
/* Value i, 0 = the oldest kept. */
int64_t  ring_get(const struct ring *r, uint32_t i);
/* The newest `max` values into out (oldest first); returns how many. */
uint32_t ring_tail(const struct ring *r, int64_t *out, uint32_t max);

/* ---- the processor's registers, in units (all pure) ---- */

/* TjMax and the TCC offset (MSR 0x1A2) in degrees; false if unknown. */
bool cpu_tjmax(const struct hwinfo_cpu *c, int *tjmax, int *offset);
/* "6 cores, 12 threads" (hybrid: "16 cores (8 performance, 8
 * efficient), 24 threads"); "" from a kernel that doesn't say (K108). */
void cpu_layout_text(const struct hwinfo_cpu *c, char *out, size_t size);
/* The vector registers programs may use and how the kernel saves them:
 * "SSE, AVX, AVX2 (xsaveopt, 832-byte state, 1024 bytes a thread)". */
void cpu_vector_text(const struct hwinfo_cpu *c, char *out, size_t size);
/* The name of a core's temperature row: "Core 3", "Core 3 (P-core)",
 * "Package 1 core 3" with more than one package. */
void core_name(const struct hwinfo_cpu *c, const struct hwinfo_core *core, char *out,
               size_t size);
/* A thermal status register (0x19C / 0x1B1): the temperature, from TjMax
 * minus its digital readout; false if the reading is not valid. */
bool therm_celsius_milli(uint64_t therm, int tjmax, int64_t *out);
/* IA32_PERF_STATUS: the core voltage (bits 47:32 / 8192 V), in mV. */
int64_t perf_status_millivolts(uint64_t perf_status);
/* ...and the current ratio (bits 15:8) x 100 MHz, in milli-MHz. */
int64_t perf_status_mhz_milli(uint64_t perf_status);
/* Clocks from two readings of one processor: the EFFECTIVE clock (cycles
 * per second, idle time included) and the ACTIVE clock (while not
 * halted: APERF/MPERF x TSC rate); false without progress. */
bool clock_effective_milli(uint64_t aperf0, uint64_t aperf1, uint64_t tsc0, uint64_t tsc1,
                           uint64_t tsc_hz, int64_t *out);
bool clock_active_milli(uint64_t aperf0, uint64_t aperf1, uint64_t mperf0, uint64_t mperf1,
                        uint64_t tsc_hz, int64_t *out);
/* A C-state's share of the processors' time between two readings of its
 * residency (us, all processors added up) `interval_us` apart, `cpus`
 * processors: in milli-per-cent (54.5 % = 54500), at most 100 %; false
 * without an interval or with a counter that went back. */
bool cstate_share_milli(uint64_t residency0_us, uint64_t residency1_us, uint64_t interval_us,
                        uint32_t cpus, int64_t *out);
/* When an HWINFO_POWER answer's idle counts were read, in us of uptime
 * (K508): its own cpu_idle_sampled_us from version 3 on (for anyone but
 * root a kept copy, up to a second old), else `own_ms`, the moment this
 * program asked (an older kernel's counts are live). */
uint64_t power_idle_moment_us(uint32_t version, uint64_t sampled_us, uint64_t own_ms);
/* "Balanced", "Power saver", "Performance" (HWINFO_PROFILE_*). */
const char *cpu_profile_name(uint32_t profile);
/* RAPL: power from two readings of a 32-bit energy counter (wraps). */
bool rapl_milliwatts(uint64_t rapl_unit, uint64_t energy0, uint64_t energy1,
                     uint64_t tsc0, uint64_t tsc1, uint64_t tsc_hz, int64_t *out);
/* MSR_PKG_POWER_LIMIT: PL1/PL2 in mW and whether each is enabled. */
void rapl_limits(uint64_t rapl_unit, uint64_t limit, int64_t *pl1, bool *pl1_on,
                 int64_t *pl2, bool *pl2_on);
/* MSR_PKG_POWER_INFO: the thermal design power in mW. */
int64_t rapl_tdp(uint64_t rapl_unit, uint64_t power_info);
/* Ratios from MSR_PLATFORM_INFO / MSR_TURBO_RATIO_LIMIT. */
unsigned ratio_base(uint64_t platform_info);
unsigned ratio_min(uint64_t platform_info);
unsigned ratio_turbo_1core(uint64_t turbo_ratio_limit);
/* Busy-percent from two tick counts. */
int64_t load_percent_milli(uint64_t total0, uint64_t idle0, uint64_t total1, uint64_t idle1);
/* Thermal status bits: 0 no, 1 logged earlier, 2 active now. */
int flag_state(uint64_t reg, unsigned status_bit);
/* The names of the throttling reasons set in perf_limit_reasons (bits
 * 15:0 now, 31:16 logged): "PL1, thermal", "" if none. */
void perf_limit_names(uint64_t reasons, bool logged, char *out, size_t size);

/* ---- checking the kernel's answers ---- */

/*
 * A SYS_HWINFO answer: `rc` bytes into a structure of `size` bytes whose
 * header is at `h`. True if it can be used; otherwise *why says why
 * ("the kernel answered 8 bytes", "an unknown layout version 7"). Fields
 * past the bytes written are zeroed, every string field must be fixed up
 * by the caller with terminate().
 */
bool answer_ok(long rc, void *answer, size_t size, char *why, size_t why_size);
/* The same for an answer whose layout grew: versions 1 to `newest` are
 * all understood (abi/hwinfo.h, VERSIONS; fields past header.size are
 * zero). answer_ok is this with newest = 1. */
bool answer_ok_version(long rc, void *answer, size_t size, uint32_t newest, char *why,
                       size_t why_size);
/* HWINFO_POWER's answer (`rc` bytes in *pw), checked as every other
 * answer is (audit 17, S3): versions 1-4, the battery count cut to the
 * array, every string ended. false (and *pw zero, the reason in why) if
 * it can't be used. */
#define HWINFO_POWER_NEWEST 4u
bool power_answer_ok(long rc, struct hwinfo_power *pw, char *why, size_t why_size);
/* ---- the firmware: sensors, power, events (all pure) ---- */

/* ACPI's tenths of a kelvin as milli-degrees Celsius: 3132 -> 40000. */
int64_t decikelvin_milli(uint32_t dk);
/* Why a firmware sensor has no reading now ("not read: ..."); "" if it has. */
const char *thermal_reason(const struct hwinfo_thermal_sensor *t);
/* What a Notify value means (0x80 "status changed"), as the kernel's aml.c. */
const char *notify_meaning(uint32_t value);
const char *fw_event_kind_name(uint32_t kind);      /* "Notify", "EC query", ... */
/* One firmware event: "Notify 0x80 (status changed)", "EC query _Q37". */
void fw_event_text(const struct hwinfo_fw_event *e, char *out, size_t size);
/* Minutes the remaining energy lasts at an average draw (mWh, mW);
 * -1 when no honest answer (under 0.1 W, or unknown). */
int64_t minutes_at_rate(uint32_t remaining_mwh, int64_t avg_mw);
/* The average, lowest and highest valid value of a history; false if none. */
bool history_stats(const int64_t *v, uint32_t n, int64_t *avg, int64_t *lo, int64_t *hi);
/* "discharging", "charging", "full", "plugged in, not charging". */
const char *power_state_text(uint32_t state);

/* Make sure a fixed-size string field ends inside itself. */
void terminate(char *field, size_t size);
#define TERMINATE(f) terminate((f), sizeof (f))
/* Repair the counts in a CPU answer that would read past its arrays. */
void cpu_answer_fix(struct hwinfo_cpu *c);

/* How many bits are set. */
unsigned bit_count(uint64_t v);

/* Format helpers. */
void format_bytes(uint64_t bytes, char *out, size_t size);     /* "15.8 GiB" */
void format_duration(uint64_t ms, char *out, size_t size);     /* "2 h 05 min" */
/* "a1:b2:..." or "(root only)" when every byte is 0 and it was masked. */
void format_mac(const uint8_t mac[6], bool masked, char *out, size_t size);

/* ---- the services (initk's answers, abi/init.h) ---- */

/* The colour of a service's state: ready green; starting, stopping and
 * waiting to restart amber; failed red; stopped (and anything unknown)
 * grey. */
enum status service_state_status(uint8_t state);
/* "12 services: 10 ready, 1 failed, 1 stopped" for the list's first
 * `count` of `total`; the states with none are left out, "(8 of 70
 * shown)" added when not all are there. */
void services_summary(const struct init_service_brief *list, uint32_t count, uint32_t total,
                      char *out, size_t size);

/* ----------------------------------------------------- sensors and data -- */

/* One sensor as the window sees it (sample.c fills these). */
struct sensor {
    char     key[32];               /* stable: "cpu.core3.temp"              */
    char     name[48];              /* "Core 3"                              */
    char     reason[80];            /* why not available ("" if it is)       */
    uint8_t  group;                 /* index into snapshot.groups            */
    uint8_t  unit;                  /* enum unit                             */
    uint8_t  status;                /* enum status                           */
    bool     valid;                 /* a current reading                     */
    bool     has_stats;             /* min/max/avg mean something            */
    int64_t  value, min, max, avg;
    struct range range;
    uint16_t spark_count;
    int64_t  spark[SPARK_LENGTH];
};

struct group {
    char    name[48];               /* "Processor"                           */
    char    detail[80];             /* "Intel(R) Core(TM) i7-10750H"         */
};

/* The power kit's lists on the Power page (view_power.c). */
#define WAKE_TOP 10
struct wake_source {
    char     kind[12];              /* "interrupt", "timer", "IPI", "thread"  */
    char     name[48];
    int64_t  per_s_milli;           /* wake-ups a second x 1000              */
};
#define APP_TOP 10
struct app_power {
    int64_t  pid;
    char     name[32];
    int64_t  mw;                    /* ESTIMATE over the last sample, in mW
                                       (UNIT_WATT's milli-units)             */
    uint64_t energy_uj;             /* ESTIMATE since it started             */
    bool     measuring;             /* first listed in this sample: no interval
                                       yet, so `mw` is not a figure (S4)    */
};

/* A diagnostic finding. */
enum severity { SEV_OK, SEV_INFO, SEV_ATTENTION, SEV_PROBLEM, SEV_UNCHECKED };
#define FINDINGS_MAX 48
struct finding {
    uint8_t severity;
    char    area[24];               /* "Processor", "Storage", ...           */
    char    title[96];
    char    detail[240];
};

/* An event: a sensor that left (or came back into) its range. */
#define EVENTS_MAX 128
struct event {
    uint64_t uptime_ms;
    int64_t  unix_time;
    uint8_t  from, to;              /* enum status                           */
    uint8_t  unit;
    int64_t  value;
    char     name[64];              /* "Processor: Core 3"                   */
};

/* An event the kernel watchdog recorded (HWINFO_WATCHDOG). */
#define WD_EVENTS_MAX 32
struct wd_event {
    uint64_t uptime_ms;
    uint64_t value;
    uint32_t kind;                  /* HWINFO_WD_*                           */
    uint32_t cpu;
    char     text[96];
};

/* One interrupt source (HWINFO_INTERRUPTS version 2), with its rate. */
struct irq_source {
    char     name[32];
    uint8_t  kind;                  /* HWINFO_IRQ_*                          */
    uint8_t  vector;
    uint32_t cpu;
    uint64_t count;
    int64_t  rate;                  /* milli per second, -1 unknown          */
};

enum verdict { VERDICT_HEALTHY, VERDICT_ATTENTION, VERDICT_PROBLEM };

/* Everything the window draws, finished and never changed once
 * published. */
struct snapshot {
    uint64_t seq;                   /* 1, 2, ... (0: none yet)              */
    uint64_t uptime_ms;
    int64_t  unix_time;
    uint32_t interval_ms;           /* the refresh rate it was taken at     */
    uint32_t sample_cost_us;        /* how long the sample took             */
    bool     root;                  /* run by root: serials, the kernel log */
    uint32_t group_count;
    struct group groups[GROUPS_MAX];
    uint32_t sensor_count;
    uint32_t sensors_untracked;     /* shown, but no history, statistics or
                                       events: the sampler's table is full
                                       of keys seen in the last 10 minutes */
    uint32_t sensors_dropped;       /* not shown at all: past SENSORS_MAX   */
    struct sensor sensors[SENSORS_MAX];
    uint32_t finding_count;
    struct finding findings[FINDINGS_MAX];
    uint8_t  verdict;
    uint32_t event_count;           /* newest last                          */
    struct event events[EVENTS_MAX];
    uint64_t events_total;
    /* The kernel watchdog: valid false on a kernel without it. */
    bool     wd_valid;
    uint32_t wd_active;             /* HWINFO_WD_ACTIVE bits                 */
    uint64_t wd_total, wd_rounds;
    uint64_t wd_counts[HWINFO_WD_KINDS];
    uint32_t wd_mca_banks;
    uint64_t wd_mca_corrected;      /* all banks                             */
    uint32_t wd_lockup_s, wd_hung_s, wd_storm_per_s;
    uint32_t wd_count;              /* newest last                           */
    struct wd_event wd_events[WD_EVENTS_MAX];
    /* Interrupts by source (0 on a kernel with only version 1). */
    uint32_t irq_source_count, irq_source_total;
    bool     irq_coarse;            /* counts rounded to 16: not root (K473) */
    struct irq_source irq_sources[HWINFO_IRQ_SOURCES_MAX];
    /* Identity, for the Summary. */
    char     cpu_brand[64];
    char     cpu_vendor[16];
    char     hypervisor[16];
    char     cpu_error[96];         /* why the processor could not be read  */
    uint32_t cpus;
    char     cpu_layout[64];        /* cpu_layout_text, "" unknown          */
    uint64_t microcode;
    bool     microcode_valid;
    unsigned ratio_base, ratio_min, ratio_turbo;    /* 0 unknown            */
    int      tjmax;                 /* 0 unknown                            */
    int64_t  pl1_mw, pl2_mw, tdp_mw; /* 0 unknown                           */
    uint64_t ram_total, ram_available;
    uint64_t uptime_system_ms;
    /* The services, as initk answered (read at most once a second; the
     * same answer is in the snapshots between). */
    bool     services_read;         /* asked at least once                  */
    int32_t  services_error;        /* 0, or why not: -ENOENT no initk       */
    uint64_t services_ms;           /* uptime when asked                    */
    uint32_t service_count, service_total;
    struct init_service_brief services[SERVICES_MAX];
    /* The service the window selected (sampler_select_service), in
     * detail: service_asked is the name asked about ("" none); the detail
     * is valid when service_detail_error is 0. */
    char     service_asked[INIT_SERVICE_NAME_SIZE];
    int32_t  service_detail_error;
    struct init_service_status service_detail;
    /* The kernel's drivers (HWINFO_DRIVERS): valid false on a kernel
     * without the list. */
    bool     drivers_valid;
    uint32_t driver_count;
    struct hwinfo_driver drivers[HWINFO_DRIVERS_MAX];
    /* The battery and the charger (HWINFO_POWER): power_valid false when
     * the kernel's power service doesn't run (no AML interpreter). */
    bool     power_valid;
    struct hwinfo_power power;
    /* The processor's power management (HWINFO_POWER version 2: the
     * profile, Speed Shift, the idle states): valid false on an older
     * kernel. */
    bool     cpu_power_valid;
    struct hwinfo_cpu_power cpu_power;
    /* The firmware's temperature sensors (HWINFO_THERMAL): thermal_valid
     * false on a kernel without the op or without the AML interpreter.
     * Their sensors are "acpi.temp.N" (N = the index here). */
    bool     thermal_valid;
    struct hwinfo_thermal thermal;
    /* The firmware view (HWINFO_FIRMWARE): false on a kernel without it. */
    bool     firmware_valid;
    struct hwinfo_firmware firmware;
    /* The power kit (docs/POWER.md; sample.c, build_power_kit): false on
     * a kernel without HWINFO_ENERGY. The meters as answered; what the
     * Power page needs from the other three answers, worked out from two
     * samples (rates per second, energy since the last sample). */
    bool     kit_valid;
    struct hwinfo_energy energy;
    uint64_t kit_ms;                /* the sample time the rates span         */
    bool     devpower_valid;        /* HWINFO_DEVICE_POWER (every 5 s)        */
    uint32_t devpower_count, devpower_flags;
    struct hwinfo_devpower_fn devpower[HWINFO_PCI_MAX];
    bool     wake_valid;            /* HWINFO_WAKEUPS and two samples         */
    uint32_t wake_count;            /* entries in wake[] (the busiest first)  */
    uint64_t wake_total_milli;      /* every source together, per second x 1000 */
    struct wake_source wake[WAKE_TOP];
    bool     apps_valid;            /* HWINFO_APP_ENERGY answered             */
    uint32_t apps_flags;            /* HWINFO_APP_ENERGY_*                    */
    bool     apps_truncated;        /* the kernel listed only the first
                                       HWINFO_APPS_MAX programs (S4)        */
    char     apps_why[64];
    uint32_t app_count;             /* entries in apps[] (the most first)     */
    struct app_power apps[APP_TOP];
    int64_t  apps_kernel_mw;        /* the kernel's threads, ESTIMATE, mW     */
    int64_t  apps_others_mw;        /* other accounts' programs, mW           */
};

/* The fans, in words: a short value ("controlled by the firmware") and
 * why (no fan device in ACPI, or which one there is). */
void fans_text(const struct snapshot *s, char *value, size_t value_size, char *detail,
               size_t detail_size);
/* The kernel's record of the firmware sensor behind "acpi.temp.N"; NULL. */
const struct hwinfo_thermal_sensor *thermal_sensor_of(const struct snapshot *snap,
                                                      const char *key);

/* The Power and Firmware pages' rows (view_power.c, view_firmware.c),
 * apart from their drawing so the self-test can read them. */
struct info_row {
    char     label[32];
    char     value[160];
    enum kui_color_token color;     /* the value's (KUI_C_DISABLED: unavailable) */
};
size_t power_battery_rows(const struct snapshot *snap, struct info_row *rows, size_t max);
size_t power_policy_rows(const struct snapshot *snap, struct info_row *rows, size_t max);
size_t power_backlight_rows(const struct snapshot *snap, struct info_row *rows, size_t max);
/* The power kit's cards (view_power.c; docs/POWER.md). Every value ends
 * in what it is: measured power, measured energy, estimate, activity only,
 * or unavailable with the reason. */
size_t power_where_rows(const struct snapshot *snap, struct info_row *rows, size_t max);
size_t power_cpu_energy_rows(const struct snapshot *snap, struct info_row *rows, size_t max);
size_t power_wakeup_rows(const struct snapshot *snap, struct info_row *rows, size_t max);
size_t power_device_rows(const struct snapshot *snap, struct info_row *rows, size_t max);
size_t power_app_rows(const struct snapshot *snap, struct info_row *rows, size_t max);
/* MSR 0xE2's package C-state limit in words ("PC10, locked by the firmware"). */
void power_cst_limit_text(const struct hwinfo_energy *e, char *out, size_t size);
size_t firmware_summary_rows(const struct snapshot *snap, char rows[][2][120], size_t max);

/* The hardware inventory: read once (and on "Refresh"), slow data. */
#define NVME_MAX 8
struct inventory {
    uint64_t generation;            /* 1, 2, ... (0: not read yet)          */
    uint64_t read_ms;
    bool     root;
    char     smbios_error[96], acpi_error[96], pci_error[96], usb_error[96];
    char     system_error[96], disks_error[96], net_error[96], audio_error[96];
    char     display_error[96], wifi_error[96], cpu_error[96];
    struct hwinfo_smbios smbios;
    struct hwinfo_acpi   acpi;
    struct hwinfo_pci    pci;
    struct hwinfo_usb    usb;
    struct hwinfo_system system;
    struct hwinfo_cpu    cpu;
    char     boot_stages_error[96];
    struct hwinfo_boot_stages boot_stages;  /* HWINFO_BOOT_STAGES (zero: none) */
    uint32_t nvme_count;
    struct hwinfo_nvme   nvme[NVME_MAX];
    uint32_t disk_count;
    struct disk_io       disks[DISK_MAX];
    uint32_t net_count;
    struct net_adapter_info net[NET_ADAPTERS_MAX];
    struct audio_info    audio;
    bool                 audio_present;
    struct display_info  display;
    struct net_wifi_status wifi;
    bool                 power_valid;       /* the kernel's power service runs */
    struct hwinfo_power  power;
};

/* A battery the firmware's ACPI methods report (the power service). */
static inline bool inventory_acpi_battery(const struct inventory *inv)
{
    if (!inv->power_valid)
        return false;
    for (uint32_t i = 0; i < inv->power.battery_count && i < HWINFO_BATTERIES_MAX; i++)
        if (inv->power.batteries[i].flags & HWINFO_BAT_PRESENT)
            return true;
    return false;
}

/* SMBIOS's battery (type 22) is shown only when ACPI has none and it
 * looks real: firmwares fill it with a dummy (the Legion 5 15IMH6:
 * "-Virtual Battery 0-", zinc air, design 0 mWh). */
static inline bool inventory_smbios_battery(const struct inventory *inv)
{
    return (inv->smbios.flags & HWINFO_SMBIOS_BATTERY) && inv->smbios.battery_design_mwh > 0 &&
           !inventory_acpi_battery(inv);
}

/* ------------------------------------------------------------ sample.c -- */

/* Refresh rates the window offers. */
#define RATE_COUNT 5
extern const uint32_t rate_ms[RATE_COUNT];          /* 250 ... 5000 */
extern const char *const rate_names[RATE_COUNT];    /* "250 ms" ... */

/* Start the sampler thread (0 or a negative error) and stop it. */
int  sampler_start(uint32_t interval_ms, unsigned margin_percent);
void sampler_stop(void);
/* Settings, applied on the next sample (at once: the sampler is woken). */
void sampler_set_interval(uint32_t interval_ms);
void sampler_set_margin(unsigned margin_percent);
void sampler_reset_stats(void);         /* min/max/avg and the event log */
void sampler_refresh_inventory(void);   /* read the inventory again */
/* The service whose details the snapshots carry ("" none); asked for at
 * once (the sampler is woken). */
void sampler_select_service(const char *name);

/* The newest snapshot (NULL before the first); keep it until released.
 * Only one may be held at a time (the UI thread's). */
const struct snapshot *snapshot_acquire(void);
void snapshot_release(const struct snapshot *s);
uint64_t snapshot_latest_seq(void);     /* cheap: has anything changed? */

/* The inventory, the same way (NULL until first read). */
const struct inventory *inventory_acquire(void);
void inventory_release(const struct inventory *inv);
uint64_t inventory_latest_generation(void);

/* A sensor's full history (copied under the sampler's lock): up to
 * RING_LENGTH values, oldest first; returns how many. */
uint32_t sensor_history(const char *key, int64_t *out, uint32_t max);

/* For `--report` and the self-test: take samples on this thread. */
void sampler_run_once(void);            /* one sample, published */
void sampler_read_inventory_now(void);  /* the inventory, published */

/* The kernel log (root only), its last read; "" otherwise. */
size_t sampler_log_copy(char *out, size_t size);

/* The self-test's view of the triple buffer (selftest.c). */
struct snapshot *snapshot_begin_write(void);
void snapshot_publish(struct snapshot *s);
/* The sampler's table of sensors (S5): track `key` as a sample at
 * `now_ms` would; false when it has no slot for it. */
bool sampler_track_for_test(const char *key, uint64_t now_ms);
/* The same for the inventory's buffers. */
struct inventory *inventory_begin_write(void);
void inventory_publish(struct inventory *inv);

/* --------------------------------------------------------- sensorlog.c -- */

/* Logging chosen sensors to a CSV file over time (sensorlog.c, K567). */
#define LOG_SENSORS_MAX 16                  /* sensors in one log              */
#define LOG_KEY_MAX     32                  /* = sizeof sensor.key             */
#define LOG_MAX_BYTES   (2u * 1024 * 1024)  /* the file's limit: then it stops */
#define CSV_LINE_MAX    (LOG_SENSORS_MAX * 168 + 64)
#define LOG_SAVE_MS     15000               /* saved this often while logging  */
struct sensor_log {
    bool     active;                /* rows are being added                 */
    bool     full;                  /* stopped at LOG_MAX_BYTES             */
    char     path[256];
    uint32_t count;
    char     keys[LOG_SENSORS_MAX][LOG_KEY_MAX];
    char    *text;                  /* the whole file (LOG_MAX_BYTES)       */
    size_t   length;
    uint64_t rows, last_seq;
};
/* A sensor key as it may be kept (printable, no space or comma). */
bool sensorlog_key_ok(const char *key);
/* Start a log of `keys` (1 to LOG_SENSORS_MAX) into `path`: its first
 * row names the columns from `snap`. 0, -EINVAL or -ENOMEM. */
int  sensorlog_start(struct sensor_log *log, const char (*keys)[LOG_KEY_MAX], uint32_t count,
                     const struct snapshot *snap, const char *path);
/* A row for `snap`: 0, 1 (this sample is in already), -ENOSPC (the next
 * row would pass LOG_MAX_BYTES: the log stops, full), -EINVAL. */
int  sensorlog_add(struct sensor_log *log, const struct snapshot *snap);
void sensorlog_free(struct sensor_log *log);
/* Save `text` to `path` safely (file_save_atomic), making its folder. */
int  sensorlog_save(const char *path, const char *text, size_t length);
/* ~/Documents/sysmon-log-YYYYMMDD-HHMMSS.csv */
int  sensorlog_default_path(char *out, size_t size, int64_t unix_time);

/* ---------------------------------------------------------- diagnose.c -- */

/*
 * Inputs the diagnostics look at beyond the sensors (sample.c fills it).
 */
struct diag_input {
    const struct snapshot *snap;            /* sensors, events             */
    const struct hwinfo_cpu *cpu;           /* raw: the throttling bits    */
    bool     cpu_valid;
    const struct hwinfo_system *system;
    bool     system_valid;
    const struct hwinfo_nvme *nvme;
    uint32_t nvme_count;
    const struct disk_io *disks;
    uint32_t disk_count;
    const struct net_adapter_info *net;
    uint32_t net_count;
    const char *log;                        /* kernel log text, NULL: not root */
    uint32_t log_warnings, log_failures;    /* SYS_SYSTEM_INFO counts      */
    uint64_t ram_total, ram_available;
    uint64_t failed_allocations;
    /* Program trends (sample.c): the busiest program over the last
     * minute and the fastest-growing one over ten. */
    char     hog_name[64];
    int64_t  hog_pid;
    int64_t  hog_permille;                  /* of one processor            */
    uint64_t hog_seconds;                   /* how long above 90 %         */
    char     grow_name[64];
    int64_t  grow_pid;
    uint64_t grow_from, grow_to;            /* bytes, over grow_minutes    */
    uint64_t grow_minutes;
    uint64_t irq_storm_line;                /* 0xFF none                   */
    uint64_t irq_storm_rate;
    char     irq_storm_name[32];            /* a message source, "" none   */
};
/* Fill snap->findings and snap->verdict. */
void diagnose(const struct diag_input *in, struct snapshot *snap);
/* How this boot was checked (HWINFO_SYSTEM version 2): a severity, a
 * short value for the Summary ("Verified (Secure Boot on, 92 files)") and
 * a sentence for Diagnostics. An older kernel (version 1) gives
 * SEV_UNCHECKED and "not reported by this kernel". */
/* The boot options in words: "normal" for none, else the menu entry it
 * looks like ("safe mode", "writing to USB disks", ...) and the options
 * themselves. */
void boot_options_text(const struct hwinfo_system *sy, char *out, size_t size);
/* The boot's steps (HWINFO_SYSTEM version 4). boot_time_text: until the
 * login screen ("login screen after 2.1 s (kernel 1.2 s)"); desktop_time_text:
 * from the password to the desktop ("on screen 0.4 s after the password").
 * boot_steps_report: every step, one per line. */
void boot_time_text(const struct hwinfo_system *sy, char *out, size_t size);
void desktop_time_text(const struct hwinfo_system *sy, char *out, size_t size);
void boot_steps_report(const struct hwinfo_system *sy, char *out, size_t size);
/* The kernel's boot stages and their workers (HWINFO_BOOT_STAGES), one per
 * line: "storage  212 -> 253 ms  (deadline 30000)  in time", a worker
 * under its stage. `error`: why the kernel gave none ("" if it did).
 * boot_stages_fix: counts and strings made safe to read (any answer). */
void boot_stages_report(const struct hwinfo_boot_stages *b, const char *error, char *out,
                        size_t size);
void boot_stages_fix(struct hwinfo_boot_stages *b);
const char *boot_outcome_text(uint32_t outcome);
enum severity boot_security(const struct hwinfo_system *sy, char *value, size_t value_size,
                            char *detail, size_t detail_size);
/* The boot policy (src/boot/boot_policy.h): development or release, and
 * whether this boot met it. */
enum severity boot_policy_state(const struct hwinfo_system *sy, char *value, size_t value_size,
                                char *detail, size_t detail_size);
const char *verdict_name(enum verdict v);
const char *severity_name(enum severity s);
/* The same as stable lower-case words for `sysmon --json` (J1). */
const char *verdict_key(enum verdict v);    /* healthy, attention, problem */
const char *severity_key(enum severity s);  /* ok, info, attention, problem,
                                               unchecked */
/* Counts in a kernel log text: lines with [ WARN ], [FAILED]/[ERROR],
 * the kernel's crash marker ("*** KERNEL CRASH ***", "KERNEL PANIC"),
 * programs that crashed, Wi-Fi firmware restarts. */
struct log_counts {
    uint32_t warnings, errors, panics, crashes, program_crashes, wifi_restarts;
    char     last_error[120];
};
void log_scan(const char *log, struct log_counts *out);

/* ------------------------------------------------------------ report.c -- */

/* The report's parts, in this order; `sysmon --print NAME,...` prints
 * them on the console (the shell's `hw` and `boot`). */
enum {
    REPORT_HEADER     = 1u << 0,
    REPORT_VERDICT    = 1u << 1,    /* the order of report.c's parts from here */
    REPORT_SENSORS    = 1u << 2,
    REPORT_EVENTS     = 1u << 3,
    REPORT_WATCHDOG   = 1u << 4,
    REPORT_INTERRUPTS = 1u << 5,
    REPORT_DRIVERS    = 1u << 6,
    REPORT_SERVICES   = 1u << 7,
    REPORT_BOARD      = 1u << 8,    /* computer, firmware, processor, memory */
    REPORT_BOOT       = 1u << 9,    /* boot check, policy, options, steps    */
    REPORT_DEVICES    = 1u << 10,   /* PCI, USB, NVMe, ... and ACPI tables   */
    REPORT_DISKS      = 1u << 11,   /* each NVMe disk's health (SMART)       */
    REPORT_THERMAL    = 1u << 12,   /* every temperature, the fans           */
    REPORT_POWER      = 1u << 13,   /* battery, power drawn, charger, lid,
                                       backlight                             */
    REPORT_FIRMWARE   = 1u << 14,   /* AML, the ACPI devices, recent events  */
    REPORT_ALL        = (1u << 15) - 1,
};
/* Those parts as text; returns its length (cut to size - 1). */
size_t report_build_parts(const struct snapshot *snap, const struct inventory *inv,
                          const char *program_version, unsigned parts, char *out, size_t size);
/* REPORT_DEVICES lists only this category ("USB"); NULL: all, with the
 * ACPI tables. */
void report_only_devices(const char *category);
/* The whole report as text; returns its length (cut to size - 1). */
size_t report_build(const struct snapshot *snap, const struct inventory *inv,
                    const char *program_version, char *out, size_t size);
/* Write it to `path` (creating ~/Documents when it is the default
 * place). 0 or a negative error. */
int report_save(const char *path, const char *text, size_t length);
/* A name no file has yet: `path` itself, or with -2, -3, ... before its
 * extension (two saves in one second keep both reports). 0, -EEXIST (99
 * taken) or -ENAMETOOLONG. */
int report_unique_path(char *path, size_t size);
/* The default name: ~/Documents/sysmon-YYYYMMDD-HHMMSS.txt. */
int report_default_path(char *out, size_t size, int64_t unix_time);
/* Names for PCI classes, NVMe warnings, ... shared with the views. */
const char *chassis_name(uint8_t type);
const char *memory_type_name(uint8_t type);
const char *usb_speed_name(uint8_t speed);
const char *iommu_state_name(uint8_t code);
void nvme_warning_names(uint8_t bits, char *out, size_t size);
const char *wd_kind_name(uint32_t kind);        /* "Hung thread", ...      */
const char *irq_kind_name(uint8_t kind);        /* "MSI-X", ...            */

/* ---- the drivers (HWINFO_DRIVERS) ---- */

const char *driver_state_name(uint8_t state);   /* "Running", "Not used", ...  */
const char *driver_kind_name(uint8_t kind);     /* "Storage", "Input", ...     */
/* What a driver runs, for a list: "00:17.0, 00:1f.2 and 1 more", the
 * failure, or "no device for it". */
void driver_devices_text(const struct hwinfo_driver *d, char *out, size_t size);
/* "14 drivers: 9 running, 1 failed, 4 not used". */
void drivers_summary(const struct hwinfo_driver *list, uint32_t count, char *out, size_t size);

/* ------------------------------------------------------------ selftest.c */

int selftest_run(void);
/* The reference pictures from scene.c's made-up machine (main.c);
 * returns the number that differ. */
void scene_build(void);
void scene_events(void);            /* the Events page's events, added */
/* While the pictures are drawn, the sensors' histories are the scene's
 * (two minutes from a formula), not the sampler's. */
extern bool scene_active;
uint32_t scene_history(const char *key, int64_t *out, uint32_t max);
int  sysmon_pictures(void);

/* ---------------------------------------------------------------- ui ---- */

/*
 * THE WINDOW is a kui app (view.c and the view_*.c pages): the view is a
 * function of `app` and the held snapshot, described again for every
 * message; kui keeps the scroll positions, the keyboard's place and the
 * focus. The sampler thread does the system calls and publishes
 * snapshots; a timer on the UI thread (MSG_TICK) looks for a newer one
 * at the refresh rate and only then is the view described again.
 */
enum page { PAGE_SUMMARY, PAGE_SENSORS, PAGE_THERMAL, PAGE_POWER, PAGE_DEVICES,
            PAGE_FIRMWARE, PAGE_DIAGNOSTICS, PAGE_EVENTS, PAGE_DRIVERS, PAGE_SERVICES,
            PAGE_COUNT };
extern const char *const page_names[PAGE_COUNT];
extern const char *const page_keys[PAGE_COUNT];   /* "summary", ... (settings) */

enum msg {
    MSG_NONE,
    MSG_CLOSE, MSG_QUIT, MSG_KEYS, MSG_CHOICES,
    MSG_TICK,                       /* look for a new snapshot              */
    MSG_MESSAGE_END, MSG_MESSAGE_CLOSE,
    MSG_NAV_MENU,                   /* the hamburger: names on the rail     */
    MSG_RESET, MSG_COPY, MSG_SAVE, MSG_INVENTORY, MSG_COPY_SELECTED, MSG_FIND,
    MSG_PAGE_NEXT, MSG_PAGE_PREVIOUS,
    MSG_SENSOR_ROWS,                /* the sensor tree (a list)             */
    MSG_MARGIN,                     /* .value: the new amber margin         */
    MSG_SENSOR_FILTER,              /* the sensors' search field            */
    MSG_DEVICE_SEARCH, MSG_DEVICE_ROWS,
    MSG_SERVICE_ROWS,
    MSG_FOCUS_LATER,                /* give a field the keyboard, next frame */
    MSG_LOG,                        /* start or stop the sensor log         */
    MSG_LOG_SENSOR,                 /* "Log this sensor": .value on or off  */
    MSG_LOG_SAVE,                   /* the log's save timer                  */
    MSG_LOG_SAVED,                  /* its save task returned                */
    MSG_PAGE_0 = 64,                /* + page                               */
    MSG_RATE_0 = 80,                /* + index into rate_ms (a segment)     */
    MSG_GROUP_0 = 96,               /* + group: its chevron, value: open    */
};

/* What the UI thread keeps (main.c). */
#define SENSOR_FILTER_MAX 48
#define DEVICE_SEARCH_MAX 48
struct app {
    kui_app *kui;
    bool     scene;                 /* the reference pictures: no sampler    */
    enum page page;
    unsigned rate;                  /* index into rate_ms                    */
    unsigned margin;                /* amber within this many per cent       */
    const struct snapshot *snap;    /* the one being shown (held)            */
    const struct inventory *inv;    /* held                                  */
    uint64_t shown_seq, shown_inv;
    int      tick_timer, message_timer;
    char     message[200];
    bool     message_error;
    bool     nav_expanded;          /* the rail shows the pages' names       */
    int32_t  width, height;         /* the window, points (the last frame)   */
    /* Sensors page. */
    char     sensor_selected[32];   /* key of the selected sensor, "" none   */
    int      group_selected;        /* a group's header selected, -1 none    */
    uint32_t collapsed;             /* bit = group index folded              */
    char     sensor_filter[SENSOR_FILTER_MAX];
    /* Devices page. */
    char     search[DEVICE_SEARCH_MAX];
    int      device_selected;       /* row in the filtered list, -1          */
    /* Services page. */
    char     service_selected[INIT_SERVICE_NAME_SIZE];  /* "" none            */
    /* The sensor log (K567): the sensors chosen for it (kept in the
     * settings as log.sensors), and the log while it runs. */
    uint32_t log_count;
    char     log_keys[LOG_SENSORS_MAX][LOG_KEY_MAX];
    struct sensor_log log;
    int      log_timer, log_task;   /* the save timer; a save running (id) */
    char    *log_saving;            /* the bytes that save writes (its own) */
};
extern struct app app;
void app_message(bool error, const char *format, ...) PRINTF_FORMAT(2, 3);
/* The sensor log (main.c): is `key` chosen for it; choose it or not;
 * start or stop logging. */
bool app_log_chosen(const char *key);
void app_log_choose(const char *key, bool on);
void app_log_toggle(void);
void app_set_page(enum page p);
/* The report of what is shown now (the Copy and Save buttons, --report). */
size_t app_report(char *out, size_t size);

/* view.c: the window, its frame and the shared pieces of the pages. */
void sysmon_view(kui_ui *ui, const void *state, void *user);
int  view_setup(kui_ui *ui);        /* templates, classes (kui_app_def.setup) */
kui_id view_root_id(void);
kui_id view_id(const char *const *path, size_t count);
enum kui_color_token status_token(enum status s);
enum kui_color_token severity_token(enum severity s);
enum kui_color_token verdict_token(enum verdict v);
/* A status dot (9 points) in a row. */
void view_dot(kui_ui *ui, uint64_t key, enum kui_color_token color);
/* A theme colour with another alpha (a tint behind a pill), and a pill:
 * a caption on a rounded tint (width 0: as wide as its text). */
uint32_t view_tint(kui_ui *ui, enum kui_color_token token, uint32_t alpha);
void view_pill(kui_ui *ui, uint64_t key, const char *text, uint32_t argb, int32_t width);
/* A card (kui_card's colours, edge and corners) with padding of its own
 * (kui_card's is fixed at 12 points): give it .pad. */
#define view_card(ui, ...)                                                     \
    kui_column(ui, .background = KUI_TOKEN(KUI_C_CARD),                        \
               .border = KUI_TOKEN(KUI_C_CARD_BORDER), .radius = 8, __VA_ARGS__)
/* "Measuring..." or a reason, centred on the page. */
void view_note(kui_ui *ui, const char *text);
/* A section's title on a page ("Processor", "Right now"). */
void view_heading(kui_ui *ui, uint64_t key, const char *text);
/* A card with a title (and an optional line under it) holding
 * "label  value" rows; label_w points for the labels. */
void view_kv_card(kui_ui *ui, uint64_t key, const char *title, const char *subtitle,
                  const struct info_row *rows, size_t n, int32_t width);
/* One "label  value" row (the value wraps). */
void view_kv(kui_ui *ui, uint64_t key, int32_t label_w, const char *label, const char *value,
             enum kui_color_token color);
/* The page's box in points (from the last frame's size). */
int32_t view_page_width(void);
int32_t view_page_height(void);
/* The text width of a font token at the window's scale, in points. */
int32_t view_text_width(kui_ui *ui, enum kui_font_token f, const char *text);

/* Painters (ui.c). Each keeps what it draws in its struct, so the struct
 * must stay alive (static) until the next view: kui draws later. */
struct spark_paint {
    struct kui_painter painter;
    const int64_t *values;          /* the held snapshot's                    */
    uint32_t count;
    enum kui_color_token color;
};
void spark_painter(struct spark_paint *p, const int64_t *values, uint32_t count,
                   enum kui_color_token color, uint64_t version);
struct history_paint {
    struct kui_painter painter;
    char     key[32];               /* the sensor's (sensor_history)         */
    struct range range;
    enum unit unit;
    enum kui_color_token color;
    /* Above 0: the scale runs from 0 to this (milli-units) or the highest
     * sample, whichever is more, with no margin - a quantity with a known
     * floor of 0, drawn in honest proportion (K380). 0: fitted to the data. */
    int64_t  zero_top;
};
#define BATTERY_GRAPH_MIN_TOP 10000    /* mW: the battery graph's lowest top */
int64_t battery_graph_top(int64_t *peak, const int64_t *history, uint32_t count);
void history_painter(struct history_paint *p, const char *key, const struct range *range,
                     enum unit u, enum kui_color_token color, uint64_t version);
/* The Summary's verdict mark and Diagnostics' finding marks. */
struct mark_paint {
    struct kui_painter painter;
    int      kind;                  /* enum verdict, or 10 + enum severity   */
};
void verdict_painter(struct mark_paint *p, enum verdict v);
void severity_painter(struct mark_paint *p, enum severity s);
/* The pages' icons (white shapes the rail tints), drawn at `scale`. */
void icons_draw(uint32_t scale);
const struct gfx_surface *page_icon(enum page p);
const struct gfx_surface *menu_icon(void);

/* The pages (view_*.c): each describes itself into the page's box; the
 * ones with input take their messages (true: it was theirs). */
void summary_view(kui_ui *ui);
void sensors_view(kui_ui *ui);
bool sensors_update(const struct kui_msg *m);
void sensors_copy(void);            /* Ctrl+C: the selected sensor         */
bool sensors_key(int32_t key, uint32_t mods);
void thermal_view(kui_ui *ui);
void power_view(kui_ui *ui);
void devices_view(kui_ui *ui);
bool devices_update(const struct kui_msg *m);
void devices_copy(void);
kui_id devices_search_id(void);
void devices_forget(void);          /* the cached rows (a new scene)       */
kui_id sensors_filter_id(void);
void firmware_view(kui_ui *ui);
void diagnostics_view(kui_ui *ui);
void diagnostics_copy(void);
void events_view(kui_ui *ui);
void drivers_view(kui_ui *ui);
void services_view(kui_ui *ui);
bool services_update(const struct kui_msg *m);
void services_copy(void);
/* Case-insensitive "needle in haystack" (ASCII; other bytes as they are). */
bool text_contains(const char *hay, const char *needle);
/* Put text on the clipboard and say so (or why not). */
void app_copy_text(const char *what, const char *text, size_t length);
/* `sysmon --json`: what the System Monitor sees, for programs and agents
 * (json.c), in the /bin commands' JSON shape (command.h). */
struct command;
int  sysmon_json_cli(int argc, char **argv);
void sysmon_json_write(struct command *c, const struct snapshot *snap);
/* main.c: the app's definition, and the app headless on scene.c's
 * machine as a person would leave `page` (the selftest's window checks). */
struct kui_app_def sysmon_app_def(int32_t width, int32_t height);
int  scene_open(enum page page, kui_app **out);
void scene_close(kui_app *a);

/* The device list (view_devices.c builds it from the inventory; also
 * the report's inventory section). */
struct device_row {
    char category[16];              /* "PCI", "USB", "Storage", ...         */
    char name[72];
    char detail[96];
    char extra[512];                /* "Label: value" lines for the details  */
};
/* All rows for the inventory (rows up to max); returns how many there are. */
size_t devices_build(const struct inventory *inv, struct device_row *rows, size_t max);

#endif
