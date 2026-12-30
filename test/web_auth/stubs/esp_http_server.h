#pragma once
#include <stddef.h>
#include <sys/types.h>

#include "esp_err.h"
typedef void *httpd_handle_t;
enum { HTTP_DELETE = 0, HTTP_GET = 1, HTTP_POST = 3 };
typedef struct httpd_req {
  int method;
  char uri[513];
  size_t content_len;
  void *aux;
} httpd_req_t;
typedef struct {
  const char *uri;
  int method;
  esp_err_t (*handler)(httpd_req_t *r);
  void *user_ctx;
} httpd_uri_t;
typedef enum { HTTPD_500_INTERNAL_SERVER_ERROR = 500 } httpd_err_code_t;
#define HTTPD_SOCK_ERR_TIMEOUT -3
int httpd_req_recv(httpd_req_t *r, char *buf, size_t len);
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r, const char *field,
                                      char *val, size_t val_size);
esp_err_t httpd_resp_set_status(httpd_req_t *r, const char *status);
esp_err_t httpd_resp_set_type(httpd_req_t *r, const char *type);
esp_err_t httpd_resp_set_hdr(httpd_req_t *r, const char *field,
                             const char *value);
esp_err_t httpd_resp_sendstr(httpd_req_t *r, const char *str);
esp_err_t httpd_resp_send_err(httpd_req_t *r, httpd_err_code_t err,
                              const char *msg);
esp_err_t httpd_register_uri_handler(httpd_handle_t h, const httpd_uri_t *u);
const char *http_method_str(int method);
