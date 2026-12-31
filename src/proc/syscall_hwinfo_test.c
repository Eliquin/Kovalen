/*
 * syscall_hwinfo_test.c - the version an HWINFO answer says it is, by
 * the caller's size (abi/hwinfo.h: a program built against an older,
 * shorter structure gets the fields it knows and the version they make
 * up). G4: the header's own table had fallen one version behind.
 */
#include "test/ktest.h"
#include "proc/syscall_hwinfo.h"
#include "abi/hwinfo.h"

KTEST(hwinfo_system_version_follows_the_callers_size)
{
    KCHECK_EQ(hwinfo_answer_version(HWINFO_SYSTEM, HWINFO_SYSTEM_V1_SIZE), 1u);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_SYSTEM, HWINFO_SYSTEM_V2_SIZE - 1), 1u);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_SYSTEM, HWINFO_SYSTEM_V2_SIZE), 2u);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_SYSTEM, HWINFO_SYSTEM_V3_SIZE - 1), 2u);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_SYSTEM, HWINFO_SYSTEM_V3_SIZE), 3u);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_SYSTEM, HWINFO_SYSTEM_V4_SIZE - 1), 3u);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_SYSTEM, HWINFO_SYSTEM_V4_SIZE), 4u);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_SYSTEM, sizeof(struct hwinfo_system) - 1), 4u);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_SYSTEM, sizeof(struct hwinfo_system)), 5u);
    /* The sizes grow, each version a strict extension of the one before. */
    KCHECK(HWINFO_SYSTEM_V1_SIZE < HWINFO_SYSTEM_V2_SIZE);
    KCHECK(HWINFO_SYSTEM_V2_SIZE < HWINFO_SYSTEM_V3_SIZE);
    KCHECK(HWINFO_SYSTEM_V3_SIZE < HWINFO_SYSTEM_V4_SIZE);
    KCHECK(HWINFO_SYSTEM_V4_SIZE < sizeof(struct hwinfo_system));
}

/* K1101: HWINFO_POWER grew a fourth version (the shutdown); an older
 * caller's size still gets the version it knows. */
KTEST(hwinfo_power_version_follows_the_callers_size)
{
    KCHECK_EQ(hwinfo_answer_version(HWINFO_POWER, HWINFO_POWER_V1_SIZE), 1u);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_POWER, HWINFO_POWER_V2_SIZE), 2u);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_POWER, HWINFO_POWER_V3_SIZE), 3u);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_POWER, sizeof(struct hwinfo_power) - 1), 3u);
    KCHECK_EQ(hwinfo_answer_version(HWINFO_POWER, sizeof(struct hwinfo_power)), 4u);
}
