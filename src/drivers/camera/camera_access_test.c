/*
 * camera_access_test.c - KTESTs for who may use the camera
 * (camera_access.c on security/device_access.c; abi/camera.h "WHO MAY
 * USE THE CAMERA") and the camera switch (camera.c).
 *
 * The rules are the microphone's code (device_access.c) with the
 * camera's own store, words and limits, so these check that the camera
 * instance says the camera's words, keeps its own answers apart from the
 * microphone's, reads its own file header, and that the switch is kept
 * across a reload, damaged reads as off, and turning off ends the rule.
 */
#include "test/ktest.h"
#include "drivers/camera/camera.h"
#include "drivers/camera/camera_access.h"
#include "drivers/audio/mic_access.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "security/security.h"
#include "lib/kprintf.h"
#include "abi/file.h"
#include "mm/kheap.h"
#include "sched/thread.h"

static uint32_t camera_question_for(uint32_t uid, const char *subject)
{
    struct camera_question q[CAMERA_QUESTIONS_MAX];
    size_t n = cam_questions(0, q, CAMERA_QUESTIONS_MAX);
    for (size_t i = 0; i < n && i < CAMERA_QUESTIONS_MAX; i++)
        if (q[i].uid == uid && strcmp(q[i].subject, subject) == 0)
            return q[i].id;
    return 0;
}

KTEST(camera_rules_follow_the_persons_answers_apart_from_the_microphones)
{
    cam_test_reset(false);
    mic_test_reset(false);
    char rule[96];
    uint32_t quiet;
    KCHECK_EQ(cam_access(0, "bin:anything", &quiet, rule, sizeof rule), CAMERA_ACCESS_ALLOWED);
    KCHECK_EQ(cam_access(5, "bin:netk", &quiet, rule, sizeof rule), CAMERA_ACCESS_REFUSED);
    KCHECK_EQ(cam_ask(5, "bin:netk", 1, "netk"), -EPERM);
    KCHECK_EQ(cam_access(1000, "app:cameraapp", &quiet, rule, sizeof rule),
              CAMERA_ACCESS_NOT_ASKED);
    KCHECK_EQ(cam_ask(1000, "app:cameraapp", 42, "cameraapp"), 0);
    uint32_t id = camera_question_for(1000, "app:cameraapp");
    KCHECK(id != 0);
    struct camera_question q[CAMERA_QUESTIONS_MAX];
    KCHECK_EQ(cam_questions(1001, q, CAMERA_QUESTIONS_MAX), 0);
    KCHECK_EQ(cam_answer(id, CAMERA_ALLOW, 1001, NULL), -EPERM);
    KCHECK_EQ(cam_answer(id, CAMERA_ALLOW, 1000, NULL), 0);
    KCHECK(cam_allowed_now(1000, "app:cameraapp"));
    /* The camera's yes is not the microphone's. */
    KCHECK(!mic_allowed_now(1000, "app:cameraapp"));
    struct audio_mic_question mq[AUDIO_MIC_QUESTIONS_MAX];
    KCHECK_EQ(mic_questions(0, mq, AUDIO_MIC_QUESTIONS_MAX), 0);
    /* Settings: deny (with the camera's words), then forget. */
    KCHECK_EQ(cam_set(1000, "app:cameraapp", true, true), 0);
    KCHECK_EQ(cam_access(1000, "app:cameraapp", &quiet, rule, sizeof rule),
              CAMERA_ACCESS_DENIED);
    KCHECK(strstr(rule, "Camera") != NULL);
    KCHECK_EQ(cam_set(1000, "app:cameraapp", false, true), 0);
    KCHECK_EQ(cam_access(1000, "app:cameraapp", &quiet, rule, sizeof rule),
              CAMERA_ACCESS_NOT_ASKED);
    struct camera_app apps[4];
    KCHECK_EQ(cam_apps(1000, apps, 4, NULL), 0);
    cam_test_reset(false);
    mic_test_reset(false);
}

