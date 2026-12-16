/*
 * random_cmds.h - the shell's `random`: the kernel's random generator as
 * it stands (lib/random.h) - ready or not, where its entropy came from,
 * and how each input source's events were judged (lib/entropy_health.h).
 * Counts only, never a byte of the generator's state: for everyone.
 */
#ifndef SHELL_RANDOM_CMDS_H
#define SHELL_RANDOM_CMDS_H

void cmd_random(const char *args);

#endif
