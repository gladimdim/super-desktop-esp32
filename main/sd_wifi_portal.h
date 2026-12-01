#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef void (*sd_wifi_portal_saved_cb_t)(const char *manual_host, uint16_t manual_port);

// Formats the device's setup AP SSID ("SUPER-DESKTOP-XXXX") into `out`.
void sd_wifi_portal_ssid(char out[32]);

// Starts SoftAP ("SUPER-DESKTOP-XXXX"), scans nearby 2.4 GHz SSIDs, and serves
// a captive-portal DNS + HTTP setup page on 192.168.4.1.
bool sd_wifi_portal_start(sd_wifi_portal_saved_cb_t on_saved);

// Stops the captive portal HTTP server and DNS responder (keeps Wi-Fi ready
// for STA connection by sd_client).
void sd_wifi_portal_stop(void);

bool sd_wifi_portal_active(void);
