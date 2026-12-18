#pragma once

#include <stdbool.h>

// Reports which voltage the SPI flash gets (VDD_SDIO) and checks it against
// the flash chip's JEDEC ID. On ESP32 a board that pulls GPIO12 (MTDI) high
// at reset switches VDD_SDIO to 1.8 V unless the XPD_SDIO eFuses force 3.3 V;
// a 3.3 V flash then runs out of spec and instruction fetches get corrupted.

// Reads strap, eFuses, regulator state and flash ID once and logs the result
// (warning on a mismatch). Call early in app_main.
void flash_vdd_check(void);

// Logs the result of flash_vdd_check() again, e.g. once the network logger
// is up. Does nothing if flash_vdd_check() was not called.
void flash_vdd_log(void);

// With CONFIG_SNAPCLIENT_FLASH_VDD_FUSE: if the eFuse is burned for 3.3 V
// but the bootloader's old 1.8 V override is still active (it survives
// software restarts), do an RTC reset once the running image is confirmed.
// Call from a task, e.g. periodically.
void flash_vdd_poll(void);

// true if the flash is a known 3.3 V part, VDD_SDIO is 1.8 V and the eFuses
// don't force the voltage yet, i.e. burning XPD_SDIO_FORCE/REG/TIEH (3.3 V)
// would fix it. Never true for an unknown flash.
bool flash_vdd_needs_3v3_fuse(void);
