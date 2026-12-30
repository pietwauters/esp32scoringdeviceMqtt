// Copyright (c) Piet Wauters 2026 <piet.wauters@gmail.com>
// Local confirmation for sensitive actions requested over the network.
//
// A web page asks for an action; the box shows a random 4-digit code on its own
// displays (digits on the LED strip, "CODE" on the 7-segment display); the action
// runs only if the same code is typed back on the page within CODE_VALID_MS. Whoever
// can read the code is at the box, which is what OpenPiste/protocols deployment.md
// §10 means by an operator action "on the component itself" -- this device has no
// physical buttons by design.
//
// Threads: Start()/Confirm() are called from the web server task (async_tcp),
// Service() from the main loop. The displays are drawn and the action is run only
// in Service(), so they are never driven from two tasks at once, and the web page
// gets its answer before an action that reboots.
//
// Reusable: add a value to Action and a case to the switch in LocalConfirm.cpp.
#ifndef LOCAL_CONFIRM_H
#define LOCAL_CONFIRM_H
#include <cstdint>

class TimeScoreDisplay;
class WS2812B_LedStrip;

namespace LocalConfirm {

enum class Action : uint8_t {
  None,
  ForgetCredentials, // discard the Tier A certificate, key and CA, then reboot
};

enum class StartResult : uint8_t {
  Started,      // the code is on the displays now
  Busy,         // another code is being shown
  TooSoon,      // a new code is possible again MIN_INTERVAL_MS after the last one
  ClockRunning, // refused while the stopwatch runs (never over a bout)
};

enum class ConfirmResult : uint8_t {
  Ok,          // the action will run within a few seconds
  Wrong,       // wrong code; attempts remain
  Failed,      // wrong code, no attempts left: cancelled
  NoChallenge, // nothing to confirm (never started, expired or cancelled)
};

constexpr uint32_t CODE_VALID_MS = 60000;
constexpr uint32_t MIN_INTERVAL_MS = 30000;
constexpr uint8_t MAX_ATTEMPTS = 3;

StartResult Start(Action action);
ConfirmResult Confirm(Action action, const char *code);

// Whether the displays belong to a code now.
bool IsActive();

// Call on every main-loop iteration (cheap when idle).
void Service(TimeScoreDisplay *display, WS2812B_LedStrip *strip);

} // namespace LocalConfirm

#endif // LOCAL_CONFIRM_H
