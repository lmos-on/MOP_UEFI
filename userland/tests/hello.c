#include <stdint.h>
extern int kprintf(const char* fmt, ...);

/* Packed into the ET_REL object as .modinfo; the loader reads "name=hello"
 * from it.  `used` keeps this unreferenced static alive so the section is
 * guaranteed to reach hello.ko. */
__attribute__((section(".modinfo"), used))
static const char hello_modinfo[] = "name=hello";

int module_init(void) {
    kprintf("HELLO_LKM_OK\r\n");
    return 0;
}
void module_exit(void) {
    kprintf("HELLO_LKM_BYE\r\n");
}
