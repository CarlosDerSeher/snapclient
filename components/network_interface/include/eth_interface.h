
#ifndef COMPONENTS_NETWORK_INTERFACE_INCLUDE_ETH_INTERFACE_H
#define COMPONENTS_NETWORK_INTERFACE_INCLUDE_ETH_INTERFACE_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_netif.h"

#ifdef __cplusplus
extern "C" {
#endif

bool eth_get_ip(esp_netif_ip_info_t *ip);
bool eth_is_takeover_pending(void);
bool eth_is_enabled(void);
void eth_start(void);
/* Called by network_playback_started/stopped(): starts or cancels the
 * deferred Ethernet operations (takeover, MAC unification, static IP). */
void eth_playback_state_changed(bool playing);
/* Times since boot the deferred-ops task couldn't be created (no RAM);
 * each failure retries 2 s later while playback stays stopped. */
uint32_t eth_deferred_task_create_failures(void);

#ifdef __cplusplus
}
#endif

#endif  // COMPONENTS_NETWORK_INTERFACE_INCLUDE_ETH_INTERFACE_H
