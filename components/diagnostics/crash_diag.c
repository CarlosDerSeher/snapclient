#include "crash_diag.h"

#include "sdkconfig.h"

#if CONFIG_SNAPCLIENT_HEAP_DIAG && CONFIG_IDF_TARGET_ARCH_XTENSA

#include <stdint.h>
#include <stdio.h>

#include "esp_attr.h"
#include "esp_debug_helpers.h"
#include "esp_log.h"
#include "esp_private/panic_internal.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "xtensa_context.h"

/* Boards that can only be reached over the network lose the panic output on
   the UART. The panic handler is wrapped (-Wl,--wrap=esp_panic_handler) to
   keep the reason, task and backtrace in RTC memory, which survives the
   reset; HEAPDIAG then logs it after the restart (over the UDP logger too).
   Decode the addresses with addr2line and the ELF of that build. */

static const char *TAG = "CRASH";

#define CRASH_MAGIC 0x43525348u
#define CRASH_DEPTH 16
#define CRASH_TEXT 64

typedef struct {
  uint32_t magic;
  uint32_t core;
  uint32_t exception;
  uint32_t addr;
  uint32_t excvaddr;  // address the faulting load/store used
  uint32_t a0;        // return address of the faulting function
  uint32_t depth;
  uint32_t pc[CRASH_DEPTH];
  char task[16];
  char text[CRASH_TEXT];
} crash_info_t;

static RTC_NOINIT_ATTR crash_info_t s_crash;
static bool s_valid;

static void copy_str(char *dst, const char *src, int len) {
  int i = 0;
  if (src) {
    for (; i < len - 1 && src[i]; i++) {
      dst[i] = src[i];
    }
  }
  dst[i] = '\0';
}

// same as esp_cpu_process_stack_pc(): strip the window bits, point at the call
static uint32_t stack_pc(uint32_t pc) {
  if (pc & 0x80000000u) {
    pc = (pc & 0x3fffffffu) | 0x40000000u;
  }
  return pc - 3;
}

void __real_esp_panic_handler(panic_info_t *info);

void __wrap_esp_panic_handler(panic_info_t *info) {
  s_crash.magic = 0;
  s_crash.core = info->core;
  s_crash.exception = info->exception;
  s_crash.addr = (uint32_t)info->addr;
  copy_str(s_crash.text,
           g_panic_abort ? g_panic_abort_details
                         : (info->reason ? info->reason : info->description),
           CRASH_TEXT);

  TaskHandle_t t = xTaskGetCurrentTaskHandleForCore(info->core);
  copy_str(s_crash.task, t ? pcTaskGetName(t) : "?", sizeof(s_crash.task));

  uint32_t n = 0;
  const XtExcFrame *xf = (const XtExcFrame *)info->frame;
  s_crash.excvaddr = xf ? xf->excvaddr : 0;
  s_crash.a0 = xf ? stack_pc(xf->a0) : 0;
  if (xf) {
    esp_backtrace_frame_t f = {.pc = xf->pc, .sp = xf->a1, .next_pc = xf->a0,
                               .exc_frame = xf};
    s_crash.pc[n++] = f.pc;
    while (n < CRASH_DEPTH && f.next_pc != 0 &&
           esp_backtrace_get_next_frame(&f)) {
      s_crash.pc[n++] = stack_pc(f.pc);
    }
  }
  s_crash.depth = n;
  s_crash.magic = CRASH_MAGIC;

  __real_esp_panic_handler(info);
}

void crash_diag_init(void) {
  s_valid = s_crash.magic == CRASH_MAGIC &&
            esp_reset_reason() == ESP_RST_PANIC &&
            s_crash.depth <= CRASH_DEPTH;
  s_crash.magic = 0;  // report it for this boot only
}

void crash_diag_log(void) {
  if (!s_valid) {
    return;
  }
  ESP_LOGW(TAG,
           "last panic: core %lu task %s exception %lu addr 0x%08lx "
           "excvaddr 0x%08lx a0 0x%08lx: %s",
           (unsigned long)s_crash.core, s_crash.task,
           (unsigned long)s_crash.exception, (unsigned long)s_crash.addr,
           (unsigned long)s_crash.excvaddr, (unsigned long)s_crash.a0,
           s_crash.text);
  char bt[CRASH_DEPTH * 11 + 1];
  int pos = 0;
  for (uint32_t i = 0; i < s_crash.depth; i++) {
    pos += snprintf(bt + pos, sizeof(bt) - pos, " 0x%08lx",
                    (unsigned long)s_crash.pc[i]);
  }
  bt[pos] = '\0';
  ESP_LOGW(TAG, "backtrace:%s", bt);
}

#else

void crash_diag_init(void) {}
void crash_diag_log(void) {}

#endif
