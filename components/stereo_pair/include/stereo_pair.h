#ifndef STEREO_PAIR_H
#define STEREO_PAIR_H

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Sockets of the stereo pair: the listener, one link per follower (a
 * follower has one link to its leader) and one short connection at a time
 * (a request to another device or the snapserver's client list). The web
 * server leaves these free. */
#if CONFIG_SNAPCLIENT_STEREO_PAIR
#define STEREO_PAIR_SOCKETS (2 + CONFIG_SNAPCLIENT_STEREO_PAIR_MAX_FOLLOWERS)
#else
#define STEREO_PAIR_SOCKETS 0
#endif

/* Longest DAC name sent to other devices, with the terminating zero; longer
 * names are cut. Part of the pair protocol: changing it breaks older devices. */
#define STEREO_PAIR_DAC_LEN 12

/* DAC name (a string literal) sent to other devices, so their stereo pair
 * page can show it and suggest devices with the same DAC. */
void stereo_pair_set_dac(const char *dac);

/* Starts the pair task. Does nothing without CONFIG_SNAPCLIENT_STEREO_PAIR. */
void stereo_pair_start(void);

/* This device's pairing as JSON (role, leader, followers and their state). */
esp_err_t stereo_pair_state_json(char *buf, size_t len);

/* Asks the snapserver for its clients and each ESP32 client whether it runs
 * the pair (blocks up to a few seconds) and writes them as JSON. The result
 * is also kept for stereo_pair_add_follower(). */
esp_err_t stereo_pair_discover_json(char *buf, size_t len);

/* Makes the device with this id (from the last discovery) follow this one.
 * On failure, msg says why. */
esp_err_t stereo_pair_add_follower(const char *id, char *msg, size_t msgLen);

/* Tells a follower of this device to stop following. */
esp_err_t stereo_pair_remove_follower(const char *id, char *msg,
                                      size_t msgLen);

/* This device stops following its leader. */
esp_err_t stereo_pair_leave(void);

#ifdef __cplusplus
}
#endif

#endif
