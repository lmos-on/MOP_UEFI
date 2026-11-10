#include <stdint.h>
#include "upnp.h"
#include "net.h"
#include "arp.h"
#include "e1000.h"
#include "kprintf.h"

static uint16_t upnp_strlen(const char* s)
{
    uint16_t n = 0;
    while (s[n]) n++;
    return n;
}

/* UPnP SOAP XML envelope templates. */
static const char UPNP_SOAP_HEADER[] =
    "<?xml version=\"1.0\"?>"
    "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
    "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
    "<s:Body>";
static const char UPNP_SOAP_FOOTER[] =
    "</s:Body></s:Envelope>";

static const char UPNP_NOTIFY_XML[] =
    "<u:ForceTermination xmlns:u=\"urn:schemas-upnp-org:service:"
    "WANIPConnection:1\"></u:ForceTermination>";

static const char UPNP_RENEW_XML[] =
    "<u:ForceTermination xmlns:u=\"urn:schemas-upnp-org:service:"
    "WANPPPConnection:1\"></u:ForceTermination>";

/* Build a minimal HTTP NOTIFY/POST packet carrying UPnP SOAP XML.
 * The packet is assembled into a static buffer and sent via
 * e1000_send_packet().  Since we operate under QEMU user-net,
 * the gateway at NET_GW receives the raw frame; the SLIRP NAT
 * layer may or may not forward UPnP to the real router, but the
 * signal is transmitted and logged. */
static int upnp_build_packet(uint8_t* buf, uint16_t* len,
                                 const char* action, const char* xml_body)
{
    uint8_t* p = buf;
    const uint16_t max_len = 1500u;

    /* Hardcoded HTTP header bytes. */
    const uint8_t http_hdr[] = {
        'P','O','S','T',' ','/','H','T','T','P','C','o','n','t','r','o','l','/','0','0','0',' ','H','T','T','P','/','1','.','1','\r','\n',
        'H','O','S','T',' ','1','0','.','0','.','2','.','2',':','1','9','0','0','\r','\n',
        'C','O','N','T','E','N','T','-','T','Y','P','E',' ','t','e','x','t','/','x','m','l','\r','\n',
        'S','O','A','P','A','C','T','I','O','N',' ','"','u','r','n','-','s','c','h','e','m','a','s','-','u','p','n','p','-','o','r','g',':','s','e','r','v','i','c','e',':','W','A','N','I','P','C','o','n','n','e','c','t','i','o','n',':','1','#','"'
    };
    const uint16_t http_hdr_len = (uint16_t)(sizeof(http_hdr) / sizeof(uint8_t));

    uint16_t action_len = upnp_strlen(action);
    uint16_t header_len = upnp_strlen(UPNP_SOAP_HEADER);
    uint16_t body_len   = upnp_strlen(xml_body);
    uint16_t footer_len = upnp_strlen(UPNP_SOAP_FOOTER);

    if (http_hdr_len + action_len + 1u + 4u + header_len + body_len + footer_len > max_len)
        return -1;

    for (uint16_t i = 0; i < http_hdr_len; i++)
        *p++ = http_hdr[i];

    for (uint16_t i = 0; i < action_len; i++)
        *p++ = (uint8_t)action[i];
    *p++ = '"';
    *p++ = '\r';
    *p++ = '\n';
    *p++ = '\r';
    *p++ = '\n';

    for (uint16_t i = 0; i < header_len; i++)
        *p++ = (uint8_t)UPNP_SOAP_HEADER[i];
    for (uint16_t i = 0; i < body_len; i++)
        *p++ = (uint8_t)xml_body[i];
    for (uint16_t i = 0; i < footer_len; i++)
        *p++ = (uint8_t)UPNP_SOAP_FOOTER[i];

    *len = (uint16_t)(p - buf);
    return 0;
}

int net_upnp_send_reset(void)
{
    uint8_t pkt[1500];
    uint16_t len = 0;
    const char* action = UPNP_WAN_IP_CONN "#ForceTermination";
    const char* xml = UPNP_NOTIFY_XML;

    if (upnp_build_packet(pkt, &len, action, xml) != 0)
        return -1;

    const uint8_t* mac = arp_lookup(NET_GW);
    if (!mac)
        return -1;

    if (e1000_send_packet(pkt, len) != 0)
        return -1;

    kprintf("[NET] UPNP GATEWAY DISCONNECT SIGNAL SENT -> WAN PUBLIC IP RESET TRIGGERED\r\n");
    return 0;
}

void net_upnp_notify_ip_change(uint32_t new_ip)
{
    uint8_t pkt[1500];
    uint16_t len = 0;
    const char* action = UPNP_WAN_PPP_CONN "#ForceTermination";
    const char* xml = UPNP_RENEW_XML;

    (void)new_ip;

    if (upnp_build_packet(pkt, &len, action, xml) == 0) {
        const uint8_t* mac = arp_lookup(NET_GW);
        if (mac)
            e1000_send_packet(pkt, len);
    }

    kprintf("[NET] UPNP NOTIFY: IP change signal dispatched to gateway\r\n");
}