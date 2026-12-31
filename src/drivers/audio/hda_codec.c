/*
 * hda_codec.c - the codec half of Intel High Definition Audio: reading a
 * codec's widget graph, choosing where to play, and setting the widgets
 * up. hda.h explains widgets and paths; hda.c is the controller that
 * carries our commands ("verbs") to the codec.
 *
 * VERBS
 * A command is 32 bits: codec address (4 bits), node id (8), and a 20-bit
 * verb with its payload. There are two shapes:
 *   12-bit verb + 8-bit payload    e.g. 0x707 "set pin control", 0x40
 *   4-bit verb + 16-bit payload    e.g. 0x3   "set amplifier", gain bits
 * The codec answers every verb with 32 bits ("get" verbs: the value).
 *
 * CHOOSING THE OUTPUTS (hda_find_paths)
 * Every pin that can output, is connected to something (its configuration
 * default doesn't say "not connected") and is a speaker, headphone or
 * line out becomes a candidate. From each, a depth-first search through
 * mixers and selectors finds a DAC - preferring a route that passes an
 * amplifier with volume steps, so the volume works on every output (some
 * laptops wire a second speaker pair to a DAC without one). Speakers come
 * first, then headphones, then line outs; up to HDA_MAX_PATHS of them are
 * driven at once, all from the same stream. While headphones are plugged
 * in (if the jack can tell) the speakers are switched off.
 *
 * CHOOSING WHERE TO RECORD FROM (hda_find_inputs; docs/AUDIO.md)
 * The same in the other direction. Every pin that can take input, is
 * connected (by its configuration default) and is a microphone or a line
 * in becomes a candidate; from each analog ADC a depth-first search
 * through selectors and mixers looks for a route to it. Microphone jacks
 * come first, then built-in microphones wired to the codec (a laptop's
 * built-in mic is often wired to the chipset's audio DSP instead - Intel
 * SST/SOF - which this driver does not drive: `audio report` says which
 * it is), then line ins. Which one records is decided when a recording
 * starts: a microphone jack with something plugged in, else the first
 * that is not a jack that is known to be empty.
 */
#include "drivers/audio/hda.h"
#include "drivers/timer.h"
#include "sched/thread.h"
#include "lib/kprintf.h"
#include "lib/string.h"

/* Verbs with an 8-bit payload. */
#define VERB_GET_PARAMETER    0xF00
#define VERB_GET_CONN_LIST    0xF02
#define VERB_SET_CONN_SELECT  0x701
#define VERB_GET_POWER_STATE  0xF05
#define VERB_SET_POWER_STATE  0x705
#define VERB_SET_STREAM       0x706     /* stream tag << 4 | first channel  */
#define VERB_SET_PIN_CONTROL  0x707
#define VERB_SET_PIN_SENSE    0x709     /* start a presence measurement     */
#define VERB_GET_PIN_SENSE    0xF09
#define VERB_GET_EAPD         0xF0C
#define VERB_SET_EAPD         0x70C
#define VERB_GET_CONFIG       0xF1C
/* Verbs with a 16-bit payload. */
#define VERB_SET_FORMAT       0x2
#define VERB_SET_AMP          0x3
#define VERB_GET_AMP          0xB

/* GET_PARAMETER parameters. */
#define PARAM_VENDOR          0x00
#define PARAM_NODE_COUNT      0x04      /* first node << 16 | count         */
#define PARAM_GROUP_TYPE      0x05      /* 1 = audio function group         */
#define PARAM_WIDGET_CAPS     0x09
#define PARAM_PIN_CAPS        0x0C
#define PARAM_IN_AMP_CAPS     0x0D
#define PARAM_CONN_LIST_LEN   0x0E
#define PARAM_OUT_AMP_CAPS    0x12

#define PIN_IN_ENABLE         0x20
#define PIN_OUT_ENABLE        0x40
#define PIN_HP_ENABLE         0x80
#define EAPD_ENABLE           0x02
#define PIN_SENSE_PRESENT     (1u << 31)

/* The one stream format we use: 48 kHz (base 48 kHz, x1, /1), 16 bits
 * (code 1 in bits 6:4), 2 channels (channels - 1 in bits 3:0). */
#define FORMAT_48K_16BIT_STEREO 0x0011
#define FORMAT_48K_16BIT_MONO   0x0010
#define MIC_BOOST_DB          20        /* a microphone's preamp: Linux's
                                         * default for most laptops' pins   */

static inline uint32_t verb8(uint32_t verb, uint32_t payload)
{
    return verb << 8 | (payload & 0xFF);
}

static inline uint32_t verb16(uint32_t verb, uint32_t payload)
{
    return verb << 16 | (payload & 0xFFFF);
}

