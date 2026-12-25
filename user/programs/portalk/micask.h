/*
 * micask.h - the person's answer to "may this program record?" (abi/
 * audio.h THE MICROPHONE, AUDIO_MIC_ASK; docs/AUDIO.md "Who may record")
 * and to "may this program use the camera?" (abi/camera.h, CAMERA_ASK;
 * docs/CAMERA.md): the same window and the same rules, its words naming
 * the device (micask.camera). A camera question comes as a struct
 * camera_question, laid out exactly as audio_mic_question (checked
 * below), and is answered with CAMERA_ALLOW/DENY/NOT_NOW - the same
 * numbers as the microphone's.
 *
 * A program asked for the microphone; the desktop starts `portalk mic
 * QUESTION` for it, as the person, and this window shows the question:
 * which program (its name and the subject the kernel tells it by - the
 * installed app, the system program or the path: what the answer will be
 * remembered for), that it wants to record sound, and where to change it
 * later. Allow, Don't allow, or close the window (nothing remembered: the
 * program may ask again after a quiet time - AUDIO_MIC_NOT_NOW).
 *
 * As for agents' questions (agentask.h, K486): Allow is not live for
 * MICASK_ARM_MS after the window is really in front of the person, and
 * goes dead again while it isn't, so a click or Enter meant for
 * something else can't allow a recording. Only the person's own input
 * counts (KUI_SOURCE_PERSON): no agent action and no program message
 * answers. The kernel takes the answer only from /bin/portalk started by
 * the session's desktop (syscall_audio.c), never from the asking program.
 *
 * The model knows nothing of the window protocol: answering goes through
 * micask.answer, so `portalk --selftest` runs it headless.
 */
#ifndef PORTALK_MICASK_H
#define PORTALK_MICASK_H

#include "kovalen.h"
#include "kui/kui.h"
#include "app_catalog.h"

enum {
    MIC_MSG_ALLOW = 1,
    MIC_MSG_DENY,
    MIC_MSG_LATER,          /* the window's X and Esc: not now              */
    MIC_MSG_ARM,            /* the timer: Allow goes live                   */
    MIC_MSG_CLOSE,          /* after an answer that couldn't be given       */
    MIC_MSG_SHOWN,          /* kui: the window is in front (1) or not (0)   */
};

#define MICASK_ARM_MS   1000
#define MICASK_WIDTH    480
#define MICASK_HEIGHT   300

_Static_assert(sizeof(struct camera_question) == sizeof(struct audio_mic_question) &&
               offsetof(struct camera_question, subject) ==
                   offsetof(struct audio_mic_question, subject) &&
               offsetof(struct camera_question, program) ==
                   offsetof(struct audio_mic_question, program) &&
               CAMERA_SUBJECT_MAX == AUDIO_MIC_SUBJECT_MAX,
               "a camera question reads as a microphone question");
_Static_assert(CAMERA_ALLOW == AUDIO_MIC_ALLOW && CAMERA_DENY == AUDIO_MIC_DENY &&
               CAMERA_NOT_NOW == AUDIO_MIC_NOT_NOW, "the same answers");

struct micask {
    bool     camera;                    /* the camera's question (kept by init) */
    /* The installed apps, for the headline's name (kept by init; NULL:
     * none, the installed name; app_catalog.h, K670). */
    const struct app_catalog *catalog;
    struct audio_mic_question q;        /* what the kernel holds          */
    char     name[64];                  /* the subject's shown name ("Recorder"):
                                         * the headline's and the window title's */
    char     who[96];                   /* "\"recorder\" wants to use the mic..." */
    char     kind[96];                  /* what the subject means          */
    bool     armed;
    int      arm_timer;
    bool     over;
    int      result;                    /* the answer's                    */
    char     info[160];                 /* why it couldn't be, or ""       */
    int (*answer)(uint32_t question, unsigned how);
};

void micask_init(struct micask *m, const struct audio_mic_question *q);
void micask_view(kui_ui *ui, const void *state, void *user);
void micask_update(kui_app *app, void *state, const struct kui_msg *msg, void *user);

/* The window's title ("Microphone - Recorder"): the subject's shown
 * name, never the program's own. */
void micask_window_title(const struct micask *m, char *out, size_t size);

#endif
