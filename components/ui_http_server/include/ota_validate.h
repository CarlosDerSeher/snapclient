#ifndef OTA_VALIDATE_H
#define OTA_VALIDATE_H

// After an OTA update: confirms the new image once the network is up and,
// with web OTA, the web server runs; else rolls back to the previous image
// after a timeout. Call after network_if_init(). Does nothing for an image
// that is not pending (e.g. flashed over serial).
void ota_validate_start(void);

// The web server with the OTA upload handler runs (called by
// init_http_server()).
void ota_validate_server_ready(void);

#endif