/* ------------------------------------------------- choosing the paths -- */

/* Is there an amp with volume steps on this path? Looks from the DAC
 * towards the pin, so the volume sits as early as possible: input amps of
 * mixers and selectors, and output amps (never a pin's input amp: that
 * one is for recording). */
static struct hda_amp volume_amp(const struct hda_codec *codec, const struct hda_path *p)
{
    struct hda_amp none = { 0, false, 0, 0 };
    for (int i = p->length - 1; i >= 0; i--) {
        const struct hda_widget *w = &codec->widgets[p->nodes[i]];
        if (i < p->length - 1 && w->type != HDA_WIDGET_PIN && (w->caps & HDA_WCAP_IN_AMP) &&
            HDA_AMP_STEPS(w->in_amp_caps) > 0)
            return (struct hda_amp){ p->nodes[i], true, p->select[i], w->in_amp_caps };
        if ((w->caps & HDA_WCAP_OUT_AMP) && HDA_AMP_STEPS(w->out_amp_caps) > 0)
            return (struct hda_amp){ p->nodes[i], false, 0, w->out_amp_caps };
    }
    return none;
}

static bool valid_nid(const struct hda_codec *codec, unsigned nid)
{
    return nid != 0 && nid >= codec->first_nid && nid <= codec->last_nid &&
           nid < HDA_MAX_NODES && codec->widgets[nid].type != 0xFF;
}

/* Depth-first search from p->nodes[depth] to an analog DAC. */
static bool search(const struct hda_codec *codec, struct hda_path *p, unsigned depth,
                   bool need_volume)
{
    const struct hda_widget *w = &codec->widgets[p->nodes[depth]];
    if (w->type == HDA_WIDGET_OUTPUT && depth > 0) {
        if (w->caps & HDA_WCAP_DIGITAL)
            return false;
        p->length = (uint8_t)(depth + 1);
        p->volume = volume_amp(codec, p);
        return !need_volume || p->volume.nid != 0;
    }
    if (depth > 0 && w->type != HDA_WIDGET_MIXER && w->type != HDA_WIDGET_SELECTOR)
        return false;
    if (depth + 1 >= HDA_PATH_MAX)
        return false;
    for (unsigned i = 0; i < w->connection_count; i++) {
        uint8_t next = w->connections[i];
        if (!valid_nid(codec, next))
            continue;
        bool loop = false;
        for (unsigned k = 0; k <= depth; k++)
            loop |= p->nodes[k] == next;
        if (loop)
            continue;
        p->select[depth] = (uint8_t)i;
        p->nodes[depth + 1] = next;
        if (search(codec, p, depth + 1, need_volume))
            return true;
    }
    return false;
}

static int path_rank(const struct hda_path *p)
{
    switch (p->device) {
    case HDA_DEVICE_SPEAKER:  return 3;
    case HDA_DEVICE_HP_OUT:   return 2;
    default:                  return 1;     /* line out */
    }
}

/* Would `p` set a selector that `q` also uses to another input? */
static bool conflicts(const struct hda_codec *codec, const struct hda_path *p,
                      const struct hda_path *q)
{
    for (unsigned i = 0; i + 1 < p->length; i++) {
        for (unsigned k = 0; k + 1 < q->length; k++) {
            if (p->nodes[i] != q->nodes[k])
                continue;
            if (codec->widgets[p->nodes[i]].type != HDA_WIDGET_MIXER &&
                p->select[i] != q->select[k])
                return true;
        }
    }
    return false;
}

