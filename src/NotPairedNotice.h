// Copyright (c) Piet Wauters 2026 <piet.wauters@gmail.com>
// Warns when the broker ignores this box because it isn't paired. MQTT 3.1.1 doesn't tell
// the sender that a publish was refused, so the box would seem to work. The authenticator
// says it instead: its retained `connection` message contains `provisioning_tiers` when the
// broker accepts nothing without credentials (deployment.md §5, §11, §15).
#ifndef NOT_PAIRED_NOTICE_H
#define NOT_PAIRED_NOTICE_H
#include <cstddef>
#include <cstdint>

class TimeScoreDisplay;

namespace NotPairedNotice {

constexpr char AUTHENTICATOR_CONNECTION_TOPIC[] =
    "openpiste/_system/authenticator/connection";

constexpr uint32_t INTERVAL_MS = 30000; // the word on the display: once in this time
constexpr uint32_t SHOW_MS = 3000;      // and this long

// Called from the MQTT client's task: on every connection (perhaps another broker), and
// for a message on the topic above.
void OnConnected();
void OnAuthenticatorConnection(const char *payload, size_t length);

// Called from the main loop. With a Cyrano CMS the scores take another route. waiting:
// bout state W with the clock stopped.
void SetContext(bool cyranoOwnsPiste, bool waiting);

// The broker ignores what this box publishes.
bool IsIgnored();
// The same, unless a Cyrano CMS owns the piste.
bool ShouldWarn();

// Call on every main-loop iteration (cheap when idle).
void Service(TimeScoreDisplay *display);

} // namespace NotPairedNotice

#endif // NOT_PAIRED_NOTICE_H
