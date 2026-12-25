#ifndef CAPTIVE_PORTAL_H
#define CAPTIVE_PORTAL_H

#include <stdbool.h>
#include "esp_err.h"

/** The device's address on its own access point. */
#define CAPTIVE_PORTAL_AP_URL "http://192.168.4.1/"

/**
 * Start the captive portal.
 *
 * Creates a WiFi AP ("lightmotron-setup"), starts a DNS server that redirects
 * all queries to the AP IP, and serves a setup page for WiFi credential entry.
 * On successful credential submission, saves to storage and reboots.
 */
esp_err_t captive_portal_start(void);

/**
 * Stop the captive portal and clean up resources.
 */
esp_err_t captive_portal_stop(void);

/**
 * Called (from the portal's HTTP task) when the user picks "Use without
 * WiFi" on the setup page. By then the portal has released port 80; the
 * handler should start the normal web UI on it. The access point and DNS
 * keep running.
 */
typedef void (*captive_portal_offline_cb_t)(void);
void captive_portal_set_offline_handler(captive_portal_offline_cb_t cb);

/** True while the access point is up and the normal web UI is serving it. */
bool captive_portal_is_offline(void);

/**
 * Show the WiFi setup page again. Port 80 must already be free (stop the
 * main web server first). If the portal isn't running (the device is on a
 * WiFi network), this leaves that network and starts the access point; if
 * it's in "without WiFi" mode, the setup page takes port 80 back.
 */
esp_err_t captive_portal_enter_setup(void);

#endif /* CAPTIVE_PORTAL_H */
