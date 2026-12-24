/*
 * hda_report.c - the microphone report: what an HD Audio codec offers for
 * recording, in words, and what the firmware's NHLT table says about
 * microphones that bypass the codec (`audio report`, docs/AUDIO.md
 * "The microphone report"). Pure functions: no hardware, no locks; the
 * codec structures were read at boot (hda_codec_probe) and the NHLT
 * table is handed in as bytes. Tested with made-up codecs and tables
 * (hda_test.c).
 *
 * WHY IT EXISTS
 * A laptop's built-in microphone is wired one of two ways. Either to the
 * HD Audio codec (a Realtek ALC's pin with an "internal mic" or a codec
 * DMIC configuration), which this driver can record from; or as a
 * digital microphone array straight to the chipset's audio DSP (Intel
 * SST/SOF, the "PDM" link in the NHLT table), which needs the DSP's
 * firmware - not driven by Kovalen. The headset jack's microphone is
 * always on the codec. The report shows which, so the owner can tell
 * from the Legion what is reachable.
 */
#include "drivers/audio/hda.h"
#include "lib/kprintf.h"
#include "lib/string.h"

/* Append to out (always ended, never past size). */
static void put(char *out, size_t size, const char *format, ...) KPRINTF_FORMAT(3, 4);
static void put(char *out, size_t size, const char *format, ...)
{
    size_t len = strnlen(out, size);
    if (len + 1 >= size)
        return;
    va_list args;
    va_start(args, format);
    kvsnprintf(out + len, size - len, format, args);
    va_end(args);
}

static const char *device_words(unsigned device)
{
    static const char *const names[16] = {
        "Line out", "Speaker", "Headphones", "CD", "S/PDIF out", "Digital out",
        "Modem (line side)", "Modem (handset side)", "Line in", "Aux", "Mic in",
        "Telephony", "S/PDIF in", "Digital in", "Reserved", "Other",
    };
    return names[device & 0xF];
}

static const char *port_words(unsigned port)
{
    switch (port) {
    case HDA_PORT_JACK:  return "jack";
    case HDA_PORT_NONE:  return "not connected";
    case HDA_PORT_FIXED: return "built in";
    default:             return "built in + jack";
    }
}

/* Bits 29:24: gross location (5:4) and geometric location (3:0). */
static void location_words(unsigned location, char *out, size_t size)
{
    static const char *const where[16] = {
        "", "rear", "front", "left", "right", "top", "bottom", "special",
        "special", "special", "", "", "", "", "", "",
    };
    unsigned gross = location >> 4, geo = location & 0xF;
    const char *g = gross == 0 ? "outside" : gross == 1 ? "inside" : gross == 2 ? "separate box"
                  : "other";
    if (gross == 1 && geo == 7)
        ksnprintf(out, size, "inside the lid");     /* the usual laptop mic place */
    else if (where[geo][0] != '\0')
        ksnprintf(out, size, "%s, %s", g, where[geo]);
    else
        ksnprintf(out, size, "%s", g);
}

static const char *connection_words(unsigned type)
{
    static const char *const names[16] = {
        "unknown", "1/8\" jack", "1/4\" jack", "ATAPI", "RCA", "optical",
        "digital (other)", "analog (other)", "multichannel DIN", "XLR", "RJ-11",
        "combination", "?", "?", "?", "other",
    };
    return names[type & 0xF];
}

static void vref_words(uint32_t pin_caps, char *out, size_t size)
{
    unsigned v = HDA_PINCAP_VREF(pin_caps);
    out[0] = '\0';
    if (v == 0) {
        ksnprintf(out, size, "no mic bias");
        return;
    }
    ksnprintf(out, size, "mic bias");
    if (v & HDA_VREF_50)
        put(out, size, " 50%%");
    if (v & HDA_VREF_80)
        put(out, size, " 80%%");
    if (v & HDA_VREF_100)
        put(out, size, " 100%%");
    if (v & HDA_VREF_GROUND)
        put(out, size, " ground");
}

