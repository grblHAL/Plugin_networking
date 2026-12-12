//
// networking.c - some shared networking code
//
// v2.3 / 2026-11-15 / Io Engineering / Terje
//

/*

Copyright (c) 2021-2026, Terje Io
All rights reserved.

Redistribution and use in source and binary forms, with or without modification,
are permitted provided that the following conditions are met:

* Redistributions of source code must retain the above copyright notice, this
list of conditions and the following disclaimer.

* Redistributions in binary form must reproduce the above copyright notice, this
list of conditions and the following disclaimer in the documentation and/or
other materials provided with the distribution.

* Neither the name of the copyright holder nor the names of its contributors may
be used to endorse or promote products derived from this software without
specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

*/

#include "networking.h"

#if ETHERNET_ENABLE || WIFI_ENABLE

#include <stdio.h>
#include <string.h>

#if MDNS_ENABLE && defined(GRBL_ESP32)
#include "mdns.h"
#endif

#ifndef MDNS_TTL
#define MDNS_TTL , 32
#endif

typedef struct net_if {
    struct net_if *next;
    const char *name;
    network_flags_t status;
} net_if_t;

static net_if_t net_if = {};

// NOTE: increase #define NETWORK_SERVICES_LEN in networking.h when adding to this array!
PROGMEM static char const *const service_names[] = {
    "Telnet,",
    "Websocket,",
    "HTTP,",
    "FTP,",
    "DNS,",
    "mDNS,",
    "SSDP,",
    "WebDAV,"
};

PROGMEM static const network_services_t allowed_services = {
#if TELNET_ENABLE
    .telnet = 1,
#endif
#if WEBSOCKET_ENABLE
    .websocket = 1,
#endif
#if FTP_ENABLE && FS_ENABLE
    .ftp = 1,
#endif
#if HTTP_ENABLE
    .http = 1,
  #if WEBDAV_ENABLE
    .webdav = 1,
  #endif
#endif
#if DNS_ENABLE
    .dns = 1,
#endif
#if MDNS_ENABLE
    .mdns = 1,
#endif
#if SSDP_ENABLE
    .ssdp = 1,
#endif
};

static stream_type_t active_stream = StreamType_Null;

static on_report_options_ptr on_report_options;
static on_stream_changed_ptr on_stream_changed;

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif

static void network_event (const char *interface, network_status_t status);

FLASHMEM static network_info_t *get_info (const char *interface)
{
    return NULL;
}

networking_t networking = {
    .event = network_event,
    .get_info = get_info
};

FLASHMEM static void network_event (const char *interface, network_status_t status)
{
    net_if_t *intf = &net_if;

    if(intf->name == NULL)
        intf->name = interface;

    do {
        if(intf->name == interface)
            break;
        if(intf->next == NULL) {
            if((intf->next = calloc(1, sizeof(net_if_t)))) {
                intf = intf->next;
                intf->name = interface;
                break;
            }
        }
    } while((intf = intf->next));

    if(intf == NULL)
        return;

//    if(!ntf->status.value)
//        report_message(interface, Message_Plain);

    if(status.changed.ap_started && status.flags.ap_started)
        report_message("WIFI AP READY", Message_Plain);

    if(status.changed.ip_aquired) {

        network_info_t *info;

        if((info = networking.get_info(interface))) {

            char buf[30];

            if(info->is_ethernet) {
                sprintf(buf, "ETHERNET IP=%s", info->status.ip);
            } else
                sprintf(buf, status.flags.ap_started ? "WIFI AP IP=%s" : "WIFI STA IP=%s", info->status.ip);

            report_message(buf, Message_Plain);
        }
    }

    if(status.changed.ap_scan_completed && status.flags.ap_scan_completed)
        report_message("WIFI AP SCAN COMPLETED", Message_Plain);

    intf->status.value = status.flags.value;
}

FLASHMEM bool networking_enumerate_interfaces (networking_enumerate_interfaces_callback_ptr callback, void *data)
{
    bool ok = false;
    net_if_t *intf = &net_if;

    if(intf->name) do {
        network_info_t *info;
        if((info = networking.get_info(intf->name)))
            ok = callback(info, intf->status, data);
    } while(!ok && (intf = intf->next));

    return ok;
}

FLASHMEM static inline bool add_port (char *buf, uint16_t port, bool add_sep)
{
    if(add_sep)
        strcat(buf, ",");

    strcat(buf, uitoa(port));

    return true;
}

