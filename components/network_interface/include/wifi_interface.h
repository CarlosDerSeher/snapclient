#ifndef _WIFI_INTERFACE_H_
#define _WIFI_INTERFACE_H_

#include <stdbool.h>
#include <stdint.h>

#include "esp_netif.h"
#include "esp_wifi_types.h"
#include "sdkconfig.h"

// use wifi provisioning
#define ENABLE_WIFI_PROVISIONING CONFIG_ENABLE_WIFI_PROVISIONING

/* Hardcoded WiFi configuration that you can set via
   'make menuconfig'.
*/
#if !ENABLE_WIFI_PROVISIONING
#define WIFI_SSID CONFIG_WIFI_SSID
#define WIFI_PASSWORD CONFIG_WIFI_PASSWORD
#endif

#define WIFI_MAXIMUM_RETRY CONFIG_WIFI_MAXIMUM_RETRY

bool wifi_get_ip(esp_netif_ip_info_t *ip);
/* true while Improv provisioning listens on the console (false without it) */
bool wifi_improv_active(void);
bool wifi_get_ap_record(wifi_ap_record_t *ap);
// true: a disconnect doesn't start a reconnect (Improv tries new credentials
// and connects itself); false: back to normal
void wifi_hold_reconnect(bool hold);
/* Save the login in use to NVS. Only call once it is known to work: until
 * then esp_wifi_set_config() changes RAM only. */
esp_err_t wifi_save_login(void);
/* join only the AP with this BSSID on this channel (0: scan all; RAM only,
 * not saved; reconnects at once), NULL: any AP of the SSID again from the
 * next connect on */
esp_err_t wifi_pin_bssid(const uint8_t *bssid, uint8_t channel);
/* true while playing (power save pinned off for playback) */
bool wifi_playback_active(void);
/* true while associated over Wi-Fi with a power save mode for idle (not
 * suppressed for an Ethernet takeover, CONFIG_WIFI_PS_NONE_MODE not set) */
bool wifi_idle_power_save(void);
/* counts the idle phases with power save: playback ended (power save back on)
 * while wifi_idle_power_save(). Unchanged across a short player stop during
 * playback, e.g. a stream change. */
uint32_t wifi_idle_power_save_count(void);
void wifi_start(void);
#ifdef CONFIG_SNAPCLIENT_APP_UI
/* Power saving on or off: Wi-Fi modem sleep while idle, and light sleep. Off
 * until the first call. Call after wifi_start(). */
void wifi_allow_power_save(bool enable);
#endif

#ifdef CONFIG_SNAPCLIENT_WIFI_TX_POWER_CONTROL
// TX power in ESP-IDF units (0.25 dBm): 8.5 to 20 dBm
#define WIFI_TX_POWER_MIN 34
#define WIFI_TX_POWER_MAX 80
// Clamps raw to the range above and applies it (Wi-Fi must be started).
// Returns the clamped value.
int32_t wifi_set_tx_power(int32_t raw);
#endif

#endif /* _WIFI_INTERFACE_H_ */
