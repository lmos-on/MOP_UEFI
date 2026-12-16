#ifndef _LINUX_BYTEORDER_GENERIC_H
#define _LINUX_BYTEORDER_GENERIC_H
#include <linux/types.h>
/* x86 is little-endian: the conversions are identity casts. */
#define cpu_to_le16(v) ((u16)(v))
#define le16_to_cpu(v) ((u16)(v))
#define cpu_to_le32(v) ((u32)(v))
#define le32_to_cpu(v) ((u32)(v))
#define cpu_to_le64(v) ((u64)(v))
#define le64_to_cpu(v) ((u64)(v))
#define cpu_to_be16(v) __builtin_bswap16((u16)(v))
#define be16_to_cpu(v) __builtin_bswap16((u16)(v))
#define cpu_to_be32(v) __builtin_bswap32((u32)(v))
#define be32_to_cpu(v) __builtin_bswap32((u32)(v))
#endif
