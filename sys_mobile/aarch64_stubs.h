#ifndef MOP_SYS_MOBILE_H
#define MOP_SYS_MOBILE_H

#include <stdint.h>

/* sys_mobile - ARM64/AArch64 & Mobile Platform Stub Headers */

/* Stub headers for ARM64/AArch64 platforms, MIPI DSI framebuffer
 * hooks, and USB-OTG touch drivers. Placeholder interfaces for
 * future mobile platform support. */

#define ARM64_STUB_VERSION  0x0100
#define MIPI_DSI_MAX_LANES  4
#define USB_OTG_MAX_ENDPOINTS 8

/* ARM64/AArch64 Stub Headers */
int aarch64_init_stubs(void);
void aarch64_clear_stubs(void);

/* MIPI DSI Framebuffer Hooks */
int mipi_dsi_init(void);
void mipi_dsi_write_command(uint8_t cmd);
void mipi_dsi_write_data(const uint8_t* data, uint32_t len);

/* USB-OTG Touch Drivers */
int usb_otg_touch_init(void);
int usb_otg_touch_read(int* x, int* y);
void usb_otg_touch_shutdown(void);

#define ENVIRONMENT_LABEL "sys_mobile"
#define ENVIRONMENT_MODE  "LIVE-USB (RAM-EXECUTION ONLY)"

#endif
