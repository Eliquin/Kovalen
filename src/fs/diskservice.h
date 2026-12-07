/*
 * diskservice.h - the kernel's end of the channel to diskk, the disk
 * service (abi/volume.h's DISK_SVC_*, docs/SERVICES.md section 15).
 *
 * diskk chooses which volumes are mounted and where; the kernel mounts
 * them (fs/storage.c), after checking the volume and the folder. Only the
 * process started with SPAWN_DISK_SERVICE may attach, one at a time.
 */
#ifndef FS_DISKSERVICE_H
#define FS_DISKSERVICE_H

#include <stdbool.h>
#include <stdint.h>

struct process;

/* SYS_VOLUME's DISK_SVC_* operations (proc/syscall_volume.c). */
int64_t disk_service_op(uint64_t op, uint64_t a, uint64_t b);
/* Is a disk service attached right now? */
bool    disk_service_attached(void);
/* The volumes changed (the block layer's generation moved): wake diskk. */
void    disk_service_changed(void);
/* process.c: a process started with SPAWN_DISK_SERVICE ended. */
void    disk_service_process_ended(struct process *p);

/* For the KTESTs, where process 1 isn't running: start /bin/diskk as the
 * disk service (storage in service mode) and wait until it attached;
 * end: stop it and go back to the kernel mounting everything itself. */
int     disk_service_test_begin(void);
void    disk_service_test_end(void);
/* Kill the test's diskk but stay in service mode: plugged volumes wait. */
void    disk_service_test_kill(void);

#define KTEST_WITH_DISKK(test_name)                                          \
    static void test_name##_body(struct ktest_context *ktest_ctx);           \
    KTEST(test_name)                                                         \
    {                                                                        \
        int diskk_err_ = disk_service_test_begin();                          \
        if (diskk_err_ < 0)                                                  \
            ktest_fail(ktest_ctx, __FILE__, __LINE__,                        \
                       "the disk service (diskk) did not start: %d",         \
                       diskk_err_);                                          \
        else                                                                 \
            test_name##_body(ktest_ctx);                                     \
        disk_service_test_end();                                             \
    }                                                                        \
    static void test_name##_body(__attribute__((unused)) struct ktest_context *ktest_ctx)

#endif
