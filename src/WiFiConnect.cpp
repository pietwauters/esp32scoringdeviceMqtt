// Copyright (c) Piet Wauters 2026 <piet.wauters@gmail.com>
#include "WiFiConnect.h"
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace WiFiConnect {

String SavedSSID() {
  wifi_config_t conf;
  esp_wifi_get_config(WIFI_IF_STA, &conf);
  return String(reinterpret_cast<const char *>(conf.sta.ssid));
}

bool HasSavedNetwork() { return SavedSSID().length() > 0; }

static bool WaitForConnection(uint32_t timeoutMs) {
  uint32_t deadline = millis() + timeoutMs;
  while (millis() < deadline) {
    if (WiFi.status() == WL_CONNECTED)
      return true;
    vTaskDelay(200 / portTICK_PERIOD_MS);
  }
  return WiFi.status() == WL_CONNECTED;
}

bool ConnectToSaved(uint32_t timeoutMs) {
  if (!HasSavedNetwork())
    return false;
  EnforceNoModemSleep();
  WiFi.begin();
  return WaitForConnection(timeoutMs);
}

bool ConnectAndSave(const char *ssid, const char *pass, uint32_t timeoutMs) {
  EnforceNoModemSleep();
  WiFi.begin(ssid, pass);
  return WaitForConnection(timeoutMs);
}

// ── Modem sleep: never (see header) ─────────────────────────────────────────
static volatile uint32_t s_PsCorrections = 0;

void EnforceNoModemSleep() {
  static bool s_EventInstalled = false;
  // Layer 1: the Arduino core's stored value, re-applied by the core itself
  // on every ARDUINO_EVENT_WIFI_STA_START. No-op if already NONE.
  WiFi.setSleep(WIFI_PS_NONE);
  if (!s_EventInstalled) {
    // Layer 2. Runs on the Arduino event task, after the core's own
    // STA_START handler (registered first) has applied its stored value.
    WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t) {
      esp_wifi_set_ps(WIFI_PS_NONE);
    }, ARDUINO_EVENT_WIFI_STA_START);
    WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t) {
      esp_wifi_set_ps(WIFI_PS_NONE);
    }, ARDUINO_EVENT_WIFI_STA_CONNECTED);
    WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t) {
      esp_wifi_set_ps(WIFI_PS_NONE);
    }, ARDUINO_EVENT_WIFI_STA_GOT_IP);
    s_EventInstalled = true;
  }
  // Layer 3: trust the driver, not the stored value.
  wifi_ps_type_t ps;
  if (esp_wifi_get_ps(&ps) == ESP_OK && ps != WIFI_PS_NONE) {
    esp_wifi_set_ps(WIFI_PS_NONE);
    s_PsCorrections = s_PsCorrections + 1;
  }
}

const char *PowerSaveModeName() {
  wifi_ps_type_t ps;
  if (esp_wifi_get_ps(&ps) != ESP_OK)
    return "n/a";
  switch (ps) {
  case WIFI_PS_NONE:
    return "NONE";
  case WIFI_PS_MIN_MODEM:
    return "MIN_MODEM";
  case WIFI_PS_MAX_MODEM:
    return "MAX_MODEM";
  default:
    return "unknown";
  }
}

uint32_t PowerSaveCorrections() { return s_PsCorrections; }

} // namespace WiFiConnect
