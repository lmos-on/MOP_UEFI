#ifndef _LINUX_ERRNO_H
#define _LINUX_ERRNO_H
#include <linux/types.h>
#include <linux/compiler.h>
#define EPERM    1
#define ENOENT   2
#define EIO      5
#define ENOMEM   12
#define EACCES   13
#define EBUSY    16
#define EEXIST   17
#define ENODEV   19
#define EINVAL   22
#define ENOSPC   28
#define EAGAIN   35
#define ENOSYS   38
#define ERANGE   34
#define ETIMEDOUT 110
#define EPROBE_DEFER 517
#define MAX_ERRNO 4095
#define IS_ERR_VALUE(x) ((unsigned long)(void *)(x) >= (unsigned long)-MAX_ERRNO)
static inline void *ERR_PTR(long error) { return (void *)error; }
static inline long PTR_ERR(const void *ptr) { return (long)ptr; }
static inline bool IS_ERR(const void *ptr) { return IS_ERR_VALUE((unsigned long)ptr); }
#endif
