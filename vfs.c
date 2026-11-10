#include "vfs.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - VFS dispatcher (Step 4.1)
 *
 *  Thin, uniform gluing over whatever node a filesystem provides.  All four
 *  wrappers are NULL-tolerating so `kill` a failed mount cannot crash the
 *  caller; a missing operation pointer just degenerates to "0 bytes"
 *  (read/write) or "no such entry" (finddir/readdir NULL).
 * ------------------------------------------------------------------------- */

vfs_node_t* vfs_root = 0;

uint32_t vfs_read(vfs_node_t* node, uint32_t offset, uint32_t size,
                  uint8_t* buffer)
{
    if (node && node->read)
        return node->read(node, offset, size, buffer);
    return 0;
}

uint32_t vfs_write(vfs_node_t* node, uint32_t offset, uint32_t size,
                   const uint8_t* buffer)
{
    if (node && node->write)
        return node->write(node, offset, size, buffer);
    return 0;
}

void vfs_open(vfs_node_t* node)
{
    if (node && node->open)
        node->open(node);
}

void vfs_close(vfs_node_t* node)
{
    if (node && node->close)
        node->close(node);
}

/* Directory-only dispatch: scanning a non-directory node is a caller bug. */
vfs_node_t* vfs_finddir(vfs_node_t* node, const char* name)
{
    if (node && (node->flags & FS_DIRECTORY) && node->finddir)
        return node->finddir(node, name);
    return 0;
}

struct dirent* vfs_readdir(vfs_node_t* node, uint32_t index)
{
    if (node && (node->flags & FS_DIRECTORY) && node->readdir)
        return node->readdir(node, index);
    return 0;
}

/* Resolve a '/'-separated absolute path ("bin/payload.elf" -> the payload
 * node).  Each component is a single vfs_finddir hop, so backing filesystems
 * only ever implement the parent->child primitive.  Leading slashes are
 * collapsed; a path "" or "/" returns the root itself. */
vfs_node_t* vfs_resolve(vfs_node_t* root, const char* path)
{
    vfs_node_t* cur = root;
    const char* p   = path;

    if (!cur || !path)
        return 0;

    while (*p) {
        char    name[64];
        unsigned n = 0;

        while (*p == '/')                 /* collapse leading slashes    */
            p++;
        if (!*p)
            break;
        while (*p && *p != '/' && n < 63)
            name[n++] = *p++;
        name[n] = '\0';

        cur = vfs_finddir(cur, name);
        if (!cur)
            return 0;                     /* dead end mid-path          */
    }
    return cur;
}