#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

/* Sends the board, DAC, processor, firmware and feature facts as JSON
 * (GET /capabilities?tab=device); see device_info.c */
esp_err_t device_info_send(httpd_req_t *req);
