#ifndef WIFI_MANAGER_H
#define WIFI_MANAGER_H

#include "esp_err.h"
#include "cJSON.h"
#include <stdbool.h>
#include <stdint.h>

/**
 * WiFi connection states.
 */
typedef enum {
    WIFI_STATE_DISCONNECTED,
    WIFI_STATE_CONNECTING,
    WIFI_STATE_CONNECTED,
    WIFI_STATE_FAILED,
} wifi_state_t;

/**
 * Initialize the WiFi manager (event loop, netif, WiFi driver).
 *
 * Must be called once before connect.
 */
esp_err_t wifi_manager_init(void);

/**
 * Set the DHCP/mDNS hostname advertised by the STA interface.
 *
 * Mirrors comms.py's use of MicroPython's network.hostname(), which is set
 * before connecting so the hostname is used for the whole session. Safe to
 * call before or after the interface has connected.
 */
esp_err_t wifi_manager_set_hostname(const char *hostname);

/**
 * Scan once, then try to connect to whichever saved network (if any) is
 * actually visible, preferring the strongest signal when more than one
 * match is in range. SSIDs match case-insensitively (connecting with the
 * exact broadcast case), so stored credentials with different
 * capitalisation still connect. `networks` is a cJSON array of
 * {"ssid":str, "password":str} objects (the system settings
 * "wifi.networks" shape). Blocks until connected or timeout (20s).
 *
 * On success, writes the connected SSID to `out_ssid` (if non-NULL) and
 * returns ESP_OK. Returns ESP_ERR_NOT_FOUND if no saved network is visible,
 * or ESP_FAIL/ESP_ERR_TIMEOUT if the connect itself failed.
 */
esp_err_t wifi_manager_connect_known(const cJSON *networks, char *out_ssid, size_t out_ssid_size);

/**
 * Disconnect from the current network.
 */
esp_err_t wifi_manager_disconnect(void);

/**
 * Get the current IP address as a string.
 *
 * Returns pointer to static buffer. Empty string if not connected.
 */
const char *wifi_manager_get_ip(void);

/**
 * Get the SSID actually connected to right now (empty string if not
 * connected). With multiple saved networks, this is the only reliable way
 * to know *which* one is active -- there's no single "the" configured
 * network anymore.
 */
const char *wifi_manager_get_connected_ssid(void);

/**
 * Check if WiFi is currently connected.
 */
bool wifi_manager_is_connected(void);

/**
 * Remembers a network: adds {ssid,password} to system_settings.wifi.networks
 * (creating the wifi object/networks array if needed), updating the saved
 * password in place if that SSID is already known rather than storing a
 * duplicate. Preserves blink_on_connect/print_on_connect and any other keys
 * already on the wifi object. Used whenever the user submits credentials
 * (system settings form, captive portal) so every network they've ever
 * given the device gets tried automatically from then on.
 */
void wifi_manager_save_network(const char *ssid, const char *password);

#endif /* WIFI_MANAGER_H */
