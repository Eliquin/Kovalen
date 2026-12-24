/*
 * page_microphone.c - Microphone (under Privacy & Security): the one
 * switch for every recording, and the apps that asked to record, with
 * the answer the person gave each.
 *
 * Who may record is the kernel's (abi/audio.h THE MICROPHONE; docs/
 * AUDIO.md): a program asks once (AUDIO_MIC_ASK), the person answers in
 * the system's question window (portalk mic), and the answer is kept per
 * account and app in the security store, where no program can write.
 * This page only ever narrows it:
 *
 *   Turn off  the app may not record any more (AUDIO_MIC_SET deny); a
 *             recording it has open ends at once
 *   Forget    the answer goes (AUDIO_MIC_SET forget): the app is asked
 *             again the next time it wants to record
 *   Mute      every recording hears silence (AUDIO_MIC_MUTE), the
 *             streams stay open; the indicator still shows who records
 *
 * Allowing is not here on purpose: only the question window allows, when
 * the app itself asks, so that the person sees who wants it and why at
 * the moment it matters. The page is the person's alone (person_only):
 * an agent may read it but not change it (and has no SYS_AUDIO at all).
 */
#include "settingsapp.h"

enum { ID_MUTE = 1, ID_TURN_OFF, ID_FORGET };

static struct {
    bool  known;                        /* the kernel answered             */
    int   error;                        /* why it didn't                   */
    struct audio_mic_info info;
    struct audio_mic_app apps[AUDIO_MIC_APPS_MAX];
    size_t count;
} mic;

static void refresh(void)
{
    int err = audio_mic_info(&mic.info);
    long n = err < 0 ? err : audio_mic_apps(mic.apps, AUDIO_MIC_APPS_MAX);
    mic.known = err == 0 && n >= 0;
    mic.error = err < 0 ? err : n < 0 ? (int)n : 0;
    mic.count = n > 0 ? ((size_t)n < AUDIO_MIC_APPS_MAX ? (size_t)n : AUDIO_MIC_APPS_MAX) : 0;
    mic.info.source[sizeof mic.info.source - 1] = '\0';
    for (size_t i = 0; i < mic.count; i++)
        mic.apps[i].subject[sizeof mic.apps[i].subject - 1] = '\0';
}

static void enter(void)
{
    refresh();
}

static bool tick(void)
{
    struct audio_mic_info before = mic.info;
    size_t count = mic.count;
    struct audio_mic_app first = count > 0 ? mic.apps[0] : (struct audio_mic_app){ 0 };
    refresh();
    return memcmp(&before, &mic.info, sizeof before) != 0 || count != mic.count ||
           (count > 0 && memcmp(&first, &mic.apps[0], sizeof first) != 0) ||
           mic.count > 1;               /* cheap to redraw; the list may have moved */
}

/* "Recorder (app)", "sometool (system program)", "/home/ana/rec". */
static void subject_words(const char *s, char *out, size_t size)
{
    if (strncmp(s, "app:", 4) == 0)
        snprintf(out, size, "%s (installed app)", s + 4);
    else if (strncmp(s, "bin:", 4) == 0)
        snprintf(out, size, "%s (system program)", s + 4);
    else if (strncmp(s, "path:", 5) == 0)
        snprintf(out, size, "%s", s + 5);
    else
        snprintf(out, size, "%s", s);
}

