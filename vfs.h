#ifndef MOP_VFS_H
#define MOP_VFS_H

#include <stdint.h>

/* ----------------------------------------------------------------------------
 *  MOP OS - Virtual File System layer (Step 4.1)
 *
 *  A tiny VFS in the spirit of the classic "ToS"/JamesM kernels: every object
 *  that lives under a path is a `vfs_node_t` carrying its type, size and a set
 *  of operation function pointers.  Drivers (like the USTAR initrd filesystem)
 *  allocate nodes, fill the pointers with their own handlers, and link their
 *  children together with `next`.  The `vfs_*` wrappers below are the only
 *  filesystem API the rest of the kernel calls.
 *
 *  NODE TYPES (single-bit flags, stored in vfs_node_t.flags):
 *     FS_FILE        regular file            (readable / maybe writable)
 *     FS_DIRECTORY   directory               (readdir / finddir)
 *     FS_CHARDEVICE  character device        (raw byte stream)
 *     FS_BLOCKDEVICE block device            (fixed 512B sectors)
 *
 *  INTERFACE CONTRACTS (kernel <-> driver):
 *     read   (node, off, size, buf) -> bytes actually read.  Clamping at EOF
 *            is the driver's job; returning fewer bytes than requested is LEGAL
 *            and simply means "no more data".
 *     write  (node, off, size, buf) -> bytes actually written, or 0 if the
 *            node is read-only (driver leaves the pointer NULL then).
 *     open   / close - opportunistic hooks (may be NULL / no-ops).
 *     readdir(node, index) -> a `struct dirent` describing child `index`,
 *            starting at 0 = "." and 1 = "..".  Returns NULL past the end.
 *     finddir(node, name)  -> the child node with `name`, or NULL.
 * ------------------------------------------------------------------------- */

#define FS_FILE          0x01u
#define FS_DIRECTORY     0x02u
#define FS_CHARDEVICE    0x03u
#define FS_BLOCKDEVICE   0x04u

struct vfs_node;

/* dirent is what readdir hands back: a STABLE snapshot of one directory slot.
 * Drivers keep a private static copy and overwrite it on each call. */
struct dirent {
    char     name[64];
    uint32_t ino;
    uint32_t type;                 /* FS_* flag of the child                  */
};

typedef uint32_t (*read_type_t)(struct vfs_node*, uint32_t offset,
                                uint32_t size, uint8_t* buffer);
typedef uint32_t (*write_type_t)(struct vfs_node*, uint32_t offset,
                                 uint32_t size, const uint8_t* buffer);
typedef void (*open_type_t)(struct vfs_node*);
typedef void (*close_type_t)(struct vfs_node*);
typedef struct dirent* (*readdir_type_t)(struct vfs_node*, uint32_t index);
typedef struct vfs_node* (*finddir_type_t)(struct vfs_node*, const char* name);

typedef struct vfs_node {
    char              name[64];   /* RULE: never more than 63 chars + NUL   */
    uint32_t          flags;      /* FS_* node type bits                     */
    uint32_t          permissions;/* 0o644 files, 0o755 dirs, etc.           */
    uint32_t          size;       /* bytes (files), child count (dirs opt.)  */
    uint32_t          inode;      /* fs-private unique index                 */

    read_type_t       read;
    write_type_t      write;
    open_type_t       open;
    close_type_t      close;
    readdir_type_t    readdir;
    finddir_type_t    finddir;

    /* driver-local fields, understood only by the owning filesystem: */
    struct vfs_node*  next;       /* sibling pointer on a directory's list   */
    void*             fs_data;    /* private backing info (entry, dir state) */
} vfs_node_t;

/* Global root of the whole namespace; each filesystem sets this when it takes
 * over, or the kernel assigns it explicitly after mounting. */
extern vfs_node_t* vfs_root;

/* ---- Kernel-facing wrappers.  Each checks the node tips and dispatches. ---- */
uint32_t      vfs_read(vfs_node_t* node, uint32_t offset, uint32_t size,
                       uint8_t* buffer);
uint32_t      vfs_write(vfs_node_t* node, uint32_t offset, uint32_t size,
                        const uint8_t* buffer);
void          vfs_open(vfs_node_t* node);
void          vfs_close(vfs_node_t* node);
vfs_node_t*   vfs_finddir(vfs_node_t* node, const char* name);
struct dirent* vfs_readdir(vfs_node_t* node, uint32_t index);
vfs_node_t*   vfs_resolve(vfs_node_t* root, const char* path);

#endif /* MOP_VFS_H */