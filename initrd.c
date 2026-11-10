#include <stdint.h>
#include "initrd.h"
#include "heap.h"
#include "kprintf.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - USTAR initrd driver (Step 4.1)
 *
 *  See initrd.h for the wire format.  Layout of the driver's heap metadata:
 *
 *      sg_entries[n]   parsed tar records:  path, name, size, flags, data ptr
 *      sg_dirs[n]      every unique directory PATH, one per dir node
 *      sg_nodes[n]     the VFS nodes:  root + dirs + files, one big slab
 *
 *  Every directory node's fs_data points at an initrd_dirfile_t holding the
 *  head/tail of its doubly-, er, SINGLY linked child list (vfs_node_t.next).
 *  Files carry fs_data = &sg_entries[their index], so initrd_read() can walk
 *  straight into the archive payload.
 * ------------------------------------------------------------------------- */

#define IR_BLOCK       512u    /* one tar record (header or aligned data)    */
#define IR_PATH_CAP    128u    /* max archive path incl. NUL                 */
#define IR_NAME_CAP    64u     /* vfs_node_t.name capacity                   */

typedef struct initrd_entry {
    uint8_t* data;             /* points AT the payload inside the archive  */
    uint32_t size;
    uint32_t flags;            /* FS_FILE or FS_DIRECTORY                   */
    char     path[IR_PATH_CAP];
    char     name[IR_NAME_CAP]; /* basename, e.g. "README.txt"              */
} initrd_entry_t;

typedef struct initrd_dirfile {   /* the child-list state hanging off a dir */
    vfs_node_t* head;
    vfs_node_t* tail;
} initrd_dirfile_t;

typedef struct initrd_dirrec {
    char        path[IR_PATH_CAP];
    vfs_node_t* node;
} initrd_dirrec_t;

static initrd_entry_t* sg_entries;
static uint32_t        sg_count;
static initrd_dirrec_t* sg_dirs;       /* sorted? no - insertion order only */
static uint32_t        sg_ndirs;
static vfs_node_t*     sg_nodes;
static struct dirent   sg_dirent;      /* one stable readdir reply slot     */

