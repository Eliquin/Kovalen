/*
 * volume_words.h - what mount, umount and eject share (G8d stage 4): a
 * device name or a directory turned into a mount point, and the kernel's
 * refusals said in words. Header-only: each program is its own ELF.
 */
#ifndef COMMANDS_VOLUME_WORDS_H
#define COMMANDS_VOLUME_WORDS_H

#include "command.h"
#include "lib/errno.h"

#define VOLUME_WORDS_MAX 64

/* Is `word` a device VOLUME_LIST knows? Then its entry. */
static inline bool volume_find_device(const char *word, struct volume_device *out)
{
    static struct volume_device list[VOLUME_WORDS_MAX];
    long n = volume_list(list, VOLUME_WORDS_MAX);
    for (long i = 0; i < n && i < VOLUME_WORDS_MAX; i++) {
        if (strcmp(list[i].name, word) == 0) {
            *out = list[i];
            return true;
        }
    }
    return false;
}

/* A device name ("usb1p1": where it is mounted) or a directory, as an
 * absolute path in `path` (FILE_PATH_MAX). -EINVAL for a device that is
 * not mounted; command_path's errors (already said) as 1. */
static inline int volume_mount_point(struct command *c, const char *word, char *path)
{
    struct volume_device dev;
    if (volume_find_device(word, &dev)) {
        if (dev.path[0] == '\0')
            return -EINVAL;
        size_t n = strlen(dev.path);
        if (n >= FILE_PATH_MAX)
            return -ENAMETOOLONG;
        memcpy(path, dev.path, n + 1);
        return 0;
    }
    return command_path(c, word, path) < 0 ? 1 : 0;
}

/* The kernel's answer to an unmount or eject of `word`, in words. */
static inline void volume_say_refusal(struct command *c, const char *verb, const char *word,
                                      int err)
{
    if (err == -EPERM)
        command_error(c, err, "%s isn't a USB drive you may %s; only root %ss the computer's "
                      "own disks", word, verb, verb);
    else if (err == -EACCES)
        command_error(c, err, "an agent may not %s drives", verb);
    else if (err == -EBUSY)
        command_error(c, err, "%s is in use (a program has files open there, or it holds the "
                      "home folder)", word);
    else if (err == -EINVAL)
        command_error(c, err, "nothing %s can %s is mounted at %s ('df' shows what is)", verb,
                      verb, word);
    else
        command_fail(c, verb, word, err);
}

#endif
