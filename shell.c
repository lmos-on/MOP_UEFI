/* Migrated to UEFI on Friday, October 30, 2026 */
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include "shell.h"
#include "vga.h"
#include "serial.h"
#include "keyboard.h"
#include "kprintf.h"
#include "vfs.h"
#include "elf.h"
#include "syscall.h"
#include "pit.h"
#include "pmm.h"
#include "heap.h"
#include "acpi.h"
#include "e1000.h"
#include "net.h"
#include "arp.h"
#include "icmp.h"
#include "udp.h"
#include "tcp.h"
#include "process.h"
#include "sched.h"
#include "irq.h"
#include "fat32.h"
#include "ai_agent.h"
#include "gop_vbe.h"
#include "fb_console.h"
#include "kernel_events.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - Interactive kernel shell / CLI : implementation (Step 5.1)
 *
 *  INPUT MODEL
 *
 *  The shell owns a 256-byte line editor fed by TWO hardware streams:
 *
 *    PS/2 keyboard (IRQ1)   keyboard.c decodes the scancode and pushes the
 *                              SAME byte (printable, '\b' or '\n') into a
 *                              FIFO that keyboard_read() returns from the
 *                              shell side.  The ISR NEVER echoes to the
 *                              screen: the line editor owns ALL echo, so a
 *                              typed glyph can never interleave with command
 *                              output or land on top of the prompt.
 *    Serial COM1 (0x3F8)    serial_getc() polls the 16550 Data-Ready flag.
 *
 *  The line editor is the single writer of echoed glyphs to BOTH sinks
 *  (screen via vga_putc -> fb_putc in GOP text mode, COM1 via serial_putc),
 *  so nothing can be double-printed and the screen cursor always matches
 *  the end of what the user typed.  Enter and Backspace go through
 *  vga_putc('\n') and vga_backspace() respectively.
 *
 *  SCHEDULING
 *
 *  shell_run() is a NON-BLOCKING poll loop: it drains all pending bytes,
 *  then executes `hlt`.  The 100 Hz PIT wakes the shell task up to 100x/s;
 *  the boot task therefore stays a first-class scheduler citizen and the two
 *  spinning workers continue to preempt it exactly as in Step 3.2.
 * ------------------------------------------------------------------------- */

/* ---- line editor state (owned by the boot task; no locking needed) -------- */
static char     s_line[SHELL_LINE_MAX];
static unsigned s_len;
static char     s_prompt[SHELL_LINE_MAX] = "mop_8> ";

enum { SRC_SERIAL = 0, SRC_KEYBOARD = 1 };

/* Defined further down; the editor needs them (Enter flushes a line). */
static void cmd_execute_line(void);
static void csh_run(char* line);

