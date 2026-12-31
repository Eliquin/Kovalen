/*
 * hda.h - Intel High Definition Audio: the parts shared by the controller
 * driver (hda.c), the codec code (hda_codec.c) and their tests. Programs
 * and the rest of the kernel use drivers/audio/audio.h instead.
 *
 * THE TWO HALVES OF HD AUDIO
 *   The CONTROLLER is a PCI device (in the chipset). It moves samples
 *   between RAM and a serial link, the "HDA link", with DMA engines called
 *   STREAMS, and it carries commands to the chips on the link.
 *   The CODECS are those chips: a Realtek ALC on a laptop's mainboard, an
 *   HDMI codec in the graphics chip, an emulated one in QEMU. A codec turns
 *   the samples into sound (and back), and decides where they go: speaker,
 *   headphone jack, line out.
 *
 * INSIDE A CODEC: A GRAPH OF WIDGETS
 * A codec is a small graph of "widgets", each with a node id (NID):
 *
 *     DAC (audio output) --> mixer / selector --> pin --> speaker
 *      0x02                   0x0c                0x14
 *
 *   audio output   a DAC: turns samples of one stream into an analog signal
 *   mixer          adds several inputs together (each with its own mute)
 *   selector       picks ONE of several inputs
 *   pin complex    a connector: jack, built-in speaker, HDMI port, ...
 * Each widget lists which widgets feed it (its CONNECTION LIST), and may
 * have AMPLIFIERS on its inputs and/or its output: a gain in steps, and
 * a mute switch. The firmware describes every pin in its "configuration
 * default": what is plugged there (speaker, headphones, line out, mic),
 * and whether it is a jack, built in, or not connected at all.
 *
 * To play sound we pick pins worth playing on, find a route from each back
 * to a DAC ("path"), switch every widget on the way on, select the right
 * inputs, unmute, and tell the DAC which stream to listen to.
 */
#ifndef DRIVERS_AUDIO_HDA_H
#define DRIVERS_AUDIO_HDA_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define HDA_MAX_NODES        128    /* NIDs 0..127 (all short-form codecs)    */
#define HDA_MAX_CONNECTIONS  16     /* inputs we remember per widget          */
#define HDA_PATH_MAX         5      /* widgets from pin to DAC, both included */
#define HDA_MAX_PATHS        4      /* outputs we drive at once               */
#define HDA_MAX_INPUTS       6      /* input paths we remember (microphones)  */

/* Widget types (bits 23:20 of the widget capabilities). */
#define HDA_WIDGET_OUTPUT    0x0    /* DAC                                    */
#define HDA_WIDGET_INPUT     0x1    /* ADC                                    */
#define HDA_WIDGET_MIXER     0x2
#define HDA_WIDGET_SELECTOR  0x3
#define HDA_WIDGET_PIN       0x4
#define HDA_WIDGET_POWER     0x5
#define HDA_WIDGET_KNOB      0x6
#define HDA_WIDGET_BEEP      0x7
#define HDA_WIDGET_VENDOR    0xF

/* Audio widget capabilities (parameter 0x09). */
#define HDA_WCAP_STEREO      (1u << 0)
#define HDA_WCAP_IN_AMP      (1u << 1)
#define HDA_WCAP_OUT_AMP     (1u << 2)
#define HDA_WCAP_AMP_OVERRIDE (1u << 3) /* own amp caps (else the group's)    */
#define HDA_WCAP_CONN_LIST   (1u << 8)
#define HDA_WCAP_DIGITAL     (1u << 9)
#define HDA_WCAP_POWER       (1u << 10) /* has power states                   */
#define HDA_WCAP_TYPE(caps)  (((caps) >> 20) & 0xF)

