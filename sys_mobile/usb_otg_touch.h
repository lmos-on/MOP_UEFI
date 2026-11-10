#ifndef MOP_USB_OTG_TOUCH_H
#define MOP_USB_OTG_TOUCH_H

/* sys_mobile - USB-OTG Touch Driver Header */

/* USB-OTG touch driver interface for mobile platforms.
 * Provides touch coordinate reading via USB-OTG controller. */

/* Initialize USB-OTG touch interface */
int usb_otg_touch_init(void);

/* Read touch coordinates from USB-OTG controller */
int usb_otg_touch_read(int* x, int* y);

/* Shutdown USB-OTG touch controller */
void usb_otg_touch_shutdown(void);

/* Maximum number of simultaneous touch points */
#define USB_OTG_MAX_POINTS 10

#endif
