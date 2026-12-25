/*
 * camera_access.h - who may use the camera: the person's answers, app by
 * app (docs/CAMERA.md "Who may use the camera"; abi/camera.h).
 *
 * The rules are the microphone's (security/device_access.h): a program
 * counts as its subject ("app:NAME", "bin:NAME" or "path:/its/path"),
 * root needs no question, a service account gets no camera, the first
 * use asks the person in the system's window, the answer is remembered
 * per account in the security store's `camera` file, which no program can
 * write. The camera's answers are its own: allowing an app the
 * microphone allows it nothing here.
 */
#ifndef DRIVERS_CAMERA_CAMERA_ACCESS_H
#define DRIVERS_CAMERA_CAMERA_ACCESS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "abi/camera.h"
#include "security/device_access.h"

struct process;

#define CAMERA_STORE_NAME   "camera"

int  cam_subject_of(const struct process *p, char *out);
bool cam_subject_valid(const char *subject);
enum camera_access cam_access(uint32_t uid, const char *subject, uint32_t *quiet_ms,
                              char *rule, size_t rule_size);
bool cam_allowed_now(uint32_t uid, const char *subject);
int  cam_ask(uint32_t uid, const char *subject, int64_t pid, const char *program);
size_t cam_questions(uint32_t viewer, struct camera_question *out, size_t max);
int  cam_show(uint32_t id, int64_t portalk_pid, int64_t desktop_pid, uint32_t person_uid);
int  cam_answer(uint32_t id, unsigned answer, uint32_t answerer,
                const struct devaccess_window *window);
size_t cam_apps(uint32_t viewer, struct camera_app *out, size_t max,
                bool (*in_use)(uint32_t uid, const char *subject));
int  cam_set(uint32_t uid, const char *subject, bool deny, bool by_person);  /* as mic_set */
/* The store's text, for the tests. */
size_t cam_format(const struct devaccess_entry *entries, size_t count, char *out, size_t size);
int    cam_parse(const char *text, size_t length, struct devaccess_entry *out, size_t max,
                 size_t *count);

void     cam_test_reset(bool persist);
uint64_t cam_test_writes(void);
bool     cam_test_save_pending(void);       /* a paced write waiting */

#endif