size_t hda_find_paths(struct hda_codec *codec)
{
    struct hda_path found[HDA_MAX_NODES / 4];
    size_t count = 0;
    codec->path_count = 0;
    for (unsigned nid = codec->first_nid; nid <= codec->last_nid && nid < HDA_MAX_NODES; nid++) {
        const struct hda_widget *w = &codec->widgets[nid];
        if (w->type != HDA_WIDGET_PIN || !(w->pin_caps & HDA_PINCAP_OUT))
            continue;
        unsigned port = HDA_CONFIG_PORT(w->config);
        unsigned device = HDA_CONFIG_DEVICE(w->config);
        if (port == HDA_PORT_NONE)
            continue;                           /* the firmware says: unused */
        if (device != HDA_DEVICE_LINE_OUT && device != HDA_DEVICE_SPEAKER &&
            device != HDA_DEVICE_HP_OUT)
            continue;                           /* a mic jack, S/PDIF, HDMI... */
        if ((w->caps & HDA_WCAP_DIGITAL) || (w->pin_caps & (HDA_PINCAP_HDMI | HDA_PINCAP_DP)))
            continue;
        struct hda_path p;
        memset(&p, 0, sizeof p);
        p.nodes[0] = (uint8_t)nid;
        if (!search(codec, &p, 0, true) && !search(codec, &p, 0, false))
            continue;
        p.device = (uint8_t)device;
        p.port = (uint8_t)port;
        p.can_sense = (w->pin_caps & HDA_PINCAP_PRESENCE) && !(w->config & HDA_CONFIG_NO_DETECT) &&
                      port != HDA_PORT_FIXED;
        if (count < sizeof found / sizeof found[0])
            found[count++] = p;
    }
    /* Best first (insertion sort keeps pins in NID order within a rank). */
    for (size_t i = 1; i < count; i++) {
        struct hda_path p = found[i];
        size_t k = i;
        while (k > 0 && path_rank(&found[k - 1]) < path_rank(&p)) {
            found[k] = found[k - 1];
            k--;
        }
        found[k] = p;
    }
    for (size_t i = 0; i < count && codec->path_count < HDA_MAX_PATHS; i++) {
        bool clash = false;
        for (size_t k = 0; k < codec->path_count; k++)
            clash |= conflicts(codec, &found[i], &codec->paths[k]);
        if (!clash)
            codec->paths[codec->path_count++] = found[i];
    }
    return codec->path_count;
}

/* ------------------------------------------------- the input side -- */

/* The amp on an input path for the mic mute and 0 dB: the ADC's input
 * amp (on the input it takes), else the first selector's or mixer's on
 * the way, else an output amp on the way that isn't the pin's. */
static struct hda_amp input_gain_amp(const struct hda_codec *codec, const struct hda_input *in)
{
    struct hda_amp none = { 0, false, 0, 0 };
    for (unsigned i = 0; i + 1 < in->length; i++) {
        const struct hda_widget *w = &codec->widgets[in->nodes[i]];
        if ((w->caps & HDA_WCAP_IN_AMP) && (HDA_AMP_STEPS(w->in_amp_caps) > 0 ||
                                            (w->in_amp_caps & HDA_AMP_MUTE)))
            return (struct hda_amp){ in->nodes[i], true, in->select[i], w->in_amp_caps };
        if (i > 0 && (w->caps & HDA_WCAP_OUT_AMP) && (HDA_AMP_STEPS(w->out_amp_caps) > 0 ||
                                                      (w->out_amp_caps & HDA_AMP_MUTE)))
            return (struct hda_amp){ in->nodes[i], false, 0, w->out_amp_caps };
    }
    return none;
}

/* Depth-first from in->nodes[depth] (the ADC first) to the pin `target`. */
static bool search_input(const struct hda_codec *codec, struct hda_input *in, unsigned depth,
                         unsigned target)
{
    const struct hda_widget *w = &codec->widgets[in->nodes[depth]];
    if (depth > 0 && in->nodes[depth] == target) {
        in->length = (uint8_t)(depth + 1);
        return true;
    }
    if (depth > 0 && w->type != HDA_WIDGET_MIXER && w->type != HDA_WIDGET_SELECTOR)
        return false;
    if (depth + 1 >= HDA_PATH_MAX)
        return false;
    for (unsigned i = 0; i < w->connection_count; i++) {
        uint8_t next = w->connections[i];
        if (!valid_nid(codec, next))
            continue;
        bool loop = false;
        for (unsigned k = 0; k <= depth; k++)
            loop |= in->nodes[k] == next;
        if (loop)
            continue;
        const struct hda_widget *n = &codec->widgets[next];
        if (n->type == HDA_WIDGET_PIN && next != target)
            continue;                           /* another pin: a dead end */
        in->select[depth] = (uint8_t)i;
        in->nodes[depth + 1] = next;
        if (search_input(codec, in, depth + 1, target))
            return true;
    }
    return false;
}

static int input_rank(unsigned kind)
{
    switch (kind) {
    case HDA_INPUT_MIC_JACK:     return 3;
    case HDA_INPUT_INTERNAL_MIC: return 2;
    default:                     return 1;      /* line in */
    }
}

/* What kind of input pin `w` is (0: not one we record from). */
static unsigned input_kind(const struct hda_widget *w)
{
    if (w->type != HDA_WIDGET_PIN || !(w->pin_caps & HDA_PINCAP_IN))
        return 0;
    if (w->pin_caps & (HDA_PINCAP_HDMI | HDA_PINCAP_DP))
        return 0;
    unsigned port = HDA_CONFIG_PORT(w->config), device = HDA_CONFIG_DEVICE(w->config);
    if (port == HDA_PORT_NONE)
        return 0;                               /* the firmware says: unused */
    if (device == HDA_DEVICE_MIC_IN)
        return port == HDA_PORT_FIXED ? HDA_INPUT_INTERNAL_MIC : HDA_INPUT_MIC_JACK;
    if (device == HDA_DEVICE_LINE_IN || device == HDA_DEVICE_AUX)
        return HDA_INPUT_LINE_IN;
    return 0;                                   /* S/PDIF in, CD, an output ... */
}

