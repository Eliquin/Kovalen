/*
 * syscall_file.h - the file system calls (SYS_FILE_* ... SYS_GETCWD),
 * implemented in syscall_file.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_FILE_H
#define PROC_SYSCALL_FILE_H

#include <stdint.h>

#define FILE_SYSCALL(name) \
    int64_t name(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)

FILE_SYSCALL(sys_file_open);
FILE_SYSCALL(sys_file_read);
FILE_SYSCALL(sys_file_pread);
FILE_SYSCALL(sys_file_pwrite);
FILE_SYSCALL(sys_file_write);
FILE_SYSCALL(sys_file_seek);
FILE_SYSCALL(sys_file_truncate);
FILE_SYSCALL(sys_file_fstat);
FILE_SYSCALL(sys_dir_read);
FILE_SYSCALL(sys_file_stat);
FILE_SYSCALL(sys_dir_create);
FILE_SYSCALL(sys_file_delete);
FILE_SYSCALL(sys_dir_delete);
FILE_SYSCALL(sys_rename);
FILE_SYSCALL(sys_fs_sync);
FILE_SYSCALL(sys_file_sync);
FILE_SYSCALL(sys_file_replace);
FILE_SYSCALL(sys_fs_info);
FILE_SYSCALL(sys_chdir);
FILE_SYSCALL(sys_getcwd);
FILE_SYSCALL(sys_chmod);
FILE_SYSCALL(sys_chown);
FILE_SYSCALL(sys_link);
FILE_SYSCALL(sys_file_times);

#endif
