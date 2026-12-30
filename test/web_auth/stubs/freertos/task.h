#pragma once
#include <stdint.h>
#define pdPASS 1
int xTaskCreate(void (*fn)(void *), const char *name, uint32_t stack, void *arg,
                int prio, void *handle);
void vTaskDelete(void *task);
