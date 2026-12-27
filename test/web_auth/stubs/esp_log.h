#pragma once
/* The log goes to stderr, printf() to stdout: on the board the UDP logger gets
 * the log, but not printf(). */
#include <stdio.h>
#define HOST_LOG(l, tag, fmt, ...) \
  fprintf(stderr, l " %s: " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGE(tag, ...) HOST_LOG("E", tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) HOST_LOG("W", tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) HOST_LOG("I", tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) ((void)(tag))
#define ESP_LOG_BUFFER_HEX_LEVEL(tag, buf, len, level) ((void)(tag))
