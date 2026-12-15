/*
 * path_join.c - a checked ksnprintf for paths. See path_join.h.
 */
#include "lib/path_join.h"
#include "lib/errno.h"

int path_join(char *out, size_t size, const char *format, ...)
{
    if (size == 0)
        return -EINVAL;
    va_list args;
    va_start(args, format);
    size_t need = kvsnprintf(out, size, format, args);
    va_end(args);
    if (need >= size) {
        out[0] = '\0';                  /* never a cut path: nothing */
        return -ENAMETOOLONG;
    }
    return 0;
}
