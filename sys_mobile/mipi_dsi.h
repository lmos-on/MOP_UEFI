#ifndef MOP_MIPI_DSI_H
#define MOP_MIPI_DSI_H

#include <stdint.h>

/* sys_mobile - MIPI DSI Framebuffer Hooks */

/* MIPI DSI (Display Serial Interface) framebuffer hooks
 * for mobile platform support. Defines the interface for
 * driving displays via MIPI DSI lanes. */

#define MIPI_DSI_MAX_LANES  4
#define MIPI_DSI_MAX_FORMATS 8

/* Initialize MIPI DSI display controller */
int mipi_dsi_init(void);

/* Write command register to MIPI DSI */
void mipi_dsi_write_command(uint8_t cmd);

/* Write data burst to MIPI DSI */
void mipi_dsi_write_data(const uint8_t* data, uint32_t len);

/* Set pixel format for the DSI host */
int mipi_dsi_set_format(unsigned int format);

/* Enable/disable MIPI DSI clock */
void mipi_dsi_set_clock(unsigned int clock_hz);

/* Shutdown MIPI DSI interface */
void mipi_dsi_shutdown(void);

#endif
