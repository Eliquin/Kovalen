/*
 * abi/errno.h - error numbers, shared by the kernel and user programs.
 *
 * "ABI" = Application Binary Interface: the exact numbers and layouts that
 * programs and the kernel must agree on. Everything in src/abi/ is used by
 * BOTH sides, so changing a value here changes it everywhere at once.
 *
 * A system call that fails returns a NEGATIVE number from this list, e.g.
 * -ENOMEM. The numbers are the same as Linux uses, which makes them
 * familiar.
 */
#ifndef ABI_ERRNO_H
#define ABI_ERRNO_H

#define EPERM     1     /* not allowed                                      */
#define ENOENT    2     /* no such file or entry                            */
#define ESRCH     3     /* no such process                                  */
#define EINTR     4     /* interrupted (a signal, or the process is ending) */
#define EIO       5     /* input/output error (e.g. the disk failed)        */
#define E2BIG     7     /* argument list too long                           */
#define ENOEXEC   8     /* not a valid program file                         */
#define EBADF     9     /* bad handle                                       */
#define ECHILD   10     /* no such child process                            */
#define EAGAIN   11     /* not available right now, try again later         */
#define ENOMEM   12     /* out of memory                                    */
#define EACCES   13     /* permission denied (the file's mode forbids it)    */
#define EFAULT   14     /* bad address (memory that isn't accessible)       */
#define EBUSY    16     /* resource is in use                               */
#define EEXIST   17     /* already exists                                   */
#define EXDEV    18     /* can't move between different filesystems         */
#define ENOTDIR  20     /* not a directory                                  */
#define EISDIR   21     /* is a directory                                   */
#define ENODEV   19     /* no such device                                   */
#define EINVAL   22     /* invalid argument                                 */
#define ENFILE   23     /* too many of that object in the whole system (the desktop's window table, wm/protocol.h) */
#define EMFILE   24     /* too many open handles                            */
#define ENOTTY   25     /* not the keyboard: input is a pipe or a file (a
                         * password is typed, never piped)                  */
#define ETXTBSY  26     /* the file is a running program (can't be written) */
#define EFBIG    27     /* file too large                                   */
#define ENOSPC   28     /* no space left (e.g. disk full)                   */
#define ESPIPE   29     /* can't seek on this                               */
#define EROFS    30     /* read-only filesystem or device                   */
#define EMLINK   31     /* a file has as many names as it may have          */
#define EPIPE    32     /* the other side is gone                           */
#define ERANGE   34     /* value out of range                               */
#define ENAMETOOLONG 36 /* a name is too long                               */
#define ENOSYS   38     /* function not implemented / unsupported           */
#define EDEADLK  35     /* waiting would wait for itself                    */
#define ENOLCK   37     /* too many file locks (abi/file.h, FILE LOCKS)     */
#define ENOTEMPTY 39    /* directory not empty                              */
#define ELOOP    40     /* too many symbolic links in a path (a loop?), or
                         * a link where none may be (FILE_NOFOLLOW)         */
#define ENOTSOCK 88     /* not a socket                                     */
#define ENODATA  61     /* it exists, but has no data of that kind (DNS)    */
#define EPROTO   71     /* the other side broke the rules of a protocol    */
#define EMSGSIZE 90     /* message too long                                 */
#define EADDRINUSE 98   /* that address and port are taken                 */
#define EADDRNOTAVAIL 99 /* that address isn't one of this machine's        */
#define ENETDOWN 100    /* the network is down (no cable, no link)          */
#define ENETUNREACH 101 /* no route to that network (no address yet?)       */
#define ECONNABORTED 103 /* the connection was given up before it was used  */
#define ECONNRESET 104  /* the other side aborted the connection            */
#define ENOBUFS  105    /* no buffer space (socket memory used up)          */
#define EISCONN  106    /* already connected                                */
#define ENOTCONN 107    /* not connected                                    */
#define ETIMEDOUT 110   /* waited too long                                  */
#define ECONNREFUSED 111 /* nobody listens there                            */
#define EHOSTDOWN 112   /* the service that would answer isn't running      */
#define EHOSTUNREACH 113 /* nobody answers to that address                  */
#define EALREADY 114    /* already in progress                              */
#define EINPROGRESS 115 /* started; it completes later (non-blocking)       */
#define EDQUOT   122    /* over a quota: an app's network cap (abi/net.h), a program's window budget (wm/protocol.h) */
#define ESTALE   116    /* what was asked about changed meanwhile (look again) */
#define ECANCELED 125   /* stopped because someone asked                    */
#define ENOKEY   126    /* no key: the account can't open the encrypted homes yet */
/* Kovalen's own (no Linux equivalent): execution control (abi/security.h)
 * refused to start a program kept in a place not trusted to hold programs. */
#define EUNTRUSTED 140  /* programs may not run from this place             */
/* Kovalen's own: the kernel's random generator is not ready yet (a
 * processor without a source Kovalen counts on, early in a boot: moving
 * the mouse and typing make it ready). What needs fresh random bytes - a
 * new password's salt, the waits' key - answers this instead of failing
 * (K470); the same request a moment later can pass. */
#define ENOTREADY 141   /* not yet: the random generator isn't ready        */
/* Kovalen's own (K1106, app interface v1.8): the computer is shutting
 * down or restarting (shell/power.h). What can't start once a shutdown
 * is on its way answers this, not EBUSY: a new program (SYS_PROCESS_SPAWN
 * and the other spawns), kernel disk work (the console's fsck repair,
 * image, recover), a disk job (SYS_DISK's DISK_OP_*). Unlike "busy" it
 * will not pass later in this boot: don't try again. (A second shutdown
 * request still answers EBUSY: initk's INIT_POWER contract, abi/init.h.)
 * musl's programs see EBUSY, as before. */
#define ESHUTTINGDOWN 142 /* the computer is shutting down                  */

#endif
