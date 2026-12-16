#include <stdint.h>
#include <stdarg.h>
#include "kprintf.h"
#include "vga.h"
#include "fb_console.h"
#include "serial.h"
#include "spinlock.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - kprintf: tiny varargs formatter (Step 3.2)
 *
 *  The formatter is deliberately a from-scratch ~90 line engine - no libc
 *  (freestanding build).  Every emitted character fans out to BOTH sinks:
 *
 *    kputc()  ->  fb_putc(c)   (GOP framebuffer software text console)
 *             ->  serial_putc(c) (COM1 THR)
 *
 *  ATOMICITY: kprintf() snapshots RFLAGS, issues cli, formats, then restores
 *  the ORIGINAL flags. The lock also serializes output across CPUs; cli alone
 *  only prevents local interrupt preemption and cannot protect the shared VGA
 *  cursor or serial stream from another core.
 * ------------------------------------------------------------------------- */

static spinlock_t s_kprintf_lock;

/* Front-Row sink used by the digit/string helpers below. */
/* GUI mode (Ring-3 owns the framebuffer): the kernel console MUST NOT paint
 * onto the user's screen.  The framebuffer is the GUI's canvas then, so
 * kprintf falls back to COM1-only, exactly like the silent-boot gate does.
 * g_gui_mode is owned by kernel_events.c. */
extern volatile uint8_t g_gui_mode;

static void kputc(char c)
{
    /* Silent boot: when g_verbose_boot == 0 the diagnostic stream goes to
     * COM1 (serial) only so the VGA screen stays clean for the logo/welcome.
     * When g_verbose_boot == 1 (ESC held at boot) output hits both sinks.
     * When the GUI (Ring 3) owns the framebuffer the VGA side stays quiet. */
    if (g_verbose_boot && !g_gui_mode)
        fb_putc(c, FB_DEF_FG, FB_DEF_BG);
    serial_putc(c);
}

static void kputs(const char* s)
{
    while (*s)
        kputc(*s++);
}

/* Emit an unsigned value in any base, right-justified in an optional
 * zero-filled field: kput_uint(11, 16, 4) -> "000b".
 *
 * The buffer is filled RIGHT-to-LEFT: digits first, then the zero padding is
 * inserted ahead of them.  All formatting happens in memory and only the
 * final, bounded emit loop touches the sinks; there is no data-dependent
 * loop that calls kputc a variable number of times (early -O2 LLVM builds
 * miscompiled such a loop by dropping its induction variable). */
static void kput_uint(uint64_t v, unsigned base, int pad)
{
    char buf[24];
    int  i = 24;
    int  d;

    do {
        buf[--i] = "0123456789abcdef"[(int)(v % base)];
        v /= base;
    } while (v);

    d = 24 - i;                     /* digit count                          */
    while (pad > d) {               /* pad() zeros ahead of the digits      */
        buf[--i] = '0';
        pad--;
    }
    while (i < 24)
        kputc(buf[i++]);
}

/* Atomically format + emit.  Returns the number of characters written. */
int kprintf(const char* fmt, ...)
{
    va_list  ap;
    uint64_t saved_flags;
    uint64_t lock_flags;
    int      count = 0;

    va_start(ap, fmt);

    /* RFLAGS snapshot + cli: serialized, preemption-proof output section. */
    __asm__ volatile ("pushfq; pop %0" : "=r"(saved_flags) : : "memory");
    __asm__ volatile ("cli" : : : "memory");
    spinlock_acquire(&s_kprintf_lock, &lock_flags);

    while (*fmt) {
        char c = *fmt++;
        int  pad = 0;

        if (c != '%') {
            kputc(c);
            count++;
            continue;
        }

        /* Optional zero-padded width: "%0<digits><conv>". */
        if (*fmt == '0') {
            fmt++;
            pad = 0;
            while (*fmt >= '0' && *fmt <= '9') {
                pad = pad * 10 + (*fmt - '0');
                fmt++;
            }
        }

        c = *fmt++;
        switch (c) {
        case '%':
            kputc('%');
            count++;
            break;
        case 's': {
            const char* s = va_arg(ap, const char*);
            if (!s)
                s = "(null)";
            kputs(s);
            while (*s++)
                count++;
            break;
        }
        case 'c':
            kputc((char)va_arg(ap, int));
            count++;
            break;
        case 'd': {
            int v = va_arg(ap, int);
            if (v < 0) {
                kputc('-');
                count++;
                kput_uint((uint64_t)(-(int64_t)v), 10, pad);
            } else {
                kput_uint((uint64_t)v, 10, pad);
            }
            count += 1; /* best-effort digit count; the pad is informational */
            break;
        }
        case 'u':
            kput_uint(va_arg(ap, unsigned int), 10, pad);
            count++;
            break;
        case 'x':
            kput_uint(va_arg(ap, unsigned int), 16, pad);
            count++;
            break;
        case 'p': {
            uintptr_t p = (uintptr_t)va_arg(ap, void*);
            kputs("0x");
            kput_uint(p, 16, 0);
            count += 2;
            break;
        }
        case 'l': {                      /* %ld %lu %lx and %lld %llu %llx    */
            int lls = (*fmt == 'l');
            if (lls)
                fmt++;
            c = *fmt++;
            if (c == 'd') {
                int64_t v = lls ? va_arg(ap, long long) : va_arg(ap, long);
                if (v < 0) {
                    kputc('-');
                    count++;
                    kput_uint((uint64_t)(-v), 10, pad);
                } else {
                    kput_uint((uint64_t)v, 10, pad);
                }
            } else if (c == 'u') {
                kput_uint(lls ? va_arg(ap, unsigned long long)
                              : va_arg(ap, unsigned long),
                          10, pad);
            } else if (c == 'x') {
                kput_uint(lls ? va_arg(ap, unsigned long long)
                              : va_arg(ap, unsigned long),
                          16, pad);
            } else {
                kputc('l');
                count++;
                if (c) { kputc(c); count++; }
            }
            count++;
            break;
        }
        default:
            if (c)
                kputc(c);
            count++;
            break;
        }
    }

    va_end(ap);

    spinlock_release(&s_kprintf_lock, lock_flags);
    __asm__ volatile ("push %0; popfq" : : "r"(saved_flags) : "memory", "cc");

    return count;
}