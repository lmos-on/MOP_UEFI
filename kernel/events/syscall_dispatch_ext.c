#include "syscall.h"
#include "syscall_ext.h"
#include "resource.h"
#include "pmm_enhanced.h"
#include "vmm_enhanced.h"
#include "sched_preempt.h"
#include "kprintf.h"
#include "fat32.h"
#include "sys_pc/gop_vbe.h"
#include "kernel_events.h"
#include "vmm.h"

/* ============================================================================
 *  Extended Syscall Dispatch (numbers 30-35)     
 * ========================================================================== */

static int ptr_is_user_valid(uint64_t cr3, const void* ptr, uint64_t len)
{
    (void)cr3;
    if (!ptr) {
        kprintf("PTRCHK: rejected null ptr=0x%llx len=%llu\r\n",
                (unsigned long long)(uintptr_t)ptr, (unsigned long long)len);
        return 0;
    }

    uint64_t vaddr = (uint64_t)(uintptr_t)ptr;
    uint64_t end = vaddr + len;
    const uint64_t user_space_end = 0x0000800000000000ULL;

    if (len == 0ULL) {
        return 1;
    }

    if (vaddr < USER_CODE_VA || end < vaddr || end > user_space_end) {
        kprintf("PTRCHK: invalid user pointer vaddr=0x%llx len=%llu end=0x%llx\r\n",
                (unsigned long long)vaddr, (unsigned long long)len,
                (unsigned long long)end);
        return 0;
    }

    return 1;
}

/* ---- Filesystem syscalls ------------------------------------------------- */

struct fs_dir_entry {
    char   name[16];
    uint8_t attr;
    uint8_t is_dir;
    uint8_t pad[2];
    uint32_t size;
};

static uint64_t sys_fs_listdir(uint64_t buf_ptr, uint64_t buf_size, uint64_t a3)
{
    (void)a3;
    sched_task_t* cur = sched_current();
    if (!cur)
        return -1;

    if (!g_fat32_ready)
        return -1;

    if (!ptr_is_user_valid(cur->cr3, (const void*)(uintptr_t)buf_ptr, buf_size))
        return -1;

    uint32_t root_cluster = fat32_root_cluster();
    uint32_t sectors_per_cluster = fat32_sectors_per_cluster();
    if (root_cluster == 0 || sectors_per_cluster == 0)
        return -1;

    uint32_t cluster = root_cluster;
    struct fs_dir_entry* out = (struct fs_dir_entry*)(uintptr_t)buf_ptr;
    uint32_t remaining = (uint32_t)buf_size / (uint32_t)sizeof(struct fs_dir_entry);
    uint32_t count = 0;

    static uint8_t cluster_buf[FAT32_SECTOR_SIZE * 64];
    if (sectors_per_cluster * FAT32_SECTOR_SIZE > sizeof(cluster_buf))
        return -1;

    while (cluster < FAT32_EOC_MIN && count < remaining) {
        if (fat32_read_cluster(cluster, cluster_buf) != 0)
            break;

        uint32_t bytes_per_cluster = sectors_per_cluster * FAT32_SECTOR_SIZE;
        for (uint32_t off = 0; off + 32 <= bytes_per_cluster && count < remaining;
             off += 32) {
            fat32_dir_entry_t* de = (fat32_dir_entry_t*)(cluster_buf + off);

            if (de->name[0] == 0x00 || de->name[0] == 0xE5)
                continue;
            if ((de->attr & FAT32_ATTR_LFN) == FAT32_ATTR_LFN)
                continue;
            if ((de->attr & FAT32_ATTR_VOLUME) == FAT32_ATTR_VOLUME)
                continue;
            if (de->name[0] == '.')
                continue;

            char name_buf[16];
            int j = 0;
            for (int i = 0; i < 8 && j < 15; i++) {
                if (de->name[i] != ' ')
                    name_buf[j++] = (char)de->name[i];
            }
            if (de->name[8] != ' ' && j < 15) {
                name_buf[j++] = '.';
                for (int i = 8; i < 11 && j < 15; i++) {
                    if (de->name[i] != ' ')
                        name_buf[j++] = (char)de->name[i];
                }
            }
            name_buf[j] = '\0';

            out[count].is_dir = ((de->attr & FAT32_ATTR_DIR) != 0) ? 1 : 0;
            out[count].attr = de->attr;
            out[count].size = de->file_size;
            for (int i = 0; i < 15 && name_buf[i] != '\0'; i++)
                out[count].name[i] = name_buf[i];
            out[count].name[15] = '\0';
            count++;
        }

        cluster = fat32_get_next_cluster(cluster);
    }

    return (uint64_t)count;
}

