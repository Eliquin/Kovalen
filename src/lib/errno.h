/*
 * errno.h - error codes.
 *
 * Kernel functions that can fail return an int: 0 means success, and a
 * NEGATIVE error code says what went wrong, e.g.
 *
 *     int err = vmm_map_page(space, address, page, VMM_WRITE);
 *     if (err < 0) {
 *         kprintf("mapping failed: %s\n", error_name(err));
 *         return err;      // pass the error up to our caller
 *     }
 *
 * The numbers are the same as Linux uses, which makes them familiar.
 */
#ifndef LIB_ERRNO_H
#define LIB_ERRNO_H

#define ENOENT   2      /* no such file or entry                            */
#define EIO      5      /* input/output error (e.g. the disk failed)        */
#define EAGAIN  11      /* not available right now, try again later         */
#define ENOMEM  12      /* out of memory                                    */
#define EFAULT  14      /* bad address (memory that isn't accessible)       */
#define EBUSY   16      /* resource is in use                               */
#define EEXIST  17      /* already exists                                   */
#define EINVAL  22      /* invalid argument                                 */
#define ENOSPC  28      /* no space left (e.g. disk full)                   */
#define ERANGE  34      /* value out of range                               */
#define ENOSYS  38      /* function not implemented / unsupported           */
#define ETIMEDOUT 110   /* waited too long                                  */

/* A readable name for an error code (accepts negative or positive). */
static inline const char *error_name(int err)
{
    switch (err < 0 ? -err : err) {
    case 0:      return "success";
    case ENOENT: return "not found";
    case EIO:    return "I/O error";
    case EAGAIN: return "try again";
    case ENOMEM: return "out of memory";
    case EFAULT: return "bad address";
    case EBUSY:  return "busy";
    case EEXIST: return "already exists";
    case EINVAL: return "invalid argument";
    case ENOSPC: return "no space left";
    case ERANGE: return "out of range";
    case ENOSYS: return "not supported";
    case ETIMEDOUT: return "timed out";
    default:     return "unknown error";
    }
}

#endif
