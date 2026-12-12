/*
 * improv_serial.h: Improv Wi-Fi over the console serial line
 * (https://www.improv-wifi.com/serial/)
 *
 * The protocol itself (frame checks, command decoding, RPC payloads) comes
 * from the Improv SDK (improv-sdk-cpp, C++). improv_serial.cpp holds the
 * receive buffer, writes the serial frames and runs the commands; the
 * platform (UART, Wi-Fi) is in wifi_provisioning.c.
 */

#ifndef COMPONENTS_IMPROV_WIFI_PRIV_INCLUDE_IMPROV_SERIAL_H_
#define COMPONENTS_IMPROV_WIFI_PRIV_INCLUDE_IMPROV_SERIAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// one network of a Wi-Fi scan
typedef struct {
  char ssid[33];  // zero-terminated
  int8_t rssi;    // dBm
  bool secured;   // false: open network
} improv_scan_entry_t;

// Allocates the buffers (~400 B, freed by improv_serial_stop()). The strings
// are not copied: they must stay valid until then. deviceUrl may contain
// {LOCAL_IPV4}, replaced by the current IP. false: no memory.
bool improv_serial_start(const char *firmwareName, const char *firmwareVersion,
                         const char *deviceName, const char *deviceUrl);
// bytes received on the serial line, in any chunks
void improv_serial_handle(const uint8_t *data, size_t length);
void improv_serial_stop(void);

// provided by wifi_provisioning.c
void improv_serial_write(const uint8_t *data, size_t length);
bool improv_wifi_connect(const char *ssid, const char *password);
// fills up to max entries, returns how many
int improv_wifi_scan(improv_scan_entry_t *entries, int max);
bool improv_wifi_is_connected(void);
void improv_wifi_get_local_ip(uint8_t *address);

#ifdef __cplusplus
}
#endif

#endif /* COMPONENTS_IMPROV_WIFI_PRIV_INCLUDE_IMPROV_SERIAL_H_ */