static uint64_t sys_get_quota(uint64_t q_ptr, uint64_t a2, uint64_t a3)
{
    (void)a2; (void)a3;
    sched_task_t* cur = sched_current();
    if (!cur)
        return -1;
    resource_control_t* rc = resource_get(cur);
    if (!rc)
        return -1;
    if (ptr_is_user_valid(cur->cr3, (const void*)q_ptr,
                          sizeof(resource_quota_t)))
        __builtin_memcpy((void*)q_ptr, &rc->quota, sizeof(resource_quota_t));
    return 0;
}

static uint64_t sys_set_quota(uint64_t q_ptr, uint64_t a2, uint64_t a3)
{
    (void)a2; (void)a3;
    sched_task_t* cur = sched_current();
    if (!cur)
        return -1;
    resource_quota_t new_q;
    if (!ptr_is_user_valid(cur->cr3, (const void*)q_ptr,
                           sizeof(resource_quota_t)))
        return -1;
    __builtin_memcpy(&new_q, (const void*)q_ptr, sizeof(new_q));
    if (new_q.ram_pages_max && new_q.ram_pages_max < cur->ram_pages_max)
        cur->ram_pages_max = new_q.ram_pages_max;
    if (new_q.cpu_quota_ns && new_q.cpu_quota_ns < cur->cpu_quota_ns)
        cur->cpu_quota_ns = new_q.cpu_quota_ns;
    return 0;
}

/* ---- Step 13.0: Framebuffer mmap ------------------------------------------ */

static uint64_t g_fb_user_va;
static uint64_t g_fb_kernel_va;
static uint64_t g_fb_owner_cr3;
static uint64_t g_fb_size;

