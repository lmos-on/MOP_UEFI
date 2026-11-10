#include <stdint.h>
#include <stdarg.h>
#include "logs.h"
#include "serial.h"

/* ------------------------------------------------------------------ */
/* Minimal integer -> string conversions (freestanding, no libc)      */
/* ------------------------------------------------------------------ */

static void uitoa(uint64_t value, char *buf, int base, int uppercase)
{
    static const char *digits_lower = "0123456789abcdef";
    static const char *digits_upper = "0123456789ABCDEF";
    const char *digits = uppercase ? digits_upper : digits_lower;
    char tmp[64];
    int pos = 0;

    if (value == 0) {
        tmp[pos++] = '0';
    } else {
        while (value > 0) {
            tmp[pos++] = digits[value % (uint64_t)base];
            value /= (uint64_t)base;
        }
    }

    while (pos > 0) {
        *buf++ = tmp[--pos];
    }
    *buf = '\0';
}

static void itoa(int value, char *buf)
{
    if (value < 0) {
        *buf++ = '-';
        /* Negate safely so INT_MIN does not overflow */
        uint64_t uval = (uint64_t)(-(value + 1)) + 1;
        uitoa(uval, buf, 10, 0);
    } else {
        uitoa((uint64_t)value, buf, 10, 0);
    }
}

/* ------------------------------------------------------------------ */
/* Logger initialization                                              */
/* ------------------------------------------------------------------ */

void logs_init(void)
{
    serial_init();
}

/* ------------------------------------------------------------------ */
/* Formatted kernel log                                               */
/* ------------------------------------------------------------------ */

void log_write(const char *level, const char *file, int line,
               const char *format, ...)
{
    /* Prefix: [LEVEL] file:line: */
    serial_puts("[");
    serial_puts(level);
    serial_puts("] ");
    serial_puts(file);
    serial_putc(':');

    {
        char numbuf[16];
        itoa(line, numbuf);
        serial_puts(numbuf);
    }

    serial_puts(": ");

    va_list args;
    va_start(args, format);

    while (*format) {
        if (*format == '%') {
            format++;
            if (*format == '\0') {
                break;
            }

            switch (*format) {
            case 's': {
                const char *s = va_arg(args, const char *);
                serial_puts(s ? s : "(null)");
                break;
            }
            case 'd': {
                int val = va_arg(args, int);
                char numbuf[32];
                itoa(val, numbuf);
                serial_puts(numbuf);
                break;
            }
            case 'u': {
                unsigned int val = va_arg(args, unsigned int);
                char numbuf[32];
                uitoa((uint64_t)val, numbuf, 10, 0);
                serial_puts(numbuf);
                break;
            }
            case 'x': {
                unsigned int val = va_arg(args, unsigned int);
                char numbuf[32];
                uitoa((uint64_t)val, numbuf, 16, 0);
                serial_puts(numbuf);
                break;
            }
            case 'p': {
                uintptr_t val = (uintptr_t)va_arg(args, void *);
                char numbuf[32];
                serial_puts("0x");
                uitoa(val, numbuf, 16, 0);
                serial_puts(numbuf);
                break;
            }
            case '%':
                serial_putc('%');
                break;
            default:
                serial_putc('%');
                serial_putc(*format);
                break;
            }
            format++;
        } else {
            serial_putc(*format++);
        }
    }

    va_end(args);
    serial_putc('\n');
}
