/*
 * fuzz_hda_codec.c - fuzz the HD Audio codec walk (drivers/audio/
 * hda_codec.c): reading a codec's widget graph, choosing the outputs,
 * setting them up, the volume and the headphone jack.
 *
 * Everything a codec says comes back as answers to verbs, and a codec -
 * a broken one, or a device made to attack the kernel - can say anything.
 * The fake codec here answers each (node, verb) from the input: the answer
 * is the input's 32-bit word at a place chosen by the node and the verb,
 * so the same question gets the same answer, as from a real codec, and a
 * small input describes a whole graph. Input byte 0: after how many verbs
 * the codec stops answering (0: never).
 *
 * Checked: every path chosen is inside the graph - nodes inside the node
 * range and present, each step's input selector inside its connection
 * list, lengths inside their arrays - and nothing reads or writes outside
 * the codec structure (AddressSanitizer).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "drivers/audio/hda.h"

static const uint8_t *answers;
static size_t answer_words;
static unsigned verbs_left;             /* 0: unlimited                      */
static bool limited;

bool hda_command(struct hda_controller *c, struct hda_codec *codec, uint8_t nid,
                 uint32_t verb, uint32_t *response)
{
    (void)c;
    if (codec->dead)
        return false;
    if (limited && verbs_left-- == 0) {
        codec->dead = true;             /* as hda.c marks a silent codec */
        return false;
    }
    if (answer_words == 0) {
        *response = 0;
        return true;
    }
    size_t i = ((size_t)nid * 131u + (verb >> 8) * 17u + (verb & 0xFF)) % answer_words;
    const uint8_t *w = answers + 4 * i;
    *response = (uint32_t)w[0] | (uint32_t)w[1] << 8 | (uint32_t)w[2] << 16 |
                (uint32_t)w[3] << 24;
    return true;
}

static void check_paths(const struct hda_codec *codec)
{
    if (codec->path_count > HDA_MAX_PATHS)
        abort();
    for (size_t p = 0; p < codec->path_count; p++) {
        const struct hda_path *path = &codec->paths[p];
        if (path->length < 2 || path->length > HDA_PATH_MAX)
            abort();
        for (unsigned k = 0; k < path->length; k++) {
            uint8_t nid = path->nodes[k];
            if (nid < codec->first_nid || nid > codec->last_nid || nid >= HDA_MAX_NODES ||
                codec->widgets[nid].type == 0xFF)
                abort();
            if (k + 1 < path->length) {
                const struct hda_widget *w = &codec->widgets[nid];
                if (path->select[k] >= w->connection_count ||
                    w->connections[path->select[k]] != path->nodes[k + 1])
                    abort();
            }
        }
        if (codec->widgets[path->nodes[0]].type != HDA_WIDGET_PIN ||
            codec->widgets[path->nodes[path->length - 1]].type != HDA_WIDGET_OUTPUT)
            abort();
        if (path->volume.nid != 0 && path->volume.nid >= HDA_MAX_NODES)
            abort();
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 1)
        return 0;
    limited = data[0] != 0;
    verbs_left = (unsigned)data[0] * 8;
    size_t words = (size - 1) / 4;
    uint8_t *copy = malloc(words * 4 + 1);
    if (copy == NULL)
        return 0;
    memcpy(copy, data + 1, words * 4);
    answers = copy;
    answer_words = words;

    struct hda_codec *codec = calloc(1, sizeof *codec);
    if (codec == NULL) {
        free(copy);
        return 0;
    }
    codec->address = 0;
    if (hda_codec_probe(NULL, codec)) {
        hda_find_paths(codec);
        check_paths(codec);
        hda_codec_setup(NULL, codec, 1);
        hda_codec_set_volume(NULL, codec, 0, false);
        hda_codec_set_volume(NULL, codec, 57, false);
        hda_codec_set_volume(NULL, codec, 100, true);
        /* The jack's two halves (K1193: sensed without the mixer's lock,
         * applied under it), twice: the first time and a repeat. */
        for (int round = 0; round < 2; round++) {
            bool headphones = false;
            if (hda_codec_sense_jacks(NULL, codec, &headphones))
                hda_codec_apply_jacks(NULL, codec, headphones);
        }
        if (codec->path_count > 0) {
            unsigned gain;
            bool muted;
            hda_codec_read_amp(NULL, codec, &codec->paths[0].volume, &gain, &muted);
        }
        if (memchr(codec->name, '\0', sizeof codec->name) == NULL)
            abort();
    }
    for (unsigned v = 0; v <= 100; v += 33)
        (void)hda_volume_to_gain(v * 0x01010101u, v);
    free(codec);
    free(copy);
    return 0;
}