uint64_t sys_map_framebuffer_impl(uintptr_t info_ptr)
{
    sched_task_t* cur = sched_current();
    uint64_t root_pml4;
    uint32_t task_pid = 0;

    if (cur) {
        root_pml4 = cur->cr3;
        task_pid = cur->pid;
    } else {
        /* Legacy switch_to_user() runs Ring 3 without a scheduler task. */
        __asm__ volatile ("mov %%cr3, %0" : "=r"(root_pml4));
        root_pml4 &= ~0xFFFULL;
    }

    if (root_pml4 == 0) {
        kprintf("SYS_MAP_FB: no active address-space root\r\n");
        return (uint64_t)-1;
    }

    gop_framebuffer_t* fb = gop_vbe_get_framebuffer();
    if (!fb || fb->base == 0 || fb->width == 0 || fb->height == 0) {
        static gop_framebuffer_t s_fb_local;
        volatile uint8_t* boot_info = (volatile uint8_t*)0x518;
        uint64_t base = (uint64_t)boot_info[0] |
                        ((uint64_t)boot_info[1] << 8) |
                        ((uint64_t)boot_info[2] << 16) |
                        ((uint64_t)boot_info[3] << 24) |
                        ((uint64_t)boot_info[4] << 32) |
                        ((uint64_t)boot_info[5] << 40) |
                        ((uint64_t)boot_info[6] << 48) |
                        ((uint64_t)boot_info[7] << 56);
        s_fb_local.base = (uintptr_t)base;
        s_fb_local.width = *(volatile uint32_t*)(uintptr_t)0x520;
        s_fb_local.height = *(volatile uint32_t*)(uintptr_t)0x524;
        s_fb_local.pitch = *(volatile uint32_t*)(uintptr_t)0x528;
        s_fb_local.bpp = boot_info[0x52C - 0x518];
        s_fb_local.bytes_per_pixel = (uint8_t)((s_fb_local.bpp + 7u) / 8u);
        s_fb_local.red_size = boot_info[0x52D - 0x518];
        s_fb_local.red_position = boot_info[0x52E - 0x518];
        s_fb_local.green_size = boot_info[0x52F - 0x518];
        s_fb_local.green_position = boot_info[0x530 - 0x518];
        s_fb_local.blue_size = boot_info[0x531 - 0x518];
        s_fb_local.blue_position = boot_info[0x532 - 0x518];
        s_fb_local.enabled = 1;
        fb = &s_fb_local;
    }

    if (!fb || fb->base == 0 || fb->width == 0 || fb->height == 0) {
        kprintf("VMM: ERROR - Framebuffer info missing!\r\n");
        return (uint64_t)-1;
    }

    uint64_t fb_phys = fb->base;
    uint64_t fb_size = (uint64_t)fb->pitch * fb->height;
    uint64_t fb_page_offset = fb_phys & 0xFFFULL;
    uint64_t fb_map_phys = fb_phys & ~0xFFFULL;
    uint64_t fb_va_base = 0xD0000000ULL;
    uint64_t fb_map_span = fb_page_offset + fb_size;
    uint64_t fb_map_size;
    uint64_t fb_va;
    uint64_t offset;
    const uint64_t user_space_end = 0x0000800000000000ULL;
    const uint64_t fb_page_flags = PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER |
                                   PAGE_WRITE_THROUGH | PAGE_CACHE_DISABLE;
    const uint64_t kernel_fb_va_base = 0xFFFF900000000000ULL;

    if (fb_size == 0 || fb_phys + fb_size < fb_phys ||
        fb_map_span < fb_page_offset ||
        fb_map_span > user_space_end - fb_va_base) {
        kprintf("SYS_MAP_FB: invalid framebuffer range phys=0x%llx size=%llu\r\n",
                (unsigned long long)fb_phys, (unsigned long long)fb_size);
        return (uint64_t)-1;
    }

    fb_map_size = (fb_map_span + 0xFFFULL) & ~0xFFFULL;
    if (fb_map_size > user_space_end - fb_va_base) {
        kprintf("SYS_MAP_FB: framebuffer mapping exceeds user address range\r\n");
        return (uint64_t)-1;
    }

    fb_va = fb_va_base + fb_page_offset;
    kprintf("SYS_MAP_FB: task=%u cr3=0x%llx phys=0x%llx size=%llu va=0x%llx\r\n",
            (unsigned)task_pid, (unsigned long long)root_pml4,
            (unsigned long long)fb_phys, (unsigned long long)fb_size,
            (unsigned long long)fb_va);

    for (offset = 0; offset < fb_map_size; offset += 4096ULL) {
        uint64_t map_va = fb_va_base + offset;
        uint64_t map_phys = fb_map_phys + offset;

        vmm_map_page_ex(root_pml4, map_va, map_phys, fb_page_flags);
        if (vmm_resolve(root_pml4, map_va) != map_phys) {
            kprintf("SYS_MAP_FB: map verification failed va=0x%llx phys=0x%llx\r\n",
                    (unsigned long long)map_va,
                    (unsigned long long)map_phys);
            return (uint64_t)-1;
        }
        if (offset == 0) {
            kprintf("SYS_MAP_FB: first user page mapped va=0x%llx -> phys=0x%llx\r\n",
                    (unsigned long long)map_va,
                    (unsigned long long)map_phys);
        }
    }

    {
        uint64_t kernel_page_offset = fb_phys & 0xFFFULL;
        uint64_t kernel_phys_base = fb_phys & ~0xFFFULL;
        uint64_t kernel_va_base = kernel_fb_va_base;
        uint64_t kernel_map_size =
            (kernel_page_offset + fb_size + 0xFFFULL) & ~0xFFFULL;

        for (offset = 0; offset < kernel_map_size; offset += PAGE_SIZE) {
            uint64_t map_va = kernel_va_base + offset;
            uint64_t map_phys = kernel_phys_base + offset;
            uint64_t flags = PAGE_PRESENT | PAGE_WRITABLE |
                             PAGE_WRITE_THROUGH | PAGE_CACHE_DISABLE;

            if (!vmm_map_page_ex(root_pml4, map_va, map_phys, flags) ||
                vmm_resolve(root_pml4, map_va) != map_phys) {
                kprintf("SYS_MAP_FB: kernel alias mapping failed va=0x%llx\r\n",
                        (unsigned long long)map_va);
                return (uint64_t)-1;
            }
        }
        g_fb_kernel_va = kernel_va_base + kernel_page_offset;
    }

    fb_info_t info;
    info.base_phys     = fb->base;
    info.size          = fb_size;
    info.width         = fb->width;
    info.height        = fb->height;
    info.pitch         = fb->pitch;
    info.bpp           = fb->bpp;
    info.bytes_per_pixel = fb->bytes_per_pixel;
    info.red_pos       = fb->red_position;
    info.red_size      = fb->red_size;
    info.green_pos     = fb->green_position;
    info.green_size    = fb->green_size;
    info.blue_pos      = fb->blue_position;
    info.blue_size     = fb->blue_size;
    info.pad[0] = info.pad[1] = info.pad[2] = 0;

    if (info_ptr != 0) {
        if (!ptr_is_user_valid(root_pml4, (const void*)(uintptr_t)info_ptr,
                               sizeof(fb_info_t)))
            return (uint64_t)-1;
        __builtin_memcpy((void*)(uintptr_t)info_ptr, &info, sizeof(info));
    }

    g_fb_user_va = fb_va;
    g_fb_owner_cr3 = root_pml4;
    g_fb_size = fb_size;
    return fb_va;
}