static void view(kui_ui *ui)
{
    bool present = mic.known && (mic.info.flags & AUDIO_MIC_PRESENT);
    bool muted = (mic.info.flags & AUDIO_MIC_MUTED) != 0;
    char line[128];
    if (!mic.known)
        snprintf(line, sizeof line, "Kovalen could not say: %s", error_name(mic.error));
    else if (!present)
        strlcpy(line, "No microphone this computer can record from", sizeof line);
    else if (mic.info.flags & AUDIO_MIC_BROKEN)
        strlcpy(line, "The microphone failed; it works again after a restart", sizeof line);
    else if (muted)
        strlcpy(line, "Muted: apps that record hear silence", sizeof line);
    else if (mic.info.streams > 0)
        snprintf(line, sizeof line, "Recording now (%u stream%s): %s", mic.info.streams,
                 mic.info.streams == 1 ? "" : "s", mic.info.source);
    else
        snprintf(line, sizeof line, "On: %s", mic.info.source);
    part_hero(ui, ICON_SOUND, "Microphone", line,
              !present || (mic.info.flags & AUDIO_MIC_BROKEN) ? DOT_GREY
              : muted ? DOT_WARNING : DOT_GOOD);

    part_heading(ui, "Microphone");
    part_card_open(ui, "microphone");
    part_switch(ui, "Mute the microphone",
                "Every app that records hears silence until you switch it back", ID_MUTE, muted,
                present);
    part_close(ui);

    part_heading(ui, "Apps");
    part_card_open(ui, "apps");
    if (mic.count == 0) {
        part_value(ui, "No app has asked yet",
                   "An app asks the first time it wants to record", "");
    }
    bool many_accounts = false;
    for (size_t i = 1; i < mic.count; i++)
        many_accounts |= mic.apps[i].uid != mic.apps[0].uid;
    for (size_t i = 0; i < mic.count; i++) {
        const struct audio_mic_app *a = &mic.apps[i];
        bool allowed = (a->flags & AUDIO_MIC_APP_ALLOWED) != 0;
        char label[80], detail[96];
        subject_words(a->subject, label, sizeof label);
        char account[24] = "";
        if (many_accounts)                      /* root sees every account's */
            snprintf(account, sizeof account, " (account %u)", a->uid);
        snprintf(detail, sizeof detail, "%s%s%s", allowed ? "Allowed" : "Not allowed",
                 (a->flags & AUDIO_MIC_APP_IN_USE) ? " - recording now" : "", account);
        if (i > 0)
            part_line(ui);
        part_row_open(ui, label, detail);
        if (allowed)
            part_button(ui, "Turn off", ID_TURN_OFF, (int)i, PART_NORMAL, true);
        part_button(ui, "Forget", ID_FORGET, (int)i, PART_NORMAL, true);
        part_close(ui);
    }
    part_close(ui);
    part_note(ui, "Apps ask the first time they want to record, in a window of the system's; "
                  "only that window allows. Turn off ends an app's recording at once. Forget "
                  "means it is asked again. Whenever any app records, a pill at the top of the "
                  "screen says which, and stops it with one click.");
}

static void set_app(size_t i, bool deny)
{
    if (i >= mic.count)
        return;
    char words[80];
    subject_words(mic.apps[i].subject, words, sizeof words);
    int err = audio_mic_set(mic.apps[i].subject, deny, mic.apps[i].uid);
    if (err == -EPERM)
        app_toast(true, "Only the person logged in may change %s, in Settings started from "
                  "the desktop.", words);
    else if (err < 0)
        app_toast(true, "%s could not be changed: %s.", words, error_name(err));
    else
        app_toast(false, deny ? "%s may not record any more." : "%s will be asked again.",
                  words);
    refresh();
}

static void update(int id, int choice, const struct kui_msg *m)
{
    switch (id) {
    case ID_MUTE: {
        int err = audio_mic_mute(m->value != 0);
        if (err == -EPERM)
            app_toast(true, "Only the person logged in may turn the microphone back on, in "
                      "Settings started from the desktop.");
        else if (err < 0)
            app_toast(true, "The microphone could not be switched: %s.", error_name(err));
        refresh();
        break;
    }
    case ID_TURN_OFF:
        if (choice >= 0)
            set_app((size_t)choice, true);
        break;
    case ID_FORGET:
        if (choice >= 0)
            set_app((size_t)choice, false);
        break;
    default:
        break;
    }
}

const struct page page_microphone = {
    .name = "Microphone",
    .key = "privacy/microphone",
    .aliases = "microphone|mic",
    .keywords = "Mute=Microphone|Mute the microphone|Recording=Apps|Record=Apps|"
                "Permissions=Apps|Turn off=Apps|Forget=Apps|Mic=Microphone",
    .icon = ICON_SOUND,
    .enter = enter,
    .view = view,
    .update = update,
    .tick = tick,
    .person_only = true,
};
