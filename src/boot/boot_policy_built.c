/*
 * boot_policy_built.c - the boot policy this kernel was built with
 * (boot_policy.h). The only file compiled differently for a release
 * kernel: `make release` compiles it with -DKOVALEN_RELEASE=1 and links
 * it in place of the development one (GNUmakefile, "release"), so both
 * kernels are otherwise the same objects.
 */
#include "boot/boot_policy.h"

#if defined(KOVALEN_RELEASE) && KOVALEN_RELEASE
#define BUILT_POLICY BOOT_POLICY_RELEASE
#else
#define BUILT_POLICY BOOT_POLICY_DEVELOPMENT
#endif

/* volatile: read at run time, so a release kernel can be told from a
 * development one by this one word, and no caller folds it away. */
static volatile const enum boot_policy built_policy = BUILT_POLICY;

enum boot_policy boot_policy_built(void)
{
    return built_policy;
}

/* The release kernel's list fingerprint (boot_policy.h), given by the
 * build as -DKOVALEN_RELEASE_LIST="<128 hex digits>". */
#if defined(KOVALEN_RELEASE) && KOVALEN_RELEASE
#ifndef KOVALEN_RELEASE_LIST
#error "a release kernel needs KOVALEN_RELEASE_LIST (make release)"
#endif
_Static_assert(sizeof KOVALEN_RELEASE_LIST == 2 * BLAKE2B_SIZE + 1,
               "KOVALEN_RELEASE_LIST is not a BLAKE2B hash in hex");
static const char built_list[] = KOVALEN_RELEASE_LIST;
const char *boot_policy_built_list(void)
{
    return built_list;
}
#else
const char *boot_policy_built_list(void)
{
    return NULL;
}
#endif
