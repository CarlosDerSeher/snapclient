/*
 * state Button handler
 * A. Fohl andreas@fohl.net
 * configure Buttons for custom boards
 */
#include "cmdkeys.h"

#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "iot_button.h"
#include "button_gpio.h"
#include "esp_log.h"



#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "lwip/api.h"
#include "lwip/netif.h"


#ifndef CONFIG_VOL_UP_PIN
#define CONFIG_VOL_UP_PIN -1
#endif

#ifndef CONFIG_VOL_DOWN_PIN
#define CONFIG_VOL_DOWN_PIN -1
#endif

#ifndef CONFIG_VOL_MUTE_PIN
#define CONFIG_VOL_MUTE_PIN -1
#endif

#ifndef CONFIG_BUTTON_ACTIVE_LEVEL
#define CONFIG_BUTTON_ACTIVE_LEVEL 0
#endif

#ifndef CONFIG_RPC_PORT
#define CONFIG_RPC_PORT 1705
#endif

static const char *TAG = "CMDKeys";

ip_addr_t remote_ip;
extern struct netconn* lwipNetconn;
static char s_host[64]            = {0};
struct VolParams {
    int volume;
    bool muted;
};

esp_err_t cmdkeys_init() 
{
esp_err_t ret = ESP_OK;
    // Create button configurations
    const button_config_t btn_cfg = {
        .long_press_time = 5000,      // Long press time in milliseconds
        .short_press_time = 200,      // Short press time in milliseconds
    };
#if CONFIG_VOL_UP_PIN != -1
    // Create button configurations
    const button_gpio_config_t btn_vol_up_gpio_cfg = {
        .gpio_num = CONFIG_VOL_UP_PIN,
        .active_level = CONFIG_BUTTON_ACTIVE_LEVEL,
        .disable_pull = false,
    };

    // Button handle
    button_handle_t btn_vol_up;
    // Create a new button device
	ret = iot_button_new_gpio_device(&btn_cfg, &btn_vol_up_gpio_cfg, &btn_vol_up);
    ESP_ERROR_CHECK(ret);

    // Register callback for button press //BUTTON_SINGLE_CLICK
    ret = iot_button_register_cb(btn_vol_up, BUTTON_PRESS_DOWN, NULL, button_vol_up_single_click_event_cb, NULL);
    ESP_ERROR_CHECK(ret);
#else
  ESP_LOGI(TAG, "VOL UP Pin not specified");
#endif
#if CONFIG_VOL_DOWN_PIN != -1
    const button_gpio_config_t btn_vol_down_gpio_cfg = {
        .gpio_num = CONFIG_VOL_DOWN_PIN,
        .active_level = CONFIG_BUTTON_ACTIVE_LEVEL,
        .disable_pull = false,
    };

    // Button handle
    button_handle_t btn_vol_down;
    // Create a new button device
	ret = iot_button_new_gpio_device(&btn_cfg, &btn_vol_down_gpio_cfg, &btn_vol_down);
    ESP_ERROR_CHECK(ret);

    // Register callback for button press
    ret = iot_button_register_cb(btn_vol_down, BUTTON_PRESS_DOWN, NULL, button_vol_down_single_click_event_cb, NULL);
    ESP_ERROR_CHECK(ret);
#else
  ESP_LOGI(TAG, "VOL DOWN Pin not specified");
#endif
#if CONFIG_VOL_MUTE_PIN != -1
    const button_gpio_config_t btn_vol_mute_gpio_cfg = {
        .gpio_num = CONFIG_VOL_MUTE_PIN,
        .active_level = CONFIG_BUTTON_ACTIVE_LEVEL,
        .disable_pull = false,
    };

    // Button handle
    button_handle_t btn_vol_mute;
    // Create a new button device
	ret = iot_button_new_gpio_device(&btn_cfg, &btn_vol_mute_gpio_cfg, &btn_vol_mute);
    ESP_ERROR_CHECK(ret);

    // Register callback for button press
    ret = iot_button_register_cb(btn_vol_mute, BUTTON_PRESS_DOWN, NULL, button_vol_mute_single_click_event_cb, NULL);
    ESP_ERROR_CHECK(ret);
#else
  ESP_LOGI(TAG, "VOL MUTE Pin not specified");
#endif

return ret;
}

//*************************Callbacks***********************************************************************************
static void button_vol_up_single_click_event_cb(void *arg, void *data)
{
    (void)arg;
    (void)data;
    ESP_LOGI(TAG, "Button vol up press!");
	adjust_volume(3);
}

