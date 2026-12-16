#ifndef SYSCALL_EXT_H
#define SYSCALL_EXT_H

#include <stdint.h>
#include "event_queue.h"

/* ============================================================================
 *  Extended Syscall Numbers (30-39)
 *  Added to syscall.c dispatch table default case.
 * ========================================================================== */

/* Filesystem (Ring 3 -> kernel mediator) */
#define SYS_FS_LISTDIR   30   /* int sys_fs_listdir(char* buf, uint32_t buf_size) */

/* Ring-3 file access (10/12): dm.elf pulls /hello.ko.signed out of the
 * initrd and hands the bytes to SYS_LOAD_MODULE.  30-37 are taken, so these
 * take the next free numbers 38/39/40 (mirrored verbatim in the userland
 * ABI header syscall.h - identical token sequences, safe to include both). */
#define SYS_OPEN_FILE    38   /* long sys_open_file(const char* path) -> fd / -1 */
#define SYS_READ_FILE    39   /* long sys_read_file(int fd, void* buf, uint64_t len) -> bytes / 0 EOF / -1 */
#define SYS_CLOSE_FILE   40   /* long sys_close_file(int fd) -> 0 / -1 */

/* Process/resource management */
#define SYS_GET_QUOTA    31   /* int sys_get_quota(resource_quota_t* q) */
#define SYS_SET_QUOTA    32   /* int sys_set_quota(const resource_quota_t* q) */

/* Decoupled mouse state (absolute position + buttons, latest only) */
#define SYS_GET_MOUSE_STATE 37 /* int sys_get_mouse_state(void* out) -> 0/-1 */

/* ---------------------------------------------------------------------------
 *  Network bridge (Step 13.4)
 *
 *  QEMU has no 802.11 radio, so the "Wi-Fi" tray is bound to the one real
 *  network device the machine owns: the e1000 Ethernet NIC.  SYS_WIFI_SCAN
 *  therefore reports the LIVE link - its name, its real IPv4 address, the
 *  real gateway and whether the link is up - instead of canned test data,
 *  and SYS_WIFI_CONNECT performs the kernel's lease renewal (MAC rotation
 *  + gateway re-resolution).  The ABI is shared verbatim with userland.
 *
 *    SYS_WIFI_SCAN    - fill an array of wifi_net_t with the live link
 *    SYS_WIFI_CONNECT - (re)associate: renew the lease, return 1
 *    SYS_DHCP_RENEW   - renew the lease on demand, return 1 / 0
 * ------------------------------------------------------------------------- */
#define SYS_WIFI_SCAN    42   /* int sys_wifi_scan(wifi_net_t* out, uint32_t bytes) -> count */
#define SYS_WIFI_CONNECT 43   /* int sys_wifi_connect(const char* ssid, const char* pass) -> 1 */
#define SYS_DHCP_RENEW   44   /* int sys_dhcp_renew(void) -> 1 (ok) / 0 (no gateway) */

/* Step 13.x : Loadable Kernel Module management (Ring-3 -> Ring-0 mediator).
 * SYS_LOAD_MODULE(buf_ptr, buf_len, flags) -> 0 on success, negative error.
 *   buf_ptr : user VA of a buffer containing [16-byte size header][ELF][sig]
 *   buf_len : total bytes in that buffer
 *   flags   : 0 = normal (signature required), 1 = dev-mode (allow unsigned)
 * Only Ring-0 code executes the module; Ring-3 merely delivers the bytes.
 */
#define SYS_LOAD_MODULE      50   /* int sys_load_module(void* buf, uint64_t len, uint64_t flags) */

/* Step 13.x : PCI config read for Ring-3 driver manager (device discovery).
 * SYS_PCI_READ(bus, slot, func, off) -> u32 config value or 0xFFFFFFFF if invalid.
 * Allows Ring-3 to enumerate PCI devices and read Vendor/Device IDs without
 * direct port I/O (Ring-3 cannot execute in/out instructions).
 */
#define SYS_PCI_READ         51   /* uint32_t sys_pci_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) */

/* One scanned network entry, now carrying the live link state that the
 * "Network" menu in the GUI displays.  Layout is part of the kernel<->userland
 * ABI and must stay byte-identical on both sides (like fb_info_t / event_t).
 *   ssid      : NUL-terminated network name ("MOP Ethernet (WAN)")
 *   signal    : signal strength in percent (100 for the wired link)
 *   secured   : 1 = password protected, 0 = open network
 *   channel   : radio channel (0/1 for wired)
 *   ip        : dotted-quad of the interface address ("10.0.2.15")
 *   gateway   : dotted-quad of the default gateway ("10.0.2.2")
 *   connected : 1 = link up
 * Size = 78 bytes -> padded to 80. */
typedef struct {
    char     ssid[32];
    uint8_t  signal;
    uint8_t  secured;
    uint8_t  reserved[2];
    uint32_t channel;
    char     ip[16];
    char     gateway[16];
    uint8_t  connected;
    uint8_t  pad[3];
    uint8_t  pad2[2];
} wifi_net_t;

/* Maximum number of networks a single scan may report. */
#define WIFI_MAX_NETS 8

/* User-mode virtual layout */
#define USER_CODE_VA   0x400000ULL
#define USER_STACK_VA  0x401000ULL
#define USER_STACK_TOP (USER_STACK_VA + 0x1000ULL)

#endif /* SYSCALL_EXT_H */