/* Pin capabilities (parameter 0x0C). */
#define HDA_PINCAP_TRIGGER   (1u << 1)  /* presence detect needs a trigger    */
#define HDA_PINCAP_PRESENCE  (1u << 2)  /* can tell if something is plugged in */
#define HDA_PINCAP_HP_DRIVE  (1u << 3)  /* has a headphone amplifier          */
#define HDA_PINCAP_OUT       (1u << 4)
#define HDA_PINCAP_IN        (1u << 5)
#define HDA_PINCAP_HDMI      (1u << 7)
#define HDA_PINCAP_EAPD      (1u << 16) /* external amplifier power-down pin  */
#define HDA_PINCAP_DP        (1u << 24)

/* Configuration default (verb 0xF1C): the firmware's description of a pin. */
#define HDA_CONFIG_PORT(c)   (((c) >> 30) & 0x3)
#define HDA_PORT_JACK        0          /* a socket on the case               */
#define HDA_PORT_NONE        1          /* not connected to anything          */
#define HDA_PORT_FIXED       2          /* built in (speaker, internal mic)   */
#define HDA_PORT_BOTH        3
#define HDA_CONFIG_DEVICE(c) (((c) >> 20) & 0xF)
#define HDA_DEVICE_LINE_OUT  0x0
#define HDA_DEVICE_SPEAKER   0x1
#define HDA_DEVICE_HP_OUT    0x2
#define HDA_DEVICE_SPDIF_OUT 0x4
#define HDA_DEVICE_DIGITAL_OUT 0x5
#define HDA_CONFIG_NO_DETECT (1u << 8)  /* misc: "jack detect override"       */
/* The input side (the microphone, Stage 1 of docs/AUDIO.md). */
#define HDA_CONFIG_LOCATION(c)  (((c) >> 24) & 0x3F)  /* 0x10 bit: inside     */
#define HDA_CONFIG_CONN_TYPE(c) (((c) >> 16) & 0xF)   /* 1: 1/8" jack, 6: digital */
#define HDA_DEVICE_LINE_IN   0x8
#define HDA_DEVICE_AUX       0x9
#define HDA_DEVICE_MIC_IN    0xA
#define HDA_DEVICE_SPDIF_IN  0xC
#define HDA_DEVICE_DIGITAL_IN 0xD
#define HDA_CONN_TYPE_DIGITAL 0x6           /* "other digital": a digital mic  */
/* Pin capabilities bits 15:8: the microphone bias voltages ("VREF") the
 * pin can give; pin control bits 2:0 choose one. An electret microphone
 * (a headset's, a laptop's analog one) needs it to work at all. */
#define HDA_PINCAP_VREF(c)   (((c) >> 8) & 0xFF)
#define HDA_VREF_HIZ         (1u << 0)
#define HDA_VREF_50          (1u << 1)
#define HDA_VREF_GROUND      (1u << 2)
#define HDA_VREF_80          (1u << 4)
#define HDA_VREF_100         (1u << 5)

/* Amplifier capabilities (parameters 0x0D in, 0x12 out). */
#define HDA_AMP_OFFSET(c)    ((c) & 0x7F)           /* the step that is 0 dB  */
#define HDA_AMP_STEPS(c)     (((c) >> 8) & 0x7F)    /* highest step (0: fixed) */
#define HDA_AMP_STEP_SIZE(c) (((c) >> 16) & 0x7F)   /* (n + 1) * 0.25 dB      */
#define HDA_AMP_MUTE         (1u << 31)             /* has a mute switch      */

struct hda_widget {
    uint8_t  type;                  /* HDA_WIDGET_*; 0xFF: no widget here     */
    uint8_t  connection_count;      /* in `connections` (we keep 16 at most)  */
    uint8_t  connections[HDA_MAX_CONNECTIONS];      /* NIDs feeding it        */
    uint32_t caps;                  /* audio widget capabilities              */
    uint32_t pin_caps;              /* pins only                              */
    uint32_t config;                /* pins only: configuration default       */
    uint32_t in_amp_caps;           /* resolved: its own, or the group's      */
    uint32_t out_amp_caps;
};

/* An amplifier: on widget `nid`, the output amp or input amp `index`. */
struct hda_amp {
    uint8_t  nid;                   /* 0 = none                               */
    bool     input;
    uint8_t  index;                 /* input amps: which input                */
    uint32_t caps;
};

