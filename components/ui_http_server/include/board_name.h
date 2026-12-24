#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define BOARD_NAME_SIZE 32

/* copies CONFIG_SNAPCLIENT_BOARD_NAME without characters that need escaping in
 * JSON (it is free text from menuconfig); empty if none is set */
void board_name_get(char name[BOARD_NAME_SIZE]);

#ifdef __cplusplus
}
#endif