size_t hda_find_inputs(struct hda_codec *codec)
{
    struct hda_input found[HDA_MAX_INPUTS];
    size_t count = 0;
    codec->input_count = 0;
    for (unsigned pin = codec->first_nid; pin <= codec->last_nid && pin < HDA_MAX_NODES; pin++) {
        const struct hda_widget *p = &codec->widgets[pin];
        unsigned kind = input_kind(p);
        if (kind == 0)
            continue;
        bool dmic = (p->caps & HDA_WCAP_DIGITAL) ||
                    HDA_CONFIG_CONN_TYPE(p->config) == HDA_CONN_TYPE_DIGITAL;
        if (dmic && kind != HDA_INPUT_INTERNAL_MIC)
            continue;                           /* a digital line in: S/PDIF */
        /* The first analog ADC with a route to it. */
        struct hda_input in = { 0 };
        bool routed = false;
        for (unsigned adc = codec->first_nid; adc <= codec->last_nid && adc < HDA_MAX_NODES &&
             !routed; adc++) {
            const struct hda_widget *a = &codec->widgets[adc];
            if (a->type != HDA_WIDGET_INPUT || (a->caps & HDA_WCAP_DIGITAL))
                continue;
            memset(&in, 0, sizeof in);
            in.nodes[0] = (uint8_t)adc;
            routed = search_input(codec, &in, 0, pin);
        }
        if (!routed)
            continue;
        in.kind = (uint8_t)kind;
        in.codec_dmic = dmic;
        in.stereo = (codec->widgets[in.nodes[0]].caps & HDA_WCAP_STEREO) != 0;
        in.can_sense = kind != HDA_INPUT_INTERNAL_MIC && (p->pin_caps & HDA_PINCAP_PRESENCE) &&
                       !(p->config & HDA_CONFIG_NO_DETECT);
        in.gain = input_gain_amp(codec, &in);
        if ((p->caps & HDA_WCAP_IN_AMP) && HDA_AMP_STEPS(p->in_amp_caps) > 0)
            in.boost = (struct hda_amp){ (uint8_t)pin, true, 0, p->in_amp_caps };
        if (count < HDA_MAX_INPUTS)
            found[count++] = in;
    }
    /* Best first (insertion sort keeps NID order within a kind). */
    for (size_t i = 1; i < count; i++) {
        struct hda_input in = found[i];
        size_t k = i;
        while (k > 0 && input_rank(found[k - 1].kind) < input_rank(in.kind)) {
            found[k] = found[k - 1];
            k--;
        }
        found[k] = in;
    }
    memcpy(codec->inputs, found, count * sizeof found[0]);
    codec->input_count = count;
    return count;
}

const char *hda_input_name(unsigned kind)
{
    switch (kind) {
    case HDA_INPUT_MIC_JACK:     return "Microphone jack";
    case HDA_INPUT_INTERNAL_MIC: return "Built-in microphone";
    case HDA_INPUT_LINE_IN:      return "Line in";
    default:                     return "Input";
    }
}

unsigned hda_gain_for_db(uint32_t amp_caps, unsigned db)
{
    unsigned steps = HDA_AMP_STEPS(amp_caps);
    if (steps == 0)
        return 0;
    unsigned offset = HDA_AMP_OFFSET(amp_caps) <= steps ? HDA_AMP_OFFSET(amp_caps) : steps;
    unsigned quarter_db_per_step = HDA_AMP_STEP_SIZE(amp_caps) + 1;
    unsigned up = (db * 4 + quarter_db_per_step / 2) / quarter_db_per_step;
    return offset + up < steps ? offset + up : steps;
}

unsigned hda_mic_vref(uint32_t pin_caps)
{
    unsigned v = HDA_PINCAP_VREF(pin_caps);
    if (v & HDA_VREF_80)
        return 4;
    if (v & HDA_VREF_100)
        return 5;
    if (v & HDA_VREF_50)
        return 1;
    return 0;
}

unsigned hda_volume_to_gain(uint32_t amp_caps, unsigned volume)
{
    unsigned steps = HDA_AMP_STEPS(amp_caps);
    unsigned offset = HDA_AMP_OFFSET(amp_caps);
    if (steps == 0 || volume == 0)
        return 0;
    /* The top is 0 dB - more would clip loud sounds - unless the whole
     * range is a boost (offset 0). */
    unsigned top = offset > 0 && offset <= steps ? offset : steps;
    if (volume >= 100)
        return top;
    unsigned quarter_db_per_step = HDA_AMP_STEP_SIZE(amp_caps) + 1;
    unsigned range = 48 * 4 / quarter_db_per_step;          /* steps in 48 dB */
    if (range > top)
        range = top;
    unsigned down = ((100 - volume) * range + 50) / 100;
    return top - down;
}

