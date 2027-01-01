/*
 * help_group.h - the groups kosh's `help` sorts the /bin commands into
 * (K1786, owner's request of 1 January 2027).
 *
 * Each command names its group in its own definition (struct command's
 * `.group`, command.h), one line in user/commands/NAME.c. That line is
 * the only place a command's group is written: tools/command_index.sh
 * reads it from every command at build time into kosh's index
 * (build/gen/command_index.h), refusing a command with no group, two, or
 * one that is not below; the command's --help prints it too, and kosh's
 * self-test checks the two agree for every command on the image.
 *
 * The groups follow the commands Kovalen has. There is no "network" or
 * "services" group yet: the network and service tools (ifconfig, ping,
 * netstat, service, firewall, ...) are programs of their own, not built
 * on command.c, so they have no group and no common --help yet (K1788).
 * `help` lists them under the other programs in /bin.
 *
 * Plain C, no system calls: kosh, the commands and the host checks
 * (tests/host/find_test.c) share it.
 */
#ifndef USER_HELP_GROUP_H
#define USER_HELP_GROUP_H

enum help_group {
    HELP_GROUP_NONE = 0,        /* not set: the build's index refuses it */
    HELP_GROUP_SYSTEM,
    HELP_GROUP_PROCESSES,
    HELP_GROUP_FILES,
    HELP_GROUP_STORAGE,
    HELP_GROUP_USERS,
    HELP_GROUP_SECURITY,
    HELP_GROUP_HARDWARE,
    HELP_GROUP_POWER,
    HELP_GROUP_APPS,
    HELP_GROUP_OTHER,
    HELP_GROUP_COUNT
};

/* The group's word, as `help GROUP` takes it ("files"); NULL for NONE or
 * a value out of range. */
static inline const char *help_group_name(enum help_group g)
{
    switch (g) {
    case HELP_GROUP_SYSTEM:    return "system";
    case HELP_GROUP_PROCESSES: return "processes";
    case HELP_GROUP_FILES:     return "files";
    case HELP_GROUP_STORAGE:   return "storage";
    case HELP_GROUP_USERS:     return "users";
    case HELP_GROUP_SECURITY:  return "security";
    case HELP_GROUP_HARDWARE:  return "hardware";
    case HELP_GROUP_POWER:     return "power";
    case HELP_GROUP_APPS:      return "apps";
    case HELP_GROUP_OTHER:     return "other";
    default:                   return 0;
    }
}

/* One line about the group, for `help`. */
static inline const char *help_group_about(enum help_group g)
{
    switch (g) {
    case HELP_GROUP_SYSTEM:    return "the system at a glance: status, memory, time, log";
    case HELP_GROUP_PROCESSES: return "running programs: list, stop, pause, priority";
    case HELP_GROUP_FILES:     return "files and folders: list, find, copy, move, delete";
    case HELP_GROUP_STORAGE:   return "disks and volumes: space, mount, check, partitions";
    case HELP_GROUP_USERS:     return "accounts: who you are, passwords, acting as another";
    case HELP_GROUP_SECURITY:  return "the lock screen, the boot's checks, randomness";
    case HELP_GROUP_HARDWARE:  return "the devices: processors, sensors, camera, keyboard";
    case HELP_GROUP_POWER:     return "battery, power profile, restart and switch off";
    case HELP_GROUP_APPS:      return "apps and the panel";
    case HELP_GROUP_OTHER:     return "small helpers for the shell";
    default:                   return 0;
    }
}

/* The group a word names, exactly (lower case), or HELP_GROUP_NONE. */
static inline enum help_group help_group_parse(const char *word)
{
    for (int g = HELP_GROUP_NONE + 1; g < HELP_GROUP_COUNT; g++) {
        const char *name = help_group_name((enum help_group)g);
        const char *a = word, *b = name;
        while (*a != '\0' && *a == *b) {
            a++;
            b++;
        }
        if (*a == '\0' && *b == '\0')
            return (enum help_group)g;
    }
    return HELP_GROUP_NONE;
}

#endif