static void button_vol_down_single_click_event_cb(void *arg, void *data)
{
    (void)arg;
    (void)data;
    ESP_LOGI(TAG, "Button vol down press!");
	adjust_volume(-3);
}

static void button_vol_mute_single_click_event_cb(void *arg, void *data)
{
    (void)arg;
    (void)data;
    ESP_LOGI(TAG, "Button vol mute press!");
	toggle_mute();
}

//***************************Network Part*******************************************************************************
static int rpc_connect(void)
{
    struct addrinfo hints = {
        .ai_family   = AF_INET,
        .ai_socktype = SOCK_STREAM,
    };
    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%d", CONFIG_RPC_PORT);
	ip_addr_t naddr;
	u16_t nport;
	esp_err_t status = netconn_getaddr(lwipNetconn, &naddr, &nport, 0);
	ESP_LOGI(TAG, "Serveraddress is: %s", ipaddr_ntoa(&naddr));
	int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        ESP_LOGE(TAG, "socket() failed");
        return -1;
    }
	if (strlen(ipaddr_ntoa(&naddr)) < 2){
	    ESP_LOGE(TAG, "get Server Address failed");
        return -1;
    }
	
    struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	struct sockaddr_in serv_addr;
	serv_addr.sin_family = AF_INET;
	serv_addr.sin_port = htons(CONFIG_RPC_PORT); // Ziel-Port
	inet_pton(AF_INET, ipaddr_ntoa(&naddr), &serv_addr.sin_addr);

    if (connect(fd, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) < 0) {
        ESP_LOGE(TAG, "connect() to %s:%d failed", s_host, CONFIG_RPC_PORT);
        close(fd);
        return -1;
    }
    return fd;
}

static int rpc_send_recv(int fd, const char *request, char *buf, size_t buf_len)
{
    size_t req_len = strlen(request);
    if ((send(fd, request, req_len, 0) < 0 ) || send(fd, "\n", 1, 0) < 0) {
        ESP_LOGE(TAG, "send() failed");
        return -1;
    }

    size_t pos = 0;
    while (pos < buf_len - 1) {
        int n = recv(fd, buf + pos, buf_len - pos - 1, 0);
        if (n <= 0) {
            ESP_LOGE(TAG, "recv() failed (n=%d)", n);
            return -1;
        }
        /* scan for newline in newly received data */
        for (int i = (int)pos; i < (int)(pos + n); i++) {
            if (buf[i] == '\n') {
                buf[i] = '\0';
                return 0;
            }
        }
        pos += n;
    }
    buf[pos] = '\0';
    return 0;   /* buffer full but no newline — treat as complete */
}

struct VolParams get_client_volume(int fd, char mac [18])
{
	struct netif *net_interface = netif_default;
	struct VolParams VP;
	char str_buffer[18];
	if ((net_interface != NULL)&&(net_interface->hwaddr_len == 6)) {
		sprintf(str_buffer, "%02X:%02X:%02X:%02X:%02X:%02X",
			net_interface->hwaddr[0], net_interface->hwaddr[1], net_interface->hwaddr[2],
			net_interface->hwaddr[3], net_interface->hwaddr[4], net_interface->hwaddr[5]);
			ESP_LOGD(TAG, "Current local MAC ADDR:%s", str_buffer);
	}else{
		VP.volume = -1;
		VP.muted = 0;
	}
    static char buf[8192];
	const char req[90] = "{\"id\":1,\"jsonrpc\":\"2.0\",\"method\":\"Client.GetStatus\",\"params\":{\"id\":\"";
	strcat(req,str_buffer);
	const char *reqclose = "\"}}";
	strcat(req,reqclose);
	ESP_LOGD(TAG, "Request is :%s", req);
	
    if (rpc_send_recv(fd, req, buf, sizeof(buf)) != 0){
		VP.volume = -1;
		VP.muted = 0;
	}
	/* Walk: "client" → "config" → "instance" → "volume" */
	ESP_LOGD(TAG, "Server response %s", buf);
    char *p = strstr(buf, "\"client\"");
    if (p) p = strstr(p, "\"config\"");
	if (p) p = strstr(p, "\"instance\"");
    if (p) p = strstr(p, "\"volume\":");
	if (p) p = strstr(p, "\"muted\":");
	if (!p) {
        ESP_LOGW(TAG, "Could not find client muted state in Server.GetStatus response");
		VP.volume = -1;
		VP.muted = 0;
    }	
	char muted[14];
    strncpy(muted, p + 0, 13);
	char *mutedtrue = strstr(muted, "true");
	char *mutedfalse = strstr(muted, "false");
	
