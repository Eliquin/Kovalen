/*
 * kapp.h - installing apps from Kondensar's program (install.c). Judging
 * a package is apppackage.h's (the user library: the install window uses
 * the same rules).
 */
#ifndef KONDENSAR_KAPP_H
#define KONDENSAR_KAPP_H

#include "kondensar.h"
#include "appconf.h"

/* `install`, `uninstall`, `apps`, `pack` (argv[1]): the exit code. */
int kapp_main(int argc, char **argv);

#endif
