#pragma once
#include <stdint.h>
int64_t esp_timer_get_time(void);
typedef struct esp_timer *esp_timer_handle_t;
typedef struct {
  void (*callback)(void *arg);
  void *arg;
  const char *name;
} esp_timer_create_args_t;
int esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *t);
int esp_timer_start_once(esp_timer_handle_t t, uint64_t us);
int esp_timer_delete(esp_timer_handle_t t);