void hda_codec_name(uint32_t vendor_id, char *out, size_t size)
{
    unsigned vendor = vendor_id >> 16, device = vendor_id & 0xFFFF;
    switch (vendor) {
    case 0x10EC: ksnprintf(out, size, "Realtek ALC%x", device); break;
    case 0x1AF4: ksnprintf(out, size, "QEMU HDA codec"); break;
    case 0x8086: ksnprintf(out, size, "Intel HDMI/DP (%04x)", device); break;
    case 0x10DE: ksnprintf(out, size, "NVIDIA HDMI/DP (%04x)", device); break;
    case 0x1002: ksnprintf(out, size, "AMD HDMI/DP (%04x)", device); break;
    case 0x14F1: ksnprintf(out, size, "Conexant (%04x)", device); break;
    case 0x11D4: ksnprintf(out, size, "Analog Devices AD%x", device); break;
    case 0x1013: ksnprintf(out, size, "Cirrus Logic CS%x", device); break;
    case 0x111D: ksnprintf(out, size, "IDT 92HD (%04x)", device); break;
    case 0x8384: ksnprintf(out, size, "SigmaTel (%04x)", device); break;
    case 0x1106: ksnprintf(out, size, "VIA VT%x", device); break;
    default:     ksnprintf(out, size, "HDA codec %04x:%04x", vendor, device); break;
    }
}

const char *hda_device_name(unsigned device)
{
    switch (device) {
    case HDA_DEVICE_SPEAKER: return "Speaker";
    case HDA_DEVICE_HP_OUT:  return "Headphones";
    case HDA_DEVICE_LINE_OUT: return "Line out";
    default:                 return "Output";
    }
}

/* ----------------------------------------------------- reading a codec -- */

static bool verb(struct hda_controller *c, struct hda_codec *codec, uint8_t nid, uint32_t v,
                 uint32_t *response)
{
    uint32_t ignored;
    return hda_command(c, codec, nid, v, response != NULL ? response : &ignored);
}

static bool param(struct hda_controller *c, struct hda_codec *codec, uint8_t nid,
                  unsigned which, uint32_t *out)
{
    return verb(c, codec, nid, verb8(VERB_GET_PARAMETER, which), out);
}

/* A widget's connection list. Short form: four 8-bit entries per answer;
 * long form: two 16-bit ones. An entry with the top bit set ends a RANGE
 * that starts at the entry before it ("0x0c, 0x0f+" = 0c 0d 0e 0f). The
 * position in the expanded list is what SET_CONN_SELECT and the input amp
 * index refer to, so it must be kept exactly. */
static bool read_connections(struct hda_controller *c, struct hda_codec *codec, uint8_t nid,
                             struct hda_widget *w)
{
    uint32_t length;
    if (!param(c, codec, nid, PARAM_CONN_LIST_LEN, &length))
        return false;
    bool long_form = length & 0x80;
    unsigned n = length & 0x7F;
    unsigned per = long_form ? 2 : 4, bits = long_form ? 16 : 8;
    uint32_t mask = long_form ? 0x7FFF : 0x7F, range_bit = long_form ? 0x8000 : 0x80;
    uint32_t answer = 0;
    unsigned previous = 0;
    w->connection_count = 0;
    for (unsigned i = 0; i < n && w->connection_count < HDA_MAX_CONNECTIONS; i++) {
        if (i % per == 0 && !verb(c, codec, nid, verb8(VERB_GET_CONN_LIST, i), &answer))
            return false;
        uint32_t entry = (answer >> (bits * (i % per))) & (mask | range_bit);
        unsigned value = entry & mask;
        if ((entry & range_bit) && previous != 0 && value > previous) {
            for (unsigned v = previous + 1; v <= value &&
                 w->connection_count < HDA_MAX_CONNECTIONS; v++)
                w->connections[w->connection_count++] = v < HDA_MAX_NODES ? (uint8_t)v : 0;
        } else {
            w->connections[w->connection_count++] = value < HDA_MAX_NODES ? (uint8_t)value : 0;
        }
        previous = value;
    }
    return true;
}

