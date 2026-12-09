/*
 * environment.c - programs' environments (environment.h).
 */
#include "proc/environment.h"
#include "proc/cred.h"
#include "proc/accounts.h"
#include "proc/uaccess.h"
#include "abi/syscall.h"
#include "mm/kheap.h"
#include "lib/errno.h"
#include "lib/string.h"
#include "lib/format.h"

bool env_valid(const char *block, size_t size, size_t count)
{
    if (count > SPAWN_MAX_ENV || size > SPAWN_MAX_ENV_BYTES)
        return false;
    if (count == 0)
        return size == 0;
    if (block == NULL || size == 0 || block[size - 1] != '\0')
        return false;
    size_t at = 0, strings = 0;
    while (at < size) {
        size_t length = strlen(block + at);
        const char *equals = memchr(block + at, '=', length);
        if (equals == NULL || equals == block + at)
            return false;
        at += length + 1;
        strings++;
    }
    return strings == count;
}

int env_copy_from_user(uint64_t envp, uint64_t count, struct spawn_env *out)
{
    memset(out, 0, sizeof *out);
    if (count > SPAWN_MAX_ENV)
        return -E2BIG;
    if (count == 0)
        return 0;
    uint64_t *pointers = kmalloc(count * sizeof *pointers);
    char *block = kmalloc(SPAWN_MAX_ENV_BYTES);
    int err = 0;
    if (pointers == NULL || block == NULL)
        err = -ENOMEM;
    else if (copy_from_user(pointers, (const void *)envp, count * sizeof *pointers) < 0)
        err = -EFAULT;
    size_t used = 0;
    for (size_t i = 0; i < count && err == 0; i++) {
        long n = copy_string_from_user(block + used, (const char *)pointers[i],
                                       SPAWN_MAX_ENV_BYTES - used);
        if (n < 0) {
            err = n == -ENAMETOOLONG ? -E2BIG : (int)n;
            break;
        }
        const char *equals = memchr(block + used, '=', (size_t)n);
        if (equals == NULL || equals == block + used)
            err = -EINVAL;
        used += (size_t)n + 1;
    }
    kfree(pointers);
    if (err < 0) {
        kfree(block);
        return err;
    }
    out->block = block;
    out->size = used;
    out->count = count;
    return 0;
}

int env_copy(const struct spawn_env *from, struct spawn_env *out)
{
    memset(out, 0, sizeof *out);
    if (from == NULL || from->count == 0)
        return 0;
    out->block = kmalloc(from->size);
    if (out->block == NULL)
        return -ENOMEM;
    memcpy(out->block, from->block, from->size);
    out->size = from->size;
    out->count = from->count;
    return 0;
}

int env_default(const struct cred *cred, struct spawn_env *out)
{
    memset(out, 0, sizeof *out);
    struct account_entry account;
    char name[ACCOUNT_NAME_MAX];
    if (account_by_uid(cred->uid, &account) && account.name[0] != '\0' &&
        strchr(account.name, '/') == NULL) {
        strlcpy(name, account.name, sizeof name);
    } else {
        name[0] = '\0';
    }
    char *block = kmalloc(512);
    if (block == NULL)
        return -ENOMEM;
    size_t used = 0;
    const char *fixed[] = { "PATH=/bin", "LANG=C.UTF-8" };
    for (size_t i = 0; i < sizeof fixed / sizeof fixed[0]; i++) {
        used += strlcpy(block + used, fixed[i], 512 - used) + 1;
        out->count++;
    }
    if (name[0] != '\0') {
        used += ksnprintf(block + used, 512 - used, "HOME=/home/%s", name) + 1;
        used += ksnprintf(block + used, 512 - used, "USER=%s", name) + 1;
        used += ksnprintf(block + used, 512 - used, "LOGNAME=%s", name) + 1;
        out->count += 3;
    } else {
        used += strlcpy(block + used, "HOME=/", 512 - used) + 1;
        out->count++;
    }
    out->block = block;
    out->size = used;
    return 0;
}

void env_free(struct spawn_env *env)
{
    kfree(env->block);
    memset(env, 0, sizeof *env);
}

const char *env_get(const struct spawn_env *env, const char *name)
{
    size_t length = strlen(name);
    for (size_t at = 0; env->block != NULL && at < env->size;) {
        const char *s = env->block + at;
        if (strncmp(s, name, length) == 0 && s[length] == '=')
            return s + length + 1;
        at += strlen(s) + 1;
    }
    return NULL;
}
