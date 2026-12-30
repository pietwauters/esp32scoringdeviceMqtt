// Copyright (c) Piet Wauters 2026 <piet.wauters@gmail.com>
#include "LocalConfirm.h"
#include "Opp2Handler.h"
#include "TierAProvisioning.h"
#include "TimeScoreDisplay.h"
#include "WS2812BLedStrip.h"
#include <Arduino.h>
#include <cstdlib>
#include <esp_log.h>
#include <esp_random.h>
#include <freertos/FreeRTOS.h>

static const char *TAG = "LOCAL_CONFIRM";

namespace {

enum class Phase : uint8_t { Idle, Showing, Confirmed };

// Shared between the web task and the main loop; guarded by s_lock.
struct ConfirmState {
  Phase phase = Phase::Idle;
  LocalConfirm::Action action = LocalConfirm::Action::None;
  uint16_t code = 0;
  uint8_t attemptsLeft = 0;
  uint32_t startedMs = 0;
  uint32_t confirmedMs = 0;
  bool everStarted = false;
  bool needsRestore = false; // displays must go back to normal
};
ConfirmState s_state;
portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

// Runs the action, in the main loop. Returns true if it reboots.
bool runAction(LocalConfirm::Action action) {
  switch (action) {
  case LocalConfirm::Action::ForgetCredentials:
    TierAProvisioning::getInstance().ForgetCredentials();
    return true;
  case LocalConfirm::Action::None:
    break;
  }
  return false;
}

// Only reads the clock state; called from the web task (16 KB stack).
bool clockRunning() {
  return Opp2Handler::getInstance().getStateCopy().clock.running;
}

} // namespace

namespace LocalConfirm {

StartResult Start(Action action) {
  if (clockRunning())
    return StartResult::ClockRunning;
  uint32_t now = millis();
  StartResult result = StartResult::Started;
  portENTER_CRITICAL(&s_lock);
  if (s_state.phase != Phase::Idle) {
    result = StartResult::Busy;
  } else if (s_state.everStarted && now - s_state.startedMs < MIN_INTERVAL_MS) {
    result = StartResult::TooSoon;
  } else {
    s_state.phase = Phase::Showing;
    s_state.action = action;
    s_state.code = esp_random() % 10000; // hardware RNG
    s_state.attemptsLeft = MAX_ATTEMPTS;
    s_state.startedMs = now;
    s_state.everStarted = true;
  }
  portEXIT_CRITICAL(&s_lock);
  if (result == StartResult::Started) {
    // Also on the serial port: boards without displays, and reading it there
    // needs a cable at the box as well. (ESP_LOGx is silenced in this build.)
    uint16_t code;
    portENTER_CRITICAL(&s_lock);
    code = s_state.code;
    portEXIT_CRITICAL(&s_lock);
    Serial.printf("\n*** Confirmation code: %04u (valid %u s) ***\n", code,
                  (unsigned)(CODE_VALID_MS / 1000));
  }
  return result;
}

ConfirmResult Confirm(Action action, const char *code) {
  // Exactly four digits, nothing else.
  bool wellFormed = code && strlen(code) == 4;
  for (int i = 0; wellFormed && i < 4; i++)
    wellFormed = code[i] >= '0' && code[i] <= '9';
  uint16_t typed = wellFormed ? (uint16_t)atoi(code) : 0xFFFF;

  ConfirmResult result;
  uint32_t now = millis();
  portENTER_CRITICAL(&s_lock);
  if (s_state.phase != Phase::Showing || s_state.action != action ||
      now - s_state.startedMs >= CODE_VALID_MS) {
    result = ConfirmResult::NoChallenge;
  } else if (typed == s_state.code) {
    s_state.phase = Phase::Confirmed;
    s_state.confirmedMs = now;
    result = ConfirmResult::Ok;
  } else if (--s_state.attemptsLeft == 0) {
    s_state.phase = Phase::Idle;
    s_state.needsRestore = true;
    result = ConfirmResult::Failed;
  } else {
    result = ConfirmResult::Wrong;
  }
  portEXIT_CRITICAL(&s_lock);
  ESP_LOGI(TAG, "confirmation for action %d: %d", (int)action, (int)result);
  Serial.printf("Confirmation: %s\n", result == ConfirmResult::Ok      ? "OK"
                                       : result == ConfirmResult::Wrong ? "wrong code"
                                       : result == ConfirmResult::Failed ? "wrong code, cancelled"
                                                                         : "no code active");
  return result;
}

bool IsActive() {
  portENTER_CRITICAL(&s_lock);
  const bool active = s_state.phase != Phase::Idle || s_state.needsRestore;
  portEXIT_CRITICAL(&s_lock);
  return active;
}

void Service(TimeScoreDisplay *display, WS2812B_LedStrip *strip) {
  static uint32_t s_lastDrawMs = 0;
  uint32_t now = millis();

  portENTER_CRITICAL(&s_lock);
  ConfirmState st = s_state;
  if (st.phase == Phase::Showing && now - st.startedMs >= CODE_VALID_MS) {
    s_state.phase = Phase::Idle; // expired
    st.phase = Phase::Idle;
    st.needsRestore = true;
  }
  s_state.needsRestore = false;
  portEXIT_CRITICAL(&s_lock);

  if (st.phase == Phase::Showing) {
    // Redrawn regularly: other tasks may draw over it (clock/score cycling).
    if (now - s_lastDrawMs >= 250) {
      s_lastDrawMs = now;
      if (display)
        display->DisplayWord("CODE");
      if (strip)
        strip->showCode(st.code);
    }
    return;
  }

  if (st.phase == Phase::Confirmed) {
    if (now - s_lastDrawMs >= 250) {
      s_lastDrawMs = now;
      if (display)
        display->DisplayWord("OK");
      if (strip)
        strip->ClearAll();
    }
    // Give the web page time to receive its answer before a reboot.
    if (now - st.confirmedMs < 1500)
      return;
    portENTER_CRITICAL(&s_lock);
    s_state.phase = Phase::Idle;
    portEXIT_CRITICAL(&s_lock);
    if (runAction(st.action)) {
      ESP_LOGI(TAG, "action done, rebooting");
      Serial.println("Credentials discarded, rebooting");
      delay(200);
      ESP.restart();
    }
    st.needsRestore = true;
  }

  if (st.needsRestore) {
    if (strip) {
      strip->ClearAll();
      strip->SetLedStatus(0xff); // redraw the current lights/scores
    }
    if (display)
      display->ShowTime();
  }
}

} // namespace LocalConfirm
