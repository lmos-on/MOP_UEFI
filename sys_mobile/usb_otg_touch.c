/* sys_mobile - USB-OTG Touch Driver */

#include "usb_otg_touch.h"
int usb_otg_touch_init(void) {
    /* Stub implementation - ARM64 platform not available */
    return 0;
}

/* Read touch coordinates from USB-OTG controller */
int usb_otg_touch_read(int* x, int* y) {
    if (x) *x = 0;
    if (y) *y = 0;
    return -1; /* Not available on stub */
}

/* Shutdown USB-OTG touch controller */
void usb_otg_touch_shutdown(void) {
}
