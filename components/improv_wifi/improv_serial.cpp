/*
 * improv_serial.cpp: Improv Wi-Fi over a serial line on top of the Improv SDK
 * (improv-sdk-cpp), see improv_serial.h.
 */
#include "improv_serial.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <span>

#include "improv.h"  // improv-sdk-cpp: frame parsing and RPC payloads
#include "sdkconfig.h"
#include "web_auth.h"
#include "wifi_provisioning.h"

namespace {

#if CONFIG_IDF_TARGET_ESP32S3
const char *const CHIP_FAMILY = "ESP32-S3";
#elif CONFIG_IDF_TARGET_ESP32S2
const char *const CHIP_FAMILY = "ESP32-S2";
#elif CONFIG_IDF_TARGET_ESP32C3
const char *const CHIP_FAMILY = "ESP32-C3";
#else
const char *const CHIP_FAMILY = "ESP32";
#endif

const size_t HEADER_LEN = 9;  // "IMPROV", version, type, length
const size_t MAX_SCAN_ENTRIES = 16;

// on the heap only while Improv runs
struct ImprovSerial {
  uint8_t rxBuffer[128];
  size_t rxPosition;
  uint8_t txBuffer[HEADER_LEN + improv::RPC_RESPONSE_MAX_SIZE];
  const char *firmwareName;
  const char *firmwareVersion;
  const char *deviceName;
  const char *deviceUrl;
};

ImprovSerial *s = nullptr;

using Rpc = improv::RpcResponseBuilder;

Rpc rpc_builder(improv::Command cmd) {
  return Rpc(std::span<uint8_t, improv::RPC_RESPONSE_MAX_SIZE>(
                 s->txBuffer + HEADER_LEN, improv::RPC_RESPONSE_MAX_SIZE),
             cmd);
}

void send_frame(improv::ImprovSerialType type, size_t payloadLen) {
  static const uint8_t magic[6] = {'I', 'M', 'P', 'R', 'O', 'V'};
  uint8_t *tx = s->txBuffer;
  memcpy(tx, magic, sizeof(magic));
  tx[6] = improv::IMPROV_SERIAL_VERSION;
  tx[7] = type;
  tx[8] = (uint8_t)payloadLen;

  uint8_t checksum = 0;
  size_t len = HEADER_LEN + payloadLen;
  for (size_t i = 0; i < len; i++) {
    checksum += tx[i];
  }
  tx[len] = checksum;

  // one write: log lines between pieces would break the frame
  improv_serial_write(tx, len + 1);
}

void set_state(improv::State state) {
  s->txBuffer[HEADER_LEN] = state;
  send_frame(improv::TYPE_CURRENT_STATE, 1);
}

void set_error(improv::Error error) {
  s->txBuffer[HEADER_LEN] = error;
  send_frame(improv::TYPE_ERROR_STATE, 1);
}

void send_rpc(Rpc &rpc) {
  // finish(false) ends with a 0 byte in place of a checksum: the serial frame
  // has its own, so it isn't sent
  std::span<const uint8_t> out = rpc.finish(false);
  send_frame(improv::TYPE_RPC_RESPONSE, out.size() - 1);
}

void send_device_url(improv::Command cmd) {
  uint8_t address[4] = {0, 0, 0, 0};
  improv_wifi_get_local_ip(address);
  char ip[16];
  snprintf(ip, sizeof(ip), "%u.%u.%u.%u", address[0], address[1], address[2],
           address[3]);

  // the template keeps {LOCAL_IPV4} for the next call (new IP)
  static const char key[] = "{LOCAL_IPV4}";
  char url[96];
  const char *tmpl = s->deviceUrl;
  if (tmpl == nullptr || tmpl[0] == 0) {
    snprintf(url, sizeof(url), "http://%s", ip);
  } else {
    size_t n = 0;
    const char *p = tmpl;
    for (const char *k; (k = strstr(p, key)) != nullptr;
         p = k + sizeof(key) - 1) {
      n += snprintf(url + n, sizeof(url) - n, "%.*s%s", (int)(k - p), p, ip);
      if (n >= sizeof(url)) {
        break;
      }
    }
    if (n < sizeof(url)) {
      snprintf(url + n, sizeof(url) - n, "%s", p);
    }
  }

  // The page then has the setup code for the first password filled in. It is on
  // this serial line anyway, and a browser doesn't send the part after '#'.
  size_t len = strlen(url);
  const char *code = web_auth_setup_code();
  if (code != nullptr && len + sizeof("/#setup=") + strlen(code) <= sizeof(url)) {
    snprintf(url + len, sizeof(url) - len, "/#setup=%s", code);
  }

  Rpc rpc = rpc_builder(cmd);
  rpc.add_string(url);
  send_rpc(rpc);
}

void send_device_info() {
  Rpc rpc = rpc_builder(improv::GET_DEVICE_INFO);
  rpc.add_string(s->firmwareName);
  rpc.add_string(s->firmwareVersion);
  rpc.add_string(CHIP_FAMILY);
  rpc.add_string(s->deviceName);
  send_rpc(rpc);
}

// one response per network (SSID, RSSI, "YES"/"NO" for secured), then an
// empty one to end the list
void send_wifi_networks() {
  int n = 0;
  // ~0.6 KB: on the heap for the scan only
  improv_scan_entry_t *entries = (improv_scan_entry_t *)calloc(
      MAX_SCAN_ENTRIES, sizeof(improv_scan_entry_t));
  if (entries) {
    n = improv_wifi_scan(entries, MAX_SCAN_ENTRIES);
  }

  for (int i = 0; i < n; i++) {
    char rssi[8];
    snprintf(rssi, sizeof(rssi), "%d", entries[i].rssi);
    entries[i].ssid[sizeof(entries[i].ssid) - 1] = 0;

    Rpc rpc = rpc_builder(improv::GET_WIFI_NETWORKS);
    rpc.add_string(entries[i].ssid);
    rpc.add_string(rssi);
    rpc.add_string(entries[i].secured ? "YES" : "NO");
    send_rpc(rpc);
  }
  free(entries);

  Rpc end = rpc_builder(improv::GET_WIFI_NETWORKS);
  send_rpc(end);
}

void on_command(const improv::ImprovCommand &cmd) {
  // a host is talking Improv: keep provisioning running for a while
  improv_note_activity();

  switch (cmd.command) {
    case improv::GET_CURRENT_STATE:
      if (improv_wifi_is_connected()) {
        set_state(improv::STATE_PROVISIONED);
        send_device_url(cmd.command);
      } else {
        set_state(improv::STATE_AUTHORIZED);
      }
      break;

    case improv::WIFI_SETTINGS: {
      if (cmd.ssid.empty()) {
        set_error(improv::ERROR_INVALID_RPC);
        break;
      }
      set_state(improv::STATE_PROVISIONING);
      bool success = improv_wifi_connect(cmd.ssid.c_str(), cmd.password.c_str());
      improv_note_activity();  // connecting takes up to ~15 s
      if (success) {
        set_error(improv::ERROR_NONE);
        set_state(improv::STATE_PROVISIONED);
        send_device_url(cmd.command);
      } else {
        // ready again: the page shows the error and keeps the form
        set_state(improv::STATE_AUTHORIZED);
        set_error(improv::ERROR_UNABLE_TO_CONNECT);
      }
      break;
    }

    case improv::GET_DEVICE_INFO:
      send_device_info();
      break;

    case improv::GET_WIFI_NETWORKS:
      send_wifi_networks();
      break;

    case improv::UNKNOWN:
      // the SDK reports Wi-Fi settings with lengths past the frame as UNKNOWN
      set_error(s->rxBuffer[HEADER_LEN] == improv::WIFI_SETTINGS
                    ? improv::ERROR_INVALID_RPC
                    : improv::ERROR_UNKNOWN_RPC);
      break;

    default:  // also the newer HOSTNAME, DEVICE_NAME, GET_NETWORK_STATE
      set_error(improv::ERROR_UNKNOWN_RPC);
      break;
  }
}

}  // namespace

