/* net_cmds.h - the network commands of the shell. See net_cmds.c. */
#ifndef SHELL_NET_CMDS_H
#define SHELL_NET_CMDS_H

void cmd_ifconfig(const char *args);
void cmd_ping(const char *args);
void cmd_nslookup(const char *args);
void cmd_nc(const char *args);
void cmd_fetch(const char *args);
void cmd_netstat(const char *args);
void cmd_wifi(const char *args);
void cmd_httpd(const char *args);

#endif
