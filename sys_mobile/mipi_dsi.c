/* sys_mobile - MIPI DSI Framebuffer Hooks */

#include "mipi_dsi.h"

/* Initialize MIPI DSI display interface */
int mipi_dsi_init(void) {
    /* Stub implementation - ARM64 platform not available */
    return 0;
}

/* Write command to MIPI DSI controller */
void mipi_dsi_write_command(uint8_t cmd) {
    (void)cmd;
}

/* Write data burst to MIPI DSI controller */
void mipi_dsi_write_data(const uint8_t* data, uint32_t len) {
    (void)data;
    (void)len;
}