/* Power a node up (D0) and wait - briefly - until it says it is. */
static void power_up(struct hda_controller *c, struct hda_codec *codec, uint8_t nid)
{
    verb(c, codec, nid, verb8(VERB_SET_POWER_STATE, 0), NULL);
    uint64_t deadline = timer_deadline_ms(100);
    uint32_t state;
    while (verb(c, codec, nid, verb8(VERB_GET_POWER_STATE, 0), &state) &&
           ((state >> 4) & 0xF) != 0 && timer_ticks() < deadline)
        thread_sleep_ms(1);
}

bool hda_codec_probe(struct hda_controller *c, struct hda_codec *codec)
{
    uint32_t nodes;
    if (!param(c, codec, 0, PARAM_VENDOR, &codec->vendor_id) ||
        !param(c, codec, 0, PARAM_NODE_COUNT, &nodes))
        return false;
    hda_codec_name(codec->vendor_id, codec->name, sizeof codec->name);

    /* The function groups: we want the AUDIO one (a modem codec has none). */
    unsigned first = (nodes >> 16) & 0xFF, count = nodes & 0xFF;
    codec->afg = 0;
    for (unsigned g = first; g < first + count && g < HDA_MAX_NODES; g++) {
        uint32_t type;
        if (!param(c, codec, (uint8_t)g, PARAM_GROUP_TYPE, &type))
            return false;
        if ((type & 0xFF) == 1) {
            codec->afg = (uint8_t)g;
            break;
        }
    }
    if (codec->afg == 0)
        return false;
    power_up(c, codec, codec->afg);

    uint32_t widgets;
    if (!param(c, codec, codec->afg, PARAM_NODE_COUNT, &widgets) ||
        !param(c, codec, codec->afg, PARAM_IN_AMP_CAPS, &codec->afg_in_amp_caps) ||
        !param(c, codec, codec->afg, PARAM_OUT_AMP_CAPS, &codec->afg_out_amp_caps))
        return false;
    first = (widgets >> 16) & 0xFF;
    count = widgets & 0xFF;
    if (first == 0 || count == 0 || first >= HDA_MAX_NODES)
        return false;
    codec->first_nid = (uint8_t)first;
    codec->last_nid = (uint8_t)(first + count - 1 < HDA_MAX_NODES ? first + count - 1
                                                                   : HDA_MAX_NODES - 1);
    for (unsigned n = 0; n < HDA_MAX_NODES; n++)
        codec->widgets[n].type = 0xFF;

    for (unsigned n = codec->first_nid; n <= codec->last_nid; n++) {
        struct hda_widget *w = &codec->widgets[n];
        uint8_t nid = (uint8_t)n;
        memset(w, 0, sizeof *w);
        if (!param(c, codec, nid, PARAM_WIDGET_CAPS, &w->caps))
            return false;
        w->type = (uint8_t)HDA_WCAP_TYPE(w->caps);
        if (w->type == HDA_WIDGET_PIN &&
            (!param(c, codec, nid, PARAM_PIN_CAPS, &w->pin_caps) ||
             !verb(c, codec, nid, verb8(VERB_GET_CONFIG, 0), &w->config)))
            return false;
        bool own = w->caps & HDA_WCAP_AMP_OVERRIDE;
        if (w->caps & HDA_WCAP_IN_AMP) {
            w->in_amp_caps = codec->afg_in_amp_caps;
            if (own && !param(c, codec, nid, PARAM_IN_AMP_CAPS, &w->in_amp_caps))
                return false;
        }
        if (w->caps & HDA_WCAP_OUT_AMP) {
            w->out_amp_caps = codec->afg_out_amp_caps;
            if (own && !param(c, codec, nid, PARAM_OUT_AMP_CAPS, &w->out_amp_caps))
                return false;
        }
        if ((w->caps & HDA_WCAP_CONN_LIST) && !read_connections(c, codec, nid, w))
            return false;
    }
    return true;
}

/* ----------------------------------------------------- setting it up -- */

static void set_amp(struct hda_controller *c, struct hda_codec *codec, uint8_t nid,
                    bool input, unsigned index, unsigned gain, bool mute)
{
    uint32_t payload = (input ? 0x4000u : 0x8000u) | 0x3000u /* left and right */ |
                       (index & 0xF) << 8 | (mute ? 0x80u : 0) | (gain & 0x7F);
    verb(c, codec, nid, verb16(VERB_SET_AMP, payload), NULL);
}

/* 0 dB, or the nearest step there is. */
static unsigned unity_gain(uint32_t caps)
{
    unsigned offset = HDA_AMP_OFFSET(caps), steps = HDA_AMP_STEPS(caps);
    return offset <= steps ? offset : steps;
}

