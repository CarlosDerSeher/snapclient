/*
 * cmdkeys handler
 * A. Fohl andreas@fohl.net
 * configure cmdkeys for custom boards
 */
#ifndef _CMDKEYS_H_
#define _CMDKEYS_H_

#include "board.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize CMDKey Pins and Callbacks
 */
esp_err_t cmdkeys_init();

/**
 * Deinitialize CMDKey Pins and Callbacks
 */
esp_err_t cmdkeys_deinit();

/**
 * Handle vol up single click
 */
static void button_vol_up_single_click_event_cb(void *arg, void *data);

/**
 * Handle vol down single click
 */
static void button_vol_down_single_click_event_cb(void *arg, void *data);

/**
 * Handle vol mute single click
 */
static void button_vol_mute_single_click_event_cb(void *arg, void *data);

static int rpc_connect(void);

static int rpc_send_recv(int fd, const char *request, char *buf, size_t buf_len);

struct VolParams get_client_volume(int fd, char mac[18]);

static int set_client_volume(int fd, int volume, bool muted, char mac[18]);

static void adjust_volume(int delta);

static void toggle_mute();


#ifdef __cplusplus
}
#endif

#endif