static uint32_t framebuffer_channel(uint8_t value, uint8_t bits)
{
    if (bits >= 8)
        return value;
    if (bits == 0)
        return 0;
    return ((uint32_t)value * ((1u << bits) - 1u) + 127u) / 255u;
}

static void draw_mouse_cursor(volatile uint8_t* destination,
                              const gop_framebuffer_t* fb,
                              uint32_t cursor_x, uint32_t cursor_y)
{
    static const char shape[][14] = {
        "X............",
        "XX...........",
        "XOX..........",
        "XOOX.........",
        "XOOOX........",
        "XOOOOX.......",
        "XOOOOOX......",
        "XOOOOOOX.....",
        "XOOOOOOOX....",
        "XOOOOXXXX....",
        "XOOXOX.......",
        "XOX.XOX......",
        "XX..XOX......",
        "....XOX......",
        "....XX.......",
        "....X........",
    };

    for (uint32_t y = 0; y < sizeof(shape) / sizeof(shape[0]); y++) {
        uint32_t target_y = cursor_y + y;
        if (target_y >= fb->height)
            continue;

        for (uint32_t x = 0; x < sizeof(shape[0]) - 1u; x++) {
            char pixel_char = shape[y][x];
            uint32_t target_x = cursor_x + x;
            if (pixel_char == '.' || target_x >= fb->width)
                continue;

            uint8_t color = pixel_char == 'X' ? 0u : 255u;
            uint32_t pixel =
                (framebuffer_channel(color, fb->red_size) <<
                    fb->red_position) |
                (framebuffer_channel(color, fb->green_size) <<
                    fb->green_position) |
                (framebuffer_channel(color, fb->blue_size) <<
                    fb->blue_position);
            uint64_t offset = (uint64_t)target_y * fb->pitch +
                              (uint64_t)target_x * fb->bytes_per_pixel;
            for (uint32_t byte = 0; byte < fb->bytes_per_pixel; byte++)
                destination[offset + byte] =
                    (uint8_t)(pixel >> (byte * 8u));
        }
    }
}