static void setup_path(struct hda_controller *c, struct hda_codec *codec,
                       const struct hda_path *p, unsigned tag)
{
    for (unsigned i = 0; i < p->length; i++) {
        uint8_t nid = p->nodes[i];
        const struct hda_widget *w = &codec->widgets[nid];
        bool last = i + 1 == p->length;
        if (w->caps & HDA_WCAP_POWER)
            power_up(c, codec, nid);
        if (!last && w->connection_count > 1 && w->type != HDA_WIDGET_MIXER)
            verb(c, codec, nid, verb8(VERB_SET_CONN_SELECT, p->select[i]), NULL);
        if (!last && w->type != HDA_WIDGET_PIN && (w->caps & HDA_WCAP_IN_AMP)) {
            unsigned gain = unity_gain(w->in_amp_caps);
            if (w->type == HDA_WIDGET_MIXER) {
                /* Only our input: the others (the mic loop-back on a
                 * Realtek, say) would add their hiss. */
                for (unsigned k = 0; k < w->connection_count; k++)
                    set_amp(c, codec, nid, true, k, gain, k != p->select[i]);
            } else {
                set_amp(c, codec, nid, true, p->select[i], gain, false);
            }
        }
        if (w->caps & HDA_WCAP_OUT_AMP)
            set_amp(c, codec, nid, false, 0, unity_gain(w->out_amp_caps), false);
    }

    /* The DAC: which stream, which format. */
    uint8_t dac = p->nodes[p->length - 1];
    verb(c, codec, dac, verb16(VERB_SET_FORMAT, FORMAT_48K_16BIT_STEREO), NULL);
    verb(c, codec, dac, verb8(VERB_SET_STREAM, tag << 4 | 0), NULL);

    /* The pin: output on (with the headphone amplifier for headphones),
     * and the external amplifier ("EAPD") on - many laptops' speakers stay
     * silent without it. */
    const struct hda_widget *pin = &codec->widgets[p->nodes[0]];
    uint32_t control = PIN_OUT_ENABLE;
    if (p->device == HDA_DEVICE_HP_OUT && (pin->pin_caps & HDA_PINCAP_HP_DRIVE))
        control |= PIN_HP_ENABLE;
    verb(c, codec, p->nodes[0], verb8(VERB_SET_PIN_CONTROL, control), NULL);
    if (pin->pin_caps & HDA_PINCAP_EAPD) {
        uint32_t eapd = 0;
        verb(c, codec, p->nodes[0], verb8(VERB_GET_EAPD, 0), &eapd);
        verb(c, codec, p->nodes[0], verb8(VERB_SET_EAPD, (eapd & 0xFF) | EAPD_ENABLE), NULL);
    }
}

void hda_codec_setup(struct hda_controller *c, struct hda_codec *codec, unsigned tag)
{
    for (size_t i = 0; i < codec->path_count; i++)
        setup_path(c, codec, &codec->paths[i], tag);
}

void hda_codec_set_volume(struct hda_controller *c, struct hda_codec *codec,
                          unsigned volume, bool muted)
{
    for (size_t i = 0; i < codec->path_count; i++) {
        const struct hda_amp *a = &codec->paths[i].volume;
        if (a->nid == 0)
            continue;
        unsigned gain = hda_volume_to_gain(a->caps, volume);
        set_amp(c, codec, a->nid, a->input, a->index, gain, muted || volume == 0);
    }
}

bool hda_codec_sense_jacks(struct hda_controller *c, struct hda_codec *codec, bool *out)
{
    bool headphones = false, any_jack = false;
    for (size_t i = 0; i < codec->path_count; i++) {
        const struct hda_path *p = &codec->paths[i];
        if (p->device != HDA_DEVICE_HP_OUT || !p->can_sense)
            continue;
        any_jack = true;
        if (codec->widgets[p->nodes[0]].pin_caps & HDA_PINCAP_TRIGGER)
            verb(c, codec, p->nodes[0], verb8(VERB_SET_PIN_SENSE, 0), NULL);
        uint32_t sense = 0;
        if (verb(c, codec, p->nodes[0], verb8(VERB_GET_PIN_SENSE, 0), &sense) &&
            (sense & PIN_SENSE_PRESENT))
            headphones = true;
    }
    *out = headphones;
    return any_jack;
}

void hda_codec_apply_jacks(struct hda_controller *c, struct hda_codec *codec, bool headphones)
{
    if (codec->jacks_checked && headphones == codec->headphones)
        return;                                 /* nothing changed */
    codec->jacks_checked = true;
    codec->headphones = headphones;
    for (size_t i = 0; i < codec->path_count; i++) {
        const struct hda_path *p = &codec->paths[i];
        if (p->device == HDA_DEVICE_SPEAKER)
            verb(c, codec, p->nodes[0],
                 verb8(VERB_SET_PIN_CONTROL, headphones ? 0 : PIN_OUT_ENABLE), NULL);
    }
}

