/*
 * The board name, right behind esp_app_desc_t in the image, i.e. at byte 288
 * of the .bin file: the OTA page reads it from the selected file
 * (html/ota-update.html).
 */
#include "board_name.h"

#include <stddef.h>
#include <stdint.h>

#include "sdkconfig.h"

typedef struct {
  uint32_t magic;
  char name[BOARD_NAME_SIZE];
} board_name_desc_t;

_Static_assert(sizeof(CONFIG_SNAPCLIENT_BOARD_NAME) <= BOARD_NAME_SIZE,
               "CONFIG_SNAPCLIENT_BOARD_NAME is longer than 31 characters");

const __attribute__((section(".rodata_custom_desc")))
board_name_desc_t board_name_desc = {
    .magic = 0x4E424353,  // "SCBN" in the file
    .name = CONFIG_SNAPCLIENT_BOARD_NAME,
};

void board_name_get(char name[BOARD_NAME_SIZE]) {
  size_t n = 0;
  for (const char *c = board_name_desc.name; *c; c++) {
    if ((uint8_t)*c >= ' ' && *c != '"' && *c != '\\') {
      name[n++] = *c;
    }
  }
  name[n] = 0;
}
