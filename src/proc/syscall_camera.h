/*
 * syscall_camera.h - SYS_CAMERA (abi/camera.h), implemented in
 * syscall_camera.c and called from syscall.c's table.
 */
#ifndef PROC_SYSCALL_CAMERA_H
#define PROC_SYSCALL_CAMERA_H

#include <stdint.h>

int64_t sys_camera(uint64_t op, uint64_t a, uint64_t b, uint64_t c, uint64_t d);

#endif