    if (p) p = strstr(p, "\"percent\":");
	if (!p) {
        ESP_LOGW(TAG, "Could not find client volume in Server.GetStatus response");
		VP.volume = -1;
		VP.muted = 0;
    }
    int vol = atoi(p + 10);
	VP.volume = vol;
    ESP_LOGD(TAG, "Stream volume: %d", vol);
	ESP_LOGD(TAG, "mutedstring: %s", muted);
	if (mutedtrue != NULL){
	ESP_LOGD(TAG, "Muted: %s", mutedtrue);
	VP.muted = 1;
	}
	else if (mutedfalse != NULL){
	ESP_LOGD(TAG, "Muted: %s", mutedfalse);
	VP.muted = 0;
	}
	else{
	VP.volume = -1;
	VP.muted = 0;
	}
    return VP;
}

static int set_client_volume(int fd, int volume, bool muted, char mac[18])
{
    if (volume < 0)   volume = 0;
    if (volume > 100) volume = 100;

    char req[192];
	char *mutedval;
	if (muted){
		mutedval = "true";
	} else {
		mutedval = "false";
	}
    snprintf(req, sizeof(req),
             "{\"id\":2,\"jsonrpc\":\"2.0\",\"method\":\"Client.SetVolume\","
             "\"params\":{\"id\":\"%s\",\"volume\":{\"muted\":%s,\"percent\":%d}}}",
             mac, mutedval, volume);
    ESP_LOGD(TAG, "Request: %s", req);

    char resp[256];
    if (rpc_send_recv(fd, req, resp, sizeof(resp)) != 0)
        return -1;

    if (strstr(resp, "\"error\"")) {
        ESP_LOGW(TAG, "SetProperty error: %s", resp);
        return -1;
    }

    ESP_LOGI(TAG, "Volume set to %d", volume);
    return 0;
}

static void adjust_volume(int delta)
{
    int fd = rpc_connect();
    if (fd < 0) return;


	struct netif *net_interface = netif_default;
	char str_buffer[18];
	if ((net_interface != NULL)&&(net_interface->hwaddr_len == 6)) {
		sprintf(str_buffer, "%02X:%02X:%02X:%02X:%02X:%02X",
			net_interface->hwaddr[0], net_interface->hwaddr[1], net_interface->hwaddr[2],
			net_interface->hwaddr[3], net_interface->hwaddr[4], net_interface->hwaddr[5]);
			ESP_LOGD(TAG, "Current local MAC ADDR:%s", str_buffer);
	}

    
	struct VolParams VolReponse = get_client_volume(fd, str_buffer);
    if (VolReponse.volume < 0) {
        close(fd);
        return;
    }
	int current = VolReponse.volume;
    int new_vol = current + delta;
    if (new_vol < 0)   new_vol = 0;
    if (new_vol > 100) new_vol = 100;

    if (set_client_volume(fd, new_vol, VolReponse.muted, str_buffer) == 0) {
        ESP_LOGI(TAG, "Volume %d → %d", current, new_vol);
    }
    close(fd);
}

static void toggle_mute()
{
    int fd = rpc_connect();
    if (fd < 0) return;


	struct netif *net_interface = netif_default;
	char str_buffer[18];
	if ((net_interface != NULL)&&(net_interface->hwaddr_len == 6)) {
		sprintf(str_buffer, "%02X:%02X:%02X:%02X:%02X:%02X",
			net_interface->hwaddr[0], net_interface->hwaddr[1], net_interface->hwaddr[2],
			net_interface->hwaddr[3], net_interface->hwaddr[4], net_interface->hwaddr[5]);
			ESP_LOGD(TAG, "Current local MAC ADDR:%s", str_buffer);
	}
    
	struct VolParams VolReponse = get_client_volume(fd, str_buffer);
    if (VolReponse.volume < 0) {
        close(fd);
        return;
    }

    if (set_client_volume(fd, VolReponse.volume, !VolReponse.muted, str_buffer) == 0) {
        ESP_LOGI(TAG, "Mute: %d Volume: %d ",!VolReponse.muted,VolReponse.volume );
    }
    close(fd);
}
