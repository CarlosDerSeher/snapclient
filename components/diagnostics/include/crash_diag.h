#pragma once

// Keeps the panic reason, task and backtrace across the reset (RTC memory)
// and logs them after the restart. Only with CONFIG_SNAPCLIENT_HEAP_DIAG.
void crash_diag_init(void);
void crash_diag_log(void);