FLASHMEM static bool if_enumerate (network_info_t *info, network_flags_t flags, void *data)
{
    if(flags.interface_up) {

        char buf[110];
        bool add_sep = false;

        sprintf(buf, "IF=%s IP=%s MAC=%s", info->interface, info->status.ip, info->mac);

#if LWIP_ALTCP_TLS
        sprintf(strchr(buf, '\0'), " TLS=%d", info->tls);
#endif

        if(info->status.services.mask) {
            strcat(buf, " Listening=");
            if(info->dhcp)
                add_sep = add_port(buf, 67, add_sep);
            if(info->status.services.ftp)
                add_sep = add_port(buf, info->status.ftp_port, add_sep);
            if(info->status.services.telnet)
                add_sep = add_port(buf, info->status.telnet_port, add_sep);
            if(info->status.services.http)
                add_sep = add_port(buf, info->status.http_port, add_sep);
            if(info->status.services.websocket)
                add_sep = add_port(buf, info->status.websocket_port, add_sep);
        }
        report_message(buf, Message_Plain);
    }

    return false;
}

FLASHMEM static status_code_t netif (sys_state_t state, char *args)
{
    networking_enumerate_interfaces(if_enumerate, NULL);

    return Status_OK;
}

FLASHMEM static void stream_changed (void)
{
    if(!stream_is_file())
        active_stream = hal.stream.type;

    if(on_stream_changed)
        on_stream_changed();
}

typedef struct {
    bool hostname;
    bool ethernet;
    bool newopt;
    network_services_t services;
} net_report_t;

FLASHMEM static bool report_interfaces (network_info_t *info, network_flags_t flags, void *data)
{
    net_report_t *report = (net_report_t *)data;

    if(!report->newopt) {

        uint8_t if_type = info->is_ethernet ? 0 : info->wifi_mode == WiFiMode_STA ? 1 : 2;

        hal.stream.write(((const char * const[]){"[MAC:","[WIFI STA MAC:","[WIFI AP MAC:"})[if_type]);
        hal.stream.write(info->mac);
        hal.stream.write("]" ASCII_EOL);

        hal.stream.write(((const char * const[]){"[IP:","[STA IP:","[AP IP:"})[if_type]);
        hal.stream.write(info->status.ip);
        hal.stream.write("]" ASCII_EOL);

#if MDNS_ENABLE
        if(report->hostname && info->status.services.mdns && *info->status.hostname) {
            report->hostname = false;
            hal.stream.write("[HOSTNAME:");
            hal.stream.write(info->status.hostname);
            hal.stream.write(".local]" ASCII_EOL);
        }
#endif

#if MQTT_ENABLE
        if(*info->mqtt_client_id) {
            hal.stream.write("[MQTT CLIENTID:");
            hal.stream.write(info->mqtt_client_id);
            hal.stream.write(flags.mqtt_connected ? "]" ASCII_EOL : " (offline)]" ASCII_EOL);
        }
#endif
    }

    report->ethernet |= info->is_ethernet;
    report->services.mask |= info->status.services.mask;

    return false;
}

FLASHMEM static void report_options (bool newopt)
{
    if(net_if.name) {

        net_report_t report = { .newopt = newopt, .hostname = true };

        networking_enumerate_interfaces(report_interfaces, &report);

        if(newopt) {

            hal.stream.write(report.ethernet ? ",ETH" : ",WIFI");
#if FTP_ENABLE
            if(report.services.ftp)
                hal.stream.write(",FTP");
#endif
#if WEBDAV_ENABLE
            if(report.services.webdav)
                hal.stream.write(",WebDAV");
#endif
#if MDNS_ENABLE
            if(report.services.mdns)
                hal.stream.write(",mDNS");
#endif
#if SSDP_ENABLE
            if(report.services.ssdp)
                hal.stream.write(",SSDP");
#endif
        } else {

            if(active_stream == StreamType_Telnet || active_stream == StreamType_WebSocket) {
                hal.stream.write("[NETCON:");
                hal.stream.write(active_stream == StreamType_Telnet ? "Telnet" : "Websocket");
                hal.stream.write("]" ASCII_EOL);
            }
        }
    }

    on_report_options(newopt);
}

FLASHMEM void networking_init (void)
{
    static bool ok = false;

    PROGMEM static const sys_command_t net_command_list[] = {
        {"NETIF", netif, { .allow_blocking = On, .noargs = On }, { .str = "provides information about network interfaces" } }
    };

    static sys_commands_t net_commands = {
        .n_commands = sizeof(net_command_list) / sizeof(sys_command_t),
        .commands = net_command_list
    };

    if(!ok) {
        ok = true;

        system_register_commands(&net_commands);

        on_report_options = grbl.on_report_options;
        grbl.on_report_options = report_options;

        on_stream_changed = grbl.on_stream_changed;
        grbl.on_stream_changed = stream_changed;
    }
}