/* A route from an output pin back to a DAC. nodes[0] is the pin,
 * nodes[length - 1] the DAC; select[i] is the position in nodes[i]'s
 * connection list of nodes[i + 1]. */
struct hda_path {
    uint8_t  nodes[HDA_PATH_MAX];
    uint8_t  select[HDA_PATH_MAX];
    uint8_t  length;
    uint8_t  device;                /* HDA_DEVICE_* of the pin                */
    uint8_t  port;                  /* HDA_PORT_* of the pin                  */
    bool     can_sense;             /* we can see a plug in the jack          */
    struct hda_amp volume;          /* the amp the volume goes to (nid 0: none) */
};

/* Where we can record from (hda_find_inputs). */
enum hda_input_kind {
    HDA_INPUT_MIC_JACK = 1,         /* a microphone (or headset) jack         */
    HDA_INPUT_INTERNAL_MIC,         /* a built-in microphone wired to the codec */
    HDA_INPUT_LINE_IN,              /* a line-in (or aux) socket              */
};

/* A route from an ADC to an input pin - the other way round from a
 * hda_path: nodes[0] is the ADC (the audio input converter), nodes[length
 * - 1] the pin; select[i] is the position in nodes[i]'s connection list of
 * nodes[i + 1] (what SET_CONN_SELECT and an input amp's index name). */
struct hda_input {
    uint8_t  nodes[HDA_PATH_MAX];
    uint8_t  select[HDA_PATH_MAX];
    uint8_t  length;
    uint8_t  kind;                  /* enum hda_input_kind                    */
    bool     can_sense;             /* we can see a plug in the jack          */
    bool     codec_dmic;            /* a digital microphone on the codec      */
    bool     stereo;                /* the ADC delivers two channels          */
    struct hda_amp gain;            /* where the mic mute goes (nid 0: none)  */
    struct hda_amp boost;           /* the pin's input amp: mic boost (0: none) */
};

struct hda_codec {
    uint8_t  address;               /* 0..14 on the link                      */
    bool     dead;                  /* stopped answering: no more commands   */
    uint32_t vendor_id;             /* 0x10EC0257 = Realtek ALC257            */
    uint8_t  afg;                   /* the audio function group (0: none)     */
    uint8_t  first_nid, last_nid;   /* its widgets                            */
    uint32_t afg_in_amp_caps, afg_out_amp_caps;     /* defaults for widgets  */
    struct hda_widget widgets[HDA_MAX_NODES];       /* by NID                 */
    struct hda_path paths[HDA_MAX_PATHS];           /* best first             */
    size_t   path_count;
    struct hda_input inputs[HDA_MAX_INPUTS];        /* best first             */
    size_t   input_count;
    bool     jacks_checked;         /* hda_codec_apply_jacks ran once         */
    bool     headphones;            /* ...for headphones plugged in           */
    char     name[48];
};

/* ---- hda_codec.c: pure functions (no hardware; tested with made-up codecs) -- */

/* Find the outputs worth playing on, best first: built-in speakers, then
 * headphones, then line outs - analog ones only (HDMI and S/PDIF need far
 * more work). Paths that would need a widget set two different ways are
 * left out. Fills codec->paths; returns how many. */
size_t hda_find_paths(struct hda_codec *codec);

/* The gain step for volume 0..100 on an amp with these caps: 100 is 0 dB
 * (or the top), and each percent below takes off the same number of dB,
 * down to about -48 dB at 1 %. Volume 0 is the lowest step (and muted). */
unsigned hda_volume_to_gain(uint32_t amp_caps, unsigned volume);

/* Find where to record from, best first: a microphone jack, then a
 * built-in microphone wired to the codec, then line in (analog ADCs
 * only). Fills codec->inputs; returns how many. Which one records is
 * chosen when a recording starts (a plugged-in jack first). */