/* "3 steps of 10 dB (0 dB at 0)", or "mute only", "fixed". */
static void amp_words(uint32_t caps, char *out, size_t size)
{
    unsigned steps = HDA_AMP_STEPS(caps);
    unsigned quarter = (HDA_AMP_STEP_SIZE(caps) + 1);
    if (steps == 0) {
        ksnprintf(out, size, (caps & HDA_AMP_MUTE) ? "mute only" : "fixed");
        return;
    }
    ksnprintf(out, size, "%u steps of %u.%02u dB, 0 dB at %u%s", steps, quarter / 4,
              quarter % 4 * 25, HDA_AMP_OFFSET(caps), (caps & HDA_AMP_MUTE) ? ", mute" : "");
}

static void connections(const struct hda_widget *w, char *out, size_t size)
{
    out[0] = '\0';
    for (unsigned i = 0; i < w->connection_count; i++)
        put(out, size, i == 0 ? "%02x" : " %02x", w->connections[i]);
    if (w->connection_count == 0)
        ksnprintf(out, size, "none");
}

static const char *type_words(unsigned type)
{
    switch (type) {
    case HDA_WIDGET_OUTPUT:   return "DAC";
    case HDA_WIDGET_INPUT:    return "ADC";
    case HDA_WIDGET_MIXER:    return "mixer";
    case HDA_WIDGET_SELECTOR: return "selector";
    case HDA_WIDGET_PIN:      return "pin";
    default:                  return "widget";
    }
}

void hda_report_codec(const struct hda_codec *codec, char *out, size_t size)
{
    char a[64], b[64], c[64];
    put(out, size, "  Codec %u: %s (vendor id %08x)\n", codec->address, codec->name,
        codec->vendor_id);
    unsigned pins = 0;
    for (unsigned nid = codec->first_nid; nid <= codec->last_nid && nid < HDA_MAX_NODES; nid++) {
        const struct hda_widget *w = &codec->widgets[nid];
        if (w->type != HDA_WIDGET_PIN || !(w->pin_caps & HDA_PINCAP_IN))
            continue;
        if (w->pin_caps & (HDA_PINCAP_HDMI | HDA_PINCAP_DP))
            continue;                       /* HDMI's "input" is its audio return */
        pins++;
        unsigned config = w->config;
        location_words(HDA_CONFIG_LOCATION(config), a, sizeof a);
        put(out, size, "    pin %02x: %s, %s, %s, %s (config %08x)\n", nid,
            device_words(HDA_CONFIG_DEVICE(config)), port_words(HDA_CONFIG_PORT(config)), a,
            connection_words(HDA_CONFIG_CONN_TYPE(config)), config);
        vref_words(w->pin_caps, b, sizeof b);
        if ((w->caps & HDA_WCAP_IN_AMP))
            amp_words(w->in_amp_caps, c, sizeof c);
        else
            ksnprintf(c, sizeof c, "none");
        put(out, size, "            %s%s%s, %s, boost amp: %s\n",
            (w->caps & HDA_WCAP_DIGITAL) ? "digital, " : "",
            (w->pin_caps & HDA_PINCAP_PRESENCE) ? "can sense a plug" : "can't sense a plug",
            (config & HDA_CONFIG_NO_DETECT) ? " (firmware: don't)" : "", b, c);
    }
    if (pins == 0)
        put(out, size, "    no pin that can take input\n");
    unsigned adcs = 0;
    for (unsigned nid = codec->first_nid; nid <= codec->last_nid && nid < HDA_MAX_NODES; nid++) {
        const struct hda_widget *w = &codec->widgets[nid];
        if (w->type != HDA_WIDGET_INPUT)
            continue;
        adcs++;
        connections(w, a, sizeof a);
        if (w->caps & HDA_WCAP_IN_AMP)
            amp_words(w->in_amp_caps, b, sizeof b);
        else
            ksnprintf(b, sizeof b, "none");
        put(out, size, "    ADC %02x: %s%s, from %s, amp: %s\n", nid,
            (w->caps & HDA_WCAP_STEREO) ? "stereo" : "mono",
            (w->caps & HDA_WCAP_DIGITAL) ? ", digital (S/PDIF in)" : "", a, b);
        /* What feeds it, one level down: the capture selectors. */
        for (unsigned i = 0; i < w->connection_count; i++) {
            unsigned from = w->connections[i];
            if (from >= HDA_MAX_NODES)
                continue;
            const struct hda_widget *f = &codec->widgets[from];
            if (f->type != HDA_WIDGET_MIXER && f->type != HDA_WIDGET_SELECTOR)
                continue;
            connections(f, c, sizeof c);
            put(out, size, "      %s %02x: from %s\n", type_words(f->type), from, c);
        }
    }
    if (adcs == 0)
        put(out, size, "    no ADC: this codec can't record\n");
    if (codec->input_count == 0) {
        put(out, size, "    input paths: none\n");
        return;
    }
    for (size_t i = 0; i < codec->input_count; i++) {
        const struct hda_input *in = &codec->inputs[i];
        a[0] = '\0';
        for (unsigned k = 0; k < in->length; k++)
            put(a, sizeof a, k == 0 ? "%02x" : "<%02x", in->nodes[k]);
        put(out, size, "    input path: %s%s, %s, %s%s%s\n", hda_input_name(in->kind),
            in->codec_dmic ? " (digital, on the codec)" : "", a, in->stereo ? "stereo" : "mono",
            in->can_sense ? ", senses a plug" : "",
            in->boost.nid != 0 ? ", mic boost" : "");
    }
}

