#ifndef _LINUX_TYPES_H
#define _LINUX_TYPES_H
/* MOP OS Linux KPI bridge - freestanding Linux-compatible integer types. */
#include <stdint.h>
#include <stddef.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   s8;
typedef int16_t  s16;
typedef int32_t  s32;
typedef int64_t  s64;

typedef unsigned int   gfp_t;
typedef unsigned long  dma_addr_t;
typedef unsigned long  phys_addr_t;
typedef uint64_t       irqreturn_t;

#ifndef __cplusplus
typedef int bool;
#define true  1
#define false 0
#endif

#endif /* _LINUX_TYPES_H */
