#ifndef OTA_VALIDATE_H
#define OTA_VALIDATE_H

#include <stdbool.h>

// After an OTA update: confirms the new image once the network is up, the DAC
// answered and, with web OTA, the web server runs; else rolls back to the
// previous image, for the network and the server after a timeout. Call after
// network_if_init(). Does nothing for an image that is not pending (e.g.
// flashed over serial).
void ota_validate_start(void);

// The web server with the OTA upload handler runs (called by
// init_http_server()).
void ota_validate_server_ready(void);

// The result of the DAC's init. Restarts into the previous image if a pending
// image can't reach the DAC and the previous one could. Until it is called, a
// pending image isn't confirmed.
void ota_validate_dac(bool ok);

// Before switching to an uploaded image: tells it whether the DAC works here
// and forgets the reason of an earlier rollback.
void ota_validate_prepare(void);

// Why the last update was rolled back: "dac", "network", "start", "crash",
// "watchdog", "brownout", "power" or "restart"; "" if it wasn't. After a crash
// ("crash" and the rest) only right until the next restart.
const char *ota_validate_rollback_reason(void);

#endif