FLASHMEM network_services_t networking_get_services_list (char *list)
{
    uint_fast8_t idx = 0;
    network_services_t services = {allowed_services.mask};

    while(services.mask) {
        if(services.mask == 1)
            strncat(list, service_names[idx], strlen(service_names[idx]) - 1);
        else
            strcat(list, services.mask & 0x1 ? service_names[idx] : "N/A,");
        idx++;
        services.mask >>= 1;
    }

    return *list != '\0' ? allowed_services : (network_services_t){0};
}

FLASHMEM bool networking_ismemnull (void *data, size_t len)
{
    uint8_t *p = data;

    do {
        if(*p++ != 0)
            return false;
    } while(--len);

    return true;
}

FLASHMEM char *networking_mac_to_string (uint8_t mac[6])
{
    static char s[18];

    if(networking_ismemnull(mac, 6))
        *s = '\0';
    else
        sprintf(s, MAC_FORMAT_STRING, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    return s;
}

FLASHMEM bool networking_string_to_mac (char *s, uint8_t mac[6])
{
    if(*s) {

        uint bmac[6];

        if(sscanf(s,"%2X:%2X:%2X:%2X:%2X:%2X", &bmac[0], &bmac[1], &bmac[2], &bmac[3], &bmac[4], &bmac[5]) == 6) {

            char c = LCAPS(s[strlen(s) - 1]);
            if(!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
                return false;

            uint_fast8_t idx;
            for(idx = 0; idx < 6; idx++)
                mac[idx] = (uint8_t)bmac[idx];
        } else
            return false;
    } else
        memset(mac, 0, 6);

    return true;
}

// Returns default MAC address for $535 (Setting_NetworkMAC)

__attribute__((weak)) bool bmac_eth_get (uint8_t mac[6])
{
    memset(mac, 0, 6);

    return false;
}

__attribute__((weak)) bool bmac_wifi_get (uint8_t mac[6])
{
    memset(mac, 0, 6);

    return false;
}

#if MDNS_ENABLE && !defined(GRBL_ESP32)

FLASHMEM static void mdns_device_info (struct mdns_service *service, void *txt_userdata)
{
    char build[20] = "build=";

    strcat(build, uitoa(GRBL_BUILD));
    mdns_resp_add_service_txtitem(service, "model=grblHAL", 13);
    mdns_resp_add_service_txtitem(service, (char *)txt_userdata, strlen((char *)txt_userdata));
    mdns_resp_add_service_txtitem(service, build, strlen(build));
}

FLASHMEM static void mdns_service_info (struct mdns_service *service, void *txt_userdata)
{
    if(txt_userdata)
        mdns_resp_add_service_txtitem(service, (char *)txt_userdata, strlen((char *)txt_userdata));
}

#endif

void networking_start_services (netif_t *netif, netadapter_t *adapter)
{
    if(adapter->cfg.telnet_port == 0)
        adapter->cfg.telnet_port = NETWORK_TELNET_PORT;
    if(adapter->cfg.websocket_port == 0)
        adapter->cfg.websocket_port = NETWORK_WEBSOCKET_PORT;
    if(adapter->cfg.http_port == 0)
        adapter->cfg.http_port = NETWORK_HTTP_PORT;
    if(adapter->cfg.ftp_port == 0)
        adapter->cfg.ftp_port = NETWORK_FTP_PORT;
#if MQTT_ENABLE
    if(adapter->cfg.mqtt.port == 0)
        adapter->cfg.mqtt.port = NETWORK_MQTT_PORT;
#endif

#if TELNET_ENABLE
    if(adapter->cfg.services.telnet && !adapter->services.telnet)
        adapter->services.telnet =  telnetd_init(adapter->cfg.telnet_port);
#endif

#if FTP_ENABLE
    if(adapter->cfg.services.ftp && !adapter->services.ftp) {
#if FTP_ENABLE_FTPS
        if(adapter->tls)
            adapter->services.ftp = ftpd_inits(adapter->tls, adapter->cfg.ftp_port);
        else
            adapter->services.ftp = ftpd_init((adapter->cfg.ftp_port = 21));
#else
        adapter->services.ftp = ftpd_init(adapter->cfg.ftp_port);
#endif
    }
#endif

#if HTTP_ENABLE
    if(adapter->cfg.services.http && !adapter->services.http) {
  #if HTTPD_ENABLE_HTTPS
        if(adapter->tls)
            adapter->services.http = httpd_inits(adapter->tls, adapter->cfg.http_port);
        else
            adapter->services.http = httpd_init((adapter->cfg.http_port = 80));
  #else
        adapter->services.http = httpd_init(adapter->cfg.http_port);
  #endif
  #if WEBDAV_ENABLE
        if(adapter->cfg.services.webdav && !adapter->services.webdav)
            adapter->services.webdav = webdav_init();
  #endif
  #if SSDP_ENABLE
        if(adapter->cfg.services.ssdp && !adapter->services.ssdp)
            adapter->services.ssdp = ssdp_init(networking.get_info(adapter->if_name));
  #endif
    }
#endif

#if WEBSOCKET_ENABLE
    if(adapter->cfg.services.websocket && !adapter->services.websocket) {
        if(adapter->services.http && adapter->cfg.websocket_port == adapter->cfg.http_port)
            adapter->cfg.websocket_port++;
  #if HTTPD_ENABLE_HTTPS
        if(adapter->tls)
            adapter->services.websocket = websocketd_inits(adapter->tls, adapter->cfg.websocket_port);
        else
            adapter->services.websocket = websocketd_init((adapter->cfg.websocket_port = 81));
  #else
        adapter->services.websocket = websocketd_init(adapter->cfg.websocket_port);
  #endif
    }
#endif

#if MDNS_ENABLE

  #ifdef GRBL_ESP32

    if(*adapter->cfg.hostname && adapter->cfg.services.mdns && !adapter->services.mdns) {
        if((adapter->services.mdns = mdns_init() == ESP_OK)) {

            mdns_hostname_set(adapter->cfg.hostname);
            mdns_instance_name_set(adapter->cfg.hostname);

            mdns_txt_item_t device_info[3] = {
                { .key = "version", .value = GRBL_VERSION},
                { .key = "build", .value = NULL},
                { .key = "model", .value = "grblHAL"}
            };
            device_info[1].value = uitoa(GRBL_BUILD);
            mdns_service_add(NULL, "_device-info", "_tcp", 1, device_info, 3); // ESP-IDF does not allow port 0?

            if(adapter->services.http)
                mdns_service_add(NULL, "_http", "_tcp", adapter->cfg.http_port, &(mdns_txt_item_t){ .key = "path", .value = "/" }, 1);
            if(adapter->services.webdav)
                mdns_service_add(NULL, "_webdav", "_tcp", adapter->cfg.http_port, &(mdns_txt_item_t){ .key = "path", .value = "/" }, 1);
            if(adapter->services.ftp)
                mdns_service_add(NULL, "_ftp", "_tcp", adapter->cfg.ftp_port, &(mdns_txt_item_t){ .key = "path", .value = "/" }, 1);
            if(adapter->services.websocket)
                mdns_service_add(NULL, "_websocket", "_tcp", adapter->cfg.websocket_port, NULL, 0);
            if(adapter->services.telnet)
                mdns_service_add(NULL, "_telnet", "_tcp", adapter->cfg.telnet_port, NULL, 0);
        }
    }

  #else

    if(*adapter->cfg.hostname && adapter->cfg.services.mdns && !adapter->services.mdns) {

        mdns_resp_init();

        if((adapter->services.mdns = mdns_resp_add_netif(netif, adapter->cfg.hostname MDNS_TTL) == ERR_OK)) {

            mdns_resp_add_service(netif, adapter->cfg.hostname, "_device-info", DNSSD_PROTO_TCP, 0 MDNS_TTL, mdns_device_info, "version=" GRBL_VERSION);

            if(adapter->services.http)
                mdns_resp_add_service(netif, adapter->cfg.hostname, "_http", DNSSD_PROTO_TCP, adapter->cfg.http_port MDNS_TTL, mdns_service_info, "path=/");
            if(adapter->services.webdav)
                mdns_resp_add_service(netif, adapter->cfg.hostname, "_webdav", DNSSD_PROTO_TCP, adapter->cfg.http_port MDNS_TTL, mdns_service_info, "path=/");
            if(adapter->services.websocket)
                mdns_resp_add_service(netif, adapter->cfg.hostname, "_websocket", DNSSD_PROTO_TCP, adapter->cfg.websocket_port MDNS_TTL, mdns_service_info, NULL);
            if(adapter->services.telnet)
                mdns_resp_add_service(netif, adapter->cfg.hostname, "_telnet", DNSSD_PROTO_TCP, adapter->cfg.telnet_port MDNS_TTL, mdns_service_info, NULL);
            if(adapter->services.ftp)
                mdns_resp_add_service(netif, adapter->cfg.hostname, "_ftp", DNSSD_PROTO_TCP, adapter->cfg.ftp_port MDNS_TTL, mdns_service_info, "path=/");

  //          mdns_resp_announce(netif);
        }
    }

  #endif
#endif // MDNS_ENABLE

#if MQTT_ENABLE
    if(!adapter->status.mqtt_connected)
        mqtt_connect(get_info(adapter->if_name), &adapter->cfg.mqtt);
#endif

#if MODBUS_ENABLE & MODBUS_TCP_ENABLED
    modbus_tcp_client_start();
#endif
}

void networking_stop_services (netif_t *netif, netadapter_t *adapter)
{
    network_services_t running;

    running.mask = adapter->services.mask;
    adapter->services.mask = 0;

#if xHTTP_ENABLE
    if(running.http)
        httpdaemon_stop();
#endif
#if TELNET_ENABLE
    if(running.telnet)
        telnetd_stop();
#endif
#if WEBSOCKET_ENABLE
    if(running.websocket)
        websocketd_stop();
#endif
#if SSDP_ENABLE
    if(!running.ssdp)
        ssdp_stop();
#endif
//    if(running.dns)
//        dns_server_stop();
}

#if SNTP_ENABLE

FLASHMEM static bool publish_rtc_set (network_info_t *info, network_flags_t flags, void *data)
{
    flags.rtc_set = On;

    network_event(info->interface, (network_status_t){ .flags = flags, .changed.rtc_set = On });

    return false;
}

FLASHMEM bool networking_start_sntp (network_settings_t *network)
{
    uint8_t idx = 0;

    if(hal.rtc.set_datetime) {

        if(*network->ntp_server[0])
            sntp_setservername(idx++, network->ntp_server[0]);
        if(*network->ntp_server[1])
            sntp_setservername(idx++, network->ntp_server[1]);
        if(*network->ntp_server[2])
            sntp_setservername(idx++, network->ntp_server[2]);

        if(idx) {
            sntp_setoperatingmode(SNTP_OPMODE_POLL);
            sntp_init();
        }
    }

    return idx > 0;
}

FLASHMEM void networking_set_rtc (uint32_t sec, uint32_t us)
{
    time_t time = sec - ((u32_t)2208988800);
    if(hal.rtc.set_datetime(localtime(&time)))
        networking_enumerate_interfaces(publish_rtc_set, NULL);
    sntp_stop();
}

#endif // SNTP_ENABLE

#if MQTT_ENABLE

// Create MQTT client id from last three values of MAC address
FLASHMEM void networking_make_mqtt_clientid (const char *mac, char *client_id)
{
    if(*mac) {

        char c, *s1, *s2 = (char *)mac + 9;

        strcpy(client_id, "grblHAL.");
        s1 = strchr(client_id, '\0');

        while((c = *s2++)) {
            if(c != ':')
                *s1++ = c;
        }
        *s1 = '\0';
    } else
        strcpy(client_id, "grblHAL");
}

#endif

#if LWIP_ALTCP_TLS

cert_file_t *networking_get_certificate (const char *name)
{
    const char *path;
    vfs_stat_t st;
    cert_file_t *cert = NULL;

    if((path = vfs_locate_file(name)) && vfs_stat(path, &st) == 0 && (cert = malloc(st.st_size + sizeof(cert_file_t)))) {
        vfs_file_t *f;
        if(!((f = vfs_open(path, "rb")) && vfs_read(cert->data, cert->size = st.st_size, 1, f) == st.st_size)) {
            free(cert);
            cert = NULL;
        } else {
            cert->data[cert->size++] = '\0';
#if xLWIP_ALTCP_TLS_MBEDTLS
            mbedtls_x509_crt x509;
            mbedtls_x509_crt_init(&x509);
            if(mbedtls_x509_crt_parse(&x509, cert->data, cert->size)) {
                free(cert);
                cert = NULL;
            }
#endif
        }
    }

    return cert;
}

struct altcp_tls_config *networking_tls_config (void)
{
    static cert_file_t *sc, *sk;

    struct altcp_tls_config *cfg = NULL;

    sk = networking_get_certificate("server.key");
    sc = networking_get_certificate("server.cert");

    if(!(sk && sc && (cfg = altcp_tls_create_config_server_privkey_cert(sk->data, sk->size, NULL, 0, sc->data, sc->size)))) {
        if(sk)
            free(sk);
        if(sc)
            free(sc);
    }

    return cfg;
}

#endif // LWIP_ALTCP_TLS

#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

#endif // ETHERNET_ENABLE || WIFI_ENABLE
