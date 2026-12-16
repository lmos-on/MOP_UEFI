#ifndef DM_H
#define DM_H

#include <stdint.h>

/* ============================================================================
 *  MOP OS - User-space Driver Manager (Ring-3)
 *  ============================================================================
 *
 *  Discovers PCI hardware, reads the signed driver module image from the
 *  initrd (SYS_OPEN_FILE/SYS_READ_FILE), and invokes SYS_LOAD_MODULE to hand
 *  it to the kernel (Ring-0) for signature verification + load.
 *
 *  Built as a freestanding ELF64 ET_EXEC (linked with user.ld at 0x800000),
 *  packed into initrd, launched via switch_to_user().
 * ========================================================================== */

#define DM_SYS_PCI_READ   51
#define DM_SYS_LOAD_MODULE 50
#define DM_SYS_WRITE       0
#define DM_SYS_EXIT        4

/* Ring-3 file access (10/12): mirrors SYS_OPEN_FILE/SYS_READ_FILE/
 * SYS_CLOSE_FILE from syscall.h + syscall_ext.h.  dm.c cannot include those
 * headers (no -I path in USERFLAGS), so the numbers are mirrored here like
 * DM_SYS_LOAD_MODULE above. */
#define DM_SYS_OPEN_FILE   38
#define DM_SYS_READ_FILE   39
#define DM_SYS_CLOSE_FILE  40

/* PCI IDs we care about. */
#define PCI_VENDOR_INTEL  0x8086u
#define PCI_DEVICE_IWL8260 0x08B0u   /* Intel Wireless-AC 8260 (example) */
#define PCI_CLASS_NET     0x02u

/* Update server (QEMU user-net: 10.0.2.2 is the gateway/host). */
#define DM_SERVER_IP   0x0200020Au   /* 10.0.2.2 in host byte order (u32) */
#define DM_SERVER_PORT 8080u

/* Result codes. */
#define DM_OK      0
#define DM_ERR_NET -1
#define DM_ERR_MOD -2

/* Module buffer passed to SYS_LOAD_MODULE:
 *   [16-byte size header][ELF bytes][signature block]
 */
#define DM_HDR_SIZE 16

#endif /* DM_H */