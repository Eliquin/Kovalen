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
    case ENOTTY:  return "not the keyboard";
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
    case ENOTREADY: return "not yet: the random generator isn't ready";
    case ESHUTTINGDOWN: return "the computer is shutting down";
    default:     return "unknown error";
    }
}

/*
 * A short plain explanation of an error code (G8c; docs/AI.md 3.1): one
 * sentence saying what happened and what usually helps, for a person -
 * and for an agent passing a refusal on to its person instead of a bare
 * number. Next to error_name (the few words a message line uses). Every
 * code in abi/errno.h has one; the host check tests/host/errno_test.c
 * and the KTEST errno_every_code_is_named_and_explained fail when a new
 * code is added without. Accepts negative or positive; NULL never.
 */
static inline const char *error_explain(int err)
{
    switch (err < 0 ? -err : err) {
    case 0:       return "It worked.";
    case EPERM:   return "Not allowed: the system's rules forbid this for this program or "
                         "account (root or the owner may be able to).";
    case EACCES:  return "Permission denied: the file's or folder's permissions, or an "
                         "agent's grants, don't allow it.";
    case ESRCH:   return "No such process: it has ended, or the number is wrong.";
    case EINTR:   return "Interrupted before it finished (a signal, or the program is "
                         "ending); trying again usually works.";
    case E2BIG:   return "The list of arguments or the environment is too long for a "
                         "program to start with.";
    case ENOEXEC: return "Not a program Kovalen can run: the file is damaged or not an "
                         "x86-64 Kovalen program.";
    case EBADF:   return "The handle is not open, or not open for this (reading or "
                         "writing); it may have been closed or taken back.";
    case ECHILD:  return "There is no child process to wait for.";
    case ENFILE:  return "The whole system has as many of these open as it can hold; "
                         "close some and try again.";
    case EMFILE:  return "This program has as many handles open as it may; it must close "
                         "some first.";
    case EPIPE:   return "The other end of the pipe or connection is gone.";
    case ENAMETOOLONG: return "A name or path is longer than the system allows.";
    case EMSGSIZE: return "The message is too long to be sent in one piece.";
    case ENOENT:  return "Not found: no file, folder or entry has that name.";
    case EIO:     return "Input/output error: the disk or device failed to read or write; "
                         "the kernel log may say more.";
    case EAGAIN:  return "Not available right now (busy, over a rate limit, or nothing to "
                         "read yet); try again later.";
    case ENOMEM:  return "Out of memory: the system or this program could not get the "
                         "memory it needed.";
    case EFAULT:  return "A bad address: the program passed memory it can't use.";
    case EBUSY:   return "Busy: something else is using it (a mounted disk, an open "
                         "device).";
    case ENOTTY:  return "This needs the keyboard; its input is a pipe or a file.";
    case ETXTBSY: return "The file is a program that is running; it can't be changed "
                         "until it ends.";
    case EEXIST:  return "Already exists: something has that name already.";
    case EINVAL:  return "Invalid argument: a value given is not one this accepts.";
    case ENOSPC:  return "No space left on the disk or in the table being filled.";
    case EXDEV:   return "Can't move between two different disks or file systems; copy "
                         "instead.";
    case ENOTDIR: return "A part of the path is not a folder.";
    case EISDIR:  return "It is a folder, and this needs a file.";
    case EFBIG:   return "Too large: the file or data is over the size allowed.";
    case ESPIPE:  return "This can't seek (a pipe or a device that only streams).";
    case EROFS:   return "Read-only: the disk or file system can't be written (or writing "
                         "it is turned off).";
    case ENOTEMPTY: return "The folder is not empty.";
    case ELOOP:   return "Too many symbolic links in the path (a loop?), or a link where "
                         "none was allowed.";
    case EMLINK:  return "The file has as many names (hard links) as it may.";
    case ENODEV:  return "No such device, or the device does not do this.";
    case ERANGE:  return "A value is out of the range allowed.";
    case ENOSYS:  return "Not supported: this system call or operation is not implemented.";
    case ETIMEDOUT: return "Timed out: no answer came in time.";
    case ENETDOWN: return "The network is down: no cable, no Wi-Fi, or the adapter is off.";
    case ENETUNREACH: return "No route to that network (no address yet, or no gateway).";
    case EHOSTUNREACH: return "Nobody answers to that address.";
    case EHOSTDOWN: return "The service that would answer is not running.";
    case EDEADLK: return "Waiting here would wait for itself forever (a deadlock); refused.";
    case ENOLCK:  return "Too many file locks are held already.";
    case EADDRINUSE: return "That address and port are already taken by another socket.";
    case EADDRNOTAVAIL: return "That address is not one of this machine's.";
    case ECONNABORTED: return "The connection was given up before it was used.";
    case ECONNRESET: return "The other side ended the connection abruptly.";
    case ENOBUFS: return "No buffer space: the socket memory is used up for now.";
    case EISCONN: return "The socket is already connected.";
    case ENOTCONN: return "The socket is not connected.";
    case ECONNREFUSED: return "Connection refused: nothing listens at that address and port.";
    case EALREADY: return "That is already in progress.";
    case EINPROGRESS: return "Started; it finishes later (the operation does not wait).";
    case ENOTSOCK: return "The handle is not a socket.";
    case ENODATA: return "It exists, but has no data of the kind asked for.";
    case EPROTO:  return "The other side broke the rules of the protocol.";
    case ESTALE:  return "What was asked about changed in the meantime; look again.";
    case ECANCELED: return "Stopped because someone asked it to stop.";
    case EDQUOT:  return "Over a quota (an app's network allowance, for example).";
    case ENOKEY:  return "No key: the encrypted homes can't be opened until the account's "
                         "password unlocks them.";
    case EUNTRUSTED: return "Programs may not run from this place: execution control allows "
                            "only /bin and places root allowed ('security allow').";
    case ENOTREADY: return "Not yet: the random generator isn't ready. Moving the mouse and "
                           "typing help; try again in a moment.";
    case ESHUTTINGDOWN: return "The computer is shutting down or restarting: nothing new starts "
                               "now. Don't try again; it won't pass before the next start.";
    default:      return "An error this system does not know.";
    }
}

#endif
