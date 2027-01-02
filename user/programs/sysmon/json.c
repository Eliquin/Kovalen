/*
 * json.c - `sysmon --json`: what the System Monitor sees, for programs
 * and agents (docs/AI.md section 3.1: honest machine-readable state).
 *
 * Two samples a second apart (rates need two), then one JSON object on
 * standard output, written with libkovalen's command writer
 * (user/include/command.h), so it has the same shape as every /bin
 * command's --json: "command", "version", the data, "errors" and "ok".
 *
 *   verdict    "healthy" | "attention" | "problem"; verdict_text the
 *              window's words ("Healthy", ...)
 *   findings   every diagnostic: severity ("ok" | "info" | "attention" |
 *              "problem" | "unchecked"; severity_text the window's
 *              words), area, title, detail
 *   sensors    key (stable), name, group, unit, status ("ok" |
 *              "near_limit" | "out_of_range" | "no_limit"; status_text
 *              the window's words), valid; value, min, max and average
 *              in milli-units (the unit's symbol says which), and the
 *              expected range when there is one
 *   sensors_untracked  sensors shown this sample with no history,
 *              statistics or events (the table was full); 0 normally
 *   sensors_dropped    sensors past the most a sample holds (not in
 *              `sensors` at all); 0 normally
 *
 * The lower-case words are the contract (audit 17, J1): programs and
 * agents compare those, never the *_text display words, which may change
 * with the window's wording.
 *   drivers    the kernel's drivers: name, kind, state, failures
 *   services   initk's services: name, state, restarts, flags
 *
 * Numbers stay numbers (milli-units, never rounded text), keys are the
 * report's stable keys; a part this kernel cannot read is null with the
 * reason, not missing.
 */
#include "sysmon.h"
#include "command.h"

static void range_json(struct command *c, const struct range *r)
{
    if ((r->flags & (RANGE_LOW | RANGE_HIGH)) == 0) {
        json_null(c, "range");
        return;
    }
    json_object(c, "range");
    if (r->flags & RANGE_LOW)
        json_int(c, "low_milli", r->low);
    if (r->flags & RANGE_HIGH)
        json_int(c, "high_milli", r->high);
    json_bool(c, "warn_near_low", (r->flags & RANGE_WARN_LOW) != 0);
    json_bool(c, "warn_near_high", (r->flags & RANGE_WARN_HIGH) != 0);
    json_string(c, "source", r->source);
    json_end_object(c);
}

static void sensors_json(struct command *c, const struct snapshot *snap)
{
    json_array(c, "sensors");
    for (uint32_t i = 0; i < snap->sensor_count; i++) {
        const struct sensor *s = &snap->sensors[i];
        json_object(c, NULL);
        json_string(c, "key", s->key);
        json_string(c, "name", s->name);
        json_string(c, "group", s->group < snap->group_count ? snap->groups[s->group].name : "");
        json_string(c, "unit", unit_symbol((enum unit)s->unit));
        json_string(c, "status", status_key((enum status)s->status));
        json_string(c, "status_text", status_name((enum status)s->status));
        json_bool(c, "valid", s->valid);
        if (s->valid)
            json_int(c, "value_milli", s->value);
        else
            json_null(c, "value_milli");
        if (s->reason[0] != '\0')
            json_string(c, "reason", s->reason);
        if (s->has_stats) {
            json_int(c, "min_milli", s->min);
            json_int(c, "max_milli", s->max);
            json_int(c, "average_milli", s->avg);
        }
        range_json(c, &s->range);
        json_end_object(c);
    }
    json_end_array(c);
}

static void findings_json(struct command *c, const struct snapshot *snap)
{
    json_array(c, "findings");
    for (uint32_t i = 0; i < snap->finding_count; i++) {
        const struct finding *f = &snap->findings[i];
        json_object(c, NULL);
        json_string(c, "severity", severity_key((enum severity)f->severity));
        json_string(c, "severity_text", severity_name((enum severity)f->severity));
        json_string(c, "area", f->area);
        json_string(c, "title", f->title);
        json_string(c, "detail", f->detail);
        json_end_object(c);
    }
    json_end_array(c);
}

static void drivers_json(struct command *c, const struct snapshot *snap)
{
    if (!snap->drivers_valid) {
        json_null(c, "drivers");
        json_string(c, "drivers_reason", "this kernel does not list its drivers");
        return;
    }
    json_array(c, "drivers");
    for (uint32_t i = 0; i < snap->driver_count; i++) {
        const struct hwinfo_driver *d = &snap->drivers[i];
        char devices[240];
        driver_devices_text(d, devices, sizeof devices);
        json_object(c, NULL);
        json_string(c, "name", d->name);
        json_string(c, "kind", driver_kind_name(d->kind));
        json_string(c, "state", driver_state_name(d->state));
        json_string(c, "what", d->what);
        json_string(c, "devices", devices);
        json_uint(c, "failures", d->failures);
        if (d->failures > 0)
            json_string(c, "failure", d->message);
        json_end_object(c);
    }
    json_end_array(c);
}

static void services_json(struct command *c, const struct snapshot *snap)
{
    if (snap->services_error != 0) {
        json_null(c, "services");
        json_string(c, "services_reason", error_name(snap->services_error));
        return;
    }
    json_array(c, "services");
    for (uint32_t i = 0; i < snap->service_count; i++) {
        const struct init_service_brief *sv = &snap->services[i];
        char notes[96];
        init_flags_text(sv->flags, notes, sizeof notes);
        json_object(c, NULL);
        json_string(c, "name", sv->name);
        json_string(c, "state", init_state_text(sv->state));
        json_uint(c, "restarts", sv->restarts);
        json_string(c, "notes", notes);
        json_end_object(c);
    }
    json_end_array(c);
    json_uint(c, "services_total", snap->service_total);
}

void sysmon_json_write(struct command *c, const struct snapshot *snap)
{
    json_uint(c, "uptime_ms", snap->uptime_ms);
    json_int(c, "unix_time", snap->unix_time);
    json_string(c, "verdict", verdict_key((enum verdict)snap->verdict));
    json_string(c, "verdict_text", verdict_name((enum verdict)snap->verdict));
    findings_json(c, snap);
    sensors_json(c, snap);
    json_uint(c, "sensors_untracked", snap->sensors_untracked);
    json_uint(c, "sensors_dropped", snap->sensors_dropped);
    drivers_json(c, snap);
    services_json(c, snap);
}

int sysmon_json_cli(int argc, char **argv)
{
    struct command c = {
        .name = "sysmon", .usage = "sysmon --json",
        .about = "What the System Monitor sees: the verdict, the findings, every sensor,\n"
                 "the drivers and the services, as one JSON object.",
        .options = COMMAND_JSON,
    };
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (argc != 1)
        return command_usage(&c, "sysmon: --json takes no other words");
    sampler_set_interval(1000);
    sampler_run_once();
    sleep_ms(1000);
    sampler_run_once();                 /* rates need two samples */
    const struct snapshot *snap = snapshot_acquire();
    if (snap == NULL)
        command_error(&c, -EIO, "sysmon: no sample could be taken");
    else
        sysmon_json_write(&c, snap);
    if (snap != NULL)
        snapshot_release(snap);
    return command_end(&c);
}
