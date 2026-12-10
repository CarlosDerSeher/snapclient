/*
 * wifi_provisioning.h
 *
 *  Created on: Apr 28, 2024
 *      Author: karl
 */

#ifndef COMPONENTS_WIFI_PROVISIONING_H_
#define COMPONENTS_WIFI_PROVISIONING_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>

void improv_init(void);
void improv_deinit(void);

// a valid Improv command came in (called by the Improv parser)
void improv_note_activity(void);
// ms since the last Improv command, UINT32_MAX if none came in since boot
uint32_t improv_idle_ms(void);

#ifdef __cplusplus
}
#endif

#endif /* COMPONENTS_WIFI_PROVISIONING_H_ */
