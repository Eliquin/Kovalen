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
 * The numbers themselves are in abi/errno.h, shared with user programs.
 */
#ifndef LIB_ERRNO_H
#define LIB_ERRNO_H

#include "abi/errno.h"

/* A readable name for an error code (accepts negative or positive). */
static inline const char *error_name(int err)
{
    switch (err < 0 ? -err : err) {
    case 0:      return "success";
    case EPERM:  return "not allowed";
    case EACCES: return "permission denied";
    case ESRCH:  return "no such process";
    case EINTR:  return "interrupted";
    case E2BIG:  return "argument list too long";
    case ENOEXEC: return "not a valid program";
    case EBADF:  return "bad handle";
    case ECHILD: return "no such child process";
    case ENFILE: return "too many in the system";
    case EMFILE: return "too many handles";
    case EPIPE:  return "the other side is gone";
    case ENAMETOOLONG: return "name too long";
    case EMSGSIZE: return "message too long";
    case ENOENT: return "not found";
    case EIO:    return "I/O error";
    case EAGAIN: return "try again";
    case ENOMEM: return "out of memory";
    case EFAULT: return "bad address";
    case EBUSY:  return "busy";
    case ETXTBSY: return "a running program";
    case EEXIST: return "already exists";
    case EINVAL: return "invalid argument";
    case ENOSPC: return "no space left";
    case EXDEV:  return "not on the same filesystem";
    case ENOTDIR: return "not a directory";
    case EISDIR: return "is a directory";
    case EFBIG:  return "file too large";
    case ESPIPE: return "can't seek";
    case EROFS:  return "read-only";
    case ENOTEMPTY: return "directory not empty";
    case ELOOP:  return "too many symbolic links (a loop?)";
    case EMLINK: return "too many names (links)";
    case ENODEV: return "no such device";
    case ERANGE: return "out of range";
    case ENOSYS: return "not supported";
    case ETIMEDOUT: return "timed out";
    case ENETDOWN: return "network is down";
    case ENETUNREACH: return "network unreachable";
    case EHOSTUNREACH: return "host unreachable";
    case EHOSTDOWN: return "the service is not running";
    case EDEADLK: return "would wait for itself";
    case ENOLCK: return "too many file locks";
    case EADDRINUSE: return "address already in use";
    case EADDRNOTAVAIL: return "address not available";
    case ECONNABORTED: return "connection aborted";
    case ECONNRESET: return "connection reset by peer";
    case ENOBUFS: return "no buffer space";
    case EISCONN: return "already connected";
    case ENOTCONN: return "not connected";
    case ECONNREFUSED: return "connection refused";
    case EALREADY: return "already in progress";
    case EINPROGRESS: return "in progress";
    case ENOTSOCK: return "not a socket";
    case ENODATA: return "no data of that kind";
    case EPROTO: return "protocol error";
    case ESTALE: return "changed meanwhile";
    case ECANCELED: return "cancelled";
    case EDQUOT: return "over its quota";
    case ENOKEY:   return "no key to the encrypted homes";
    case EUNTRUSTED: return "programs may not run from this place (execution control)";
    default:     return "unknown error";
    }
}

#endif