extern "C" bool improv_serial_start(const char *firmwareName,
                                    const char *firmwareVersion,
                                    const char *deviceName,
                                    const char *deviceUrl) {
  improv_serial_stop();
  s = (ImprovSerial *)calloc(1, sizeof(ImprovSerial));
  if (s == nullptr) {
    return false;
  }
  s->firmwareName = firmwareName;
  s->firmwareVersion = firmwareVersion;
  s->deviceName = deviceName;
  s->deviceUrl = deviceUrl;
  return true;
}

extern "C" void improv_serial_stop(void) {
  free(s);
  s = nullptr;
}

extern "C" void improv_serial_handle(const uint8_t *data, size_t length) {
  if (s == nullptr) {
    return;
  }
  for (size_t i = 0; i < length; i++) {
    uint8_t b = data[i];
    bool keep = improv::parse_improv_serial_byte(
        s->rxPosition, b, s->rxBuffer,
        // a complete RPC frame: false starts the next frame at byte 0
        [](improv::ImprovCommand cmd) {
          on_command(cmd);
          return false;
        },
        [](improv::Error) {});

    // the length byte: the whole frame must fit into rxBuffer
    if (keep && (s->rxPosition == 8) &&
        (HEADER_LEN + b + 1 > sizeof(s->rxBuffer))) {
      keep = false;
    }

    if (keep) {
      s->rxBuffer[s->rxPosition++] = b;
    } else {
      s->rxPosition = 0;
    }
  }
}