/* ------------------------------------------------------------- NHLT -- */

/* ACPI's table header is 36 bytes; then the endpoint count (1 byte), then
 * each endpoint descriptor, starting with its own length (4 bytes):
 *   +4 link type (0 HD Audio, 1 DSP, 2 PDM = digital mics, 3 SSP = I2S)
 *   +5 instance, +6 vendor, +8 device, +10 revision, +12 subsystem
 *   +16 device type, +17 direction (0 render, 1 capture, 2 render with
 *   loopback, 3 feedback), +18 virtual bus, +19 its specific config: a
 *   4-byte size, then that many bytes (+23 on) - for a PDM endpoint:
 *   +23 virtual slot, +24 config type (1: a mic array), +25 array type
 *   (0x0A/0x0B two mics, 0x0C-0x0E four; 0x0F vendor defined: +26 the
 *   number of mics).
 * (Intel's "NHLT" specification; Linux reads it in sound/hda/intel-nhlt.c,
 * which this follows for what the fields mean.) */
#define NHLT_HEADER        36
#define NHLT_ENDPOINT_MIN  23               /* through the config's size     */
#define NHLT_LINK_HDA      0
#define NHLT_LINK_PDM      2
#define NHLT_LINK_SSP      3

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* The microphones of a PDM endpoint's mic array, from its specific
 * config's bytes (`caps`, `size` of them); 0 when it doesn't say. */
static unsigned array_mics(const uint8_t *caps, uint32_t size)
{
    if (size < 3 || caps[1] != 1)
        return 0;                           /* not a mic array config        */
    switch (caps[2]) {
    case 0x0A: case 0x0B: return 2;         /* small and big two-mic arrays  */
    case 0x0C: case 0x0D: case 0x0E: return 4;
    case 0x0F: return size >= 4 ? caps[3] : 0;      /* vendor-defined: it says */
    default:   return 0;
    }
}

void hda_nhlt_parse(const uint8_t *table, uint32_t length, struct hda_nhlt_summary *out)
{
    memset(out, 0, sizeof *out);
    if (table == NULL || length < NHLT_HEADER + 1 || le32(table + 4) != length)
        return;                             /* the header's length must agree */
    unsigned count = table[NHLT_HEADER];
    uint32_t at = NHLT_HEADER + 1;
    for (unsigned i = 0; i < count; i++) {
        if (length - at < NHLT_ENDPOINT_MIN)
            return;
        uint32_t size = le32(table + at);
        if (size < NHLT_ENDPOINT_MIN || size > length - at)
            return;                         /* cut short, or a lie: stop here */
        const uint8_t *e = table + at;
        unsigned link = e[4], direction = e[17];
        uint32_t config_size = le32(e + 19);
        out->endpoints++;
        if (link == NHLT_LINK_PDM && direction == 1) {
            out->dmic_capture++;
            if (config_size <= size - NHLT_ENDPOINT_MIN) {
                unsigned mics = array_mics(e + NHLT_ENDPOINT_MIN, config_size);
                if (mics > out->dmic_mics)
                    out->dmic_mics = mics;
            }
        } else if (link == NHLT_LINK_SSP) {
            out->ssp++;
        } else if (link == NHLT_LINK_HDA) {
            out->hda++;
        }
        at += size;
    }
    out->valid = true;
}
