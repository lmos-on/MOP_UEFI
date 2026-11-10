#include <stdint.h>
#include <stdarg.h>
#include "syscall.h"
#include "stdio.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - userspace libc: buffered console printf (Step 5.3)
 *
 *  OUT_CAP bytes are accumulated per printf; a full buffer (or the end of a
 *  printf call) flushes as one SYS_WRITE of the console.  Format engine:
 *  %c %s %d %u %x %p %ld %lu %lx %lld %llu %llx %%.  The va_arg type follows
 *  exactly what the caller pushed (int stays int, long stays long), so no
 *  default-promotion guesswork is needed on the reader side.
 * ------------------------------------------------------------------------- */

#define OUT_CAP 512

static char    s_out[OUT_CAP];
static unsigned s_n;

static void out_flush(void)
{
    if (s_n) {
        syscall4(SYS_WRITE, 1, (long)(uintptr_t)s_out, s_n);
        s_n = 0;
    }
}

static void out_push(char c)
{
    if (s_n >= OUT_CAP)
        out_flush();
    s_out[s_n++] = c;
}

int putchar(int c)
{
    out_push((char)c);
    if (c == '\n')
        out_flush();
    return c;
}

int puts(const char* s)
{
    while (*s)
        out_push(*s++);
    out_push('\n');
    out_flush();
    return 0;
}

long read(int fd, void* buf, long len)
{
    return syscall4(SYS_READ, fd, (long)(uintptr_t)buf, len);
}

long write(int fd, const void* buf, long len)
{
    return syscall4(SYS_WRITE, fd, (long)(uintptr_t)buf, len);
}

static void push_unsigned(unsigned long v, unsigned base)
{
    char   buf[24];
    unsigned n = 0;

    if (v == 0)
        buf[n++] = '0';
    while (v) {
        buf[n++] = "0123456789abcdef"[v % base];
        v /= base;
    }
    while (n--)
        out_push(buf[n]);
}

static void push_signed(long v)
{
    if (v < 0) {
        out_push('-');
        push_unsigned((unsigned long)(-(v + 1)) + 1UL, 10);
    } else {
        push_unsigned((unsigned long)v, 10);
    }
}

void printf(const char* fmt, ...)
{
    va_list    ap;
    const char* p;

    va_start(ap, fmt);
    for (p = fmt; *p; p++) {
        if (*p != '%') {
            out_push(*p);
            continue;
        }
        p++;
        if (*p == '\0')
            break;
        switch (*p) {
        case '%': out_push('%');                                  break;
        case 'c': out_push((char)va_arg(ap, int));                break;
        case 's': {
            const char* s = va_arg(ap, const char*);
            if (!s) s = "(null)";
            while (*s) out_push(*s++);
            break;
        }
        case 'd': push_signed((long)va_arg(ap, int));             break;
        case 'u': push_unsigned((unsigned long)va_arg(ap, unsigned int), 10); break;
        case 'x': push_unsigned((unsigned long)va_arg(ap, unsigned int), 16); break;
        case 'p': {
            unsigned long v = (unsigned long)va_arg(ap, void*);
            out_push('0'); out_push('x');
            push_unsigned(v, 16);
            break;
        }
        case 'l':
            p++;
            if (*p == 'l') {
                p++;
                if      (*p == 'd') push_signed((long)va_arg(ap, long long));
                else if (*p == 'u') push_unsigned((unsigned long)va_arg(ap, unsigned long long), 10);
                else if (*p == 'x') push_unsigned((unsigned long)va_arg(ap, unsigned long long), 16);
                else out_push('%');
            } else if (*p == 'd') push_signed(va_arg(ap, long));
            else if (*p == 'u') push_unsigned((unsigned long)va_arg(ap, unsigned long), 10);
            else if (*p == 'x') push_unsigned((unsigned long)va_arg(ap, unsigned long), 16);
            else out_push('%');
            break;
        default: out_push('%'); out_push(*p);                     break;
        }
    }
    va_end(ap);
    out_flush();
}