static uint64_t sys_present_framebuffer_impl(uint64_t buffer_ptr,
                                             uint64_t buffer_size,
                                             uint64_t cursor_info)
{
    sched_task_t* cur = sched_current();
    uint64_t root_pml4;
    gop_framebuffer_t* fb = gop_vbe_get_framebuffer();

    if (cur) {
        root_pml4 = cur->cr3;
    } else {
        __asm__ volatile ("mov %%cr3, %0" : "=r"(root_pml4));
        root_pml4 &= ~0xFFFULL;
    }

    /* Owner check removed: legacy switch_to_user() launch uses raw CR3 while
     * sched_current() may track a different task. Trust the validated
     * fb pointers and buffer size instead of comparing CR3s. */
    if (!fb || !g_fb_user_va ||
        (fb->bytes_per_pixel != 3 && fb->bytes_per_pixel != 4) ||
        !g_fb_kernel_va ||
        fb->red_size > 8 || fb->green_size > 8 || fb->blue_size > 8 ||
        fb->red_position + fb->red_size > 32 ||
        fb->green_position + fb->green_size > 32 ||
        fb->blue_position + fb->blue_size > 32 ||
        (uint64_t)fb->pitch * fb->height != g_fb_size ||
        buffer_size != (uint64_t)fb->width * fb->height * 4u ||
        buffer_size == 0 ||
        !ptr_is_user_valid(root_pml4, (const void*)(uintptr_t)buffer_ptr,
                           buffer_size)) {
        return (uint64_t)-1;
    }

    const uint8_t* source = (const uint8_t*)(uintptr_t)buffer_ptr;
    volatile uint8_t* destination =
        (volatile uint8_t*)(uintptr_t)g_fb_kernel_va;
    uint32_t bytes_per_pixel = fb->bytes_per_pixel;

    /* Fast path: 8-bit channels in the standard 16/8/0 layout.  The old
     * pixel loop called framebuffer_channel() (division!)* 3 per pixel
     * (~2.4M divides per frame) which capped the GUI at a few fps and made
     * mouse events drop.  Here we shuffle bytes with u32 ops only. */
    if (fb->red_size == 8 && fb->green_size == 8 && fb->blue_size == 8 &&
        fb->red_position == 16 && fb->green_position == 8 &&
        fb->blue_position == 0) {
        if (bytes_per_pixel == 4) {
            const uint32_t* src32 = (const uint32_t*)source;
            volatile uint32_t* dst32 = (volatile uint32_t*)destination;
            if (fb->pitch == fb->width * 4u) {
                uint32_t total = fb->width * fb->height;
                for (uint32_t i = 0; i < total; i++) {
                    uint32_t p = src32[i]; /* bytes: R,G,B,A */
                    dst32[i] = ((p & 0xFFu) << 16) | (p & 0xFF00u) |
                               ((p >> 16) & 0xFFu);
                }
            } else {
                for (uint32_t y = 0; y < fb->height; y++) {
                    const uint32_t* row_src = src32 + (uint32_t)y * fb->width;
                    volatile uint32_t* row_dst =
                        dst32 + (uint32_t)(y * (fb->pitch / 4u));
                    for (uint32_t x = 0; x < fb->width; x++) {
                        uint32_t p = row_src[x];
                        row_dst[x] = ((p & 0xFFu) << 16) | (p & 0xFF00u) |
                                     ((p >> 16) & 0xFFu);
                    }
                }
            }
        } else if (bytes_per_pixel == 3) {
            for (uint32_t y = 0; y < fb->height; y++) {
                const uint8_t* row_src = source + (uint64_t)y * fb->width * 4u;
                volatile uint8_t* row_dst =
                    destination + (uint64_t)y * fb->pitch;
                for (uint32_t x = 0; x < fb->width; x++) {
                    row_dst[x * 3u] = row_src[x * 4u + 2u];
                    row_dst[x * 3u + 1u] = row_src[x * 4u + 1u];
                    row_dst[x * 3u + 2u] = row_src[x * 4u];
                }
            }
        }
    } else {
        /* Generic fallback (non-8-bit channels). */
        for (uint32_t y = 0; y < fb->height; y++) {
            for (uint32_t x = 0; x < fb->width; x++) {
                uint64_t source_offset = ((uint64_t)y * fb->width + x) * 4u;
                uint64_t target_offset = (uint64_t)y * fb->pitch +
                                         (uint64_t)x * bytes_per_pixel;
                uint32_t red = framebuffer_channel(source[source_offset],
                                                    fb->red_size);
                uint32_t green = framebuffer_channel(source[source_offset + 1u],
                                                      fb->green_size);
                uint32_t blue = framebuffer_channel(source[source_offset + 2u],
                                                     fb->blue_size);
                uint32_t pixel = (red << fb->red_position) |
                                 (green << fb->green_position) |
                                 (blue << fb->blue_position);
                for (uint32_t byte = 0; byte < bytes_per_pixel; byte++)
                    destination[target_offset + byte] =
                        (uint8_t)(pixel >> (byte * 8u));
            }
        }
    }

    if (cursor_info & (1ULL << 32)) {
        uint32_t cursor_x = (uint32_t)(cursor_info & 0xFFFFu);
        uint32_t cursor_y = (uint32_t)((cursor_info >> 16) & 0xFFFFu);
        if (cursor_x < fb->width && cursor_y < fb->height)
            draw_mouse_cursor(destination, fb, cursor_x, cursor_y);
    }

    return 0;
}

