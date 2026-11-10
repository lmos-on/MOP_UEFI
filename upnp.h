#ifndef MOP_UPNP_H
#define MOP_UPNP_H

#include <stdint.h>

/* Step 11.3: UPnP Dynamic Network Identity & Anti-Tracking Engine.
 *
 * Constructs UPnP WANIPConnection/WANPPPConnection control packets
 * (HTTP NOTIFY/POST XML payloads to default gateway port 1900/5000)
 * to command active router PPPoE re-connection and force dynamic
 * Public IP reassignment from ISP.
 *
 * int  net_upnp_send_reset(void)  - Send WAN disconnect signal
 * void net_upnp_notify_ip_change(void) - Notify gateway of IP rotation
 */

/* UPnP SOAP action types. */
#define UPNP_WAN_IP_CONN   "WANIPConnection:1"
#define UPNP_WAN_PPP_CONN  "WANPPPConnection:1"

/* UPnP service ports. */
#define UPNP_DISCOVERY_PORT 1900u
#define UPNP_CONTROL_PORT   5000u

/* Build and send a UPnP WAN disconnect packet to force
 * public IP reassignment from the ISP via the gateway. */
int net_upnp_send_reset(void);

/* Send a NOTIFY packet to the gateway announcing the
 * local IP has changed due to MAC rotation. */
void net_upnp_notify_ip_change(uint32_t new_ip);

#endif /* MOP_UPNP_H */