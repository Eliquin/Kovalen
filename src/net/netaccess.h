/*
 * netaccess.h - who may use the network, the network-off switch, and the
 * network as one record (G7; docs/AI.md FR-05, P5; abi/net.h NET_REPORT,
 * NET_OFF).
 *
 * WHO MAY USE THE NETWORK (FR-05, the owner's decisions, G7)
 * A program started from an installed app follows its app's `network`
 * line (security/apps.h, THE NETWORK LINE):
 *   network = no     IP sockets and pings are refused (-EACCES), and the
 *                    refusal is logged (the kernel log, once per process;
 *                    the security log; NET_REPORT counts them);
 *   network = yes    allowed;
 *   no line          allowed for now; the log says once per app per boot
 *                    that the app should declare it.
 * Programs in /bin are the system's and keep the network, as does any
 * other program that is not an installed app. A process started by one
 * that is refused is refused too, whatever it is (a /bin program
 * included): otherwise an app saying `network = no` would only have to
 * start /bin/fetch. An app.conf that can't be read (an I/O error, a
 * damaged line) refuses too: when in doubt, no network.
 *
 * WHERE IT IS CHECKED: when the socket is made (SOCKET_CREATE, also UDP),
 * and for NET_PING. Not at connect, bind or each send: the answer can't
 * change during a process's life, so once per socket is enough and costs
 * nothing per packet, and a refused app never holds a socket at all - not
 * even a loopback one, as a local server could relay for it. A socket
 * handle passed to it by a program that has the network stays usable:
 * that program chose to share it (handles are capabilities).
 *
 * THE NETWORK-OFF SWITCH (P5, offline first): NET_OFF. Root only. See
 * abi/net.h. In one step: the adapters' gate closes (netdev.c: nothing
 * sent, nothing received), DHCP addresses are given up (netk sees no link
 * and asks again when the network is back), Wi-Fi's radio is held off
 * (its saved switch unchanged), TCP connections to other machines are
 * reset with -ENETDOWN, and routing refuses every destination but this
 * machine (-ENETDOWN). Loopback and this machine's own addresses keep
 * working, so local programs that talk over 127.0.0.1 are not affected.
 *
 * KEPT ACROSS A RESTART (K409): in root's NETACCESS_STORE_PATH, next to
 * firewall.conf, as one line "network = on" or "network = off". The
 * firewall's thread keeps it with the firewall's file and at the same
 * times (firewall.c, KEEPING THE RULES): it reads it whenever it reads
 * firewall.conf - once root's home is there, and again when /home moves
 * to a disk - and writes it after each switch, with vfs_save_atomic (a
 * power cut leaves the old line or the new one; docs/SAFE_SAVING.md), a
 * failed write tried again every FIREWALL_RETRY_MS. Read:
 *   - "off": switched off, before netk is told of any link again;
 *   - no file: on;
 *   - anything else (damaged, cut, a key twice, too big): OFF, the more
 *     closed state - failing safe as the firewall's file does - and the
 *     log says so; root's next `net on` writes the file whole;
 *   - root switched in this boot before the file could be read: that
 *     choice stands and is written to the file.
 * Until the file is read at boot the network is as on every start: on.
 * Between the start and the moment root's home on the disk is there
 * (seconds), an Ethernet link may get its DHCP address and programs may
 * connect; the switch then closes everything as `net off` does. The
 * firewall's own rules have the same window (they come from the same
 * folder).
 */
#ifndef NET_NETACCESS_H
#define NET_NETACCESS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

struct net_report;
struct process;
struct vfs_file;

enum net_access {
    NET_ACCESS_SYSTEM = 0,          /* not an installed app: allowed       */
    NET_ACCESS_APP_UNDECLARED,      /* an app without the line: allowed    */
    NET_ACCESS_APP_YES,             /* `network = yes`                     */
    NET_ACCESS_APP_NO,              /* `network = no`, or its parent's     */
};

/* process.c, at spawn: set child->net_access and child->net_app from the
 * program's app (`image`, the open file the hash rule checked) and its
 * parent (NULL: started by the kernel). Never fails: what can't be read
 * refuses the network. */
void netaccess_spawn(struct process *child, const struct process *parent,
                     const struct vfs_file *image);
/* Part of netaccess_spawn (and its test): child->net_app_own from
 * apps_network_of's answer (`err`, `app`) for the child's own image, once
 * child->net_app is set. */
void netaccess_mark_own(struct process *child, int err, const char *app);

/* May the calling thread's process use the network? `what` names the use
 * for the log ("a socket", "a ping"). 0 or -EACCES (logged). Kernel
 * threads may. */
int  netaccess_check(const char *what);

/* The network-off switch. set: 0, -EPERM (not root: the caller's
 * credentials are checked here). */
int  netaccess_set_off(bool off);
bool netaccess_is_off(void);

/* Keeping the switch (K409, above). The firewall thread calls these, as
 * the kernel (they read and write as root themselves). */
#define NETACCESS_STORE_PATH "/home/root/Settings/network-switch"
/* Read the file and apply it (unless root switched in this boot). 0, or
 * the read's error (not read: nothing changed; try again). */
int  netaccess_store_load(void);
/* Does the switch wait to be written? */
bool netaccess_store_unsaved(void);
/* Write it if it waits. 0 or the write's error (try again). */
int  netaccess_store_save(void);
/* The file's text: 0 and *off_out, or -EINVAL for anything but one
 * "network = on|off" line among comments and blank lines. */
int  netaccess_switch_parse(const char *text, size_t size, bool *off_out);
/* Tests: as at a new start - on, nothing chosen, nothing waiting (the
 * file as it is). */
void netaccess_test_reboot(void);

/* SYS_NET's NET_REPORT, NET_OFF and NET_CONN_LOG, and G7b's NET_APP_USAGE
 * and NET_APP_CAP (each app's network use and its cap: netlog.h) - net.c
 * passes them on. */
int64_t netaccess_syscall(uint64_t op, uint64_t a1, uint64_t a2, uint64_t a3);

/* NET_REPORT's record for a caller whose struct is `size` bytes (at least
 * NET_REPORT_SIZE_V1): all of `r` filled, `version` and `size` saying what
 * fits in `size` (version 2, with the guard's counters, only when all of
 * it fits). 0, -EINVAL (`size` too small), -ENOMEM. The system call
 * copies min(size, sizeof *r) bytes of it out; tests read it directly. */
int  netaccess_report(struct net_report *r, size_t size);

/* Tests: forget which apps were already logged as undeclared, and the
 * counters (so a test sees its own log lines). */
void netaccess_test_reset(void);
/* Tests and NET_REPORT: sockets refused, apps logged as undeclared. */
void netaccess_counts(uint64_t *refused, uint64_t *undeclared);

#endif