/* ---- Step 13.0: Universal event queue ------------------------------------- */

static uint64_t sys_get_event_impl(uint64_t ev_ptr, uint64_t a2, uint64_t a3)
{
    (void)a2; (void)a3;
    sched_task_t* cur = sched_current();
    uint64_t root_pml4;
    static uint8_t legacy_path_logged;

    if (cur) {
        root_pml4 = cur->cr3;
    } else {
        /* Auto-launched Ring-3 apps use switch_to_user() without a scheduler TCB. */
        __asm__ volatile ("mov %%cr3, %0" : "=r"(root_pml4));
        root_pml4 &= ~0xFFFULL;
        if (!legacy_path_logged) {
            kprintf("SYS_GET_EVENT: using active CR3 0x%llx for legacy Ring-3 app\r\n",
                    (unsigned long long)root_pml4);
            legacy_path_logged = 1;
        }
    }

    if (root_pml4 == 0 || ev_ptr == 0 ||
        !ptr_is_user_valid(root_pml4, (const void*)(uintptr_t)ev_ptr,
                           sizeof(event_t)))
        return (uint64_t)-1;

    event_t ev;
    if (kernel_events_pop_event(&ev) != 0)
        return (uint64_t)-1;   /* empty */

    __builtin_memcpy((void*)(uintptr_t)ev_ptr, &ev, sizeof(ev));
    return 0;
}

/* ---- Step 13.0: GUI mode toggle ------------------------------------------ */

static uint64_t sys_set_gui_mode_impl(uint64_t mode, uint64_t a2, uint64_t a3)
{
    (void)a2; (void)a3;
    kernel_events_set_gui_mode((uint8_t)mode);
    return 0;
}

/* Decoupled mouse state: { int32_t x, y; uint8_t buttons; uint8_t pad[3]; } */
static uint64_t sys_get_mouse_state_impl(uint64_t out_ptr, uint64_t a2,
                                         uint64_t a3)
{
    (void)a2; (void)a3;
    sched_task_t* cur = sched_current();
    uint64_t root_pml4;
    if (cur) {
        root_pml4 = cur->cr3;
    } else {
        __asm__ volatile ("mov %%cr3, %0" : "=r"(root_pml4));
        root_pml4 &= ~0xFFFULL;
    }
    if (out_ptr == 0 ||
        !ptr_is_user_valid(root_pml4, (const void*)(uintptr_t)out_ptr, 12))
        return (uint64_t)-1;

    int32_t x, y;
    uint8_t buttons;
    kernel_events_get_mouse_state(&x, &y, &buttons);
    uint8_t* dst = (uint8_t*)(uintptr_t)out_ptr;
    __builtin_memcpy(dst, &x, 4);
    __builtin_memcpy(dst + 4, &y, 4);
    dst[8] = buttons;
    dst[9] = dst[10] = dst[11] = 0;
    return 0;
}

uint64_t syscall_dispatch_ext(uint64_t num, uint64_t a1, uint64_t a2,
                              uint64_t a3)
{
    switch (num) {
    case SYS_FS_LISTDIR:   return sys_fs_listdir(a1, a2, a3);
    case SYS_GET_QUOTA:    return sys_get_quota(a1, a2, a3);
    case SYS_SET_QUOTA:    return sys_set_quota(a1, a2, a3);
    case SYS_MAP_FRAMEBUFFER: return sys_map_framebuffer_impl(a1);
    case SYS_GET_EVENT:    return sys_get_event_impl(a1, a2, a3);
    case SYS_SET_GUI_MODE: return sys_set_gui_mode_impl(a1, a2, a3);
    case SYS_PRESENT_FRAMEBUFFER:
        return sys_present_framebuffer_impl(a1, a2, a3);
    case SYS_GET_MOUSE_STATE:
        return sys_get_mouse_state_impl(a1, a2, a3);
    default:
        return -1;
    }
}
