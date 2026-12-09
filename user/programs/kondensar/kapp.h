/*
 * kapp.h - installing apps from Kondensar's program (install.c).
 */
#ifndef KONDENSAR_KAPP_H
#define KONDENSAR_KAPP_H

#include "kondensar.h"
#include "appconf.h"

/* `install`, `uninstall`, `apps`, `pack` (argv[1]): the exit code. */
int kapp_main(int argc, char **argv);
/* Judge an open package (install.c, WHAT A PACKAGE MAY HOLD): 0 and its
 * app.conf, data bytes and file count; -1 with `why`. */
int kapp_check(kz_archive *archive, struct appconf *conf, uint64_t *bytes_out,
               size_t *files_out, char *why, size_t why_size);
/* Read and check an app.conf file: 0, -EINVAL (why says), or the error. */
int kapp_read_conf(const char *path, struct appconf *conf, char *why, size_t why_size);

#endif
