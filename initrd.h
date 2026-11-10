#ifndef MOP_INITRD_H
#define MOP_INITRD_H

#include <stddef.h>
#include <stdint.h>
#include "vfs.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - USTAR initrd (Initial Ramdisk) driver (Step 4.1)
 *
 *  Parser for a classic USTAR tar stream that has been pre-loaded somewhere
 *  in memory (in this kernel: the bootloader relocates it to 0x20000 and
 *  records its address and size in BOOT_INFO).  `initrd_init` turns the flat
 *  archive into a VFS tree:
 *
 *      /                  FS_DIRECTORY  - synthetic root, children linked
 *      /hello.txt         FS_FILE       - read() streams from the tar blob
 *      /docs/README.txt   FS_FILE       - proves nested path lookup
 *      /cfg/system.conf   FS_FILE
 *      /empty             FS_DIRECTORY  - dir entry with no children
 *
 *  TAR WIRE FORMAT SUPPORTED (1988 POSIX "ustar")
 *  Each on-disk record is 512 bytes:
 *      header   : name[0..99] mode[100..107] size[108..135:octal "01234524"]
 *                 mtime[136..147] chksum[148..155] typeflag[156]
 *                 magic[257..261]="ustar" prefix[345..499] (long names)
 *      payload  : `size` bytes, padded to the next 512-byte boundary
 *      payload of a DIRECTORY entry is empty; full path = prefix + "/" + name
 *      end          : two consecutive all-zero blocks
 *  Typeflags: '0' or NUL = regular file, '5' = directory; anything else is
 *  ignored (synthesized never get mounted here).
 *
 *  MEMORY MODEL (all kernel-heap allocated, returned as a VFS tree):
 *    sg_entries[] : one record per tar entry  (name, size, flags, data ptr)
 *    sg_dirs[]    : one record per unique directory path (incl. synthetic /)
 *    sg_nodes[]   : vfs_node_t array  = root + every dir + every file
 *    Each directory node's fs_data points at a head/tail pair (children list).
 * ------------------------------------------------------------------------- */

/* Parse the archive at `location` (size bytes) and build the VFS tree.
 * Returns the root directory node on success, NULL if the blob is empty,
 * malformed, or the heap cannot fit the metadata. */
vfs_node_t* initrd_init(uintptr_t location, size_t size);

#endif /* MOP_INITRD_H */