/* ---- tiny libk helpers (no libc in a freestanding kernel) ---------------- */
static int ir_cmp(const char* a, const char* b)
{
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

static void ir_copy(char* out, unsigned cap, const char* src)
{
    unsigned i;
    for (i = 0; i + 1 < cap && src[i]; i++)
        out[i] = src[i];
    out[i] = '\0';
}

/* Pointer to the final path component ("docs/README.txt" -> "README.txt"). */
static const char* ir_basename(const char* p)
{
    const char* last = p;
    for (; *p; p++)
        if (*p == '/')
            last = p + 1;
    return last;
}

/* Write the parent directory of `path` into `out` ("" for a top-level item). */
static void ir_parent(const char* path, char* out, unsigned cap)
{
    unsigned i;
    unsigned slash = 0;               /* index OF the last '/'  */

    out[0] = '\0';
    for (i = 0; path[i] && i + 1 < cap; i++) {
        out[i] = path[i];
        if (path[i] == '/')
            slash = i;
    }
    out[i] = '\0';
    out[slash] = '\0';                /* cut AT the last slash: "a/b/c"->
                                       "a/b", "a/b/"->"a/b", "x"->"" (root) */
}

/* Parse an octal ASCII numeric field (size, mode, ...) from the header. */
static uint64_t ir_octal(const uint8_t* s, unsigned n)
{
    uint64_t v = 0;
    unsigned i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\0'))
        i++;
    for (; i < n && s[i] >= '0' && s[i] <= '7'; i++)
        v = (v << 3) | (uint64_t)(s[i] - '0');
    return v;
}

/* Map a tar header typeflag to FS_* (0 = not a usable entry). */
static uint32_t ir_typeflag_flag(uint8_t t)
{
    if (t == 0 || t == '0') return FS_FILE;
    if (t == '5')            return FS_DIRECTORY;
    return 0;
}

/* ----------------------------------------------------------------------------
 *  I/O handlers installed into the VFS nodes by initrd_init.
 * ------------------------------------------------------------------------- */
static uint32_t initrd_read(vfs_node_t* node, uint32_t offset, uint32_t size,
                            uint8_t* buffer)
{
    initrd_entry_t* e = (initrd_entry_t*)node->fs_data;
    uint32_t        take;
    uint32_t        k;

    if (e == 0 || offset >= e->size)
        return 0;

    take = (e->size - offset < size) ? e->size - offset : size;
    for (k = 0; k < take; k++)
        buffer[k] = e->data[offset + k];
    return take;
}

static void initrd_open(vfs_node_t* node)
{
    /* Read-only ramdisk nodes: open has nothing to state. */
    (void)node;
}

static void initrd_close(vfs_node_t* node)
{
    (void)node;
}

static struct dirent* initrd_readdir(vfs_node_t* node, uint32_t index)
{
    initrd_dirfile_t* df;
    vfs_node_t*       c;
    uint32_t          k;

    if ((node->flags & FS_DIRECTORY) == 0)
        return 0;

    if (index == 0) {
        ir_copy(sg_dirent.name, 64, ".");
        sg_dirent.ino  = node->inode;
        sg_dirent.type = FS_DIRECTORY;
        return &sg_dirent;
    }
    if (index == 1) {
        ir_copy(sg_dirent.name, 64, "..");
        sg_dirent.ino  = vfs_root ? vfs_root->inode : node->inode;
        sg_dirent.type = FS_DIRECTORY;
        return &sg_dirent;
    }

    df = (initrd_dirfile_t*)node->fs_data;
    k  = 2;
    for (c = df ? df->head : 0; c; c = c->next) {
        if (k == index) {
            ir_copy(sg_dirent.name, 64, c->name);
            sg_dirent.ino  = c->inode;
            sg_dirent.type = c->flags;
            return &sg_dirent;
        }
        k++;
    }
    return 0;                            /* index beyond the last child     */
}

static vfs_node_t* initrd_finddir(vfs_node_t* node, const char* name)
{
    initrd_dirfile_t* df;
    vfs_node_t*       c;

    if ((node->flags & FS_DIRECTORY) == 0)
        return 0;
    if (ir_cmp(name, ".") == 0)
        return node;
    if (ir_cmp(name, "..") == 0)
        return vfs_root ? vfs_root : node;   /* flat roots: ".." = "/"      */

    df = (initrd_dirfile_t*)node->fs_data;
    for (c = df ? df->head : 0; c; c = c->next)
        if (ir_cmp(c->name, name) == 0)
            return c;
    return 0;
}

/* ---- node construction helpers -------------------------------------------- */
static void node_reset(vfs_node_t* n)
{
    unsigned k;
    for (k = 0; k < IR_NAME_CAP; k++) n->name[k] = '\0';
    n->flags = 0;
    n->permissions = 0;
    n->size = 0;
    n->inode = 0;
    n->read = 0;
    n->write = 0;                     /* ramdisk is read-only, stays NULL    */
    n->open = initrd_open;
    n->close = initrd_close;
    n->readdir = 0;
    n->finddir = 0;
    n->next = 0;
    n->fs_data = 0;
}

static void initrd_dirnode(vfs_node_t* n, const char* path)
{
    node_reset(n);
    ir_copy(n->name, IR_NAME_CAP, ir_basename(path));
    n->flags = FS_DIRECTORY;
    n->permissions = 0x1EDu;          /* 0o755                              */
    n->readdir = initrd_readdir;
    n->finddir = initrd_finddir;
    n->fs_data = kmalloc(sizeof(initrd_dirfile_t));  /* head/tail list      */
    if (n->fs_data) {
        initrd_dirfile_t* d = (initrd_dirfile_t*)n->fs_data;
        d->head = 0;
        d->tail = 0;
    }
}

static void ir_append(initrd_dirfile_t* df, vfs_node_t* n)
{
    if (df == 0)
        return;
    n->next = 0;
    if (df->head == 0)
        df->head = n;
    else
        df->tail->next = n;
    df->tail = n;
}

/* ----------------------------------------------------------------------------
 *  initrd_init(location, size):  mount the archive.
 * ------------------------------------------------------------------------- */
vfs_node_t* initrd_init(uintptr_t location, size_t size)
{
    uint8_t*       p = (uint8_t*)location;
    size_t         rem = size;
    uint8_t*       h;
    uint32_t       cnt = 0;
    uint32_t       cap, i, e, k;
    uint32_t       used = 0;
    uint32_t       nnodes = 0;
    vfs_node_t*    root;
    vfs_node_t**   map;

    sg_entries = 0; sg_dirs = 0; sg_nodes = 0; sg_count = 0; sg_ndirs = 0;
    if (location == 0 || size < IR_BLOCK) {
        kprintf("initrd: invalid archive span addr=0x%llx size=%u\r\n",
                (unsigned long long)location, (unsigned)size);
        return 0;
    }

    /* ---- Pass 1 : count valid entries ---------------------------------- */
    while (rem >= IR_BLOCK) {
        uint64_t fsz;
        uint64_t adv;

        h = p;
        if (h[0] == '\0')                 /* end-of-archive zero block       */
            break;
        fsz = ir_octal(h + 124, 12);
        adv = IR_BLOCK + ((fsz + IR_BLOCK - 1) / IR_BLOCK) * IR_BLOCK;
        if (adv > rem || fsz > 0xFFFFFFFFULL) {
            kprintf("initrd: truncated/oversized tar record at offset=%u\r\n",
                    (unsigned)(p - (uint8_t*)location));
            return 0;
        }
        if (ir_typeflag_flag(h[156]))
            cnt++;
        p += (size_t)adv;
        rem -= (size_t)adv;
    }
    if (cnt == 0) {
        kprintf("initrd: no supported tar records (magic=%02x%02x%02x%02x%02x type=%u)\r\n",
                (unsigned)h[257], (unsigned)h[258], (unsigned)h[259],
                (unsigned)h[260], (unsigned)h[261], (unsigned)h[156]);
        return 0;
    }

    sg_entries = (initrd_entry_t*)kmalloc(cnt * sizeof(initrd_entry_t));
    if (sg_entries == 0) {
        kprintf("initrd: heap allocation failed for %u entry records\r\n",
                (unsigned)cnt);
        return 0;
    }
    sg_count = cnt;

    /* ---- Pass 2 : fill the entry records -------------------------------- */
    p = (uint8_t*)location;
    rem = size;
    e = 0;
    while (rem >= IR_BLOCK && e < cnt) {
        char     pbuf[2 * IR_PATH_CAP];
        uint64_t fsz, adv;
        unsigned o;

        h = p;
        if (h[0] == '\0') break;

        fsz = ir_octal(h + 124, 12);
        adv = IR_BLOCK + ((fsz + IR_BLOCK - 1) / IR_BLOCK) * IR_BLOCK;
        if (adv > rem || fsz > 0xFFFFFFFFULL) {
            kprintf("initrd: tar record changed/truncated during parse\r\n");
            return 0;
        }

        /* USTAR names are fixed-width fields, not C strings. */
        o = 0;
        {
            unsigned c = 0;
            int has_ustar_prefix = h[257] == 'u' && h[258] == 's' &&
                                   h[259] == 't' && h[260] == 'a' &&
                                   h[261] == 'r';
            if (has_ustar_prefix) {
                for (; c < 155u && h[345 + c] != '\0' &&
                       o < 2 * IR_PATH_CAP - 2; c++)
                    pbuf[o++] = (char)h[345 + c];
                if (c != 0 && o < 2 * IR_PATH_CAP - 2)
                    pbuf[o++] = '/';
            }
            for (c = 0; c < 100u && h[c] != '\0' &&
                 o < 2 * IR_PATH_CAP - 2; c++)
                pbuf[o++] = (char)h[c];
        }
        pbuf[o] = '\0';
        while (o > 0 && pbuf[o - 1] == '/')   /* dirs carry a trailing '/'  */
            pbuf[--o] = '\0';

        if (ir_typeflag_flag(h[156])) {
            sg_entries[e].data  = h + IR_BLOCK;
            sg_entries[e].size  = (uint32_t)fsz;
            sg_entries[e].flags = ir_typeflag_flag(h[156]);
            ir_copy(sg_entries[e].path, IR_PATH_CAP, pbuf);
            ir_copy(sg_entries[e].name, IR_NAME_CAP, ir_basename(pbuf));
            e++;
        }

        p  += (size_t)adv;
        rem -= (size_t)adv;
    }
    if (e != cnt) {
        kprintf("initrd: parsed %u of %u supported records\r\n",
                (unsigned)e, (unsigned)cnt);
        return 0;
    }

    /* ---- Directory path set: parents of every entry + every explicit dir
     *      + the synthetic root "".  Dirs[0] is ALWAYS this root. ---------- */
    cap = sg_count * 2 + 16;   /* generous: root + all unique parents + explicit dirs */
    sg_dirs = (initrd_dirrec_t*)kmalloc(cap * sizeof(initrd_dirrec_t));
    if (sg_dirs == 0) {
        kprintf("initrd: heap allocation failed for directory table\r\n");
        return 0;
    }
    sg_ndirs = 0;

    {
        unsigned j;
        for (j = 0; j < cap; j++) sg_dirs[j].path[0] = '\0';

        /* ensure_dir(): add `path` if missing, return its dirrec index. */
        /* (uses the same sg_dirs being built; insertion order preserved) */
        #define ENSURE(p) do {                                 \
            uint32_t _q; int _found = 0;                      \
            for (_q = 0; _q < sg_ndirs; _q++)                  \
                if (ir_cmp(sg_dirs[_q].path, (p)) == 0)        \
                    _found = 1;                                \
            if (!_found) {                                     \
                ir_copy(sg_dirs[sg_ndirs].path, IR_PATH_CAP, (p)); \
                sg_dirs[sg_ndirs].node = 0;                    \
                sg_ndirs++;                                    \
            }                                                  \
        } while (0)

        ENSURE("");
        for (e = 0; e < sg_count; e++) {
            char pb[IR_PATH_CAP];
            ir_parent(sg_entries[e].path, pb, IR_PATH_CAP);
            ENSURE(pb);
            if (sg_entries[e].flags & FS_DIRECTORY)
                ENSURE(sg_entries[e].path);
        }
        #undef ENSURE
    }

    /* ---- Allocate the VFS node slab and build the tree ------------------ */
    for (e = 0; e < sg_count; e++)
        if (sg_entries[e].flags == FS_FILE)
            nnodes++;
    nnodes += sg_ndirs;                     /* root + every dir              */

    sg_nodes = (vfs_node_t*)kmalloc(nnodes * sizeof(vfs_node_t));
    if (sg_nodes == 0) {
        kprintf("initrd: heap allocation failed for %u VFS nodes\r\n",
                (unsigned)nnodes);
        return 0;
    }

    map = (vfs_node_t**)kmalloc(sg_count * sizeof(vfs_node_t*));
    if (map == 0) {
        kprintf("initrd: heap allocation failed for entry map\r\n");
        return 0;
    }

    /* root (dirs[0] is "") */
    root = &sg_nodes[used++];
    node_reset(root);
    ir_copy(root->name, IR_NAME_CAP, "/");
    root->flags = FS_DIRECTORY;
    root->permissions = 0x1EDu;
    root->inode = 0;
    root->readdir = initrd_readdir;
    root->finddir = initrd_finddir;
    root->fs_data = kmalloc(sizeof(initrd_dirfile_t));
    if (root->fs_data == 0) {
        kprintf("initrd: heap allocation failed for root directory state\r\n");
        return 0;
    }
    {
        initrd_dirfile_t* d = (initrd_dirfile_t*)root->fs_data;
        d->head = 0; d->tail = 0;
    }
    sg_dirs[0].node = root;

    /* remaining directories */
    for (i = 1; i < sg_ndirs; i++) {
        vfs_node_t* n = &sg_nodes[used++];
        initrd_dirnode(n, sg_dirs[i].path);
        if (n->fs_data == 0) {
            kprintf("initrd: heap allocation failed for directory '%s'\r\n",
                    sg_dirs[i].path);
            return 0;
        }
        n->inode = used - 1;
        sg_dirs[i].node = n;
    }

    /* files, and the entry->node map (also covers dir entries) */
    for (e = 0; e < sg_count; e++) {
        map[e] = 0;
        if (sg_entries[e].flags == FS_FILE) {
            vfs_node_t* n = &sg_nodes[used++];
            node_reset(n);
            ir_copy(n->name, IR_NAME_CAP, sg_entries[e].name);
            n->flags = FS_FILE;
            n->permissions = 0x1A4u;       /* 0o644                          */
            n->size = sg_entries[e].size;
            n->inode = used - 1;
            n->read = initrd_read;
            n->fs_data = &sg_entries[e];
            map[e] = n;
        } else {                           /* explicit dir entry -> its node */
            for (k = 0; k < sg_ndirs; k++)
                if (ir_cmp(sg_dirs[k].path, sg_entries[e].path) == 0) {
                    map[e] = sg_dirs[k].node;
                    break;
                }
        }
    }

    /* ---- Link every node under its parent directory --------------------- */
    for (e = 0; e < sg_count; e++) {
        char pb[IR_PATH_CAP];
        ir_parent(sg_entries[e].path, pb, IR_PATH_CAP);
        for (k = 0; k < sg_ndirs; k++)
            if (ir_cmp(sg_dirs[k].path, pb) == 0) {
                initrd_dirfile_t* df = (initrd_dirfile_t*)sg_dirs[k].node->fs_data;
                ir_append(df, map[e]);
                break;
            }
    }

    kprintf("initrd: mounted %u records, %u dirs, %u nodes\r\n",
            (unsigned)sg_count, (unsigned)sg_ndirs, (unsigned)nnodes);
    return root;
}