/* The camera's file as it is now: its rows into out, how many in *count. */
static bool camera_file_rows(struct devaccess_entry *out, size_t max, size_t *count)
{
    void *data = NULL;
    size_t size = 0;
    *count = 0;
    if (security_store_read(CAMERA_STORE_NAME, DEVACCESS_STORE_MAX, &data, &size) != 0)
        return false;
    bool ok = cam_parse(data, size, out, max, count) == 0;
    kfree(data);
    return ok;
}

/* K669 for the camera's store (the same code as the microphone's): the
 * person's answer and Settings changes are in the file when the call
 * returns, a program denying itself is paced, a no-op writes nothing. */
KTEST(camera_store_writes_the_persons_changes_at_once)
{
    cam_test_reset(true);
    char path[FILE_PATH_MAX];
    if (!security_store_path(path)) {
        kprintf("  SKIPPED: no security store in this run\n");
        cam_test_reset(false);
        return;
    }
    struct devaccess_entry read[4];
    size_t count = 0;
    KCHECK_EQ(cam_ask(1000, "app:cameraapp", 42, "cameraapp"), 0);
    uint64_t before = cam_test_writes();
    KCHECK_EQ(cam_answer(camera_question_for(1000, "app:cameraapp"), CAMERA_ALLOW, 1000, NULL), 0);
    KCHECK_EQ(cam_test_writes() - before, 1);
    KCHECK(!cam_test_save_pending());
    KCHECK(camera_file_rows(read, 4, &count));
    KCHECK(count == 1 && read[0].allowed);
    /* The program denies itself: paced - waiting, not written yet (the
     * answer's write was just now). */
    before = cam_test_writes();
    KCHECK_EQ(cam_set(1000, "app:cameraapp", true, false), 0);
    KCHECK_EQ(cam_set(1000, "app:cameraapp", true, false), 0);       /* no-op */
    KCHECK(cam_test_writes() - before <= 1);
    for (int i = 0; i < 250 && cam_test_save_pending(); i++)
        thread_sleep_ms(20);
    KCHECK(!cam_test_save_pending());
    KCHECK_EQ(cam_test_writes() - before, 1);
    KCHECK(camera_file_rows(read, 4, &count));
    KCHECK(count == 1 && !read[0].allowed);
    /* Denied already, by the person: nothing written. */
    before = cam_test_writes();
    KCHECK_EQ(cam_set(1000, "app:cameraapp", true, true), 0);
    KCHECK_EQ(cam_test_writes() - before, 0);
    KCHECK(!cam_test_save_pending());
    /* Forgotten in Settings: at once; the file is left empty. */
    KCHECK_EQ(cam_set(1000, "app:cameraapp", false, true), 0);
    KCHECK_EQ(cam_test_writes() - before, 1);
    KCHECK(camera_file_rows(read, 4, &count));
    KCHECK_EQ(count, 0);
    cam_test_reset(false);
}

KTEST(camera_store_has_its_own_header_and_refuses_the_microphones)
{
    struct devaccess_entry in[2] = {
        { true, true, 1000, "app:cameraapp" },
        { true, false, 1001, "bin:sometool" },
    };
    char text[256];
    size_t n = cam_format(in, 2, text, sizeof text);
    KCHECK(n > 0 && n < sizeof text);
    KCHECK_STR_EQ(text, "kovalen camera v1\n"
                        "allow 1000 app:cameraapp\n"
                        "deny 1001 bin:sometool\n"
                        "end\n");
    struct devaccess_entry out[4];
    size_t count = 0;
    KCHECK_EQ(cam_parse(text, n, out, 4, &count), 0);
    KCHECK_EQ(count, 2);
    KCHECK_STR_EQ(out[0].subject, "app:cameraapp");
    KCHECK(out[0].allowed && !out[1].allowed);
    /* The microphone's file is not the camera's, nor a cut one. */
    static const char mic_file[] = "kovalen microphone v1\nallow 1000 app:cameraapp\nend\n";
    KCHECK_EQ(cam_parse(mic_file, sizeof mic_file - 1, out, 4, &count), -EINVAL);
    KCHECK_EQ(cam_parse(text, n - 4, out, 4, &count), -EINVAL);
}

