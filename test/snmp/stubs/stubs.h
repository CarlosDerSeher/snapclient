#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define CONFIG_SNAPCLIENT_SNMP 1
#define ESP_LOGI(...) ((void)0)
#define BOARD_NAME_SIZE 32
#define ESP_OK 0
#define ESP_FAIL -1
#define HTTP_POST 3
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_SPIRAM 4
#define NVS_READONLY 0
#define NVS_READWRITE 1
#define ERR_OK 0
#define ERR_MEM -1
#define PBUF_TRANSPORT 0
#define PBUF_RAM 0
#define IPADDR_TYPE_ANY 0
#define IP_ANY_TYPE NULL
typedef int esp_err_t, err_t, nvs_handle_t, ip_addr_t;
typedef uint16_t u16_t;
typedef void *httpd_handle_t;
typedef struct { int x; } httpd_req_t;
typedef struct { const char *uri; int method; esp_err_t (*handler)(httpd_req_t *); } httpd_uri_t;
typedef struct { const char *version; } esp_app_desc_t;
struct tcpip_api_call_data { int x; };
struct udp_pcb { int x; };
struct pbuf { void *payload; u16_t len, tot_len; };
struct netconn;
static inline const esp_app_desc_t *esp_app_get_description(void) { static esp_app_desc_t d = {"v1"}; return &d; }
static inline int64_t esp_timer_get_time(void) { return 123456789; }
static inline size_t heap_caps_get_free_size(int c) { return c == 4 ? 6500000 : 141000; }
static inline size_t heap_caps_get_minimum_free_size(int c) { return 128; }
static inline int esp_reset_reason(void) { return 3; }
static inline bool wifi_playback_active(void) { return true; }
esp_err_t settings_get_hostname(char *, size_t);
void board_name_get(char *);
esp_err_t nvs_open(const char *, int, nvs_handle_t *), nvs_commit(nvs_handle_t);
esp_err_t nvs_get_str(nvs_handle_t, const char *, char *, size_t *), nvs_set_str(nvs_handle_t, const char *, const char *);
void nvs_close(nvs_handle_t);
bool ui_read_body(httpd_req_t *, char *, size_t);
esp_err_t require_http_auth(httpd_req_t *), httpd_resp_sendstr(httpd_req_t *, const char *), httpd_resp_set_status(httpd_req_t *, const char *);
esp_err_t httpd_register_uri_handler(httpd_handle_t, const httpd_uri_t *);
err_t tcpip_api_call(err_t (*)(struct tcpip_api_call_data *), struct tcpip_api_call_data *);
struct udp_pcb *udp_new_ip_type(int);
err_t udp_bind(struct udp_pcb *, void *, int), udp_sendto(struct udp_pcb *, struct pbuf *, const ip_addr_t *, u16_t);
void udp_remove(struct udp_pcb *), udp_recv(struct udp_pcb *, void (*)(void *, struct udp_pcb *, struct pbuf *, const ip_addr_t *, u16_t), void *);
struct pbuf *pbuf_alloc(int, u16_t, int);
void pbuf_realloc(struct pbuf *, u16_t), pbuf_free(struct pbuf *);
uint32_t ui_live_dropouts(void);
int ui_live_rssi(void);
void player_get_buffer_fill(uint32_t *, uint32_t *, uint32_t *, uint32_t *);