size_t hda_find_inputs(struct hda_codec *codec);
/* "Microphone jack", "Built-in microphone", "Line in". */
const char *hda_input_name(unsigned kind);
/* The gain step nearest to `db` decibels on an amp with these caps (a
 * mic boost: +20 dB), never above the top. 0 for a fixed amp. */
unsigned hda_gain_for_db(uint32_t amp_caps, unsigned db);
/* The bias voltage to give a microphone pin with these pin caps, as the
 * pin control's bits 2:0: 80 %, else 100 %, else 50 %, else none (0). */
unsigned hda_mic_vref(uint32_t pin_caps);

/* "Realtek ALC257", "QEMU HDA codec", "NVIDIA HDMI", ... */
void hda_codec_name(uint32_t vendor_id, char *out, size_t size);
/* "Speaker", "Headphones", "Line out". */
const char *hda_device_name(unsigned device);

/* ---- hda.c: is the output stream healthy? (pure; tested) ---------------- */

/*
 * The stream's status register and its position, looked at on every pass
 * of the mixer (every ~5 ms while it plays): a FIFO error (FIFOE: the
 * controller could not fetch samples in time), a descriptor error (DESE:
 * it could not read the buffer list), or LPIB standing still for
 * HDA_STALL_MS while the stream should run, mean the stream is broken.
 * A look more than HDA_STALL_UNSURE_MS after the last change can't judge
 * a still LPIB (it may have gone round the whole ring meanwhile): it only
 * starts the clock again.
 */
#define HDA_SD_STS_FIFOE     (1u << 3)
#define HDA_SD_STS_DESE      (1u << 4)
#define HDA_STALL_MS         50
#define HDA_STALL_UNSURE_MS  500

struct hda_stream_watch {
    uint32_t last_lpib;
    uint64_t changed_ns;            /* when last_lpib was first seen          */
    uint64_t looked_ns;             /* the previous look                      */
};

enum hda_stream_health {
    HDA_STREAM_OK,
    HDA_STREAM_FIFO_ERROR,
    HDA_STREAM_DESCRIPTOR_ERROR,
    HDA_STREAM_STALLED,
};

/* Start watching (the stream was just started). */
void hda_stream_watch_start(struct hda_stream_watch *w, uint64_t now_ns);
enum hda_stream_health hda_stream_check(struct hda_stream_watch *w, uint8_t status,
                                        uint32_t lpib, uint64_t now_ns);

/* ---- hda_codec.c: talking to a codec (through hda.c's command path) ---- */

struct hda_controller;

/* Send one verb, get the answer. False if the codec doesn't answer. */
bool hda_command(struct hda_controller *c, struct hda_codec *codec, uint8_t nid,
                 uint32_t verb, uint32_t *response);

/* Tests (pci_msi_test.c): the controller in use, and its interrupt. */
struct hda_interrupt_info {
    bool     present;
    bool     irq;               /* answers arrive by interrupt               */
    int      mode;              /* enum pci_msi_mode                         */
    uint64_t interrupts;
    uint64_t verbs;             /* sent through the command ring             */
    uint64_t waits;             /* times a verb's answer was slept for       */
};
void hda_test_interrupt_info(struct hda_interrupt_info *out);

/* Tests (hda_test.c): a controller whose registers and command rings are
 * plain RAM, the test playing the codecs - to check how answers are
 * matched to verbs. new: NULL without memory. push: an answer `value`
 * with `extra` (bits 3:0 the codec's address, bit 4 unsolicited) lands
 * in the RIRB, as the controller would write it. */
struct hda_controller *hda_test_controller_new(void);
void hda_test_controller_free(struct hda_controller *c);
bool hda_test_ring_command(struct hda_controller *c, uint32_t command, uint32_t *response);
void hda_test_rirb_push(struct hda_controller *c, uint32_t value, uint32_t extra);
uint64_t hda_test_stray_answers(const struct hda_controller *c);
/* K1193 tests: commands made slow (every one, or only the 12-bit verb
 * `verb_id`; 0 ms: off), the most inside the driver at once since, and a
 * harmless command to the playing codec (true: the right answer). */