KTEST(camera_switch_turns_off_for_everyone_and_is_kept)
{
    camera_test_switch_persist(false);
    KCHECK(!camera_is_off());
    KCHECK_EQ(camera_set_off(true), 0);
    KCHECK(camera_is_off());
    struct camera_info info;
    memset(&info, 0, sizeof info);
    camera_state(&info);
    KCHECK(info.flags & CAMERA_OFF);
    /* Off: even root's (the kernel's) open is refused, with no camera to
     * reach at all. */
    struct camera_who who;
    camera_who_of(NULL, &who);
    struct camera_config want = { 0 };
    struct kobject *s = NULL;
    KCHECK_EQ(camera_open(&who, &want, &s), -EACCES);
    KCHECK_EQ(camera_set_off(false), 0);
    KCHECK(!camera_is_off());
    /* Kept: written to the store, read back after a reload; a damaged
     * file reads as off (fails closed). */
    char path[FILE_PATH_MAX];
    if (!security_store_path(path)) {
        kprintf("  SKIPPED (the kept part): no security store in this run\n");
        camera_test_switch_persist(true);
        return;
    }
    camera_test_switch_persist(true);
    KCHECK_EQ(camera_set_off(true), 0);
    camera_test_switch_persist(true);           /* forget it: read the file again */
    KCHECK(camera_is_off());
    KCHECK_EQ(camera_set_off(false), 0);
    camera_test_switch_persist(true);
    KCHECK(!camera_is_off());
    KCHECK_EQ(security_store_replace("camera-switch", "of", 2), 0);
    camera_test_switch_persist(true);
    KCHECK(camera_is_off());
    KCHECK_EQ(camera_set_off(false), 0);
    camera_test_switch_persist(true);
    KCHECK(!camera_is_off());
}

/* A review found that a store whose switch can't be read (an I/O error,
 * not "no file") left the camera on although the person had turned it
 * off. It fails closed now: off, and said why, until the read works. */
KTEST(camera_switch_that_cant_be_read_keeps_the_camera_off)
{
    char path[FILE_PATH_MAX];
    if (!security_store_path(path)) {
        kprintf("  SKIPPED: no security store in this run\n");
        return;
    }
    camera_test_switch_persist(true);
    KCHECK_EQ(camera_set_off(false), 0);        /* the person said on */
    camera_test_switch_read_fault(-EIO);
    KCHECK(camera_is_off());
    struct camera_info info;
    memset(&info, 0, sizeof info);
    camera_state(&info);
    KCHECK(info.flags & CAMERA_OFF);
    KCHECK(info.flags & CAMERA_SWITCH_UNREAD);
    struct camera_who who;
    camera_who_of(NULL, &who);
    struct camera_config want = { 0 };
    struct kobject *s = NULL;
    KCHECK_EQ(camera_open(&who, &want, &s), -EACCES);
    /* Still failing: still off, asked again each time. */
    KCHECK(camera_is_off());
    /* The read works again: what the store says ("on") decides. */
    camera_test_switch_read_fault(0);
    KCHECK(!camera_is_off());
    memset(&info, 0, sizeof info);
    camera_state(&info);
    KCHECK(!(info.flags & (CAMERA_OFF | CAMERA_SWITCH_UNREAD)));
    /* The person's own word while it can't be read decides too. */
    camera_test_switch_read_fault(-EIO);
    camera_test_switch_persist(true);
    KCHECK(camera_is_off());
    KCHECK_EQ(camera_set_off(false), 0);
    KCHECK(!camera_is_off());
    memset(&info, 0, sizeof info);
    camera_state(&info);
    KCHECK(!(info.flags & CAMERA_SWITCH_UNREAD));
    camera_test_switch_read_fault(0);
    camera_test_switch_persist(true);
    KCHECK(!camera_is_off());
}
