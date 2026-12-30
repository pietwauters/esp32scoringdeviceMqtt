// Copyright (c) Piet Wauters 2026 <piet.wauters@gmail.com>
#include "NotPairedNotice.h"
#include "AtlasAsyncMqttClient.h"
#include "LocalConfirm.h"
#include "TimeScoreDisplay.h"
#include <Arduino.h>
#include <ArduinoJson.h>
#include <atomic>

namespace {
std::atomic<bool> s_pairedOnly{false}; // false: open, or not known
std::atomic<bool> s_cyranoOwnsPiste{false};
std::atomic<bool> s_waiting{false};
} // namespace

namespace NotPairedNotice {

void OnConnected() { s_pairedOnly = false; }

void OnAuthenticatorConnection(const char *payload, size_t length) {
  StaticJsonDocument<64> filter;
  filter["online"] = true;
  filter["provisioning_tiers"] = true;
  DynamicJsonDocument doc(512);
  if (deserializeJson(doc, payload, length, DeserializationOption::Filter(filter)))
    return;
  // Offline says nothing: the broker keeps its rules.
  if (doc["online"] | false)
    s_pairedOnly = doc["provisioning_tiers"].is<JsonArray>();
}

void SetContext(bool cyranoOwnsPiste, bool waiting) {
  s_cyranoOwnsPiste = cyranoOwnsPiste;
  s_waiting = waiting;
}

bool IsIgnored() {
  AtlasAsyncMqttClient &mqtt = AtlasAsyncMqttClient::getInstance();
  return s_pairedOnly && mqtt.isConnected() && !mqtt.usesTls();
}

bool ShouldWarn() { return IsIgnored() && !s_cyranoOwnsPiste; }

void Service(TimeScoreDisplay *display) {
  static bool s_showing = false;
  static uint32_t s_startedMs = 0;
  static uint32_t s_lastDrawMs = 0;
  if (!display)
    return;
  const uint32_t now = millis();
  // Never over a bout, and never over the code of LocalConfirm.
  const bool allowed = ShouldWarn() && s_waiting && !LocalConfirm::IsActive();

  if (!s_showing) {
    if (!allowed || now - s_startedMs < INTERVAL_MS)
      return;
    s_showing = true;
    s_startedMs = now;
    s_lastDrawMs = now - 250;
  }
  if (!allowed || now - s_startedMs >= SHOW_MS) {
    s_showing = false;
    if (!LocalConfirm::IsActive())
      display->ShowTime();
    return;
  }
  // Redrawn regularly: other code may draw over it (clock/score cycling).
  if (now - s_lastDrawMs >= 250) {
    s_lastDrawMs = now;
    display->DisplayWord("PAIR");
  }
}

} // namespace NotPairedNotice