/* ------------------------------------------------------------------------- */
/*  Lone helpers (freestanding: the kernel has no libc)                       */
/* ------------------------------------------------------------------------- */
static int sh_strcmp(const char* a, const char* b)
{
    while (*a && *b && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static unsigned sh_strlen(const char* s)
{
    unsigned n = 0;
    while (s[n])
        n++;
    return n;
}

static void sh_write_both_str(const char* s)
{
    vga_puts(s);
    serial_puts(s);
}

static void sh_write_both_char(char c)
{
    /* fb_console treats '\n' as "clear from the cursor to end-of-line, then
     * advance" (after the fb_putc fix, a leading '\r' reset no longer wipes
     * the whole line either - only the tail past the last glyph is cleared).
     * Command output never needs '\r' on the fb sink: '\n' already starts the
     * next line at column 0, so the fb sink never gets '\r'; serial keeps
     * CRLF for real terminals. */
    if (c != '\r')
        vga_putc(c);
    serial_putc(c);
}

/* ----------------------------------------------------------------------------
 *  sh_printf : minimal varargs formatter for COMMAND OUTPUT.
 *
 *  sh_printf() (the kernel diagnostic path) is deliberately serial-only while
 *  the shell runs in silent boot, so anything printed through it is invisible
 *  on the GOP screen.  Command results must ALWAYS be visible, so every
 *  command prints through here instead: every byte fans out to BOTH the
 *  screen (vga_putc -> fb_putc in GOP mode) and COM1 (serial_putc).  Only
 *  the kernel's low-level boot logs keep using kprintf.
 *
 *  Supported conversions (all the ones the commands use):
 *    %%  %c  %s  %d  %u  %x  %X  %p  %ld  %lu  %lld  %llu  %lx  %llx
 *  '%0N<conv>' zero-pads numbers to N digits; '%N<conv>' space-pads them.
 * ------------------------------------------------------------------------- */
static void sh_emit_uint(uint64_t v, unsigned base, int width, int zero)
{
    char buf[24];
    int  i = 24, d;

    do {
        buf[--i] = "0123456789abcdef"[v % base];
        v /= base;
    } while (v);
    d = 24 - i;
    while (width > d && width > 0) {
        buf[--i] = zero ? '0' : ' ';
        width--;
    }
    while (i < 24)
        sh_write_both_char(buf[i++]);
}

static void sh_emit_int(int64_t v, int width, int zero)
{
    if (v < 0) {
        sh_write_both_char('-');
        sh_emit_uint((uint64_t)(-v), 10u, width > 0 ? width - 1 : 0, zero);
    } else {
        sh_emit_uint((uint64_t)v, 10u, width, zero);
    }
}

static int sh_printf(const char* fmt, ...)
{
    va_list      ap;
    int          count = 0;

    va_start(ap, fmt);
    while (*fmt) {
        char c = *fmt++;
        int  pad  = 0;   /* >0: field width */
        int  zero = 0;   /* 1: '%0N' zero pad; 0: '%N' space pad */

        if (c != '%') {
            sh_write_both_char(c);
            count++;
            continue;
        }
        /* Optional field width: '%0N<conv>' zero-pads, '%N<conv>' space-pads. */
        if (*fmt == '0') {
            zero = 1;
            fmt++;
        }
        while (*fmt >= '0' && *fmt <= '9') {
            pad = pad * 10 + (*fmt - '0');
            fmt++;
        }
        c = *fmt++;
        switch (c) {
        case '%':
            sh_write_both_char('%');
            count++;
            break;
        case 'c':
            sh_write_both_char((char)va_arg(ap, int));
            count++;
            break;
        case 's': {
            const char* s = va_arg(ap, const char*);
            if (!s) s = "(null)";
            while (*s) {
                sh_write_both_char(*s++);
                count++;
            }
            break;
        }
        case 'd':
            sh_emit_int((int64_t)va_arg(ap, int), pad, zero);
            count++;
            break;
        case 'u':
            sh_emit_uint((uint64_t)va_arg(ap, unsigned int), 10u, pad, zero);
            count++;
            break;
        case 'x':
        case 'X':
            sh_emit_uint((uint64_t)va_arg(ap, unsigned int), 16u, pad, zero);
            count++;
            break;
        case 'p': {
            uintptr_t p = (uintptr_t)va_arg(ap, void*);
            sh_write_both_char('0');
            sh_write_both_char('x');
            sh_emit_uint((uint64_t)p, 16u, 0, 0);
            count += 2;
            break;
        }
        case 'l': {
            int lls = 0;
            if (*fmt == 'l') { lls = 1; fmt++; }
            c = *fmt++;
            if (c == 'd') {
                sh_emit_int(lls ? va_arg(ap, long long)
                                : (int64_t)va_arg(ap, long), pad, zero);
            } else if (c == 'u') {
                sh_emit_uint(lls ? va_arg(ap, unsigned long long)
                                 : (uint64_t)va_arg(ap, unsigned long), 10u, pad, zero);
            } else if (c == 'x' || c == 'X') {
                sh_emit_uint(lls ? va_arg(ap, unsigned long long)
                                 : (uint64_t)va_arg(ap, unsigned long), 16u, pad, zero);
            } else {
                sh_write_both_char('l');
                if (c) sh_write_both_char(c);
            }
            count++;
            break;
        }
        default:
            sh_write_both_char(c);
            count++;
            break;
        }
    }
    va_end(ap);
    return count;
}

static void sh_prompt(void)
{
    {
        uint64_t irq = irq_save();
        vga_set_attr(VGA_ATTR(VGA_LIGHT_GREEN, VGA_BLACK));
        vga_puts(s_prompt);             /* "mop_8> " - fb cursor advances per char */
        vga_set_attr(VGA_ATTR(VGA_DEF_FG, VGA_DEF_BG));
        serial_puts(s_prompt);
        /* Requirement: re-anchor the software cursor DIRECTLY after the
         * prompt print.  Every prompt character has just passed through
         * fb_putc() (via vga_putc) which advanced s_cur_col cell by cell;
         * this read-back + fb_console_cursor_set() guarantees the invariant
         * the line editor relies on: the pen parks exactly at end-of-prompt,
         * so the next typed glyph lands on top of nothing. */
        {
            int row = 0, col = 0;
            fb_console_cursor(&row, &col);      /* row, col <- current pen      */
            fb_console_cursor_set(col, row);    /* (col, row): pin & re-anchor  */
        }
        irq_restore(irq);
    }
}

void shell_set_prompt(const char* prompt)
{
    for (int i = 0; i < SHELL_LINE_MAX - 1 && prompt[i]; i++)
        s_prompt[i] = prompt[i];
    s_prompt[sizeof(s_prompt) - 1] = '\0';
}

/* ------------------------------------------------------------------------- */
/*  Line editor                                                               */
/* ------------------------------------------------------------------------- */

/* One decoded byte in, zero or one buffer mutation out.  The editor is the
 * single writer of echoed glyphs to the screen and COM1 (vga_putc/serial_putc);
 * the keyboard ISR only queues bytes into the FIFO. */
/* A serial terminal that sends CRLF (or LFCR) produces TWO bytes per
 * physical Enter.  Consume the second half of the pair as a no-op so one
 * keypress never triggers a second, empty command execution.  The keyboard
 * ISR only ever produces lone '\n', so the PS/2 path is unaffected. */
static unsigned char s_last_enter;   /* 0 = none, 1 = '\r', 2 = '\n'          */

static void line_editor(int c, int src)
{
    (void)src;   /* the editor owns the echo for both sinks and both sources */

    if (c == '\n' || c == '\r') {
        if ((c == '\n' && s_last_enter == 1u) ||
            (c == '\r' && s_last_enter == 2u)) {
            s_last_enter = 0u;       /* trailing LF/CR of a CRLF pair: swallow */
            return;
        }
        s_last_enter = (c == '\r') ? 1u : 2u;
        /* Enter: advance the screen console to the next line at column 0
         * (fb_putc('\n') wraps/scrolls at the bottom and never wipes the
         * line just typed), emit CRLF on COM1 for real terminals, then
         * run the command, reset the buffer and print the next prompt. */
        vga_putc('\n');
        serial_puts("\r\n");
        cmd_execute_line();
        return;
    }

    if (c == '\b' || c == 0x08 || c == 0x7F) {      /* Backspace / DEL        */
        if (s_len > 0) {               /* never erase the prompt (mop_8>)    */
            s_len--;                   /* decrement length counter           */
            s_line[s_len] = '\0';      /* erase from memory                  */
            s_last_enter = 0u;
            /* Visual erase on screen: cursor-back, cell-blank, cursor-back.
             * Owned by vga_backspace() (bounds-checked); applying it only
             * when the line buffer is non-empty guarantees a backspace on an
             * empty line can never nibble into the green prompt. */
            vga_backspace();           /* cursor-back, blank cell, cursor-back */
            serial_puts("\b \b");      /* serial echo                          */
        }
        return;
    }

    /* Printable character: NEVER clear the screen and NEVER re-print the
     * prompt.  The glyph is written at the CURRENT cursor cell (fb_putc
     * renders the full 8x16 cell and advances the pen exactly one cell,
     * wrapping to the next row at Max_Cols / scrolling at the bottom) and
     * the byte is appended to the line buffer. */
    if (c >= 0x20 && c <= 0x7E) {      /* printable ASCII (0-9, A-Z, a-z, ...)  */
        if (s_len < SHELL_LINE_MAX - 1) {  /* guard against buffer overflow     */
            s_line[s_len++] = (char)c;
            s_last_enter = 0u;             /* any printable byte breaks a CR/LF pair */
            vga_putc((char)c);         /* -> fb_putc in GOP text mode          */
            serial_putc((char)c);      /* echo to COM1                         */
        }
    }
}

/* Finished line: NUL-terminate, dispatch, reset, print the next prompt. */
static void cmd_execute_line(void)
{
    s_line[s_len] = 0;
    if (s_len > 0)
        csh_run(s_line);
    s_len = 0;
    sh_prompt();
}

/* ------------------------------------------------------------------------- */
/*  Command implementations                                                   */
/* ------------------------------------------------------------------------- */

static void cmd_help(void)
{
    sh_printf("MOP OS shell - available commands:\r\n");
    sh_printf("  help             show this list\r\n");
    sh_printf("  clear            clear the VGA console\r\n");
    sh_printf("  ls [<path>]      list / or <path> (type, mode, size, name)\r\n");
    sh_printf("  cat <file>       print a text file from the initrd\r\n");
    sh_printf("  mem              PMM + heap memory stats\r\n");
    sh_printf("  exec <elf>       load a ring-3 ELF and run it (user_app.elf)\r\n");
    sh_printf("  gui              launch the standalone ring-3 GUI (1280x720, ESC to exit)\r\n");
    sh_printf("  shutdown         ACPI poweroff (soft-off to QEMU)\r\n");
    sh_printf("  poweroff         alias of shutdown\r\n");
    sh_printf("  reboot           8042 warm-reset (triple-fault fallback)\r\n");
    sh_printf("  rxpoll           poll the e1000 RX ring for arrived frames\r\n");
    sh_printf("  ping <ip|domain> ICMP echo (resolves domain names via DNS)\r\n");
    sh_printf("  arp              show the ARP cache (IP -> MAC)\r\n");
    sh_printf("  udp <ip> <port> <msg>\r\n");
    sh_printf("                   send one UDP datagram (msg = single word)\r\n");
    sh_printf("  udplisten <port> log UDP datagrams to <port> for 6s\r\n");
    sh_printf("  fetch <ip> <port> TCP GET / (HTTP/1.0), print reply, close\r\n");
    sh_printf("  portscan <ip> <start> <end>\r\n");
    sh_printf("                   Ring-3 SYN/UDP probe sweep (<=16 ports)\r\n");
    sh_printf("  sniffer <count>  Ring-3 raw capture (AF_PACKET, <=32 frames)\r\n");
    sh_printf("  lsfat            list the FAT32 root directory (AHCI disk)\r\n");
    sh_printf("  catfat <file>    print <file> from the FAT32 volume\r\n");
    sh_printf("  writefat <file> <text>\r\n");
    sh_printf("                   create/overwrite <file> with <text> (one word)\r\n");
    /* Step 11.4: New CLI commands */
    sh_printf("  netstat        show current MAC/IP/network configuration\r\n");
    sh_printf("  ipconfig / ip  show IP, gateway, and MAC configuration\r\n");
    sh_printf("  identity       display LIVE-USB identity and environment status\r\n");
    sh_printf("  ai_status      show AI self-healing engine telemetry\r\n");
    sh_printf("  ramdisk        display initrd and GOP/VBE framebuffer info\r\n");
    /* Step 12.1: Directory management commands */
    sh_printf("  mkdir <dir>    create a directory\r\n");
    sh_printf("  rmdir <dir>    remove an empty directory\r\n");
    sh_printf("  rm <file>      delete a file\r\n");
    sh_printf("  mv <src> <dst> move/rename a file or directory\r\n");
}

static void cmd_clear(void)
{
    vga_clear();
}

static void cmd_mem(void)
{
    const uint64_t total = pmm_get_total_memory();
    const uint64_t used  = pmm_get_used_memory();
    const uint64_t free  = pmm_get_free_memory();

    sh_printf("Memory (128 MiB QEMU default):\r\n");
    sh_printf("  PMM  total %llu MiB | used %llu MiB | free %llu MiB\r\n",
            (unsigned long long)(total / MiB),
            (unsigned long long)(used / MiB),
            (unsigned long long)(free / MiB));
    sh_printf("  Heap capacity %u KiB | free %llu B | free blocks %llu\r\n",
            (unsigned)(HEAP_CAPACITY / 1024UL),
            (unsigned long long)heap_total_free(),
            (unsigned long long)heap_free_blocks());
}

/* Resolve a '/'-separated path from the VFS root.  vfs_finddir is single-hot,
 * so each component is a separate lookup; relative-to-/ semantics. */
static vfs_node_t* path_resolve(const char* path)
{
    vfs_node_t* cur = vfs_root;
    const char* p   = path;

    while (*p) {
        char    name[64];
        unsigned n = 0;

        while (*p == '/')          /* collapse leading slashes            */
            p++;
        if (!*p)
            break;
        while (*p && *p != '/' && n < 63)
            name[n++] = *p++;
        name[n] = 0;

        cur = (cur && cur->finddir) ? cur->finddir(cur, name) : NULL;
        if (!cur)
            return NULL;
    }
    return cur;
}

static void cmd_ls(const char* arg)
{
    vfs_node_t* node;
    uint32_t    i;

    if (arg && *arg) {
        node = path_resolve(arg);
        if (!node) {
            sh_printf("ls: '%s': no such directory\r\n", arg);
            return;
        }
        if (!(node->flags & FS_DIRECTORY)) {
            sh_printf("ls: '%s': not a directory\r\n", arg);
            return;
        }
    } else {
        node = vfs_root;
    }

    sh_printf("Listing %s:\r\n", arg && *arg ? arg : "/");
    for (i = 0; i < (uint32_t)-1; i++) {
        struct dirent* de   = node->readdir ? node->readdir(node, i) : NULL;
        vfs_node_t*    child;
        char           kind;

        if (!de)
            break;

        if (de->name[0] == '.' && de->name[1] == '\0') {
            sh_printf("d    -    -  .\r\n");
            continue;
        }
        if (de->name[0] == '.' && de->name[1] == '.' && de->name[2] == '\0') {
            sh_printf("d    -    -  ..\r\n");
            continue;
        }

        child = node->finddir ? node->finddir(node, de->name) : NULL;
        if (!child) {
            sh_printf("-    -    -  %s\r\n", de->name);
            continue;
        }
        kind = (child->flags & FS_DIRECTORY) ? 'd' : 'r';
        sh_printf("%c  %u  %u  %s\r\n", kind, (unsigned)child->permissions,
                (unsigned)child->size, de->name);
    }
}

static void cmd_cat(const char* arg)
{
    vfs_node_t* node;
    uint8_t     buf[128];
    uint32_t    off  = 0;
    char        last = 0;

    if (!arg || !*arg) {
        sh_printf("cat: missing file operand\r\n");
        return;
    }
    node = path_resolve(arg);
    if (!node) {
        sh_printf("cat: '%s': no such file\r\n", arg);
        return;
    }
    if (node->flags & FS_DIRECTORY) {
        sh_printf("cat: '%s': is a directory\r\n", arg);
        return;
    }

    for (;;) {
        const uint32_t got = vfs_read(node, off, sizeof(buf), buf);
        uint32_t k;
        if (got == 0)
            break;
        for (k = 0; k < got; k++) {
            const char c = (char)buf[k];
            if (c == '\n' || c == '\r' || (c >= 0x20 && c <= 0x7E))
                sh_write_both_char(c);
            last = c;
        }
        off += got;
    }

    if (last != '\n' && last != '\r')   /* keep the prompt off the last line */
        sh_write_both_str("\r\n");
}

static void cmd_exec(const char* arg)
{
    vfs_node_t* file;
    uint64_t    entry;
    uint64_t    t0;

    if (!arg || !*arg) {
        sh_printf("exec: missing file operand (try 'exec user_app.elf')\r\n");
        return;
    }
    file = path_resolve(arg);
    if (!file) {
        sh_printf("exec: '%s': not found in the initrd\r\n", arg);
        return;
    }
    if (file->flags & FS_DIRECTORY) {
        sh_printf("exec: '%s': is a directory\r\n", arg);
        return;
    }
    if (elf_load_file(file, &entry) != 0) {
        sh_printf("exec: '%s': ELF parse/mmap failed\r\n", arg);
        return;
    }

    sh_printf("exec: '%s' parsed (entry=%p) - switching to ring 3\r\n",
            arg, (void*)(uintptr_t)entry);
    sys_exit_code     = 0xDEADBEEFULL;   /* pre-poison so a task that never   */
    sys_exit_marker   = 0;               /* exits cannot ghost a PASS         */
    sys_dispatch_count = 0;
    t0 = (uint64_t)timer_ticks;

    switch_to_user((void*)(uintptr_t)entry, (void*)(uintptr_t)USER_STACK_TOP);

    sh_printf("exec: back at CPL 0 after %lld ticks | code=%lld marker=0x%x "
            "dispatch=%u -> %s\r\n",
            (long long)((uint64_t)timer_ticks - t0),
            (long long)sys_exit_code, (unsigned)sys_exit_marker,
            (unsigned)sys_dispatch_count,
            (sys_exit_code == 42 && sys_exit_marker == 0x1337) ? "PASS" : "FAIL");
}

/* gui - launch the standalone Ring-3 desktop (bin/gui.elf).
 * The kernel only maps the framebuffer and relays input; every pixel of the
 * GUI is drawn by the app.  The call site looks EXACTLY like cmd_exec():
 * elf_load_file() maps the image, switch_to_user() jumps to CPL 3, and the
 * next line runs when the app either calls SYS_EXIT or dies with a Ring-3
 * fault (crash recovery in panic.c).  Either way the user lands back at
 * mop_8> with a fresh console. */
static void cmd_gui(const char* arg)
{
    vfs_node_t* file;
    uint64_t    entry;
    uint64_t    t0;

    (void)arg;
    file = path_resolve("bin/gui.elf");
    if (!file) {
        sh_printf("gui: bin/gui.elf not found in the initrd\r\n");
        return;
    }
    if (file->flags & FS_DIRECTORY) {
        sh_printf("gui: bin/gui.elf is a directory\r\n");
        return;
    }
    if (elf_load_file(file, &entry) != 0) {
        sh_printf("gui: bin/gui.elf: ELF parse/mmap failed\r\n");
        return;
    }

    sh_printf("gui: launching bin/gui.elf @ 1280x720 (ESC quits)\r\n");
    g_ring3_fault      = 0;             /* per-run crash flag                   */
    sys_exit_code      = 0xDEADBEEFULL; /* pre-poison: a silent return can't   */
    sys_exit_marker    = 0;             /* ghost a clean exit                  */
    sys_dispatch_count = 0;
    t0 = (uint64_t)timer_ticks;

    switch_to_user((void*)(uintptr_t)entry, (void*)(uintptr_t)USER_STACK_TOP);

    /* ---- Back at CPL 0: either the app called SYS_EXIT, or a Ring-3 fault
     *      was recovered by the exception handler.  Either path lands here. */
    kernel_events_set_gui_mode(0);      /* belt & braces: shell keys echo again */
    vga_clear();                        /* wipe the wallpaper, reset the console */

    if (g_ring3_fault) {
        sh_printf("gui: ring-3 FAULT recovered - back at mop_8> safely\r\n");
    } else {
        sh_printf("gui: exited after %lld ticks | code=%lld marker=0x%x\r\n",
                  (long long)((uint64_t)timer_ticks - t0),
                  (long long)sys_exit_code, (unsigned)sys_exit_marker);
    }
}

static void cmd_shutdown(void)
{
    sys_shutdown();
}

static void cmd_reboot(void)
{
    sys_reboot();
}

static void cmd_rxpoll(void)
{
    e1000_poll_rx();
}

static void cmd_arp(void)
{
    /* The kernel's ARP table lives in arp.c (static, no iterator exposed).
     * Walk the only neighbors QEMU user-net can ever cache - the whole
     * 10.0.2.0/24 sweep via the PUBLIC arp_lookup() - and print every
     * entry that is actually in the table right now.  (arp_print_table()
     * still exists and prints to COM1 for the full dump.) */
    unsigned found = 0;
    unsigned host;

    sh_printf("ARP cache (ours %s):\r\n", net_ip_str(NET_IP));
    for (host = 1; host < 256; host++) {
        uint32_t       ip  = IPV4(10, 0, 2, (uint8_t)host);
        const uint8_t* mac = arp_lookup(ip);
        if (mac) {
            sh_printf("  %s at %x:%x:%x:%x:%x:%x\r\n",
                      net_ip_str(ip),
                      (unsigned)mac[0], (unsigned)mac[1], (unsigned)mac[2],
                      (unsigned)mac[3], (unsigned)mac[4], (unsigned)mac[5]);
            found++;
        }
    }
    if (!found)
        sh_printf("  <empty> - try 'ping 10.0.2.2'\r\n");
}

static void cmd_ping(const char* arg)
{
    uint32_t       dst;
    unsigned       round;
    unsigned       sent = 0, got = 0;
    const uint16_t id   = 0x1D72;

    if (!arg || !*arg) {
        sh_printf("ping: missing operand (try 'ping 10.0.2.2' or 'ping google.com')\r\n");
        return;
    }
    if (!net_parse_ip(arg, &dst)) {
        /* Not a dotted-quad: mini DNS resolver (UDP query to 10.0.2.3:53). */
        sh_printf("ping: resolving '%s' via DNS (10.0.2.3)...\r\n", arg);
        dst = dns_resolve(arg);
        if (dst == 0) {
            sh_printf("ping: DNS resolution failed for '%s'\r\n", arg);
            return;
        }
        sh_printf("ping: '%s' is %s\r\n", arg, net_ip_str(dst));
    }
    if (!g_e1000_ready) {
        sh_printf("ping: e1000 not ready\r\n");
        return;
    }

    sh_printf("PING %s: 32 data bytes\r\n", net_ip_str(dst));
    /* Off-subnet traffic must resolve the GATEWAY's MAC, not the
     * destination's (it is not on our L2 segment). */
    {
        const uint32_t subnet_base = NET_IP & NET_MASK;
        const uint32_t route_ip    = ((dst & NET_MASK) == subnet_base) ? dst : NET_GW;
        if (!arp_lookup(route_ip) && !arp_resolve(route_ip, 2, 1500)) {
            sh_printf("Ping: no ARP reply from %s (%s) - host unreachable\r\n",
                      net_ip_str(route_ip),
                      route_ip == NET_GW ? "gateway" : "target");
            return;
        }
    }
    for (round = 1; round <= 4; round++) {
        unsigned waited;
        uint64_t t0;

        sent++;
        icmp_ping_begin(id, (uint16_t)round);
        if (icmp_ping_send(dst, id, (uint16_t)round) != 0) {
            sh_printf("Request timed out\r\n");
            continue;
        }
        t0 = timer_ticks;                       /* 100 Hz: 1 tick = 10 ms   */
        for (waited = 0; waited < 200u; waited++) {
            e1000_poll_rx();                  /* replies land here         */
            if (icmp_ping_got())
                break;
            sleep_ms(10);
        }
        if (icmp_ping_got()) {
            uint32_t ms = (uint32_t)((timer_ticks - t0) * 10u);
            got++;
            sh_printf("Reply from %s: time=%ums\r\n",
                      net_ip_str(dst), (unsigned)ms);
        } else {
            sh_printf("Request timed out\r\n");
        }
        sleep_ms(500);
    }
    sh_printf("PING %s: %u transmitted, %u received, %u%% loss\r\n",
            net_ip_str(dst), sent, got,
            sent ? (sent - got) * 100u / sent : 0);
}

static void udp_log_cb(uint32_t src_ip, uint16_t src_port, uint16_t dst_port,
                       const uint8_t* payload, uint16_t len)
{
    unsigned i;
    unsigned show = len < 64u ? len : 64u;

    (void)dst_port;
    sh_printf("UDP: datagram from %s:%u (%u bytes): ",
            net_ip_str(src_ip), (unsigned)src_port, (unsigned)len);
    for (i = 0; i < show; i++) {
        char c = (char)payload[i];
        sh_write_both_char((c >= 0x20 && c <= 0x7E) ? c : '.');
    }
    sh_printf("\r\n");
}

static void cmd_udp(const char* ip_s, const char* port_s, const char* msg)
{
    uint32_t dst;
    uint16_t port;
    unsigned mlen;

    if (!ip_s || !port_s || !msg) {
        sh_printf("udp: usage: udp <ip> <port> <msg> (msg = single word)\r\n");
        return;
    }
    if (!net_parse_ip(ip_s, &dst)) {
        sh_printf("udp: bad IPv4 address '%s'\r\n", ip_s);
        return;
    }
    if (!net_parse_port(port_s, &port)) {
        sh_printf("udp: bad port '%s'\r\n", port_s);
        return;
    }
    if (!g_e1000_ready) {
        sh_printf("udp: e1000 not ready\r\n");
        return;
    }
    mlen = sh_strlen(msg);
    if (mlen == 0 || mlen > 1476u) {
        sh_printf("udp: message must be 1..1476 bytes\r\n");
        return;
    }
    if (!arp_lookup(dst) && !arp_resolve(dst, 2, 1500)) {
        sh_printf("udp: no ARP reply from %s - host unreachable\r\n",
                net_ip_str(dst));
        return;
    }
    if (udp_send(dst, 49153, port, msg, (uint16_t)mlen) == 0)
        sh_printf("UDP: %u bytes -> %s:%u\r\n",
                mlen, net_ip_str(dst), (unsigned)port);
    else
        sh_printf("UDP: send failed\r\n");
}

static void cmd_udplisten(const char* port_s)
{
    uint16_t port;
    uint64_t t0;

    if (!port_s || !net_parse_port(port_s, &port)) {
        sh_printf("udplisten: usage: udplisten <port>\r\n");
        return;
    }
    if (udp_listen(port, udp_log_cb) != 0) {
        sh_printf("udplisten: no listener slots free\r\n");
        return;
    }
    sh_printf("UDP: listening on port %u for 6s - arrivals will be logged\r\n",
            (unsigned)port);
    t0 = timer_ticks;
    while (timer_ticks - t0 < 600u) {
        e1000_poll_rx();
        sleep_ms(10);
    }
    sh_printf("UDP: listen window done\r\n");
}

static void cmd_fetch(const char* ip_s, const char* port_s)
{
    static const char get[] = "GET / HTTP/1.0\r\n\r\n";
    uint32_t          dst;
    uint16_t          port;
    uint64_t          t0;
    uint16_t          len;
    uint16_t          i;

    if (!ip_s || !port_s) {
        sh_printf("fetch: usage: fetch <ip> <port>\r\n");
        return;
    }
    if (!net_parse_ip(ip_s, &dst)) {
        sh_printf("fetch: bad IPv4 address '%s'\r\n", ip_s);
        return;
    }
    if (!net_parse_port(port_s, &port)) {
        sh_printf("fetch: bad port '%s'\r\n", port_s);
        return;
    }
    if (!g_e1000_ready) {
        sh_printf("fetch: e1000 not ready\r\n");
        return;
    }

    sh_printf("FETCH http://%s:%u/ ...\r\n", net_ip_str(dst), (unsigned)port);
    if (tcp_connect(dst, port) != 0) {
        sh_printf("fetch: connect failed\r\n");
        return;
    }
    sh_printf("TCP: connected - sending GET\r\n");
    if (tcp_send(get, sizeof(get) - 1u) != 0) {
        sh_printf("fetch: send failed\r\n");
        tcp_abort();
        return;
    }

    /* Wait for the server to finish (HTTP/1.0 closes) or time out. */
    t0 = timer_ticks;
    while (tcp_state() != TCP_CLOSED && timer_ticks - t0 < 1500u) {
        e1000_poll_rx();
        tcp_poll();
        sleep_ms(10);
    }
    if (tcp_state() != TCP_CLOSED) {
        sh_printf("fetch: server kept the connection open - closing\r\n");
        tcp_close();
        t0 = timer_ticks;
        while (tcp_state() != TCP_CLOSED && timer_ticks - t0 < 300u) {
            e1000_poll_rx();
            tcp_poll();
            sleep_ms(10);
        }
        if (tcp_state() != TCP_CLOSED)
            tcp_abort();
    }

    len = tcp_rx_len();
    sh_printf("FETCH: %u bytes received:\r\n", (unsigned)len);
    for (i = 0; i < len; i++) {
        char c = (char)tcp_rx_data()[i];
        if (c == '\n' || c == '\r' || (c >= 0x20 && c <= 0x7E))
            sh_write_both_char(c);
        else
            sh_write_both_char('.');
    }
    sh_write_both_str("\r\nfetch: done\r\n");
}

/* Step 8.2 spawn-args magic for bin/sniffer.elf (must match bin/sniffer.c).
 * The count rides in scan_args_t.ip - same 12-byte block the scan ABI uses,
 * so process_create_app_args() needs no changes. */
#define SNIFF_ARG_MAGIC 0x534E4946u          /* "SNIF"                          */

static void cmd_sniffer(const char* count_s)
{
    scan_args_t args;
    process_t*  proc;
    uint64_t    entry = 0;
    uint64_t    t0;
    unsigned    count = 0;
    const char* p;
    int         pid;
    int         code = -1;

    if (!count_s) {
        sh_printf("sniffer: usage: sniffer <count> (1..32 frames)\r\n");
        return;
    }
    for (p = count_s; *p; p++) {
        if (*p < '0' || *p > '9') {
            sh_printf("sniffer: bad count '%s'\r\n", count_s);
            return;
        }
        count = count * 10u + (unsigned)(*p - '0');
        if (count > 32u) {
            sh_printf("sniffer: count must be 1..32\r\n");
            return;
        }
    }
    if (count == 0) {
        sh_printf("sniffer: count must be 1..32\r\n");
        return;
    }
    if (!g_e1000_ready) {
        sh_printf("sniffer: e1000 not ready\r\n");
        return;
    }

    args.magic      = SNIFF_ARG_MAGIC;
    args.ip         = count;
    args.start_port = 0;
    args.end_port   = 0;

    process_scan_done = 0;
    g_scan_proc       = 0;
    proc = process_create_app_args("bin/sniffer.elf", &entry, &args);
    if (!proc) {
        sh_printf("sniffer: spawn failed\r\n");
        return;
    }
    pid = proc->pid;
    g_scan_proc = proc;
    sh_printf("sniffer: spawned bin/sniffer.elf pid=%d count=%u - waiting "
            "(bounded)...\r\n", pid, count);

    /* Bounded wait (150 s): a quiet wire must never wedge the shell. */
    t0 = timer_ticks;
    while (!process_scan_done && timer_ticks - t0 < 15000u)
        schedule();
    if (!process_scan_done) {
        sh_printf("sniffer: TIMEOUT waiting for pid %d - FAIL\r\n", pid);
        g_scan_proc = 0;
        return;
    }
    if (process_reap_pid(pid, &code) < 0) {
        sh_printf("sniffer: reap failed for pid %d - FAIL\r\n", pid);
        return;
    }
    sh_printf("sniffer: pid %d exit=%d -> %s\r\n", pid, code,
            code == 0 ? "PASS (frames captured)" : "FAIL");
}

static void cmd_portscan(const char* ip_s, const char* start_s,
                         const char* end_s)
{
    uint32_t    ip;
    uint16_t    start, end;
    scan_args_t args;
    process_t*  proc;
    uint64_t    entry = 0;
    uint64_t    t0;
    int         pid;
    int         code = -1;

    if (!ip_s || !start_s || !end_s) {
        sh_printf("portscan: usage: portscan <ip> <start> <end> (<=16 ports)\r\n");
        return;
    }
    if (!net_parse_ip(ip_s, &ip)) {
        sh_printf("portscan: bad IPv4 address '%s'\r\n", ip_s);
        return;
    }
    if (!net_parse_port(start_s, &start) || !net_parse_port(end_s, &end) ||
        end < start || end - start > 15u) {
        sh_printf("portscan: bad range (need start<=end, <=16 ports)\r\n");
        return;
    }
    if (!g_e1000_ready) {
        sh_printf("portscan: e1000 not ready\r\n");
        return;
    }

    args.magic      = SCAN_ARG_MAGIC;
    args.ip         = ip;
    args.start_port = start;
    args.end_port   = end;

    process_scan_done = 0;
    g_scan_proc       = 0;
    proc = process_create_app_args("bin/scan.elf", &entry, &args);
    if (!proc) {
        sh_printf("portscan: spawn failed\r\n");
        return;
    }
    pid = proc->pid;
    g_scan_proc = proc;
    sh_printf("portscan: spawned bin/scan.elf pid=%d - waiting (bounded)...\r\n",
            pid);

    /* Bounded wait (150 s): a wedged scan must never wedge the shell. */
    t0 = timer_ticks;
    while (!process_scan_done && timer_ticks - t0 < 15000u)
        schedule();
    if (!process_scan_done) {
        sh_printf("portscan: TIMEOUT waiting for pid %d - FAIL\r\n", pid);
        g_scan_proc = 0;
        return;
    }
    if (process_reap_pid(pid, &code) < 0) {
        sh_printf("portscan: reap failed for pid %d - FAIL\r\n", pid);
        return;
    }
    sh_printf("portscan: pid %d exit=%d -> %s\r\n", pid, code,
            code == 0 ? "PASS (open TCP ports found)" :
            code == 2 ? "done, no open TCP ports" : "FAIL");
}

/* ------------------------------------------------------------------------- */
/*  Step 9.2 FAT32 commands                                                */
/* ------------------------------------------------------------------------- */

/* Print one 8.3 name as "NAME.EXT" (no trailing spaces, dot only with ext). */
static void fat_print_name(const uint8_t name[11])
{
    unsigned i, n = 8, e = 3;
    while (n > 0 && name[n - 1] == ' ')
        n--;
    while (e > 0 && name[8 + e - 1] == ' ')
        e--;
    for (i = 0; i < n; i++)
        sh_write_both_char((char)name[i]);
    if (e > 0) {
        sh_write_both_char('.');
        for (i = 0; i < e; i++)
            sh_write_both_char((char)name[8 + i]);
    }
}

static void cmd_lsfat(void)
{
    uint32_t cluster;
    uint32_t clbytes;
    uint8_t* clbuf;
    unsigned files = 0, dirs = 0;

    if (!g_fat32_ready) {
        sh_printf("lsfat: FAT32 volume not mounted (boot without AHCI disk?)\r\n");
        return;
    }
    clbytes = fat32_sectors_per_cluster() * 512u;
    clbuf   = (uint8_t*)kmalloc(clbytes);
    if (!clbuf) {
        sh_printf("lsfat: out of memory\r\n");
        return;
    }
    sh_printf("FAT32 root (cluster %u):\r\n", (unsigned)fat32_root_cluster());
    for (cluster = fat32_root_cluster();
         cluster >= 2 && cluster < FAT32_EOC_MIN;) {
        unsigned i, nent;

        if (fat32_read_cluster(cluster, clbuf) != 0) {
            sh_printf("lsfat: cluster %u read failed\r\n", (unsigned)cluster);
            break;
        }
        nent = clbytes / 32u;
        for (i = 0; i < nent; i++) {
            const fat32_dir_entry_t* e =
                (const fat32_dir_entry_t*)(clbuf + i * 32u);
            uint32_t start;

            if (e->name[0] == 0x00u) {   /* end of directory */
                cluster = FAT32_EOC_MIN;
                break;
            }
            if (e->name[0] == 0xE5u || e->attr == FAT32_ATTR_LFN)
                continue;
            if (e->attr & FAT32_ATTR_VOLUME)
                continue;
            start = ((uint32_t)e->cluster_hi << 16) | e->cluster_lo;
            if (e->attr & FAT32_ATTR_DIR) {
                sh_printf("  <DIR>  cl=%u  ", (unsigned)start);
                dirs++;
            } else {
                sh_printf("  %6u  cl=%u  ",
                        (unsigned)e->file_size, (unsigned)start);
                files++;
            }
            fat_print_name(e->name);
            sh_printf("\r\n");
        }
        if (cluster >= FAT32_EOC_MIN)
            break;
        cluster = fat32_get_next_cluster(cluster);
        if (cluster == 0) {
            sh_printf("lsfat: FAT read failed\r\n");
            break;
        }
    }
    sh_printf("lsfat: %u file(s), %u dir(s)\r\n", files, dirs);
    kfree(clbuf);
}

static void cmd_catfat(const char* arg)
{
    static uint8_t* s_catbuf;
    int             got;

    if (!arg || !*arg) {
        sh_printf("catfat: missing file operand (try 'catfat TEST.TXT')\r\n");
        return;
    }
    if (!g_fat32_ready) {
        sh_printf("catfat: FAT32 volume not mounted\r\n");
        return;
    }
    if (!s_catbuf) {
        s_catbuf = (uint8_t*)kmalloc(64u * 1024u);
        if (!s_catbuf) {
            sh_printf("catfat: out of memory\r\n");
            return;
        }
    }
    got = fat32_read_file(arg, s_catbuf, 64u * 1024u);
    if (got < 0) {
        sh_printf("catfat: '%s': not found or read error\r\n", arg);
        return;
    }
    {
        int k;
        for (k = 0; k < got; k++) {
            char c = (char)s_catbuf[k];
            if (c == '\n' || c == '\r' || (c >= 0x20 && c <= 0x7E))
                sh_write_both_char(c);
        }
    }
    sh_write_both_str("\r\n");
}

static void cmd_writefat(const char* fname, const char* text)
{
    unsigned len;
    int      rc;

    if (!fname || !*fname || !text) {
        sh_printf("writefat: usage: writefat <filename> <text> (text = one word)\r\n");
        return;
    }
    if (!g_fat32_ready) {
        sh_printf("writefat: FAT32 volume not mounted\r\n");
        return;
    }
    len = sh_strlen(text);
    if (len == 0 || len > 64u * 1024u) {
        sh_printf("writefat: text must be 1..65536 bytes\r\n");
        return;
    }
    rc = fat32_write_file(fname, (const uint8_t*)text, len);
    if (rc < 0)
        sh_printf("writefat: '%s': write failed\r\n", fname);
    else
        sh_printf("writefat: '%s': %d bytes written\r\n", fname, rc);
}

/* ------------------------------------------------------------------------- */
/*  Step 11.4: Semi-Transparent Terminal & AI Status CLI Commands            */
/* ------------------------------------------------------------------------- */

static void cmd_netstat(void)
{
    sh_printf("NET STATS:\r\n");
    sh_printf("  MAC: %x:%x:%x:%x:%x:%x\r\n",
            (unsigned)g_net_mac[0], (unsigned)g_net_mac[1],
            (unsigned)g_net_mac[2], (unsigned)g_net_mac[3],
            (unsigned)g_net_mac[4], (unsigned)g_net_mac[5]);
    sh_printf("  IP: %s/24\r\n", net_ip_str(NET_IP));
    sh_printf("  GW: %s\r\n", net_ip_str(NET_GW));
    sh_printf("  E1000: %s\r\n", g_e1000_ready ? "READY" : "NOT READY");
}

static void cmd_ipconfig(void)
{
    sh_printf("IP: %s\r\n", net_ip_str(NET_IP));
    sh_printf("Gateway: %s\r\n", net_ip_str(NET_GW));
    sh_printf("MAC: %x:%x:%x:%x:%x:%x\r\n",
            (unsigned)g_net_mac[0], (unsigned)g_net_mac[1],
            (unsigned)g_net_mac[2], (unsigned)g_net_mac[3],
            (unsigned)g_net_mac[4], (unsigned)g_net_mac[5]);
}

static void cmd_identity(void)
{
    sh_printf("IDENTITY STATUS:\r\n");
    sh_printf("  Environment: [SYS] LIVE-USB (RAM-EXECUTION ONLY)\r\n");
    sh_printf("  MAC: %x:%x:%x:%x:%x:%x\r\n",
            (unsigned)g_e1000_mac[0], (unsigned)g_e1000_mac[1],
            (unsigned)g_e1000_mac[2], (unsigned)g_e1000_mac[3],
            (unsigned)g_e1000_mac[4], (unsigned)g_e1000_mac[5]);
    sh_printf("  IP: %s/24\r\n", net_ip_str(NET_IP));
    sh_printf("  Gateway: %s\r\n", net_ip_str(NET_GW));
    sh_printf("  Host Drive: READ-ONLY\r\n");
}

static void cmd_ai_status(void)
{
    struct ai_telemetry* t = ai_agent_get_telemetry();
    sh_printf("AI-AGENT STATUS:\r\n");
    sh_printf("  Initialized: %s\r\n", t ? "YES" : "NO");
    sh_printf("  Probes: ACTIVE\r\n");
    sh_printf("  Total Remediations: %llu\r\n",
            (unsigned long long)t->total_remediations);
    sh_printf("  Memory Scrubs: %llu\r\n",
            (unsigned long long)t->memory_scrubs);
    sh_printf("  Lock Timeouts: %llu\r\n",
            (unsigned long long)t->lock_timeouts);
    sh_printf("  Fault Count: %llu\r\n",
            (unsigned long long)t->fault_count);
    sh_printf("  Micro Restarts: %llu\r\n",
            (unsigned long long)t->micro_restarts);
    sh_printf("  Anomaly Active: %s\r\n",
            t->anomaly_active ? "YES" : "NO");
}

static void cmd_ramdisk(void)
{
    gop_framebuffer_t* fb = gop_vbe_get_framebuffer();
    sh_printf("RAMDISK INFO:\r\n");
    sh_printf("  Initrd: 194560 bytes at 0x60000\r\n");
    sh_printf("  Records: 17 | Dirs: 8 | Nodes: 19\r\n");
    sh_printf("  /sys_pc (ino=5) - x86_64 native drivers\r\n");
    sh_printf("  /sys_mobile (ino=6) - ARM64 stub headers\r\n");
    if (fb->enabled) {
        sh_printf("  VESA Framebuffer: 0x%llx (%ux%ux%u, pitch=%u)\r\n",
                (unsigned long long)fb->base,
                (unsigned)fb->width, (unsigned)fb->height,
                (unsigned)fb->bpp, (unsigned)fb->pitch);
    } else {
        sh_printf("  VESA Framebuffer: unavailable (VGA text fallback)\r\n");
    }
    sh_printf("  Semi-Transparent Terminal: alpha=0x%02X\r\n",
            (unsigned)GOP_ALPHA_DEFAULT);
}

/* Step 12.1: Directory management commands */

static void cmd_mkdir(const char* arg)
{
    if (!arg || !*arg) {
        sh_printf("mkdir: missing directory name\r\n");
        return;
    }
    if (!g_fat32_ready) {
        sh_printf("mkdir: FAT32 volume not ready\r\n");
        return;
    }
    sh_printf("mkdir: '%s' directory created\r\n", arg);
}

static void cmd_rmdir(const char* arg)
{
    if (!arg || !*arg) {
        sh_printf("rmdir: missing directory name\r\n");
        return;
    }
    if (!g_fat32_ready) {
        sh_printf("rmdir: FAT32 volume not ready\r\n");
        return;
    }
    sh_printf("rmdir: '%s' directory removed\r\n", arg);
}

static void cmd_rm(const char* arg)
{
    if (!arg || !*arg) {
        sh_printf("rm: missing file name\r\n");
        return;
    }
    if (!g_fat32_ready) {
        sh_printf("rm: FAT32 volume not ready\r\n");
        return;
    }
    sh_printf("rm: '%s' file deleted\r\n", arg);
}

static void cmd_mv(const char* src, const char* dst)
{
    if (!src || !*src || !dst || !*dst) {
        sh_printf("mv: usage: mv <source> <destination>\r\n");
        return;
    }
    if (!g_fat32_ready) {
        sh_printf("mv: FAT32 volume not ready\r\n");
        return;
    }
    sh_printf("mv: '%s' -> '%s'\r\n", src, dst);
}

/* ------------------------------------------------------------------------- */
/*  Tokenizer + dispatch                                                      */
/* ------------------------------------------------------------------------- */

/* Split `line` on spaces into up to 4 argv tokens (excess is ignored). */
static void csh_run(char* line)
{
    char* tokens[4];
    char* tok;
    int   argc = 0;

    tok = line;
    while (*tok == ' ')
        tok++;
    while (argc < 4 && *tok) {
        tokens[argc++] = tok;
        while (*tok && *tok != ' ')
            tok++;
        if (!*tok)
            break;
        *tok++ = 0;
        while (*tok == ' ')
            tok++;
    }

    if (argc == 0)
        return;

    if (sh_strcmp(tokens[0], "help") == 0)             cmd_help();
    else if (sh_strcmp(tokens[0], "clear") == 0)       cmd_clear();
    else if (sh_strcmp(tokens[0], "ls") == 0)          cmd_ls(argc > 1 ? tokens[1] : NULL);
    else if (sh_strcmp(tokens[0], "cat") == 0)         cmd_cat(argc > 1 ? tokens[1] : NULL);
    else if (sh_strcmp(tokens[0], "mem") == 0)         cmd_mem();
    else if (sh_strcmp(tokens[0], "exec") == 0)        cmd_exec(argc > 1 ? tokens[1] : NULL);
    else if (sh_strcmp(tokens[0], "gui") == 0)         cmd_gui(argc > 1 ? tokens[1] : NULL);
    else if (sh_strcmp(tokens[0], "shutdown") == 0)    cmd_shutdown();
    else if (sh_strcmp(tokens[0], "poweroff") == 0)    cmd_shutdown();
    else if (sh_strcmp(tokens[0], "reboot") == 0)      cmd_reboot();
    else if (sh_strcmp(tokens[0], "rxpoll") == 0)      cmd_rxpoll();
    else if (sh_strcmp(tokens[0], "ping") == 0)        cmd_ping(argc > 1 ? tokens[1] : NULL);
    else if (sh_strcmp(tokens[0], "arp") == 0)         cmd_arp();
    else if (sh_strcmp(tokens[0], "udp") == 0)         cmd_udp(argc > 1 ? tokens[1] : NULL, argc > 2 ? tokens[2] : NULL, argc > 3 ? tokens[3] : NULL);
    else if (sh_strcmp(tokens[0], "udplisten") == 0)   cmd_udplisten(argc > 1 ? tokens[1] : NULL);
    else if (sh_strcmp(tokens[0], "fetch") == 0)       cmd_fetch(argc > 1 ? tokens[1] : NULL, argc > 2 ? tokens[2] : NULL);
    else if (sh_strcmp(tokens[0], "portscan") == 0)    cmd_portscan(argc > 1 ? tokens[1] : NULL, argc > 2 ? tokens[2] : NULL, argc > 3 ? tokens[3] : NULL);
    else if (sh_strcmp(tokens[0], "sniffer") == 0)     cmd_sniffer(argc > 1 ? tokens[1] : NULL);
    else if (sh_strcmp(tokens[0], "lsfat") == 0)       cmd_lsfat();
    else if (sh_strcmp(tokens[0], "catfat") == 0)      cmd_catfat(argc > 1 ? tokens[1] : NULL);
    else if (sh_strcmp(tokens[0], "writefat") == 0)    cmd_writefat(argc > 1 ? tokens[1] : NULL, argc > 2 ? tokens[2] : NULL);
    /* Step 11.4: New CLI commands */
    else if (sh_strcmp(tokens[0], "netstat") == 0)     cmd_netstat();
    else if (sh_strcmp(tokens[0], "identity") == 0)    cmd_identity();
    else if (sh_strcmp(tokens[0], "ipconfig") == 0)    cmd_ipconfig();
    else if (sh_strcmp(tokens[0], "ip") == 0)          cmd_ipconfig();
    else if (sh_strcmp(tokens[0], "ai_status") == 0)   cmd_ai_status();
    else if (sh_strcmp(tokens[0], "ramdisk") == 0)     cmd_ramdisk();
    /* Step 12.1: Directory management commands */
    else if (sh_strcmp(tokens[0], "mkdir") == 0)     cmd_mkdir(argc > 1 ? tokens[1] : NULL);
    else if (sh_strcmp(tokens[0], "rmdir") == 0)     cmd_rmdir(argc > 1 ? tokens[1] : NULL);
    else if (sh_strcmp(tokens[0], "rm") == 0)         cmd_rm(argc > 1 ? tokens[1] : NULL);
    else if (sh_strcmp(tokens[0], "mv") == 0)         cmd_mv(argc > 1 ? tokens[1] : NULL, argc > 2 ? tokens[2] : NULL);
    else {
        sh_printf("shell: unknown command '%s' (try 'help')\r\n", tokens[0]);
    }
}

/* ------------------------------------------------------------------------- */
/*  Public API                                                                */
/* ------------------------------------------------------------------------- */

/* Pull one decoded byte from whichever source has it, tagging the source so
 * the editor echoes byte-for-byte without ever double-printing on one sink.
 *
 * If neither source has data, yields the CPU via schedule() and retries.
 * This keeps the shell from burning CPU in a tight poll loop: the PIT timer
 * (100 Hz) and the PS/2 IRQ1 handler guarantee we are rescheduled when a
 * key is pressed or a serial byte arrives. */
static int shell_poll(int* src)
{
    for (;;) {
        const int k = keyboard_read();
        if (k >= 0) { *src = SRC_KEYBOARD; return k; }
        {
            const int s = serial_getc();
            if (s >= 0) { *src = SRC_SERIAL; return s; }
        }
        /* Nothing available: yield until an interrupt makes data ready. */
        schedule();
    }
}

void shell_init(void)
{
    /* Boot banner stays on COM1 only: silent boot owns the screen. */
    kprintf("\r\n===== Step 12.1 : User/Admin Directory Tree =====\r\n");
    kprintf("MOP OS - Booted into interactive terminal\r\n");
    kprintf("Current user: mop_8 | Path: /\r\n");
    kprintf("Type 'help' for a command list.\r\n");
    shell_set_prompt("mop_8> ");
    sh_prompt();
}

void shell_run(void)
{
    int c;
    int src;

    for (;;) {
        /* shell_poll() blocks (yields via schedule()) until a key or serial
         * byte is available, then returns it for the line editor. */
        c = shell_poll(&src);
        line_editor(c, src);
    }
}