void     hda_test_slow_verbs(uint32_t ms, uint32_t verb_id);
bool     hda_test_slow_verbs_disarm(void);          /* ktest_knobs.c */
int      hda_test_most_verbs_at_once(void);
struct audio_device;
bool     hda_test_ask_vendor(struct audio_device *d);

/* Read the codec's widget graph (and name). False: not an audio codec, or
 * it stopped answering. */
bool hda_codec_probe(struct hda_controller *c, struct hda_codec *codec);
/* Power up, route and unmute every path in codec->paths, with the DACs
 * listening to stream `tag` in 48 kHz 16-bit stereo. */
void hda_codec_setup(struct hda_controller *c, struct hda_codec *codec, unsigned tag);
/* Put volume 0..100 and mute on every path's volume amp (if it has one). */
void hda_codec_set_volume(struct hda_controller *c, struct hda_codec *codec,
                          unsigned volume, bool muted);
/* The headphone jacks (K1193), in two steps. sense: are headphones
 * plugged in (*headphones)? False when no jack can tell. Only codec
 * commands (hda_command's own lock), no change: callable without the
 * audio layer's lock. apply: switch the speakers off while headphones are
 * plugged in, on otherwise (nothing sent when that is so already); with
 * the audio layer's lock. */
bool hda_codec_sense_jacks(struct hda_controller *c, struct hda_codec *codec, bool *headphones);
void hda_codec_apply_jacks(struct hda_controller *c, struct hda_codec *codec, bool headphones);
/* The input side (docs/AUDIO.md "The microphone"). setup_input routes
 * `in` (pin on with its bias, selectors, amps at 0 dB, the boost) and
 * points its ADC at stream `tag` in 48 kHz 16-bit (stereo if the ADC is).
 * stop_input points the ADC at no stream and turns the pin's input off.
 * input_present: is something plugged into its jack (false for a pin
 * that can't tell). input_mute: the mic mute, on the ADC's amp. */
void hda_codec_setup_input(struct hda_controller *c, struct hda_codec *codec,
                           const struct hda_input *in, unsigned tag);
void hda_codec_stop_input(struct hda_controller *c, struct hda_codec *codec,
                          const struct hda_input *in);
bool hda_codec_input_present(struct hda_controller *c, struct hda_codec *codec,
                             const struct hda_input *in);
void hda_codec_input_mute(struct hda_controller *c, struct hda_codec *codec,
                          const struct hda_input *in, bool muted);

/* ---- hda_report.c: the microphone report (`audio report`; pure) ------- */

/* What the codec offers for recording, in words: every pin that can take
 * input (its configuration default decoded), every ADC and what feeds it,
 * and the input paths found. Appends to out (always ended). */
void hda_report_codec(const struct hda_codec *codec, char *out, size_t size);

/* What the firmware's NHLT table (Intel's "Non-HD Audio Link Table")
 * says about microphones that bypass the HD Audio codec: digital
 * microphones on the audio DSP's PDM link (Intel SST/SOF), and I2S (SSP)
 * devices. Hostile input: every length is checked. */
struct hda_nhlt_summary {
    bool     valid;                 /* the table could be read whole          */
    unsigned endpoints;             /* as many as could be read               */
    unsigned dmic_capture;          /* PDM (digital microphone) endpoints     */
    unsigned ssp;                   /* I2S/SSP endpoints                      */
    unsigned hda;                   /* HD Audio link endpoints                */
    unsigned dmic_mics;             /* microphones in the DMIC arrays (0: not said) */
};
void hda_nhlt_parse(const uint8_t *table, uint32_t length, struct hda_nhlt_summary *out);

/* Read back an amp's left gain and mute (tests). False: no answer. */
bool hda_codec_read_amp(struct hda_controller *c, struct hda_codec *codec,
                        const struct hda_amp *amp, unsigned *gain, bool *muted);

#endif