/* ------------------------------------------------ setting up an input -- */

void hda_codec_setup_input(struct hda_controller *c, struct hda_codec *codec,
                           const struct hda_input *in, unsigned tag)
{
    for (unsigned i = 0; i < in->length; i++) {
        uint8_t nid = in->nodes[i];
        const struct hda_widget *w = &codec->widgets[nid];
        bool last = i + 1 == in->length;
        if (w->caps & HDA_WCAP_POWER)
            power_up(c, codec, nid);
        if (!last && w->connection_count > 1 && w->type != HDA_WIDGET_MIXER)
            verb(c, codec, nid, verb8(VERB_SET_CONN_SELECT, in->select[i]), NULL);
        if (!last && (w->caps & HDA_WCAP_IN_AMP)) {
            unsigned gain = unity_gain(w->in_amp_caps);
            if (w->type == HDA_WIDGET_MIXER) {
                /* Only our input: the others would add their noise (or,
                 * on a Realtek's capture mixer, the playback loop-back). */
                for (unsigned k = 0; k < w->connection_count; k++)
                    set_amp(c, codec, nid, true, k, gain, k != in->select[i]);
            } else {
                set_amp(c, codec, nid, true, in->select[i], gain, false);
            }
        }
        if (i > 0 && !last && (w->caps & HDA_WCAP_OUT_AMP))
            set_amp(c, codec, nid, false, 0, unity_gain(w->out_amp_caps), false);
    }
    /* The pin: input on, a microphone's bias voltage, its boost. */
    uint8_t pin = in->nodes[in->length - 1];
    const struct hda_widget *p = &codec->widgets[pin];
    unsigned control = PIN_IN_ENABLE;
    if (in->kind != HDA_INPUT_LINE_IN && !in->codec_dmic)
        control |= hda_mic_vref(p->pin_caps);
    verb(c, codec, pin, verb8(VERB_SET_PIN_CONTROL, control), NULL);
    if (in->boost.nid != 0)
        set_amp(c, codec, pin, true, 0,
                in->kind == HDA_INPUT_LINE_IN ? unity_gain(in->boost.caps)
                                              : hda_gain_for_db(in->boost.caps, MIC_BOOST_DB),
                false);
    /* The ADC: which stream, which format. */
    uint8_t adc = in->nodes[0];
    verb(c, codec, adc, verb16(VERB_SET_FORMAT, in->stereo ? FORMAT_48K_16BIT_STEREO
                                                            : FORMAT_48K_16BIT_MONO), NULL);
    verb(c, codec, adc, verb8(VERB_SET_STREAM, tag << 4 | 0), NULL);
}

void hda_codec_stop_input(struct hda_controller *c, struct hda_codec *codec,
                          const struct hda_input *in)
{
    verb(c, codec, in->nodes[0], verb8(VERB_SET_STREAM, 0), NULL);
    /* The bias off too: a headset's mic is not powered while nobody records. */
    verb(c, codec, in->nodes[in->length - 1], verb8(VERB_SET_PIN_CONTROL, 0), NULL);
}

bool hda_codec_input_present(struct hda_controller *c, struct hda_codec *codec,
                             const struct hda_input *in)
{
    if (!in->can_sense)
        return false;
    uint8_t pin = in->nodes[in->length - 1];
    if (codec->widgets[pin].pin_caps & HDA_PINCAP_TRIGGER)
        verb(c, codec, pin, verb8(VERB_SET_PIN_SENSE, 0), NULL);
    uint32_t sense = 0;
    return verb(c, codec, pin, verb8(VERB_GET_PIN_SENSE, 0), &sense) &&
           (sense & PIN_SENSE_PRESENT);
}

void hda_codec_input_mute(struct hda_controller *c, struct hda_codec *codec,
                          const struct hda_input *in, bool muted)
{
    const struct hda_amp *a = &in->gain;
    if (a->nid == 0 || !(a->caps & HDA_AMP_MUTE))
        return;                             /* (the samples are zeroed anyway) */
    set_amp(c, codec, a->nid, a->input, a->index, unity_gain(a->caps), muted);
}

bool hda_codec_read_amp(struct hda_controller *c, struct hda_codec *codec,
                        const struct hda_amp *amp, unsigned *gain, bool *muted)
{
    uint32_t value;
    uint32_t payload = (amp->input ? 0 : 0x8000u) | 0x2000u /* left */ | (amp->index & 0xF);
    if (!verb(c, codec, amp->nid, verb16(VERB_GET_AMP, payload), &value))
        return false;
    *gain = value & 0x7F;
    *muted = value & 0x80;
    return true;
}
