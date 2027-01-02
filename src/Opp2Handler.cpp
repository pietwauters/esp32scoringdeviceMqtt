// platformio.ini sets -DLOG_LOCAL_LEVEL=0 (ESP_LOG_NONE) globally, silencing
// all ESP_LOGx output including errors. Overridden here (before Opp2Handler.h,
// which transitively pulls in esp_log.h via AtlasAsyncMqttClient.h) so this
// file's existing logging plus the new Tier A routing log line are visible
// while debugging.
// #undef LOG_LOCAL_LEVEL
// #define LOG_LOCAL_LEVEL ESP_LOG_INFO

#include "Opp2Handler.h"
#include "version.h"
#include "AbsoluteTime.h"
#include "BrokerDiscovery.h"
#include "CyranoHandler.h"
#include "EFP1Message.h"
#include "MDNSResolver.h"
#include "RTOSSettings.h"
#include "TaskDiagnostics.h"
#include "NotPairedNotice.h"
#include "TierAProvisioning.h"
#include <cstring>
#include <esp_timer.h>
#include <esp_log.h>
#include <string>

static const char *OPP2_TAG = "OPP2";
extern AtlasAsyncMqttClient &mqttClient; // Shared MQTT client singleton

// Queue item for m_MqttPublishQueue -- fixed-size, no dynamic allocation,
// matching this codebase's general no-heap-in-hot-paths convention. Sized
// to match the topicBuf[64]/payloadBuf[160] locals already used at each
// NEXT/PREV/END call site.
struct MqttPublishRequest {
  uint8_t qos;
  bool retain;
  char topic[64];
  char payload[160];
};

// Boot recovery state — used by CheckConnection() and OnMqttMessageStatic()
// to intercept the apparatus's own retained topics on the first MQTT connect
// and restore m_State from broker before publishing anything.
static bool s_bFirstConnect = true; // false after first connect completes
static bool s_bBootRecoveryActive =
    false; // true during the 1000ms recovery window
static uint32_t s_BootRecoveryStartMs = 0; // millis() when the window opened

// software/connection tracking (official level2.md §9, §25.3; issue #19).
// Set from the MQTT task (dispatcher), consumed in CheckConnection(): the
// reaction waits until the boot recovery window has closed, so "is a match
// loaded?" is answered on the restored state.
static volatile bool s_bSoftwareOnline = false;        // last seen online flag
static volatile bool s_bSoftwareOnlinePending = false; // offline->online seen

// Own retained topics read back during the boot recovery window. One list
// for both the subscribe (window opens) and the unsubscribe (window closes)
// so the two can never drift apart. Staying subscribed after recovery made
// the broker echo every apparatus publish straight back to the device --
// extra downlink traffic plus a PUBACK for each QoS 1 echo, on exactly the
// WiFi path that was losing packets (2026-11-09).
struct BootRecoveryTopic {
  const char *suffix;
  int qos;
};
static const BootRecoveryTopic kBootRecoveryTopics[] = {
    {"score", 1}, {"lights", 1},  {"state", 1},  {"clock", 0},
    {"uw2f", 1},  {"fencers", 1}, {"match", 1},
};

// ── Constructor / Destructor ────────────────────────────────────────────────

Opp2Handler::Opp2Handler()
    : m_SeqCounter(0), m_NextPeriodicUpdate(0), m_TimeToShowClock(0),
      m_bConnected(false), m_bWifiConnected(false),
      m_bConnectionAttempted(false), m_StateMutex(nullptr),
      m_ActiveInputProtocol(InputProtocol::NONE), m_AutoDetectProtocol(true) {
  // Initialize state with defaults
  strncpy(m_State.piste_id, "1", sizeof(m_State.piste_id) - 1);
  m_State.apparatus_state.state = OPP2::ApparatusState::WAITING;
  m_State.connection.online = false;
  m_State.clock.running = false;
  m_State.clock.time_ms = 0;
  m_State.score.priority = OPP2::Priority::NONE;
  // Match must have valid weapon/type/phase_type - UNKNOWN is not allowed by
  // OPP2 protocol
  m_State.match.weapon = OPP2::Weapon::FOIL;        // Default to FOIL
  m_State.match.type = OPP2::MatchType::INDIVIDUAL; // Default to INDIVIDUAL
  m_State.match.phase_type =
      OPP2::PhaseType::POOL; // Default to POOL (updated by EVENT_ROUND)
  m_State.match.round = 1;   // Default to round 1
}

Opp2Handler::~Opp2Handler() {
  // Publish offline status on graceful shutdown
  // Note: LWT handles ungraceful disconnects (power loss, crash)
  PublishConnection(false);

  // Clean up mutex
  if (m_StateMutex != nullptr) {
    vSemaphoreDelete(m_StateMutex);
    m_StateMutex = nullptr;
  }
}

// ── Initialization ──────────────────────────────────────────────────────────

void Opp2Handler::Begin() {
  ESP_LOGI(OPP2_TAG, "[OPP2] Begin() called - taking MQTT ownership");

  // ── Create mutex for thread-safe state access ────────────────────────
  m_StateMutex = xSemaphoreCreateRecursiveMutex();
  if (m_StateMutex == nullptr) {
    ESP_LOGE(OPP2_TAG, "[OPP2] FATAL: Failed to create state mutex!");
    return;
  }
  ESP_LOGI(OPP2_TAG, "[OPP2] State mutex created successfully");

  // ── UI event queue + dedicated task (stack safety) ────────────────────
  // update(UDPIOHandler*) runs in async_udp context (~4KB stack) and must
  // not call ProcessUIEvents() (mutex + JSON + MQTT publish) directly.
  // Mirrors the FPA422Handler queue+task pattern.
  m_UIEventQueue = xQueueCreate(16, sizeof(uint32_t));
  TaskHandle_t uiEventTaskHandle = nullptr;
  xTaskCreatePinnedToCore(uiEventTask, "opp2_ui_evt", STACK_UI_EVENT, this,
                          PRIORITY_UI_EVENT, &uiEventTaskHandle,
                          CORE_UI_EVENT);
  TaskDiagnostics::Register(uiEventTaskHandle, "opp2_ui_evt");

  // ── Control-message publish queue + dedicated task (latency) ──────────
  // See Opp2Handler.h's comment on m_MqttPublishQueue for why this exists.
  m_MqttPublishQueue = xQueueCreate(QUEUE_DEPTH_MQTT_PUBLISH,
                                    sizeof(MqttPublishRequest));
  TaskHandle_t mqttPublishTaskHandle = nullptr;
  xTaskCreatePinnedToCore(mqttPublishTask, "opp2_mqtt_pub",
                          STACK_MQTT_PUBLISH, this, PRIORITY_MQTT_PUBLISH,
                          &mqttPublishTaskHandle, CORE_MQTT_PUBLISH);
  TaskDiagnostics::Register(mqttPublishTaskHandle, "opp2_mqtt_pub");

  m_Preferences.begin("credentials", false);
  uint32_t pisteNr = m_Preferences.getInt("pisteNr", 304);
  String pisteName = m_Preferences.getString("Pistename", "");
  String mqttBroker = m_Preferences.getString("MqttBroker", "10.154.1.130");
  m_Preferences.end();

  // Set piste ID
  if (pisteName != "") {
    strncpy(m_State.piste_id, pisteName.c_str(), sizeof(m_State.piste_id) - 1);
    ESP_LOGI(OPP2_TAG, "Using piste name from preferences: %s",
             m_State.piste_id);
  } else {
    snprintf(m_State.piste_id, sizeof(m_State.piste_id), "%u", pisteNr);
    ESP_LOGI(OPP2_TAG, "Using piste number: %u", pisteNr);
  }

  m_NextPeriodicUpdate = millis() + 10000;

  // ── Start NTP time service (now owned by Opp2Handler) ─────────────────
  // Initial target: the static/configured broker IP, not the bare
  // "openpiste" mDNS name -- that name needs a ".local" suffix to resolve
  // via mDNS at all (see 2026-09-18 discussion), and SNTP's own DNS
  // resolution can't do anything useful with an un-suffixed hostname
  // either. This is only the boot-time default before the first MQTT
  // connect; OnMqttConnectStatic() re-points it at whichever address the
  // broker actually connected through (static IP or mDNS-resolved).
  ESP_LOGI(OPP2_TAG, "[OPP2] Starting AbsoluteTime (NTP client)");
  AbsoluteTime::getInstance().begin(mqttBroker.c_str(), 10,
                                    mqttBroker.c_str());

  // ── Register MQTT callbacks (Opp2Handler becomes message router) ─────
  ESP_LOGI(OPP2_TAG, "[OPP2] Registering MQTT callbacks");
  mqttClient.onConnect(Opp2Handler::OnMqttConnectStatic);
  mqttClient.onDisconnect(Opp2Handler::OnMqttDisconnectStatic);
  mqttClient.onMessage(Opp2Handler::OnMqttMessageStatic);

  // ── Setup MQTT Last Will and Testament (LWT) ─────────────────────────
  // Create offline connection message
  OPP2::Connection offlineConn;
  offlineConn.seq = 0;
  offlineConn.online = false;
  offlineConn.device_present = true;
  strncpy(offlineConn.device, "ESP32-Scoring", sizeof(offlineConn.device) - 1);
  offlineConn.fw_version_present = true;
  strncpy(offlineConn.fw_version, "1.0.0", sizeof(offlineConn.fw_version) - 1);

  // Serialize to JSON
  char lwtPayload[256];
  OPP2::Serializer::serialize(offlineConn, lwtPayload, sizeof(lwtPayload));

  // Build LWT topic
  char lwtTopic[128];
  OPP2::TopicParser::buildFrom(m_State.piste_id, OPP2::Publisher::APPARATUS,
                               OPP2::MessageType::CONNECTION, lwtTopic,
                               sizeof(lwtTopic));

  // Set OPP2 LWT (primary protocol)
  mqttClient.setWill(lwtTopic, lwtPayload, 1, true);

  ESP_LOGI(OPP2_TAG, "[OPP2] Initialized for piste: %s", m_State.piste_id);
  ESP_LOGI(OPP2_TAG, "[OPP2] Topics: openpiste/%s/apparatus/*",
           m_State.piste_id);
  ESP_LOGI(OPP2_TAG, "[OPP2] LWT configured: %s", lwtTopic);

  // ── Setup OPP2 Message Dispatcher ─────────────────────────────────────
  // Register callbacks for incoming messages from software/remote

  m_Dispatcher.onControl = [this](const OPP2::Topic &topic,
                                  const OPP2::Control &msg) {
    ESP_LOGI(OPP2_TAG, "[OPP2] Received Control command from %s: %d",
             topic.publisher == OPP2::Publisher::SOFTWARE ? "software"
                                                          : "remote",
             static_cast<int>(msg.command));
    // Control commands (ACK/NAK/BEGIN/HALT/RESET) trigger actions, not state
    // updates They're allowed from OPP2 regardless of active input protocol
    ProcessIncomingControl(msg);
  };

  m_Dispatcher.onConnection = [](const OPP2::Topic &topic,
                                 const OPP2::Connection &msg) {
    if (topic.publisher != OPP2::Publisher::SOFTWARE)
      return;
    ESP_LOGI(OPP2_TAG, "[OPP2] software/connection online=%d", msg.online);
    if (msg.online && !s_bSoftwareOnline)
      s_bSoftwareOnlinePending = true; // react in CheckConnection()
    s_bSoftwareOnline = msg.online;
  };

  m_Dispatcher.onFencers = [this](const OPP2::Topic &topic,
                                  const OPP2::Fencers &msg) {
    ESP_LOGI(OPP2_TAG, "[OPP2] ✓ Received COMPLETE Fencers message (seq=%u)",
             msg.seq);

    // Log left fencer details to prove full message was received
    if (msg.left.fencer.present) {
      ESP_LOGI(OPP2_TAG, "[OPP2]   LEFT: name='%s' id='%s'",
               msg.left.fencer.name, msg.left.fencer.id);
    }

    // Log right fencer details
    if (msg.right.fencer.present) {
      ESP_LOGI(OPP2_TAG, "[OPP2]   RIGHT: name='%s' id='%s'",
               msg.right.fencer.name, msg.right.fencer.id);
    }

    // Route through external update with protocol tracking
    updateFencersExternal(msg, InputProtocol::OPP2);
  };

  m_Dispatcher.onMatch = [this](const OPP2::Topic &topic,
                                const OPP2::Match &msg) {
    ESP_LOGI(OPP2_TAG, "[OPP2] ✓ Received COMPLETE Match message (seq=%u)",
             msg.seq);
    ESP_LOGI(OPP2_TAG, "[OPP2]   Weapon=%d Type=%d Phase=%d Round=%u",
             static_cast<int>(msg.weapon), static_cast<int>(msg.type),
             static_cast<int>(msg.phase_type), msg.round);

    // Route through external update with protocol tracking
    updateMatchExternal(msg, InputProtocol::OPP2);
  };

  m_Dispatcher.onClock = [this](const OPP2::Topic &topic,
                                const OPP2::Clock &msg) {
    ESP_LOGI(
        OPP2_TAG, "[OPP2] Received Clock update from %s: time=%u running=%d",
        topic.publisher == OPP2::Publisher::SOFTWARE ? "software" : "remote",
        msg.time_ms, msg.running);
    // Route through external update with protocol tracking
    updateClockExternal(msg, InputProtocol::OPP2);
  };

  m_Dispatcher.onScore = [this](const OPP2::Topic &topic,
                                const OPP2::Score &msg) {
    ESP_LOGI(OPP2_TAG, "[OPP2] Received Score update from %s: L=%u R=%u",
             topic.publisher == OPP2::Publisher::SOFTWARE ? "software"
                                                          : "remote",
             msg.left.score, msg.right.score);
    // Route through external update with protocol tracking
    updateScoreExternal(msg, InputProtocol::OPP2);
  };

  m_Dispatcher.onLights = [this](const OPP2::Topic &topic,
                                 const OPP2::Lights &msg) {
    ESP_LOGI(OPP2_TAG, "[OPP2] Received Lights update from %s",
             topic.publisher == OPP2::Publisher::SOFTWARE ? "software"
                                                          : "remote");
    // Route through external update with protocol tracking
    updateLightsExternal(msg, InputProtocol::OPP2);
  };

  m_Dispatcher.onApparatusState = [this](const OPP2::Topic &topic,
                                         const OPP2::ApparatusStateMsg &msg) {
    ESP_LOGI(
        OPP2_TAG, "[OPP2] Received ApparatusState update from %s: state=%d",
        topic.publisher == OPP2::Publisher::SOFTWARE ? "software" : "remote",
        static_cast<int>(msg.state));
    // Route through external update with protocol tracking
    updateApparatusStateExternal(msg, InputProtocol::OPP2);
  };

  m_Dispatcher.onUW2F = [this](const OPP2::Topic &topic,
                               const OPP2::UW2F &msg) {
    ESP_LOGI(OPP2_TAG,
             "[OPP2] Received UW2F update from %s: time=%ums L_P=%d R_P=%d",
             topic.publisher == OPP2::Publisher::SOFTWARE ? "software"
                                                          : "remote",
             msg.time_ms, msg.left.p_card, msg.right.p_card);
    // Route through external update with protocol tracking
    updateUW2FExternal(msg, InputProtocol::OPP2);
  };

  ESP_LOGI(OPP2_TAG, "[OPP2] Dispatcher callbacks registered");

  // ── Initialize CyranoHandler cache and notify observers of boot state ──
  PushCachedStatusToCyrano();
  notify(EVENT_CYRANO_STATE_W); // Broadcast WAITING to FPA422Handler and others
}

// ── MQTT Callback Implementations ───────────────────────────────────────────

void Opp2Handler::OnMqttConnectStatic(bool sessionPresent) {
  ESP_LOGI(OPP2_TAG, "[OPP2] MQTT Connected (sessionPresent=%d)",
           sessionPresent);

  // Connected -- stop the background mDNS race (see BrokerDiscovery); it
  // resumes automatically on the next disconnect.
  BrokerDiscovery::getInstance().OnConnected();

  // Point the NTP client at whichever address actually won the broker
  // connection race (static IP or mDNS-resolved) -- same box in the common
  // deployment (broker + chrony together), and always at least reachable
  // since we just connected to it.
  std::string brokerHost = mqttClient.getHost();
  ESP_LOGI(OPP2_TAG, "[OPP2] Pointing NTP client at broker host: %s",
           brokerHost.c_str());
  AbsoluteTime::getInstance().begin(brokerHost, 10, brokerHost);

  // Subscribe to OPP2 control topics
  Opp2Handler &handler = Opp2Handler::getInstance();
  char topicBuf[64];

  ESP_LOGI(OPP2_TAG, "[OPP2] Current piste_id: '%s'", handler.m_State.piste_id);

  // Only the software/* topics the apparatus consumes -- not software/#.
  // software/record (level2.md §17: "The apparatus does not subscribe to
  // this topic") is retained and often 3-8 KB (a full pool or DE slot);
  // with the wildcard the broker pushed it here, and the MQTT client
  // reserved a buffer of that size before the dispatcher dropped it --
  // a bad_alloc risk on this heap (issue #2). lights and state are not
  // defined for software in the spec but are handled here, so kept.
  static const char *const kSoftwareTopics[] = {
      "connection", "fencers", "match", "score", "clock",
      "uw2f",       "control", "lights", "state", "efp1"};
  for (const char *t : kSoftwareTopics) {
    snprintf(topicBuf, sizeof(topicBuf), "openpiste/%s/software/%s",
             handler.m_State.piste_id, t);
    mqttClient.subscribe(topicBuf, 1);
    ESP_LOGI(OPP2_TAG, "[OPP2] Subscribed to %s", topicBuf);
  }

  snprintf(topicBuf, sizeof(topicBuf), "openpiste/%s/remote/#",
           handler.m_State.piste_id);
  mqttClient.subscribe(topicBuf, 1);
  ESP_LOGI(OPP2_TAG, "[OPP2] *** SUBSCRIBING TO: %s ***", topicBuf);

  // Without a certificate: does the broker ignore this box? (NotPairedNotice.h)
  NotPairedNotice::OnConnected();
  if (!mqttClient.usesTls())
    mqttClient.subscribe(NotPairedNotice::AUTHENTICATOR_CONNECTION_TOPIC, 1);

  TierAProvisioning::getInstance().ResendAfterReconnect();

  // Do NOT publish here — boot recovery (CheckConnection) will restore state
  // from retained broker topics first, then publish once the window closes.
}

void Opp2Handler::OnMqttDisconnectStatic() {
  ESP_LOGW(OPP2_TAG, "[OPP2] MQTT Disconnected");

  // Resume the background mDNS race against the static/configured IP --
  // see BrokerDiscovery.
  BrokerDiscovery::getInstance().OnDisconnected();
}

void Opp2Handler::OnMqttMessageStatic(const char *topic, const char *payload,
                                      unsigned int length) {
  ESP_LOGI(OPP2_TAG, "[MQTT] *** MESSAGE RECEIVED *** Topic: %s, Length: %u",
           topic, length);

  // Log payload (up to 256 chars for debugging, but full payload is processed)
  char payloadPreview[257];
  size_t previewLen = length < 256 ? length : 256;
  memcpy(payloadPreview, payload, previewLen);
  payloadPreview[previewLen] = '\0';
  ESP_LOGI(OPP2_TAG, "[MQTT] Full payload (%u bytes): %s%s", length,
           payloadPreview, length > 256 ? "..." : "");

  // Route based on topic prefix
  if (strncmp(topic, "openpiste/", 10) == 0) {

    // Tier A provisioning (deployment.md §3, §8) — reserved, non-piste-scoped
    // topic (openpiste/_system/authenticator/response/{device_id}). Doesn't fit
    // the opp2-library's Dispatcher (hard 4-segment openpiste/{piste}/
    // {publisher}/{type} requirement), so it's special-cased here, ahead of
    // everything below.
    if (strncmp(topic, TIER_A_RESPONSE_PREFIX,
                sizeof(TIER_A_RESPONSE_PREFIX) - 1) == 0) {
      TierAProvisioning::getInstance().HandleResponse(payload, length);
      return;
    }
    if (strcmp(topic, NotPairedNotice::AUTHENTICATOR_CONNECTION_TOPIC) == 0) {
      NotPairedNotice::OnAuthenticatorConnection(payload, length);
      return;
    }

    // Apparatus topics are our own publishes — never process as incoming
    // events. Exception: during boot recovery, intercept them to restore
    // m_State from retained broker data before we overwrite with boot-state
    // zeros.
    if (strstr(topic, "/apparatus/") != nullptr) {
      if (s_bBootRecoveryActive) {
        Opp2Handler::getInstance().ProcessBootRecovery(topic, payload, length);
      }
      // After recovery (or if not from apparatus publisher) — drop silently.
      return;
    }

    // Level 1: raw EFP1.1 from software over MQTT
    if (strstr(topic, "/software/efp1") != nullptr) {
      ESP_LOGD(OPP2_TAG, "[L1] Routing software/efp1 to CyranoHandler");
      CyranoHandler::getInstance().ProcessMessageFromSoftware(
          EFP1Message((char *)payload), false);
    } else {
      // OPP2 protocol message
      ESP_LOGD(OPP2_TAG, "[OPP2] Routing to Opp2Handler");
      Opp2Handler::getInstance().ProcessIncomingMessage(topic, payload, length);
    }
  } else {
    ESP_LOGW(OPP2_TAG, "[MQTT] Unknown topic prefix: %s", topic);
  }
}

void Opp2Handler::SetPisteID(const char *pisteId) {
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    strncpy(m_State.piste_id, pisteId, sizeof(m_State.piste_id) - 1);
    m_State.piste_id[sizeof(m_State.piste_id) - 1] = '\0';
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] SetPisteID() timeout");
  }
}

// ── Topic Management ────────────────────────────────────────────────────────

bool Opp2Handler::isProtocolAllowed(InputProtocol source) {
  // Hard override (m_AutoDetectProtocol=false): locked to whatever was set at
  // boot.
  if (!m_AutoDetectProtocol) {
    return (m_ActiveInputProtocol == source);
  }

  // Cyrano-priority auto-detect: Cyrano can always take over from NONE or OPP2.
  if (source == InputProtocol::CYRANO) {
    if (m_ActiveInputProtocol != InputProtocol::CYRANO) {
      ESP_LOGI(OPP2_TAG,
               "[Protocol] Cyrano detected: locking to Cyrano (was %s)",
               m_ActiveInputProtocol == InputProtocol::NONE ? "NONE" : "OPP2");
      m_ActiveInputProtocol = InputProtocol::CYRANO;
    }
    return true;
  }

  // OPP2: provisional — accepted only if Cyrano has not yet been detected.
  if (source == InputProtocol::OPP2) {
    if (m_ActiveInputProtocol == InputProtocol::CYRANO) {
      ESP_LOGV(OPP2_TAG, "[Guard] OPP2 rejected: Cyrano is active");
      return false;
    }
    if (m_ActiveInputProtocol == InputProtocol::NONE) {
      ESP_LOGI(OPP2_TAG,
               "[Protocol] OPP2 provisional (no Cyrano detected yet)");
      m_ActiveInputProtocol = InputProtocol::OPP2;
    }
    return true;
  }

  return false;
}

void Opp2Handler::BuildTopic(OPP2::MessageType msgType, char *topicBuf,
                             size_t topicBufSize) {
  OPP2::TopicParser::buildFrom(m_State.piste_id, OPP2::Publisher::APPARATUS,
                               msgType, topicBuf, topicBufSize);
}

OPP2::Timestamp Opp2Handler::CreateTimestamp() {
  AbsoluteTime &absTime = AbsoluteTime::getInstance();
  uint64_t timestamp = absTime.getTimestamp();

  // Check if we're synced to NTP to set correct ClockSource flag
  if (absTime.isSynced()) {
    // NTP synced - timestamp is epoch milliseconds
    return OPP2::Timestamp::fromEpochMs(timestamp);
  } else {
    // Fallback mode - timestamp is still valid, just not NTP synced
    return OPP2::Timestamp::fromMillis(static_cast<uint32_t>(timestamp));
  }
}

// ── Publishing Methods ──────────────────────────────────────────────────────

void Opp2Handler::PublishConnection(bool online) {
  if (!mqttClient.isConnected()) {
    ESP_LOGW(OPP2_TAG, "Cannot publish connection: MQTT not connected");
    return;
  }

  OPP2::Connection snap;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    m_State.connection.online = online;
    if (online) {
      m_State.connection.device_present = true;
      strncpy(m_State.connection.device, "ESP32-Scoring",
              sizeof(m_State.connection.device) - 1);
      m_State.connection.fw_version_present = true;
      // Real build version (git describe, generated into version.h by
      // CMakeLists.txt), e.g. "v3.1.10-16-g4bb5a89"; was hard-coded
      // "1.0.0" (issue #22). strncpy truncates safely to 31 chars.
      strncpy(m_State.connection.fw_version, APP_VERSION,
              sizeof(m_State.connection.fw_version) - 1);
    }
    snap = m_State.connection;
    snap.seq = NextSeq();
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] PublishConnection() timeout");
    return;
  }

  char payloadBuf[512] = {0};
  char topicBuf[64] = {0};

  OPP2::Serializer::serialize(snap, payloadBuf, sizeof(payloadBuf));
  BuildTopic(OPP2::MessageType::CONNECTION, topicBuf, sizeof(topicBuf));

  mqttClient.publish(topicBuf, 1, true, payloadBuf);

  ESP_LOGI(OPP2_TAG, "Published connection %s to %s",
           online ? "online" : "offline", topicBuf);
  ESP_LOGD(OPP2_TAG, "Payload: %s", payloadBuf);
}

void Opp2Handler::PublishApparatusState() {
  if (!mqttClient.isConnected()) {
    ESP_LOGW(OPP2_TAG, "Cannot publish apparatus state: MQTT not connected");
    return;
  }

  OPP2::ApparatusStateMsg snap;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    snap = m_State.apparatus_state;
    snap.seq = NextSeq();
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] PublishApparatusState() timeout");
    return;
  }

  char payloadBuf[512] = {0};
  char topicBuf[64] = {0};

  OPP2::Serializer::serialize(snap, payloadBuf, sizeof(payloadBuf));
  BuildTopic(OPP2::MessageType::APPARATUS_STATE, topicBuf, sizeof(topicBuf));

  mqttClient.publish(topicBuf, 1, true, payloadBuf);

  const char *stateNames[] = {"FENCING", "HALT",   "PAUSE",
                              "WAITING", "ENDING", "UNKNOWN"};
  int stateIdx = static_cast<int>(snap.state);
  if (stateIdx < 0 || stateIdx > 5)
    stateIdx = 5;

  ESP_LOGI(OPP2_TAG, "Published state %s to %s", stateNames[stateIdx],
           topicBuf);
}

void Opp2Handler::PublishLights(const OPP2::Timestamp *eventTs) {
  if (!mqttClient.isConnected()) {
    return;
  }

  OPP2::Lights snap;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    snap = m_State.lights;
    snap.seq = NextSeq();
    // Spec: ts is the time of the light change, not of this publication
    snap.ts = eventTs ? *eventTs : CreateTimestamp();
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] PublishLights() timeout");
    return;
  }

  char payloadBuf[512] = {0};
  char topicBuf[64] = {0};

  OPP2::Serializer::serialize(snap, payloadBuf, sizeof(payloadBuf));
  BuildTopic(OPP2::MessageType::LIGHTS, topicBuf, sizeof(topicBuf));

  mqttClient.publish(topicBuf, 1, true, payloadBuf);

  ESP_LOGI(OPP2_TAG, "Published lights L(%s,%s) R(%s,%s) to %s",
           snap.left.on_target ? "red" : "off",
           snap.left.white ? "white" : "off",
           snap.right.on_target ? "green" : "off",
           snap.right.white ? "white" : "off", topicBuf);
}

void Opp2Handler::PublishClock() {
  if (!mqttClient.isConnected()) {
    return;
  }

  // Clock is QoS 0, no sequence number
  OPP2::Clock snap;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    snap = m_State.clock;
    snap.ts = CreateTimestamp();
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] PublishClock() timeout");
    return;
  }

  char payloadBuf[512];
  char topicBuf[64];

  OPP2::Serializer::serialize(snap, payloadBuf, sizeof(payloadBuf));
  BuildTopic(OPP2::MessageType::CLOCK, topicBuf, sizeof(topicBuf));

  mqttClient.publish(topicBuf, 0, true, payloadBuf);

  ESP_LOGD(OPP2_TAG, "Published clock: %s %ums to %s",
           snap.running ? "running" : "stopped", snap.time_ms, topicBuf);
}

void Opp2Handler::PublishScore() {
  if (!mqttClient.isConnected()) {
    return;
  }

  OPP2::Score snap;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    snap = m_State.score;
    snap.seq = NextSeq();
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] PublishScore() timeout");
    return;
  }

  char payloadBuf[512] = {0};
  char topicBuf[64] = {0};

  OPP2::Serializer::serialize(snap, payloadBuf, sizeof(payloadBuf));
  BuildTopic(OPP2::MessageType::SCORE, topicBuf, sizeof(topicBuf));

  mqttClient.publish(topicBuf, 1, true, payloadBuf);

  ESP_LOGI(OPP2_TAG, "Published score L:%d R:%d to %s", snap.left.score,
           snap.right.score, topicBuf);
}

void Opp2Handler::PublishFencers() {
  if (!mqttClient.isConnected()) {
    return;
  }

  OPP2::Fencers snap;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    snap = m_State.fencers;
    snap.seq = NextSeq();
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] PublishFencers() timeout");
    return;
  }

  char payloadBuf[512] = {0};
  char topicBuf[64] = {0};

  OPP2::Serializer::serialize(snap, payloadBuf, sizeof(payloadBuf));
  BuildTopic(OPP2::MessageType::FENCERS, topicBuf, sizeof(topicBuf));

  mqttClient.publish(topicBuf, 1, true, payloadBuf);

  ESP_LOGI(OPP2_TAG, "Published fencers L:%s R:%s to %s", snap.left.fencer.name,
           snap.right.fencer.name, topicBuf);
}

void Opp2Handler::PublishMatch() {
  if (!mqttClient.isConnected()) {
    ESP_LOGW(OPP2_TAG, "Cannot publish match: MQTT not connected");
    return;
  }

  OPP2::Match snap;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    snap = m_State.match;
    snap.seq = NextSeq();
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] PublishMatch() timeout");
    return;
  }

  ESP_LOGI(OPP2_TAG, "PublishMatch: weapon=%d type=%d phase_type=%d round=%d",
           static_cast<int>(snap.weapon), static_cast<int>(snap.type),
           static_cast<int>(snap.phase_type), snap.round);

  char payloadBuf[512] = {0};
  char topicBuf[64] = {0};

  OPP2::SerializeError err =
      OPP2::Serializer::serialize(snap, payloadBuf, sizeof(payloadBuf));

  if (err != OPP2::SerializeError::OK) {
    ESP_LOGE(OPP2_TAG,
             "Failed to serialize Match: error=%d (weapon=%d type=%d)",
             static_cast<int>(err), static_cast<int>(snap.weapon),
             static_cast<int>(snap.type));
    return;
  }

  BuildTopic(OPP2::MessageType::MATCH, topicBuf, sizeof(topicBuf));
  ESP_LOGI(OPP2_TAG, "Payload: %s", payloadBuf);

  mqttClient.publish(topicBuf, 1, true, payloadBuf);

  const char *weaponNames[] = {"FOIL", "EPEE", "SABRE", "UNKNOWN"};
  int weaponIdx = static_cast<int>(snap.weapon);
  if (weaponIdx < 0 || weaponIdx > 3)
    weaponIdx = 3;

  ESP_LOGI(OPP2_TAG, "Published match: weapon=%s round=%d to %s",
           weaponNames[weaponIdx], snap.round, topicBuf);
}

void Opp2Handler::PublishUW2F() {
  if (!mqttClient.isConnected()) {
    return;
  }

  OPP2::UW2F snap;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    snap = m_State.uw2f;
    snap.seq = NextSeq();
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] PublishUW2F() timeout");
    return;
  }

  char payloadBuf[512] = {0};
  char topicBuf[64] = {0};

  OPP2::Serializer::serialize(snap, payloadBuf, sizeof(payloadBuf));
  BuildTopic(OPP2::MessageType::UW2F, topicBuf, sizeof(topicBuf));

  mqttClient.publish(topicBuf, 1, true, payloadBuf);

  ESP_LOGI(OPP2_TAG, "Published UW2F: time=%ums L_P=%d R_P=%d to %s",
           snap.time_ms, snap.left.p_card, snap.right.p_card, topicBuf);
}

// ── Event Processing ────────────────────────────────────────────────────────

void Opp2Handler::PublishBladeContact(bool active,
                                      const OPP2::Timestamp *eventTs) {
  if (!mqttClient.isConnected())
    return;

  OPP2::BladeContact msg;
  msg.active = active;
  msg.ts = eventTs ? *eventTs : CreateTimestamp();

  char payloadBuf[96];
  char topicBuf[64];
  OPP2::Serializer::serialize(msg, payloadBuf, sizeof(payloadBuf));
  BuildTopic(OPP2::MessageType::BLADE_CONTACT, topicBuf, sizeof(topicBuf));
  mqttClient.publish(topicBuf, 0, false, payloadBuf); // QoS 0, not retained

  ESP_LOGD(OPP2_TAG, "Published blade_contact: active=%d", active);
}

void Opp2Handler::ProcessLightsChange(uint32_t eventtype,
                                      const OPP2::Timestamp &eventTs) {
  uint32_t event_data = eventtype & SUB_TYPE_MASK;

  // Build lights state from event data
  OPP2::Lights lights; // Copy current state to preserve seq/ts
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    lights = m_State.lights;
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] ProcessLightsChange() read timeout");
    return;
  }
  lights.left.on_target = (event_data & MASK_RED) != 0;
  lights.right.on_target = (event_data & MASK_GREEN) != 0;
  lights.left.white = (event_data & MASK_WHITE_L) != 0;
  lights.right.white = (event_data & MASK_WHITE_R) != 0;

  // Update through internal method (thread-safe, change detection, publish)
  updateLightsInternal(lights, &eventTs);

  // Blade contact: publish on transition only (QoS 0, momentary event)
  bool parry = (event_data & MASK_PARRY) != 0;
  if (parry != m_LastParryState) {
    m_LastParryState = parry;
    PublishBladeContact(parry, &eventTs);
  }
}

void Opp2Handler::uiEventTask(void *pvParam) {
  Opp2Handler *self = static_cast<Opp2Handler *>(pvParam);
  uint32_t eventtype;
  while (true) {
    if (xQueueReceive(self->m_UIEventQueue, &eventtype, portMAX_DELAY) ==
        pdTRUE)
      self->ProcessUIEvents(eventtype);
  }
}

void Opp2Handler::mqttPublishTask(void *pvParam) {
  Opp2Handler *self = static_cast<Opp2Handler *>(pvParam);
  MqttPublishRequest req;
  while (true) {
    if (xQueueReceive(self->m_MqttPublishQueue, &req, portMAX_DELAY) ==
        pdTRUE) {
      // Off opp2_ui_evt -- see Opp2Handler.h's comment on m_MqttPublishQueue.
      // Waits for a free outbox slot rather than dropping: a lost control
      // command is a missed user action, and blocking here is harmless.
      mqttClient.publishWaitForSlot(req.topic, req.qos, req.retain,
                                    req.payload, portMAX_DELAY);
    }
  }
}

void Opp2Handler::EnqueueControlPublish(const char *topic, uint8_t qos,
                                        bool retain, const char *payload) {
  if (!m_MqttPublishQueue)
    return;
  MqttPublishRequest req;
  req.qos = qos;
  req.retain = retain;
  strncpy(req.topic, topic, sizeof(req.topic) - 1);
  req.topic[sizeof(req.topic) - 1] = '\0';
  strncpy(req.payload, payload, sizeof(req.payload) - 1);
  req.payload[sizeof(req.payload) - 1] = '\0';
  // Short bounded wait, not 0 -- see RTOSSettings.h's QUEUE_DEPTH_MQTT_PUBLISH
  // comment on why dropping silently isn't acceptable here the way it is for
  // the uint32_t event queues elsewhere in this file.
  if (xQueueSend(m_MqttPublishQueue, &req, pdMS_TO_TICKS(100)) != pdTRUE) {
    ESP_LOGW(OPP2_TAG, "[OPP2] Control publish queue full, dropped: %s",
             topic);
  }
}

void Opp2Handler::ProcessUIEvents(uint32_t event) {
  // Handle UI button presses from UDPIOHandler
  // Remote control buttons update canonical state here, then notify Cyrano
  ESP_LOGD(OPP2_TAG, "ProcessUIEvents: 0x%08X", event);

  uint32_t event_data = event & SUB_TYPE_MASK;

  switch (event_data) {
  case UI_SWAP_FENCERS: {
    ESP_LOGI(OPP2_TAG, "[UI] SWAP FENCERS");

    // Snapshots for FSM sync — populated inside mutex
    uint8_t snapScoreL = 0, snapScoreR = 0;
    bool snapYcL = false, snapYcR = false;
    uint8_t snapRcL = 0, snapRcR = 0;
    Priority_t snapPrio = NO_PRIO;

    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      // Swap fencer identities
      OPP2::FencerSide tmpFencer = m_State.fencers.left;
      m_State.fencers.left = m_State.fencers.right;
      m_State.fencers.right = tmpFencer;

      // Swap scores and cards
      OPP2::ScoreState tmpScore = m_State.score.left;
      m_State.score.left = m_State.score.right;
      m_State.score.right = tmpScore;

      // Flip priority
      if (m_State.score.priority == OPP2::Priority::LEFT)
        m_State.score.priority = OPP2::Priority::RIGHT;
      else if (m_State.score.priority == OPP2::Priority::RIGHT)
        m_State.score.priority = OPP2::Priority::LEFT;

      // Swap lights
      OPP2::LightState tmpLight = m_State.lights.left;
      m_State.lights.left = m_State.lights.right;
      m_State.lights.right = tmpLight;

      // Swap UW2F (P-cards)
      OPP2::UW2FSide tmpUw2f = m_State.uw2f.left;
      m_State.uw2f.left = m_State.uw2f.right;
      m_State.uw2f.right = tmpUw2f;

      // Capture FSM sync snapshot (swapped values are now in m_State)
      snapScoreL = m_State.score.left.score;
      snapScoreR = m_State.score.right.score;
      snapYcL = m_State.score.left.yellow_card;
      snapYcR = m_State.score.right.yellow_card;
      snapRcL = m_State.score.left.red_cards;
      snapRcR = m_State.score.right.red_cards;
      switch (m_State.score.priority) {
      case OPP2::Priority::LEFT:
        snapPrio = PRIO_LEFT;
        break;
      case OPP2::Priority::RIGHT:
        snapPrio = PRIO_RIGHT;
        break;
      default:
        snapPrio = NO_PRIO;
        break;
      }

      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[SWAP] mutex timeout — swap dropped");
      break;
    }

    PublishFencers();
    PublishScore();
    PublishLights();
    PublishUW2F();
    PushCachedStatusToCyrano();
    StateChanged(EVENT_STATE_CHANGED);

    // Sync FSM so its next event doesn't overwrite the swapped canonical state
    if (m_pFSM) {
      m_pFSM->SetScoreLeft(snapScoreL);
      m_pFSM->SetScoreRight(snapScoreR);
      m_pFSM->SetYellowCardLeft(snapYcL ? 1 : 0);
      m_pFSM->SetYellowCardRight(snapYcR ? 1 : 0);
      m_pFSM->SetRedCardLeft(snapRcL);
      m_pFSM->SetRedCardRight(snapRcR);
      m_pFSM->SetPriority(snapPrio);
    }
    break;
  }

  case UI_INPUT_RESET:
    if (m_AutoDetectProtocol) {
      ESP_LOGI(OPP2_TAG, "[Protocol] Reset: releasing protocol lock (NONE)");
      m_ActiveInputProtocol = InputProtocol::NONE;
    }
    break;

  case UI_INPUT_CYRANO_NEXT:
    ESP_LOGI(OPP2_TAG, "[UI] NEXT button pressed");
    PushCachedStatusToCyrano();
    notify(EVENT_CYRANO_SEND_NEXT);
    if (mqttClient.isConnected()) {
      OPP2::Control ctrl;
      ctrl.seq = NextSeq();
      ctrl.ts = CreateTimestamp();
      ctrl.command = OPP2::Command::NEXT;
      char payloadBuf[160];
      char topicBuf[64];
      OPP2::Serializer::serialize(ctrl, payloadBuf, sizeof(payloadBuf));
      BuildTopic(OPP2::MessageType::CONTROL, topicBuf, sizeof(topicBuf));
      EnqueueControlPublish(topicBuf, 1, false, payloadBuf);
      ESP_LOGI(OPP2_TAG, "[OPP2] Queued control NEXT to %s", topicBuf);
    }
    break;

  case UI_INPUT_CYRANO_PREV:
    ESP_LOGI(OPP2_TAG, "[UI] PREV button pressed");
    PushCachedStatusToCyrano();
    notify(EVENT_CYRANO_SEND_PREV);
    if (mqttClient.isConnected()) {
      OPP2::Control ctrl;
      ctrl.seq = NextSeq();
      ctrl.ts = CreateTimestamp();
      ctrl.command = OPP2::Command::PREV;
      char payloadBuf[160];
      char topicBuf[64];
      OPP2::Serializer::serialize(ctrl, payloadBuf, sizeof(payloadBuf));
      BuildTopic(OPP2::MessageType::CONTROL, topicBuf, sizeof(topicBuf));
      EnqueueControlPublish(topicBuf, 1, false, payloadBuf);
      ESP_LOGI(OPP2_TAG, "[OPP2] Queued control PREV to %s", topicBuf);
    }
    break;

  case UI_INPUT_CYRANO_BEGIN: {
    // BEGIN (button, or remote/control BEGIN queued by
    // ProcessIncomingControl): Waiting → Halt only, without starting the
    // stopwatch; ignored in any other state (official level2.md §25.3,
    // issue #21). Before, BEGIN in F gave H with the clock running, and in
    // E it skipped ACK/NAK.
    ESP_LOGI(OPP2_TAG, "[UI] BEGIN");
    bool waiting = false;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      waiting =
          (m_State.apparatus_state.state == OPP2::ApparatusState::WAITING);
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] UI_INPUT_CYRANO_BEGIN read timeout");
      break;
    }
    if (!waiting) {
      ESP_LOGW(OPP2_TAG, "[UI] BEGIN ignored: only accepted in Waiting");
      break;
    }
    {
      OPP2::ApparatusStateMsg newState;
      newState.state = OPP2::ApparatusState::HALT;
      updateApparatusStateInternal(newState); // push + notify + send INFO
    }
    notify(
        EVENT_CYRANO_STATE_UNLOCKED); // Unlock FSM (separate from state change)
    break;
  }

  case UI_INPUT_CYRANO_END: {
    ESP_LOGI(OPP2_TAG, "[UI] END button pressed");
    OPP2::ApparatusState currentState;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      currentState = m_State.apparatus_state.state;
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] UI_INPUT_CYRANO_END read timeout");
      break;
    }
    if (currentState != OPP2::ApparatusState::HALT &&
        currentState != OPP2::ApparatusState::ENDING) {
      // END is only accepted in H (level2.md §25.3). Ignored in:
      //  - W: after a reboot the referee presses BEGIN first (W→H), then END.
      //  - F/P: the referee stops the stopwatch first. This keeps the
      //    stopwatch stopped in E, so NAK→H is always consistent, and an
      //    accidental END while fencing never reaches the software.
      // In E, END is accepted as a resend: no state change, END control
      // published again (lost ACK/NAK recovery).
      ESP_LOGW(OPP2_TAG, "[UI] END ignored in state %d — only accepted in H",
               static_cast<int>(currentState));
      break;
    }
    {
      OPP2::ApparatusStateMsg newState;
      newState.state = OPP2::ApparatusState::ENDING;
      updateApparatusStateInternal(newState); // push + notify + send INFO
    }
    if (mqttClient.isConnected()) {
      OPP2::Control ctrl;
      ctrl.seq = NextSeq();
      ctrl.ts = CreateTimestamp();
      ctrl.command = OPP2::Command::END;
      char payloadBuf[160];
      char topicBuf[64];
      OPP2::Serializer::serialize(ctrl, payloadBuf, sizeof(payloadBuf));
      BuildTopic(OPP2::MessageType::CONTROL, topicBuf, sizeof(topicBuf));
      EnqueueControlPublish(topicBuf, 1, false, payloadBuf);
      ESP_LOGI(OPP2_TAG, "[OPP2] Queued control END to %s", topicBuf);
    }
    break;
  }

  default:
    // Other UI events not handled here
    break;
  }
}

// ── MQTT Message Processing ─────────────────────────────────────────────────

void Opp2Handler::ProcessIncomingMessage(const char *topic, const char *payload,
                                         unsigned int length) {
  ESP_LOGI(OPP2_TAG, "[OPP2] Received MQTT message on topic: %s (%u bytes)",
           topic, length);

  // Use the OPP2 Dispatcher to parse, deserialize, and route the message
  OPP2::DispatchResult result = m_Dispatcher.dispatch(topic, payload, length);

  switch (result) {
  case OPP2::DispatchResult::OK:
    ESP_LOGD(OPP2_TAG, "[OPP2] Message dispatched successfully");
    break;
  case OPP2::DispatchResult::UNKNOWN_TOPIC:
    ESP_LOGW(OPP2_TAG, "[OPP2] Unknown topic format: %s", topic);
    break;
  case OPP2::DispatchResult::DESERIALIZE_ERROR:
    ESP_LOGE(OPP2_TAG, "[OPP2] Failed to deserialize payload: error=%d",
             static_cast<int>(m_Dispatcher.lastDeserializeError()));
    ESP_LOGE(OPP2_TAG, "[OPP2] Payload: %.*s", length, payload);
    break;
  case OPP2::DispatchResult::NO_CALLBACK:
    ESP_LOGD(OPP2_TAG, "[OPP2] No callback registered for this message type");
    break;
  case OPP2::DispatchResult::UNKNOWN_TYPE:
    ESP_LOGD(OPP2_TAG, "[OPP2] Unknown message type (future version?)");
    break;
  default:
    ESP_LOGW(OPP2_TAG, "[OPP2] Unexpected dispatch result: %d",
             static_cast<int>(result));
    break;
  }
}

void Opp2Handler::ProcessBootRecovery(const char *topic, const char *payload,
                                      unsigned int length) {
  // Called only during the 1000ms boot recovery window (first MQTT connect).
  // Deserializes retained apparatus messages directly into m_State without
  // triggering publish or observer notifications.  State is published once,
  // in bulk, when the window closes.
  //
  // Note: FSM is NOT synced here — the apparatus was rebooted, so button
  // behaviour will be as if in W regardless of restored bout state.  This is
  // acceptable: restored display state gives the referee a reference; a spare
  // unit or manual referee action handles the rest.

  OPP2::Topic parsedTopic;
  if (!OPP2::TopicParser::parse(topic, parsedTopic)) {
    ESP_LOGW(OPP2_TAG, "[Boot] Unparseable topic: %s", topic);
    return;
  }

  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) != pdTRUE) {
    ESP_LOGW(OPP2_TAG, "[Boot] Mutex timeout during recovery");
    return;
  }

  switch (parsedTopic.message_type) {
  case OPP2::MessageType::SCORE: {
    OPP2::Score msg;
    if (OPP2::Deserializer::deserialize(payload, length, msg) ==
        OPP2::DeserializeError::OK) {
      m_State.score = msg;
      ESP_LOGI(OPP2_TAG, "[Boot] Restored score L=%d R=%d", msg.left.score,
               msg.right.score);
    }
    break;
  }
  case OPP2::MessageType::LIGHTS: {
    // Lights are transient hit state — not valid after a reboot. The FSM
    // resets to no-hit on every power cycle, so we always start with
    // lights off regardless of what the broker retained. Skipped.
    ESP_LOGI(OPP2_TAG,
             "[Boot] Skipping retained lights — always off after reboot");
    break;
  }
  case OPP2::MessageType::APPARATUS_STATE: {
    OPP2::ApparatusStateMsg msg;
    if (OPP2::Deserializer::deserialize(payload, length, msg) ==
        OPP2::DeserializeError::OK) {
      // Always revert to W after a reboot. The FSM starts fresh regardless of
      // broker state, and external updates (NEXT/PREV/DISP) are only accepted
      // in W. Score/lights/fencers are restored as a display reference; the
      // referee presses BEGIN to start or re-confirm the match.
      if (msg.state != OPP2::ApparatusState::WAITING) {
        ESP_LOGW(
            OPP2_TAG,
            "[Boot] Restored state=%d: reverting to W (FSM reset on reboot)",
            static_cast<int>(msg.state));
      }
      msg.state = OPP2::ApparatusState::WAITING;
      m_State.apparatus_state = msg;
    }
    break;
  }
  case OPP2::MessageType::CLOCK: {
    OPP2::Clock msg;
    if (OPP2::Deserializer::deserialize(payload, length, msg) ==
        OPP2::DeserializeError::OK) {
      msg.running = false; // timer is always stopped after a reboot
      m_State.clock = msg;
      ESP_LOGI(OPP2_TAG, "[Boot] Restored clock: %ums (stopped)", msg.time_ms);
    }
    break;
  }
  case OPP2::MessageType::UW2F: {
    OPP2::UW2F msg;
    if (OPP2::Deserializer::deserialize(payload, length, msg) ==
        OPP2::DeserializeError::OK) {
      m_State.uw2f = msg;
      ESP_LOGI(OPP2_TAG, "[Boot] Restored UW2F L_P=%d R_P=%d", msg.left.p_card,
               msg.right.p_card);
    }
    break;
  }
  case OPP2::MessageType::FENCERS: {
    OPP2::Fencers msg;
    if (OPP2::Deserializer::deserialize(payload, length, msg) ==
        OPP2::DeserializeError::OK) {
      m_State.fencers = msg;
      ESP_LOGI(OPP2_TAG, "[Boot] Restored fencers L:%s R:%s",
               msg.left.fencer.name, msg.right.fencer.name);
    }
    break;
  }
  case OPP2::MessageType::MATCH: {
    OPP2::Match msg;
    if (OPP2::Deserializer::deserialize(payload, length, msg) ==
        OPP2::DeserializeError::OK) {
      m_State.match = msg;
      ESP_LOGI(OPP2_TAG, "[Boot] Restored match weapon=%d round=%d",
               static_cast<int>(msg.weapon), msg.round);
    }
    break;
  }
  default:
    // connection: LWT-managed, not restored here.
    // apparatus/fencers and apparatus/match are retained and handled above.
    // software/fencers and software/match are NOT retained per §4.5 — CMS
    // re-pushes on reconnect.
    break;
  }

  xSemaphoreGiveRecursive(m_StateMutex);
}

void Opp2Handler::ProcessIncomingControl(const OPP2::Control &msg) {
  ESP_LOGI(OPP2_TAG, "[OPP2] ProcessIncomingControl: command=%d",
           static_cast<int>(msg.command));

  // Handle control commands similar to CyranoHandler's DISP/ACK/NAK handling
  switch (msg.command) {
  case OPP2::Command::ACK:
    ESP_LOGI(OPP2_TAG, "[OPP2] ACK received");
    ProcessCyranoACK(); // E → W (ignored unless ENDING)
    break;

  case OPP2::Command::NAK:
    // Software rejected the END - same handling as a Cyrano NAK
    ESP_LOGI(OPP2_TAG, "[OPP2] NAK received");
    ProcessCyranoNAK(); // E → H (ignored unless ENDING)
    break;

  case OPP2::Command::BEGIN:
    // Remote control BEGIN: exactly the BEGIN button (Waiting → Halt only;
    // level2.md §25.3, issue #21). Queued to the UI event task, the same
    // path a button press takes.
    ESP_LOGI(OPP2_TAG, "[OPP2] BEGIN command (remote control)");
    update((UDPIOHandler *)nullptr, EVENT_UI_INPUT | UI_INPUT_CYRANO_BEGIN);
    break;

  case OPP2::Command::HALT:
    // Remote control HALT: stop the stopwatch, as the stop button. The FSM
    // decides (F → H; during a break the bout state stays P; no effect when
    // the clock is already stopped). level2.md §25.3, issue #21.
    ESP_LOGI(OPP2_TAG, "[OPP2] HALT command (remote control)");
    if (m_pFSM)
      m_pFSM->update((UDPIOHandler *)nullptr,
                     EVENT_UI_INPUT | UI_INPUT_STOP_TIMER);
    break;

  case OPP2::Command::RESET:
    // Remote control: reset machine
    ESP_LOGI(OPP2_TAG, "[OPP2] RESET command (remote control)");
    // TODO: Map to appropriate FencingStateMachine event
    // notify(EVENT_UI_INPUT | UI_INPUT_RESET);
    break;

  case OPP2::Command::VALIDATE:
    // Remote control: validate/confirm hit
    ESP_LOGI(OPP2_TAG, "[OPP2] VALIDATE command (remote control)");
    // TODO: Implement if needed for remote hit validation
    break;

  case OPP2::Command::VIDEO_REVIEW_GRANTED:
    ESP_LOGI(OPP2_TAG, "[OPP2] Video review GRANTED");
    // TODO: Update state machine or display
    break;

  case OPP2::Command::VIDEO_REVIEW_DENIED:
    ESP_LOGI(OPP2_TAG, "[OPP2] Video review DENIED");
    // TODO: Update state machine or display
    break;

  default:
    ESP_LOGW(OPP2_TAG, "[OPP2] Unhandled control command: %d",
             static_cast<int>(msg.command));
    break;
  }
}

// Returns true if the current apparatus state is ENDING. ACK and NAK are only
// valid in ENDING (level2.md §25.8); a late or duplicate one must not change state.
static bool isEnding(SemaphoreHandle_t mutex, const OPP2::SystemState &state,
                     const char *who) {
  bool ending = false;
  if (xSemaphoreTakeRecursive(mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    ending = (state.apparatus_state.state == OPP2::ApparatusState::ENDING);
    xSemaphoreGiveRecursive(mutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] %s state read timeout", who);
  }
  return ending;
}

void Opp2Handler::ProcessCyranoACK() {
  if (!isEnding(m_StateMutex, m_State, "ACK")) {
    ESP_LOGW(OPP2_TAG, "[ACK] ignored - apparatus not in ENDING state");
    return;
  }
  OPP2::ApparatusStateMsg waiting;
  waiting.state = OPP2::ApparatusState::WAITING;
  updateApparatusStateInternal(waiting); // push + notify + send INFO
  ClearIdentifyingData();
}

void Opp2Handler::ProcessCyranoNAK() {
  if (!isEnding(m_StateMutex, m_State, "NAK")) {
    ESP_LOGW(OPP2_TAG, "[NAK] ignored - apparatus not in ENDING state");
    return;
  }
  // E → H: the software refused the END. The timer is stopped; the referee
  // corrects the result and presses END again, or restarts the timer.
  // The INFO sent by this transition reports H, so the software has nothing
  // left to refuse (no INFO/NAK ping-pong - issue #10).
  ESP_LOGI(OPP2_TAG, "[NAK] END refused - returning to HALT");
  OPP2::ApparatusStateMsg halt;
  halt.state = OPP2::ApparatusState::HALT;
  updateApparatusStateInternal(halt); // publish + push + notify + send INFO
  notify(EVENT_CYRANO_STATE_NAK);     // hook for an "Incorrect END" display
}

void Opp2Handler::ClearIdentifyingData() {
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    m_State.fencers = OPP2::Fencers{};
    // Clear only the bout-identifying match fields. weapon, type, phase_type
    // and round describe the apparatus itself, and UNKNOWN is not
    // serializable (the serializer rejects it), so resetting the whole
    // struct stopped apparatus/match from being published and dropped the
    // weapon from canonical state. (Issue #23)
    OPP2::Match cleared;
    cleared.weapon = m_State.match.weapon;
    cleared.type = m_State.match.type;
    cleared.phase_type = m_State.match.phase_type;
    cleared.round = m_State.match.round;
    cleared.periods = m_State.match.periods;
    m_State.match = cleared;
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] ClearIdentifyingData() timeout");
    return;
  }
  ESP_LOGI(OPP2_TAG, "[ACK] Cleared fencer/match identifying data");
  PublishFencers();
  PublishMatch();
  PushCachedStatusToCyrano();
  notify(EVENT_CYRANO_SEND_INFO);
}

// Converts an EVENT_TIMER word (minutes/seconds/centiseconds) to milliseconds.
// centiseconds == 100 is FencingTimer's "top of second" sentinel; treat as 0
static uint32_t TimerEventToMs(uint32_t eventtype) {
  mix_t TimeInfo;
  TimeInfo.theDWord = eventtype & DATA_24BIT_MASK;
  uint32_t minutes = TimeInfo.theBytes[2];
  uint32_t seconds = TimeInfo.theBytes[1];
  uint32_t centiseconds = TimeInfo.theBytes[0];
  if (centiseconds > 99)
    centiseconds = 0;
  return (minutes * 60000) + (seconds * 1000) + (centiseconds * 10);
}

void Opp2Handler::update(FencingStateMachine *subject, uint32_t eventtype) {

  uint32_t event_data = eventtype & SUB_TYPE_MASK;
  uint32_t maineventtype = eventtype & MAIN_TYPE_MASK;
  bool bTransmit = true;

  ESP_LOGD(OPP2_TAG, "Received event: 0x%08X (main: 0x%08X, data: 0x%08X)",
           eventtype, maineventtype, event_data);

  switch (maineventtype) {

  case EVENT_LIGHTS: {
    // The FSM forwards lights from its 10 ms loop, and other observers may
    // run first -- back-date ts to when the sensor reported the change.
    OPP2::Timestamp eventTs = CreateTimestamp();
    uint32_t ageMs =
        ((uint32_t)esp_timer_get_time() - subject->GetLightsEventUs()) / 1000;
    if (ageMs < 1000 && eventTs.value >= ageMs)
      eventTs.value -= ageMs;
    ProcessLightsChange(eventtype, eventTs);
    bTransmit = false; // Already published in ProcessLightsChange
    break;
  }

  case EVENT_WEAPON:
    ESP_LOGI(OPP2_TAG, "EVENT_WEAPON received: event_data=0x%08X", event_data);
    {
      OPP2::Match match;
      if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        match = m_State.match; // Copy current state
        xSemaphoreGiveRecursive(m_StateMutex);
      } else {
        ESP_LOGW(OPP2_TAG, "[MUTEX] EVENT_WEAPON read timeout");
        bTransmit = false;
        break;
      }
      ESP_LOGI(OPP2_TAG, "Weapon BEFORE update: %d",
               static_cast<int>(match.weapon));
      switch (event_data) {
      case WEAPON_MASK_EPEE:
        match.weapon = OPP2::Weapon::EPEE;
        break;
      case WEAPON_MASK_SABRE:
        match.weapon = OPP2::Weapon::SABRE;
        break;
      case WEAPON_MASK_FOIL:
        match.weapon = OPP2::Weapon::FOIL;
        break;
      default:
        // Unknown weapon mask - keep current valid weapon
        ESP_LOGW(OPP2_TAG,
                 "Unknown weapon mask: 0x%08X - keeping current weapon",
                 event_data);
        bTransmit = false; // Don't publish for unknown weapon
        break;
      }
      if (bTransmit) {
        ESP_LOGI(OPP2_TAG, "Weapon AFTER update: %d",
                 static_cast<int>(match.weapon));
        updateMatchInternal(match);
      }
    }
    bTransmit = false;
    break;

  case EVENT_SCORE_LEFT: {
    OPP2::Score score;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      score = m_State.score; // Copy current state
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] EVENT_SCORE_LEFT read timeout");
      bTransmit = false;
      break;
    }
    score.left.score = event_data;
    updateScoreInternal(score);
  }
    bTransmit = false;
    break;

  case EVENT_SCORE_RIGHT: {
    OPP2::Score score;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      score = m_State.score; // Copy current state
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] EVENT_SCORE_RIGHT read timeout");
      bTransmit = false;
      break;
    }
    score.right.score = event_data;
    updateScoreInternal(score);
  }
    bTransmit = false;
    break;

  case EVENT_TIMER_STATE:
    // Update running state
    {
      OPP2::Clock clock;
      OPP2::ApparatusStateMsg apparatusState;
      if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        clock = m_State.clock; // Copy current state
        apparatusState = m_State.apparatus_state;
        xSemaphoreGiveRecursive(m_StateMutex);
      } else {
        ESP_LOGW(OPP2_TAG, "[MUTEX] EVENT_TIMER_STATE read timeout");
        bTransmit = false;
        break;
      }
      // m_State.clock.time_ms is only refreshed by the ~1 Hz throttled
      // EVENT_TIMER publishes, so it can be up to a second stale here. Read
      // the live timer so start/stop messages carry the actual value.
      clock.time_ms = TimerEventToMs(subject->MakeTimerEvent());

      clock.running = (eventtype & DATA_24BIT_MASK) != 0;
      if (apparatusState.state != OPP2::ApparatusState::ENDING &&
          apparatusState.state != OPP2::ApparatusState::WAITING) {
        // Pause is the break between periods, whether or not the break
        // clock runs (official level2.md §25.1, issue #14). Otherwise the
        // stopwatch decides: running -> Fencing, stopped -> Halt.
        if (subject->GetTimerstate() == BREAK)
          apparatusState.state = OPP2::ApparatusState::PAUSE;
        else if (clock.running)
          apparatusState.state = OPP2::ApparatusState::FENCING;
        else
          apparatusState.state = OPP2::ApparatusState::HALT;
        updateApparatusStateInternal(
            apparatusState); // push + notify + send INFO (only if changed)
      }
      updateClockInternal(clock);
    }
    bTransmit = false;
    break;

  case EVENT_TIMER: {
    // Throttle clock updates to approximately 1 Hz, but always publish the
    // transition to zero (checked before the throttle, or expiry is dropped)
    uint32_t now = millis();
    if (event_data) {
      if (now < m_TimeToShowClock) {
        bTransmit = false;
        break;
      }
      if (m_TimeToShowClock > 0 && (now - m_TimeToShowClock) < 1000) {
        m_TimeToShowClock += 1000;
      } else {
        m_TimeToShowClock = now + 900;
      }
    }

    OPP2::Clock clock;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      clock = m_State.clock; // Copy current state
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] EVENT_TIMER read timeout");
      bTransmit = false;
      break;
    }
    clock.time_ms = TimerEventToMs(eventtype);
    updateClockInternal(clock);
    bTransmit = false;
    break;
  }

  case EVENT_ROUND: {
    uint8_t currentRound = event_data & DATA_BYTE0_MASK;
    uint8_t nrOfRounds = (event_data & DATA_BYTE1_MASK) >> 8;

    OPP2::Match match;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      match = m_State.match; // Copy current state
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] EVENT_ROUND read timeout");
      bTransmit = false;
      break;
    }
    match.round = currentRound;

    // Values from the CMS take precedence over the box's guess (official
    // level2.md §16). The FSM's number of periods equals match.periods
    // when the format came from the CMS (SetMatchFormat()) or from an
    // earlier EVENT_ROUND. A difference means the referee changed the format
    // with the round button: then the box's format replaces the old one.
    // Otherwise only fields still unknown are derived.
    bool formatFromBox = (nrOfRounds != match.periods);
    if (formatFromBox)
      match.periods = nrOfRounds;

    OPP2::PhaseType derivedPhase = OPP2::PhaseType::UNKNOWN;
    OPP2::MatchType derivedType = OPP2::MatchType::UNKNOWN;
    if (subject->IsTeamMatch()) {
      derivedPhase = OPP2::PhaseType::DE; // Teams are typically DE format
      derivedType = OPP2::MatchType::TEAM;
    } else if (nrOfRounds == 1) {
      derivedPhase = OPP2::PhaseType::POOL; // Pools: 1 period
      derivedType = OPP2::MatchType::INDIVIDUAL;
    } else if (nrOfRounds == 2 || nrOfRounds == 3) {
      derivedPhase = OPP2::PhaseType::DE; // Direct elimination: 2 or 3
      derivedType = OPP2::MatchType::INDIVIDUAL;
    }
    if (derivedType != OPP2::MatchType::UNKNOWN &&
        (formatFromBox || match.type == OPP2::MatchType::UNKNOWN))
      match.type = derivedType;
    if (derivedPhase != OPP2::PhaseType::UNKNOWN &&
        (formatFromBox || match.phase_type == OPP2::PhaseType::UNKNOWN))
      match.phase_type = derivedPhase;

    ESP_LOGI(OPP2_TAG, "EVENT_ROUND: round=%d/%d, phase_type=%d, type=%d",
             currentRound, nrOfRounds, static_cast<int>(match.phase_type),
             static_cast<int>(match.type));

    updateMatchInternal(match);
    bTransmit = false;
    break;
  }

  case EVENT_YELLOW_CARD_LEFT: {
    OPP2::Score score;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      score = m_State.score; // Copy current state
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] EVENT_YELLOW_CARD_LEFT read timeout");
      bTransmit = false;
      break;
    }
    score.left.yellow_card = (event_data > 0);
    updateScoreInternal(score);
  }
    bTransmit = false;
    break;

  case EVENT_YELLOW_CARD_RIGHT: {
    OPP2::Score score;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      score = m_State.score; // Copy current state
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] EVENT_YELLOW_CARD_RIGHT read timeout");
      bTransmit = false;
      break;
    }
    score.right.yellow_card = (event_data > 0);
    updateScoreInternal(score);
  }
    bTransmit = false;
    break;

  case EVENT_RED_CARD_LEFT: {
    OPP2::Score score;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      score = m_State.score; // Copy current state
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] EVENT_RED_CARD_LEFT read timeout");
      bTransmit = false;
      break;
    }
    score.left.red_cards = event_data;
    updateScoreInternal(score);
  }
    bTransmit = false;
    break;

  case EVENT_RED_CARD_RIGHT: {
    OPP2::Score score;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      score = m_State.score; // Copy current state
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] EVENT_RED_CARD_RIGHT read timeout");
      bTransmit = false;
      break;
    }
    score.right.red_cards = event_data;
    updateScoreInternal(score);
  }
    bTransmit = false;
    break;

  case EVENT_BLACK_CARD_LEFT: {
    OPP2::Score score;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      score = m_State.score; // Copy current state
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] EVENT_BLACK_CARD_LEFT read timeout");
      bTransmit = false;
      break;
    }
    score.left.black_card = (event_data != 0);
    // The black card excludes the fencer who received it (issue #1: this
    // set the opposite side's status).
    if (event_data) {
      score.left.status = OPP2::FencerStatus::EXCLUSION;
    } else {
      score.left.status = OPP2::FencerStatus::UNDEFINED;
    }
    updateScoreInternal(score);
  }
    bTransmit = false;
    break;

  case EVENT_BLACK_CARD_RIGHT: {
    OPP2::Score score;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      score = m_State.score; // Copy current state
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] EVENT_BLACK_CARD_RIGHT read timeout");
      bTransmit = false;
      break;
    }
    score.right.black_card = (event_data != 0);
    // The black card excludes the fencer who received it (issue #1).
    if (event_data) {
      score.right.status = OPP2::FencerStatus::EXCLUSION;
    } else {
      score.right.status = OPP2::FencerStatus::UNDEFINED;
    }
    updateScoreInternal(score);
  }
    bTransmit = false;
    break;

  case EVENT_P_CARD: {
    mix_t PCardInfo;
    PCardInfo.theDWord = eventtype & DATA_24BIT_MASK;
    OPP2::UW2F uw2f;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      uw2f = m_State.uw2f; // Copy current state
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] EVENT_P_CARD read timeout");
      bTransmit = false;
      break;
    }
    uw2f.right.p_card = PCardInfo.theBytes[1];
    uw2f.left.p_card = PCardInfo.theBytes[0];
    updateUW2FInternal(uw2f);
    bTransmit = false;
    break;
  }

  case EVENT_PRIO: {
    OPP2::Score score;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      score = m_State.score; // Copy current state
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] EVENT_PRIO read timeout");
      bTransmit = false;
      break;
    }
    switch (event_data) {
    case 2:
      score.priority = OPP2::Priority::RIGHT;
      break;
    case 1:
      score.priority = OPP2::Priority::LEFT;
      break;
    default:
      score.priority = OPP2::Priority::NONE;
    }
    updateScoreInternal(score);
  }
    bTransmit = false;
    break;

  case EVENT_UW2F_TIMER: {
    // Extract UW2F timer value
    mix_t TimeInfo;
    TimeInfo.theDWord = eventtype & DATA_24BIT_MASK;
    uint32_t minutes = TimeInfo.theBytes[2];
    uint32_t seconds = TimeInfo.theBytes[1];
    uint32_t centiseconds = TimeInfo.theBytes[0];

    OPP2::UW2F uw2f;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      uw2f = m_State.uw2f; // Copy current state
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] EVENT_UW2F_TIMER read timeout");
      bTransmit = false;
      break;
    }
    uw2f.time_ms = (minutes * 60000) + (seconds * 1000) + (centiseconds * 10);
    updateUW2FInternal(uw2f);
    bTransmit = false;
    break;
  }

  default:
    bTransmit = false;
  }
  (void)bTransmit;
}

// ── Connection Management ───────────────────────────────────────────────────

void Opp2Handler::CheckConnection() {
  if (WiFi.status() != WL_CONNECTED) {
    if (m_bWifiConnected) {
      ESP_LOGW(OPP2_TAG, "[OPP2] WiFi disconnected");
      m_bWifiConnected = false;
      m_bConnected = false;
      m_bConnectionAttempted = false;
    }
    return;
  }

  if (!m_bWifiConnected) {
    ESP_LOGI(OPP2_TAG, "[OPP2] WiFi connected");
    m_bWifiConnected = true;
  }

  // Tier A (docs/level2.md §30.5): if a certificate was granted since the last
  // tick, this is the safe place (main loop task, not the MQTT client's own
  // task) to actually stop/reconnect the client onto mTLS. No-op most ticks.
  TierAProvisioning::getInstance().ApplyReconnectIfPending();

  NotPairedNotice::SetContext(
      m_ActiveInputProtocol == InputProtocol::CYRANO,
      m_State.apparatus_state.state == OPP2::ApparatusState::WAITING &&
          !m_State.clock.running);

  // ── Start MQTT connection (now owned by Opp2Handler) ─────────────────
  if (!mqttClient.isConnected() && !m_bConnectionAttempted) {
    // Tier A (docs/level2.md §30.5): if this device already holds a granted
    // certificate, switch to mTLS on 8883 before connecting. A
    // never-provisioned device has nothing stored, so this is a no-op and boot
    // proceeds exactly as before (anonymous, whatever port/credentials
    // CyranoHandler::Begin() set).
    if (TierAProvisioning::getInstance().HasCertificate()) {
      ESP_LOGI(OPP2_TAG,
               "[OPP2] Tier A certificate present — connecting via mTLS");
      TierAProvisioning::getInstance().LoadStoredCertsIntoClient();
    }

    ESP_LOGI(OPP2_TAG, "[OPP2] *** Starting MQTT connection to broker ***");
    ESP_LOGI(OPP2_TAG,
             "[OPP2] *** Will subscribe to openpiste/%s/software and "
             "openpiste/%s/remote ***",
             m_State.piste_id, m_State.piste_id);
    mqttClient.begin();
    m_bConnectionAttempted = true;
  }

  if (mqttClient.isConnected() && !m_bConnected) {
    m_bConnected = true;

    if (s_bFirstConnect) {
      // First boot: subscribe to our own retained apparatus topics so the
      // broker delivers last-known state back to us.  ProcessBootRecovery()
      // will write them into m_State.  We publish nothing until the window
      // closes.
      s_bBootRecoveryActive = true;
      s_BootRecoveryStartMs = millis();
      char topicBuf[80];
      for (const BootRecoveryTopic &t : kBootRecoveryTopics) {
        snprintf(topicBuf, sizeof(topicBuf), "openpiste/%s/apparatus/%s",
                 m_State.piste_id, t.suffix);
        mqttClient.subscribe(topicBuf, t.qos);
      }
      ESP_LOGI(OPP2_TAG, "[OPP2] Boot recovery: subscribed to retained "
                         "apparatus topics, holding 1000ms");
    } else {
      // WiFi glitch reconnect — RAM state is valid; republish it.
      ESP_LOGI(OPP2_TAG,
               "[OPP2] MQTT reconnect: republishing RAM state for piste %s",
               m_State.piste_id);
      PublishConnection(true);
      PublishApparatusState();
      PublishScore();
      PublishLights();
      PublishClock();
      PublishUW2F();
      PublishMatch();
      PublishFencers();
    }

  } else if (!mqttClient.isConnected() && m_bConnected) {
    // Lost connection
    ESP_LOGW(OPP2_TAG, "[OPP2] MQTT connection lost");
    m_bConnected = false;
    // The CMS may restart while we're away; the retained software/connection
    // delivered on reconnect then counts as "software came online" again.
    s_bSoftwareOnline = false;
    s_bSoftwareOnlinePending = false;
    m_bConnectionAttempted = false;
  } else if (!mqttClient.isConnected() && !m_bConnected) {
    // Still not connected
    static uint32_t lastLogTime = 0;
    if (millis() - lastLogTime > 5000) {
      ESP_LOGD(OPP2_TAG, "[OPP2] Waiting for MQTT connection...");
      lastLogTime = millis();
    }
  }

  // Close the boot recovery window after 1000ms and publish restored state.
  if (s_bBootRecoveryActive && (millis() - s_BootRecoveryStartMs >= 1000)) {
    s_bBootRecoveryActive = false;
    s_bFirstConnect = false;

    // Recovery is done -- stop receiving our own publishes back. Retained
    // messages are delivered right after SUBACK, well inside the 1000 ms
    // window; anything arriving later is dropped by OnMqttMessageStatic()
    // anyway. If the link dropped meanwhile, unsubscribe() is a no-op and
    // the clean-session reconnect never re-adds these.
    {
      char topicBuf[80];
      for (const BootRecoveryTopic &t : kBootRecoveryTopics) {
        snprintf(topicBuf, sizeof(topicBuf), "openpiste/%s/apparatus/%s",
                 m_State.piste_id, t.suffix);
        mqttClient.unsubscribe(topicBuf);
      }
    }

    // Snapshot everything needed for the log line + FSM sync under the
    // mutex, then act on the snapshot below (avoids ~15 individual
    // unguarded m_State reads racing a concurrent writer during this
    // window, e.g. a button press or an early DISP right as recovery closes).
    OPP2::Score snapScore;
    OPP2::Fencers snapFencers;
    OPP2::Match snapMatch;
    OPP2::Clock snapClock;
    OPP2::UW2F snapUw2f;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      snapScore = m_State.score;
      snapFencers = m_State.fencers;
      snapMatch = m_State.match;
      snapClock = m_State.clock;
      snapUw2f = m_State.uw2f;
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] Boot recovery close read timeout");
      return;
    }

    ESP_LOGI(
        OPP2_TAG,
        "[OPP2] Boot recovery complete — state=W score=%d:%d fencers L:%s R:%s",
        snapScore.left.score, snapScore.right.score,
        snapFencers.left.fencer.name, snapFencers.right.fencer.name);
    // Sync FSM from restored state so all FSM observers (FPA422, LED strip,
    // TimeScoreDisplay) receive the correct values on the next FSM tick.
    if (m_pFSM) {
      weapon_t snapWeapon = UNKNOWN;
      switch (snapMatch.weapon) {
      case OPP2::Weapon::EPEE:
        snapWeapon = EPEE;
        break;
      case OPP2::Weapon::FOIL:
        snapWeapon = FOIL;
        break;
      case OPP2::Weapon::SABRE:
        snapWeapon = SABRE;
        break;
      default:
        break;
      }
      m_pFSM->SetScoreLeft(snapScore.left.score);
      m_pFSM->SetScoreRight(snapScore.right.score);
      m_pFSM->SetYellowCardLeft(snapScore.left.yellow_card ? 1 : 0);
      m_pFSM->SetYellowCardRight(snapScore.right.yellow_card ? 1 : 0);
      m_pFSM->SetRedCardLeft(snapScore.left.red_cards);
      m_pFSM->SetRedCardRight(snapScore.right.red_cards);
      m_pFSM->SetClockFromMs(snapClock.time_ms);
      if (snapWeapon != UNKNOWN)
        m_pFSM->SetMachineWeapon(snapWeapon);
      m_pFSM->SetUW2FSecondsFromMs(snapUw2f.time_ms);
      m_pFSM->SetPCardLeft(snapUw2f.left.p_card);
      m_pFSM->SetPCardRight(snapUw2f.right.p_card);
      // Restore the match format (round, number of periods) as well, so the
      // next EVENT_ROUND doesn't overwrite it with the box's own setting.
      if (snapMatch.periods > 0)
        m_pFSM->SetMatchFormat(snapMatch.periods,
                               snapMatch.type == OPP2::MatchType::TEAM,
                               snapMatch.round);
      // FSM setters only set m_StateChanged/m_WeaponChanged flags; the tick
      // emits score/card/timer events only inline, not from those flags.
      // Explicitly broadcast so WS2812B and TimeScoreDisplay update now.
      m_pFSM->StateChanged(EVENT_SCORE_LEFT | snapScore.left.score);
      m_pFSM->StateChanged(EVENT_SCORE_RIGHT | snapScore.right.score);
      m_pFSM->StateChanged(EVENT_YELLOW_CARD_LEFT |
                           (snapScore.left.yellow_card ? 1 : 0));
      m_pFSM->StateChanged(EVENT_YELLOW_CARD_RIGHT |
                           (snapScore.right.yellow_card ? 1 : 0));
      m_pFSM->StateChanged(EVENT_RED_CARD_LEFT | snapScore.left.red_cards);
      m_pFSM->StateChanged(EVENT_RED_CARD_RIGHT | snapScore.right.red_cards);
      m_pFSM->StateChanged(EVENT_P_CARD | snapUw2f.left.p_card |
                           (snapUw2f.right.p_card << 8));
      m_pFSM->StateChanged(m_pFSM->MakeTimerEvent());
      uint32_t uw2fSec = snapUw2f.time_ms / 1000;
      m_pFSM->StateChanged(EVENT_UW2F_TIMER | (uw2fSec / 60) << 16 |
                           (uw2fSec % 60) << 8);
    }
    // Publish recovered state to broker.
    PublishConnection(true);
    PublishApparatusState();
    PublishScore();
    PublishLights();
    PublishMatch();
    PublishFencers();
    PushCachedStatusToCyrano();
    notify(EVENT_CYRANO_STATE_W);
    notify(EVENT_CYRANO_SEND_INFO);
  }

  // Software came online (official level2.md §25.3, issue #19): publish all
  // current state topics in full; in Waiting with no match loaded, also ask
  // for one with apparatus/control NEXT. Deferred until the boot recovery
  // window has closed, so a match restored from the broker counts as loaded.
  if (s_bSoftwareOnlinePending && !s_bBootRecoveryActive &&
      mqttClient.isConnected()) {
    s_bSoftwareOnlinePending = false;

    bool waiting = false, matchLoaded = true;
    if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      waiting = (m_State.apparatus_state.state ==
                 OPP2::ApparatusState::WAITING);
      const OPP2::Fencers &f = m_State.fencers;
      matchLoaded = f.left.fencer.id[0] || f.left.fencer.name[0] ||
                    f.right.fencer.id[0] || f.right.fencer.name[0];
      xSemaphoreGiveRecursive(m_StateMutex);
    } else {
      ESP_LOGW(OPP2_TAG, "[MUTEX] software online: state read timeout");
    }

    ESP_LOGI(OPP2_TAG, "[OPP2] Software online: republishing state");
    PublishApparatusState();
    PublishScore();
    PublishLights();
    PublishClock();
    PublishUW2F();
    PublishMatch();
    PublishFencers();

    // Not while a Cyrano CMS owns the piste: the NEXT would go to an OPP2
    // CMS that isn't driving this bout. Read-only check; isProtocolAllowed()
    // would lock the protocol to OPP2 as a side effect.
    bool cyranoOwns = m_AutoDetectProtocol
                          ? (m_ActiveInputProtocol == InputProtocol::CYRANO)
                          : (m_ActiveInputProtocol != InputProtocol::OPP2);
    if (waiting && !matchLoaded && !cyranoOwns) {
      OPP2::Control ctrl;
      ctrl.seq = NextSeq();
      ctrl.ts = CreateTimestamp();
      ctrl.command = OPP2::Command::NEXT;
      char payloadBuf[160];
      char topicBuf[64];
      OPP2::Serializer::serialize(ctrl, payloadBuf, sizeof(payloadBuf));
      BuildTopic(OPP2::MessageType::CONTROL, topicBuf, sizeof(topicBuf));
      EnqueueControlPublish(topicBuf, 1, false, payloadBuf);
      ESP_LOGI(OPP2_TAG, "[OPP2] No match loaded: queued control NEXT to %s",
               topicBuf);
    }
  }
}

// ────────────────────────────────────────────────────────────────────────────
// ZERO-COPY Cyrano Update (Phase 6 stack safety)
// ────────────────────────────────────────────────────────────────────────────

// OPP2 priority → FSM priority (EVENT_PRIO data: 1 = left, 2 = right).
static Priority_t toFsmPriority(OPP2::Priority p) {
  switch (p) {
  case OPP2::Priority::LEFT:
    return PRIO_LEFT;
  case OPP2::Priority::RIGHT:
    return PRIO_RIGHT;
  default:
    return NO_PRIO;
  }
}

// Number of periods for a bout from what the CMS sent (official level2.md
// §16). Only what the CMS left out is derived; the box's own setting is the
// last resort. EFP1.1 DISP has no periods field and doesn't say pool vs DE,
// so for Cyrano only CompetitionType is used.
static uint8_t resolvePeriods(const OPP2::Match &fromCms, bool cyrano,
                              int boxPeriods) {
  if (!cyrano && fromCms.periods > 0)
    return fromCms.periods;
  if (fromCms.type == OPP2::MatchType::TEAM)
    return 9;
  if (!cyrano) {
    if (fromCms.phase_type == OPP2::PhaseType::DE)
      return 3;
    if (fromCms.phase_type == OPP2::PhaseType::POOL)
      return 1;
  }
  int p = boxPeriods < 1 ? 1 : boxPeriods;
  if (fromCms.type == OPP2::MatchType::INDIVIDUAL && p > 3)
    p = 3; // box set to a team format, but the bout is individual
  if (fromCms.round > p)
    p = fromCms.round > 3 ? fromCms.round : 3; // the round must fit
  return (uint8_t)p;
}

bool Opp2Handler::updateFromCyranoMessage(
    const EFP1Message &EFP1Input, OPP2::ApparatusState &outApparatusState) {
  // CRITICAL: This is called from UDP callback context (async_udp task)
  // NO stack allocations allowed! EFP1Input passed by const reference.

  ESP_LOGI(OPP2_TAG, "[Cyrano→OPP2] (zero-copy) Received command: %s",
           EFP1Input.Get(Command));

  // ── Only process DISP/INFO commands (match setup) ───────────────────
  if (strcmp(EFP1Input.Get(Command), "DISP") != 0 &&
      strcmp(EFP1Input.Get(Command), "INFO") != 0) {
    return false; // Not a match setup command
  }

  bool fencersChanged = false;
  bool scoreChanged = false;
  bool matchChanged = false;
  bool lightsChanged = false;
  bool uw2fChanged = false;
  bool clockChanged = false;
  bool isDisp = (strcmp(EFP1Input.Get(Command), "DISP") == 0);
  // Snapshot for FSM sync — captured inside mutex before release
  uint8_t snapScoreLeft = 0, snapScoreRight = 0;
  bool snapYcLeft = false, snapYcRight = false;
  uint8_t snapRcLeft = 0, snapRcRight = 0;
  uint32_t snapClockMs = 0;
  weapon_t snapWeapon = UNKNOWN;
  Priority_t snapPrio = NO_PRIO;
  uint8_t snapPCardLeft = 0, snapPCardRight = 0;
  bool snapFormat = false; // DISP carried RoundNumber and/or CompetitionType
  uint8_t snapPeriods = 0, snapRound = 1;
  bool snapTeam = false;

  // ── Acquire mutex for state modification ────────────────────────────
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) != pdTRUE) {
    ESP_LOGW(OPP2_TAG,
             "[MUTEX] updateFromCyranoMessage() timeout - dropping update");
    return false;
  }

  // ── Fencers information (goes to FENCERS message, not SCORE) ────────

  // Right fencer
  if (!EFP1FieldEmpty(EFP1Input.Get(RightFencerId))) {
    strncpy(m_State.fencers.right.fencer.id, EFP1Input.Get(RightFencerId),
            sizeof(m_State.fencers.right.fencer.id) - 1);
    m_State.fencers.right.fencer.present = true;
    fencersChanged = true;
  }
  if (!EFP1FieldEmpty(EFP1Input.Get(RightFencerName))) {
    strncpy(m_State.fencers.right.fencer.name,
            EFP1Input.Get(RightFencerName),
            sizeof(m_State.fencers.right.fencer.name) - 1);
    m_State.fencers.right.fencer.present = true;
    fencersChanged = true;
  }
  if (!EFP1FieldEmpty(EFP1Input.Get(RightFencerNation))) {
    strncpy(m_State.fencers.right.fencer.nation,
            EFP1Input.Get(RightFencerNation),
            sizeof(m_State.fencers.right.fencer.nation) - 1);
    m_State.fencers.right.fencer.present = true;
    fencersChanged = true;
  }

  // Left fencer
  if (!EFP1FieldEmpty(EFP1Input.Get(LeftFencerId))) {
    strncpy(m_State.fencers.left.fencer.id, EFP1Input.Get(LeftFencerId),
            sizeof(m_State.fencers.left.fencer.id) - 1);
    m_State.fencers.left.fencer.present = true;
    fencersChanged = true;
  }
  if (!EFP1FieldEmpty(EFP1Input.Get(LeftFencerName))) {
    strncpy(m_State.fencers.left.fencer.name, EFP1Input.Get(LeftFencerName),
            sizeof(m_State.fencers.left.fencer.name) - 1);
    m_State.fencers.left.fencer.present = true;
    fencersChanged = true;
  }
  if (!EFP1FieldEmpty(EFP1Input.Get(LeftFencerNation))) {
    strncpy(m_State.fencers.left.fencer.nation,
            EFP1Input.Get(LeftFencerNation),
            sizeof(m_State.fencers.left.fencer.nation) - 1);
    m_State.fencers.left.fencer.present = true;
    fencersChanged = true;
  }

  // ── Scores (goes to SCORE message) ──────────────────────────────────

  if (!EFP1FieldEmpty(EFP1Input.Get(RightScore))) {
    m_State.score.right.score = std::atoi(EFP1Input.Get(RightScore));
    scoreChanged = true;
  }
  if (!EFP1FieldEmpty(EFP1Input.Get(LeftScore))) {
    m_State.score.left.score = std::atoi(EFP1Input.Get(LeftScore));
    scoreChanged = true;
  }

  // ── Cards ────────────────────────────────────────────────────────────

  if (!EFP1FieldEmpty(EFP1Input.Get(RightYCard))) {
    m_State.score.right.yellow_card =
        (strcmp(EFP1Input.Get(RightYCard), "1") == 0);
    scoreChanged = true;
  }
  if (!EFP1FieldEmpty(EFP1Input.Get(LeftYCard))) {
    m_State.score.left.yellow_card =
        (strcmp(EFP1Input.Get(LeftYCard), "1") == 0);
    scoreChanged = true;
  }
  if (!EFP1FieldEmpty(EFP1Input.Get(RightRCard))) {
    m_State.score.right.red_cards = std::atoi(EFP1Input.Get(RightRCard));
    scoreChanged = true;
  }
  if (!EFP1FieldEmpty(EFP1Input.Get(LeftRCard))) {
    m_State.score.left.red_cards = std::atoi(EFP1Input.Get(LeftRCard));
    scoreChanged = true;
  }

  // ── P-Cards (UW2F) ───────────────────────────────────────────────────

  if (!EFP1FieldEmpty(EFP1Input.Get(RightPCards))) {
    m_State.uw2f.right.p_card = std::atoi(EFP1Input.Get(RightPCards));
    uw2fChanged = true;
  }
  if (!EFP1FieldEmpty(EFP1Input.Get(LeftPCards))) {
    m_State.uw2f.left.p_card = std::atoi(EFP1Input.Get(LeftPCards));
    uw2fChanged = true;
  }

  // ── Priority ─────────────────────────────────────────────────────────

  if (!EFP1FieldEmpty(EFP1Input.Get(Priority))) {
    if (strcmp(EFP1Input.Get(Priority), "R") == 0) {
      m_State.score.priority = OPP2::Priority::RIGHT;
    } else if (strcmp(EFP1Input.Get(Priority), "L") == 0) {
      m_State.score.priority = OPP2::Priority::LEFT;
    } else {
      m_State.score.priority = OPP2::Priority::NONE;
    }
    scoreChanged = true;
  }

  // ── Weapon ───────────────────────────────────────────────────────────

  if (!EFP1FieldEmpty(EFP1Input.Get(Weapon))) {
    if (strcmp(EFP1Input.Get(Weapon), "E") == 0) {
      m_State.match.weapon = OPP2::Weapon::EPEE;
    } else if (strcmp(EFP1Input.Get(Weapon), "S") == 0) {
      m_State.match.weapon = OPP2::Weapon::SABRE;
    } else if (strcmp(EFP1Input.Get(Weapon), "F") == 0) {
      m_State.match.weapon = OPP2::Weapon::FOIL;
    }
    matchChanged = true;
  }

  // ── Round number ─────────────────────────────────────────────────────

  if (!EFP1FieldEmpty(EFP1Input.Get(RoundNumber))) {
    m_State.match.round = std::atoi(EFP1Input.Get(RoundNumber));
    matchChanged = true;
  }

  // ── Match identification fields (echoed back in INFO) ────────────────
  // CompetitionId: the CMS identifies the bout an INFO is about partly by
  // this field, so the value from DISP must be echoed back (Invariant #7).
  // An empty DISP value keeps the current one. (Issue #8)
  if (!EFP1FieldEmpty(EFP1Input.Get(CompetitionId))) {
    strncpy(m_State.match.competition, EFP1Input.Get(CompetitionId),
            sizeof(m_State.match.competition) - 1);
    m_State.match.competition[sizeof(m_State.match.competition) - 1] = ' ';
    matchChanged = true;
  }
  if (!EFP1FieldEmpty(EFP1Input.Get(PhaseNumber))) {
    strncpy(m_State.match.phase, EFP1Input.Get(PhaseNumber),
            sizeof(m_State.match.phase) - 1);
    m_State.match.phase[sizeof(m_State.match.phase) - 1] = '\0';
    matchChanged = true;
  }
  if (!EFP1FieldEmpty(EFP1Input.Get(Poule_Tableau_Id))) {
    strncpy(m_State.match.poule, EFP1Input.Get(Poule_Tableau_Id),
            sizeof(m_State.match.poule) - 1);
    m_State.match.poule[sizeof(m_State.match.poule) - 1] = '\0';
    matchChanged = true;
  }
  if (!EFP1FieldEmpty(EFP1Input.Get(MatchNumber))) {
    m_State.match.match_num =
        (uint16_t)std::atoi(EFP1Input.Get(MatchNumber));
    matchChanged = true;
  }
  if (!EFP1FieldEmpty(EFP1Input.Get(CompetitionType))) {
    if (strcmp(EFP1Input.Get(CompetitionType), "T") == 0)
      m_State.match.type = OPP2::MatchType::TEAM;
    else
      m_State.match.type = OPP2::MatchType::INDIVIDUAL;
    matchChanged = true;
  }

  // ── StopWatch (initial clock value from DISP) ────────────────────────
  if (!EFP1FieldEmpty(EFP1Input.Get(StopWatch))) {
    uint32_t minutes = 0, seconds = 0;
    sscanf(EFP1Input.Get(StopWatch), "%u:%u", &minutes, &seconds);
    uint32_t new_time_ms = (minutes * 60000) + (seconds * 1000);
    if (m_State.clock.time_ms != new_time_ms) {
      m_State.clock.time_ms = new_time_ms;
      clockChanged = true;
    }
  }

  // ── Lights (if present in INFO messages) ────────────────────────────

  if (!EFP1FieldEmpty(EFP1Input.Get(RightLight))) {
    m_State.lights.right.on_target =
        (strcmp(EFP1Input.Get(RightLight), "1") == 0);
    lightsChanged = true;
  }
  if (!EFP1FieldEmpty(EFP1Input.Get(LeftLight))) {
    m_State.lights.left.on_target =
        (strcmp(EFP1Input.Get(LeftLight), "1") == 0);
    lightsChanged = true;
  }
  if (!EFP1FieldEmpty(EFP1Input.Get(RightWhiteLight))) {
    m_State.lights.right.white =
        (strcmp(EFP1Input.Get(RightWhiteLight), "1") == 0);
    lightsChanged = true;
  }
  if (!EFP1FieldEmpty(EFP1Input.Get(LeftWhiteLight))) {
    m_State.lights.left.white =
        (strcmp(EFP1Input.Get(LeftWhiteLight), "1") == 0);
    lightsChanged = true;
  }

  // Return current bout state to caller (DISP does not change it)
  outApparatusState = m_State.apparatus_state.state;

  // ── Capture FSM sync snapshot (inside mutex) ─────────────────────────
  if (isDisp) {
    snapScoreLeft = m_State.score.left.score;
    snapScoreRight = m_State.score.right.score;
    snapYcLeft = m_State.score.left.yellow_card;
    snapYcRight = m_State.score.right.yellow_card;
    snapRcLeft = m_State.score.left.red_cards;
    snapRcRight = m_State.score.right.red_cards;
    snapClockMs = m_State.clock.time_ms;
    snapPrio = toFsmPriority(m_State.score.priority);
    snapPCardLeft = m_State.uw2f.left.p_card;
    snapPCardRight = m_State.uw2f.right.p_card;
    // Match format: the DISP overrides the box (round taken over as the
    // current period, number of periods derived from CompetitionType).
    if (m_pFSM && (!EFP1FieldEmpty(EFP1Input.Get(RoundNumber)) ||
                   !EFP1FieldEmpty(EFP1Input.Get(CompetitionType)))) {
      uint8_t periods =
          resolvePeriods(m_State.match, /*cyrano=*/true, m_pFSM->GetNrOfRounds());
      if (m_State.match.periods != periods) {
        m_State.match.periods = periods;
        matchChanged = true;
      }
      // DISP never says pool vs DE, so phase_type is always a guess here;
      // derive it from this format so an older guess doesn't linger.
      OPP2::PhaseType phase =
          (m_State.match.type == OPP2::MatchType::TEAM || periods > 1)
              ? OPP2::PhaseType::DE
              : OPP2::PhaseType::POOL;
      if (m_State.match.phase_type != phase) {
        m_State.match.phase_type = phase;
        matchChanged = true;
      }
      snapFormat = true;
      snapPeriods = periods;
      snapRound = m_State.match.round;
      snapTeam = (m_State.match.type == OPP2::MatchType::TEAM);
    }
    if (!EFP1FieldEmpty(EFP1Input.Get(Weapon))) {
      switch (m_State.match.weapon) {
      case OPP2::Weapon::EPEE:
        snapWeapon = EPEE;
        break;
      case OPP2::Weapon::FOIL:
        snapWeapon = FOIL;
        break;
      case OPP2::Weapon::SABRE:
        snapWeapon = SABRE;
        break;
      default:
        break;
      }
    }
  }

  // ── Release mutex before publishing ──────────────────────────────────
  xSemaphoreGiveRecursive(m_StateMutex);

  // ── Publish updated state to OPP2 MQTT topics ───────────────────────

  if (fencersChanged || scoreChanged || matchChanged || lightsChanged ||
      uw2fChanged || clockChanged) {
    ESP_LOGI(OPP2_TAG, "[Cyrano→OPP2] Publishing updated state from %s",
             EFP1Input.Get(Command));

    if (fencersChanged)
      PublishFencers();
    if (scoreChanged)
      PublishScore();
    if (matchChanged)
      PublishMatch();
    if (lightsChanged)
      PublishLights();
    if (uw2fChanged)
      PublishUW2F();
    if (clockChanged)
      PublishClock();

    StateChanged(EVENT_STATE_CHANGED);
    // force=true: SendInfoMessage() is called synchronously right after
    // this by the caller (ProcessMessageFromSoftware()'s DISP branch) and
    // must reflect what DISP just set -- Invariant #7. Only call site that
    // needs this; every other one is safe to skip when Cyrano isn't live.
    PushCachedStatusToCyrano(/*force=*/true);
  } else {
    if (strcmp(EFP1Input.Get(Command), "INFO") == 0) {
      StateChanged(EVENT_STATE_CHANGED);
    }
  }

  // ── Sync FSM internal state from canonical (DISP only) ───────────────
  if (isDisp && m_pFSM) {
    if (snapFormat)
      m_pFSM->SetMatchFormat(snapPeriods, snapTeam, snapRound);
    m_pFSM->SetScoreLeft(snapScoreLeft);
    m_pFSM->SetScoreRight(snapScoreRight);
    m_pFSM->SetYellowCardLeft(snapYcLeft ? 1 : 0);
    m_pFSM->SetYellowCardRight(snapYcRight ? 1 : 0);
    m_pFSM->SetRedCardLeft(snapRcLeft);
    m_pFSM->SetRedCardRight(snapRcRight);
    m_pFSM->SetClockFromMs(snapClockMs);
    if (snapWeapon != UNKNOWN)
      m_pFSM->SetMachineWeapon(snapWeapon);
    // Priority and P-cards as well (same gap as issue #4 on the Cyrano side).
    // Setters only, like the rest of this sync: this runs in cyrano_rx
    // (stack high-water mark not measured), so no FSM event fan-out here.
    m_pFSM->SetPriority(snapPrio);
    m_pFSM->SetPCardLeft(snapPCardLeft);
    m_pFSM->SetPCardRight(snapPCardRight);
  }

  return true;
} // End of updateFromCyranoMessage()

// ════════════════════════════════════════════════════════════════════════════
// Thread-Safe State Access (Phase 1)
// ════════════════════════════════════════════════════════════════════════════

OPP2::SystemState Opp2Handler::getStateCopy() {
  OPP2::SystemState copy;

  // Acquire mutex with timeout
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    copy = m_State;
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG,
             "[MUTEX] getStateCopy() timeout - returning default state");
    // Return default-initialized state on timeout
  }

  return copy;
}

void Opp2Handler::getPisteId(char *buffer) {
  // Acquire mutex with timeout
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    strncpy(buffer, m_State.piste_id, OPP2::PISTE_ID_MAX - 1);
    buffer[OPP2::PISTE_ID_MAX - 1] = '\0';
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] getPisteId() timeout - returning empty");
    buffer[0] = '\0';
  }
}

// ════════════════════════════════════════════════════════════════════════════
// Cache Synchronization (Phase 6 stack safety)
// ════════════════════════════════════════════════════════════════════════════

void Opp2Handler::PushCachedStatusToCyrano(bool force) {
  // Skip the rebuild entirely when no Cyrano CMS is live and the caller
  // isn't forcing it (see the header doc comment for the full rationale
  // and why exactly one call site needs force=true).
  if (!force && !CyranoHandler::getInstance().SoftwareIsLive())
    return;

  // Called after state updates (mutex already released).
  // Converts directly from m_State while holding the mutex, instead of
  // taking a full ~500-600 byte SystemState stack copy first — this runs
  // in UDP callback context (async_udp task, ~4KB stack) via
  // updateFromCyranoMessage(). convertOpp2ToCyrano() is a pure conversion
  // (no calls back into Opp2Handler), so holding the recursive mutex here
  // is safe.
  EFP1Message cyranoStatus;

  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    convertOpp2ToCyrano(m_State, m_State.piste_id, cyranoStatus);
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] PushCachedStatusToCyrano() timeout");
    return;
  }

  // Push to CyranoHandler
  CyranoHandler::getInstance().updateCachedStatus(cyranoStatus);
}

// ════════════════════════════════════════════════════════════════════════════
// Internal State Updates (from FSM/Sensor - bypass all guards)
// ════════════════════════════════════════════════════════════════════════════

void Opp2Handler::updateLightsInternal(const OPP2::Lights &lights,
                                       const OPP2::Timestamp *eventTs) {
  bool changed = false;

  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (!lightsEqual(m_State.lights, lights)) {
      m_State.lights = lights;
      changed = true;
    }
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] updateLightsInternal() timeout");
    return;
  }

  if (changed) {
    ESP_LOGI(OPP2_TAG, "[Internal] Lights updated: L=%d/%d R=%d/%d",
             lights.left.on_target, lights.left.white, lights.right.on_target,
             lights.right.white);
    PublishLights(eventTs);
    PushCachedStatusToCyrano();
    notify(EVENT_CYRANO_SEND_INFO);
  }
}

void Opp2Handler::updateScoreInternal(const OPP2::Score &score) {
  bool changed = false;

  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (!scoreEqual(m_State.score, score)) {
      m_State.score = score;
      changed = true;
    }
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] updateScoreInternal() timeout");
    return;
  }

  if (changed) {
    ESP_LOGI(OPP2_TAG, "[Internal] Score updated: L=%u R=%u priority=%d",
             score.left.score, score.right.score,
             static_cast<int>(score.priority));
    PublishScore();
    PushCachedStatusToCyrano();
    notify(EVENT_CYRANO_SEND_INFO);
  }
}

void Opp2Handler::updateClockInternal(const OPP2::Clock &clock) {
  bool changed = false;

  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (!clockEqual(m_State.clock, clock)) {
      m_State.clock = clock;
      changed = true;
    }
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] updateClockInternal() timeout");
    return;
  }

  if (changed) {
    ESP_LOGI(OPP2_TAG, "[Internal] Clock updated: time=%u running=%d",
             clock.time_ms, clock.running);
    PublishClock();
    PushCachedStatusToCyrano();
    notify(EVENT_CYRANO_SEND_INFO);
  }
}

void Opp2Handler::updateApparatusStateInternal(
    const OPP2::ApparatusStateMsg &apparatusState) {
  bool changed = false;

  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (!apparatusStateEqual(m_State.apparatus_state, apparatusState)) {
      m_State.apparatus_state = apparatusState;
      changed = true;
    }
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] updateApparatusStateInternal() timeout");
    return;
  }

  if (changed) {
    ESP_LOGI(OPP2_TAG, "[Internal] ApparatusState updated: state=%d",
             static_cast<int>(apparatusState.state));
    PublishApparatusState();
    PushCachedStatusToCyrano();

    // Map new state to the correct Cyrano event for FPA422Handler/CyranoHandler
    static const uint32_t kCyranoStateEvent[] = {
        EVENT_CYRANO_STATE_F, // FENCING = 0
        EVENT_CYRANO_STATE_H, // HALT    = 1
        EVENT_CYRANO_STATE_P, // PAUSE   = 2
        EVENT_CYRANO_STATE_W, // WAITING = 3
        EVENT_CYRANO_STATE_E, // ENDING  = 4
        EVENT_CYRANO_STATE_W, // UNKNOWN = 5
    };
    int idx = static_cast<int>(apparatusState.state);
    if (idx < 0 || idx > 5)
      idx = 5;
    notify(kCyranoStateEvent[idx]);
    notify(EVENT_CYRANO_SEND_INFO);
  }
}

void Opp2Handler::updateMatchInternal(const OPP2::Match &match) {
  bool changed = false;

  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (!matchEqual(m_State.match, match)) {
      m_State.match = match;
      changed = true;
    }
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] updateMatchInternal() timeout");
    return;
  }

  if (changed) {
    ESP_LOGI(OPP2_TAG,
             "[Internal] Match updated: weapon=%d type=%d phase=%d round=%u",
             static_cast<int>(match.weapon), static_cast<int>(match.type),
             static_cast<int>(match.phase_type), match.round);
    PublishMatch();
    PushCachedStatusToCyrano();
    notify(EVENT_CYRANO_SEND_INFO);
  }
}

void Opp2Handler::updateUW2FInternal(const OPP2::UW2F &uw2f) {
  bool changed = false;

  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (!uw2fEqual(m_State.uw2f, uw2f)) {
      m_State.uw2f = uw2f;
      changed = true;
    }
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] updateUW2FInternal() timeout");
    return;
  }

  if (changed) {
    ESP_LOGI(OPP2_TAG, "[Internal] UW2F updated: time=%ums L_P=%d R_P=%d",
             uw2f.time_ms, uw2f.left.p_card, uw2f.right.p_card);
    PublishUW2F();
    PushCachedStatusToCyrano();
    notify(EVENT_CYRANO_SEND_INFO);
  }
}

// ════════════════════════════════════════════════════════════════════════════
// External State Updates (from software - with protocol guards)
// ════════════════════════════════════════════════════════════════════════════

bool Opp2Handler::updateFencersExternal(const OPP2::Fencers &fencers,
                                        InputProtocol source) {
  if (!isProtocolAllowed(source))
    return false;

  // Guard: Only accept when apparatus is in WAITING state
  bool canUpdate = false;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    canUpdate =
        (m_State.apparatus_state.state == OPP2::ApparatusState::WAITING);
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] updateFencersExternal() guard check timeout");
    return false;
  }

  if (!canUpdate) {
    ESP_LOGV(OPP2_TAG,
             "[Guard] Fencers update rejected: apparatus not in WAITING");
    return false;
  }

  // Update state
  bool changed = false;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (!fencersEqual(m_State.fencers, fencers)) {
      m_State.fencers = fencers;
      changed = true;
    }
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] updateFencersExternal() update timeout");
    return false;
  }

  if (changed) {
    ESP_LOGI(OPP2_TAG, "[External] Fencers updated from %s",
             source == InputProtocol::OPP2 ? "OPP2" : "Cyrano");
    PublishFencers();
    PushCachedStatusToCyrano();
    notify(EVENT_CYRANO_SEND_INFO);
  }

  return true;
}

bool Opp2Handler::updateMatchExternal(const OPP2::Match &match,
                                      InputProtocol source) {
  if (!isProtocolAllowed(source))
    return false;

  // Guard 2: Only accept when apparatus is in WAITING state
  bool canUpdate = false;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    canUpdate =
        (m_State.apparatus_state.state == OPP2::ApparatusState::WAITING);
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] updateMatchExternal() guard check timeout");
    return false;
  }

  if (!canUpdate) {
    ESP_LOGV(OPP2_TAG,
             "[Guard] Match update rejected: apparatus not in WAITING");
    return false;
  }

  // The number of periods is the CMS value, or derived from what it sent;
  // stored so apparatus/match echoes the value in use (level2.md §16).
  OPP2::Match incoming = match;
  if (m_pFSM)
    incoming.periods =
        resolvePeriods(match, /*cyrano=*/false, m_pFSM->GetNrOfRounds());

  // Update state
  bool changed = false;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (!matchEqual(m_State.match, incoming)) {
      m_State.match = incoming;
      changed = true;
    }
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] updateMatchExternal() update timeout");
    return false;
  }

  // The CMS overrides the box: take over round and number of periods.
  if (m_pFSM)
    m_pFSM->SetMatchFormat(incoming.periods,
                           incoming.type == OPP2::MatchType::TEAM,
                           incoming.round);

  if (changed) {
    ESP_LOGI(OPP2_TAG, "[External] Match updated from %s",
             source == InputProtocol::OPP2 ? "OPP2" : "Cyrano");
    PublishMatch();
    PushCachedStatusToCyrano();
    notify(EVENT_CYRANO_SEND_INFO);
    if (m_pFSM) {
      weapon_t w = UNKNOWN;
      switch (match.weapon) {
      case OPP2::Weapon::EPEE:
        w = EPEE;
        break;
      case OPP2::Weapon::FOIL:
        w = FOIL;
        break;
      case OPP2::Weapon::SABRE:
        w = SABRE;
        break;
      default:
        break;
      }
      if (w != UNKNOWN)
        m_pFSM->SetMachineWeapon(w);
    }
  }

  return true;
}

bool Opp2Handler::updateClockExternal(const OPP2::Clock &clock,
                                      InputProtocol source) {
  if (!isProtocolAllowed(source))
    return false;

  // Guard 2: Only accept when clock is not running
  bool canUpdate = false;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    canUpdate = !m_State.clock.running;
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] updateClockExternal() guard check timeout");
    return false;
  }

  if (!canUpdate) {
    ESP_LOGV(OPP2_TAG, "[Guard] Clock update rejected: clock is running");
    return false;
  }

  // Update state
  bool changed = false;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (!clockEqual(m_State.clock, clock)) {
      m_State.clock = clock;
      changed = true;
    }
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] updateClockExternal() update timeout");
    return false;
  }

  if (changed) {
    ESP_LOGI(OPP2_TAG, "[External] Clock updated from %s",
             source == InputProtocol::OPP2 ? "OPP2" : "Cyrano");
    PublishClock();
    PushCachedStatusToCyrano();
    notify(EVENT_CYRANO_SEND_INFO);
    if (m_pFSM)
      m_pFSM->SetClockFromMs(clock.time_ms);
  }

  return true;
}

bool Opp2Handler::updateScoreExternal(const OPP2::Score &score,
                                      InputProtocol source) {
  if (!isProtocolAllowed(source))
    return false;

  // Note: Score can be updated anytime (e.g., transferred matches, corrections)
  // No state guard needed - unlike fencers/match which require WAITING

  // Update state
  bool changed = false;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (!scoreEqual(m_State.score, score)) {
      m_State.score = score;
      changed = true;
    }
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] updateScoreExternal() update timeout");
    return false;
  }

  if (changed) {
    ESP_LOGI(OPP2_TAG, "[External] Score updated from %s: L=%u R=%u",
             source == InputProtocol::OPP2 ? "OPP2" : "Cyrano",
             score.left.score, score.right.score);
    PublishScore();
    PushCachedStatusToCyrano();
    notify(EVENT_CYRANO_SEND_INFO);
    if (m_pFSM) {
      m_pFSM->SetScoreLeft(score.left.score);
      m_pFSM->SetScoreRight(score.right.score);
      m_pFSM->SetYellowCardLeft(score.left.yellow_card ? 1 : 0);
      m_pFSM->SetYellowCardRight(score.right.yellow_card ? 1 : 0);
      m_pFSM->SetRedCardLeft(score.left.red_cards);
      m_pFSM->SetRedCardRight(score.right.red_cards);
      // Priority too, or the FSM keeps the previous bout's priority and
      // writes it back on its next event (issue #4). The event also updates
      // the apparatus's own displays.
      Priority_t prio = toFsmPriority(score.priority);
      m_pFSM->SetPriority(prio);
      m_pFSM->StateChanged(EVENT_PRIO | prio);
    }
  }

  return true;
}

bool Opp2Handler::updateLightsExternal(const OPP2::Lights &lights,
                                       InputProtocol source) {
  if (!isProtocolAllowed(source))
    return false;

  // Note: Lights can be updated anytime (e.g., for testing, simulation)
  // No state guard needed

  // Update state
  bool changed = false;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (!lightsEqual(m_State.lights, lights)) {
      m_State.lights = lights;
      changed = true;
    }
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] updateLightsExternal() update timeout");
    return false;
  }

  if (changed) {
    ESP_LOGI(OPP2_TAG, "[External] Lights updated from %s",
             source == InputProtocol::OPP2 ? "OPP2" : "Cyrano");
    PublishLights();
    PushCachedStatusToCyrano();
    notify(EVENT_CYRANO_SEND_INFO);
  }

  return true;
}

bool Opp2Handler::updateApparatusStateExternal(
    const OPP2::ApparatusStateMsg &apparatusState, InputProtocol source) {
  if (!isProtocolAllowed(source))
    return false;

  // Guard 2: Software may only reset apparatus to WAITING.
  // FENCING/HALT/PAUSE/ENDING are driven by physical buttons and timer,
  // not by software commands. Reject stale retained MQTT messages that
  // could otherwise overwrite the device's own state on reconnect.
  if (apparatusState.state != OPP2::ApparatusState::WAITING) {
    ESP_LOGW(OPP2_TAG,
             "[Guard] ApparatusState external update rejected: software may "
             "only set WAITING (got %d)",
             static_cast<int>(apparatusState.state));
    return false;
  }

  // Update state
  bool changed = false;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (!apparatusStateEqual(m_State.apparatus_state, apparatusState)) {
      m_State.apparatus_state = apparatusState;
      changed = true;
    }
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] updateApparatusStateExternal() update timeout");
    return false;
  }

  if (changed) {
    ESP_LOGI(OPP2_TAG, "[External] ApparatusState updated from %s: state=%d",
             source == InputProtocol::OPP2 ? "OPP2" : "Cyrano",
             static_cast<int>(apparatusState.state));
    PublishApparatusState();
    PushCachedStatusToCyrano();
    notify(EVENT_CYRANO_STATE_W); // guard ensures only WAITING is accepted
    notify(EVENT_CYRANO_SEND_INFO);
  }

  return true;
}

bool Opp2Handler::updateUW2FExternal(const OPP2::UW2F &uw2f,
                                     InputProtocol source) {
  if (!isProtocolAllowed(source))
    return false;

  // Note: UW2F (blade contact warnings) can be updated anytime
  // Used for penalty card tracking during matches

  // Update state
  bool changed = false;
  if (xSemaphoreTakeRecursive(m_StateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (!uw2fEqual(m_State.uw2f, uw2f)) {
      m_State.uw2f = uw2f;
      changed = true;
    }
    xSemaphoreGiveRecursive(m_StateMutex);
  } else {
    ESP_LOGW(OPP2_TAG, "[MUTEX] updateUW2FExternal() update timeout");
    return false;
  }

  if (changed) {
    ESP_LOGI(OPP2_TAG,
             "[External] UW2F updated from %s: time=%ums L_P=%d R_P=%d",
             source == InputProtocol::OPP2 ? "OPP2" : "Cyrano", uw2f.time_ms,
             uw2f.left.p_card, uw2f.right.p_card);
    PublishUW2F();
    PushCachedStatusToCyrano();
    notify(EVENT_CYRANO_SEND_INFO);
    // Sync the FSM (issue #4), as boot recovery does: otherwise it keeps the
    // previous P-cards / passivity timer and writes them back on its next
    // event. The events also update the apparatus's own displays.
    if (m_pFSM) {
      m_pFSM->SetUW2FSecondsFromMs(uw2f.time_ms);
      m_pFSM->SetPCardLeft(uw2f.left.p_card);
      m_pFSM->SetPCardRight(uw2f.right.p_card);
      m_pFSM->StateChanged(EVENT_P_CARD | uw2f.left.p_card |
                           (uw2f.right.p_card << 8));
      uint32_t uw2fSec = uw2f.time_ms / 1000;
      m_pFSM->StateChanged(EVENT_UW2F_TIMER | (uw2fSec / 60) << 16 |
                           (uw2fSec % 60) << 8);
    }
  }

  return true;
}

// ════════════════════════════════════════════════════════════════════════════
// Equality Helpers (for change detection)
// ════════════════════════════════════════════════════════════════════════════

bool Opp2Handler::lightsEqual(const OPP2::Lights &a, const OPP2::Lights &b) {
  return (
      a.left.on_target == b.left.on_target && a.left.white == b.left.white &&
      a.right.on_target == b.right.on_target && a.right.white == b.right.white);
}

bool Opp2Handler::clockEqual(const OPP2::Clock &a, const OPP2::Clock &b) {
  return (a.time_ms == b.time_ms && a.running == b.running);
}

bool Opp2Handler::scoreEqual(const OPP2::Score &a, const OPP2::Score &b) {
  return (a.left.score == b.left.score &&
          a.left.red_cards == b.left.red_cards &&
          a.left.yellow_card == b.left.yellow_card &&
          a.left.black_card == b.left.black_card &&
          a.left.status == b.left.status && a.right.score == b.right.score &&
          a.right.red_cards == b.right.red_cards &&
          a.right.yellow_card == b.right.yellow_card &&
          a.right.black_card == b.right.black_card &&
          a.right.status == b.right.status && a.priority == b.priority);
}

static bool personEqual(const OPP2::Person &a, const OPP2::Person &b) {
  if (a.present != b.present)
    return false;
  if (!a.present)
    return true; // both absent
  return (strcmp(a.name, b.name) == 0 && strcmp(a.id, b.id) == 0 &&
          strcmp(a.nation, b.nation) == 0);
}

bool Opp2Handler::fencersEqual(const OPP2::Fencers &a, const OPP2::Fencers &b) {
  return personEqual(a.left.fencer, b.left.fencer) &&
         personEqual(a.left.coach, b.left.coach) &&
         personEqual(a.right.fencer, b.right.fencer) &&
         personEqual(a.right.coach, b.right.coach) &&
         strcmp(a.left.club, b.left.club) == 0 &&
         strcmp(a.left.club_abbr, b.left.club_abbr) == 0 &&
         strcmp(a.right.club, b.right.club) == 0 &&
         strcmp(a.right.club_abbr, b.right.club_abbr) == 0 &&
         personEqual(a.referee, b.referee);
}

bool Opp2Handler::matchEqual(const OPP2::Match &a, const OPP2::Match &b) {
  return (a.weapon == b.weapon && a.type == b.type &&
          a.phase_type == b.phase_type && a.round == b.round &&
          a.periods == b.periods && a.match_num == b.match_num &&
          strcmp(a.competition, b.competition) == 0 &&
          strcmp(a.phase, b.phase) == 0 && strcmp(a.poule, b.poule) == 0);
}

bool Opp2Handler::apparatusStateEqual(const OPP2::ApparatusStateMsg &a,
                                      const OPP2::ApparatusStateMsg &b) {
  return (a.state == b.state);
}

bool Opp2Handler::uw2fEqual(const OPP2::UW2F &a, const OPP2::UW2F &b) {
  return (a.time_ms == b.time_ms && a.left.p_card == b.left.p_card &&
          a.right.p_card == b.right.p_card);
}

// ════════════════════════════════════════════════════════════════════════════
// OPP2 to Cyrano Conversion (Phase 3)
// ════════════════════════════════════════════════════════════════════════════

void Opp2Handler::convertOpp2ToCyrano(const OPP2::SystemState &state,
                                      const char *pisteId, EFP1Message &out) {
  EFP1Message &cyrano = out;

  // ── Header fields ──────────────────────────────────────────────────────

  cyrano.Set(Protocol, "EFP1.1"); // Cyrano protocol identifier (required by software!)
  cyrano.Set(PisteId, pisteId ? pisteId : state.piste_id);

  // Weapon: OPP2::Weapon to Cyrano (E/F/S)
  switch (state.match.weapon) {
  case OPP2::Weapon::EPEE:
    cyrano.Set(Weapon, "E");
    break;
  case OPP2::Weapon::FOIL:
    cyrano.Set(Weapon, "F");
    break;
  case OPP2::Weapon::SABRE:
    cyrano.Set(Weapon, "S");
    break;
  default:
    cyrano.Set(Weapon, "F"); // Default to foil
    break;
  }

  // State: OPP2::ApparatusState to Cyrano (W/F/H/P/E)
  switch (state.apparatus_state.state) {
  case OPP2::ApparatusState::WAITING:
    cyrano.Set(State, "W");
    break;
  case OPP2::ApparatusState::FENCING:
    cyrano.Set(State, "F");
    break;
  case OPP2::ApparatusState::HALT:
    cyrano.Set(State, "H");
    break;
  case OPP2::ApparatusState::PAUSE:
    cyrano.Set(State, "P");
    break;
  case OPP2::ApparatusState::ENDING:
    cyrano.Set(State, "E");
    break;
  default:
    cyrano.Set(State, "W");
    break;
  }

  // Clock time: convert milliseconds to MM:SS format
  uint32_t total_seconds = state.clock.time_ms / 1000;
  uint32_t minutes = total_seconds / 60;
  uint32_t seconds = total_seconds % 60;
  char time_buf[8];
  snprintf(time_buf, sizeof(time_buf), "%02u:%02u", minutes, seconds);
  cyrano.Set(StopWatch, time_buf);

  // Round number
  char round_buf[8];
  snprintf(round_buf, sizeof(round_buf), "%u", state.match.round);
  cyrano.Set(RoundNumber, round_buf);

  // Match identification fields (echoed back from DISP)
  // Always set CompetitionId (possibly empty) so a stale value can never
  // linger in a reused output message; CyranoHandler::RebuildCachedStrings()
  // falls back to the HELLO competition id when this is empty.
  cyrano.Set(CompetitionId, state.match.competition);
  if (state.match.phase[0] != '\0')
    cyrano.Set(PhaseNumber, state.match.phase);
  if (state.match.poule[0] != '\0')
    cyrano.Set(Poule_Tableau_Id, state.match.poule);
  char match_num_buf[8];
  snprintf(match_num_buf, sizeof(match_num_buf), "%u", state.match.match_num);
  cyrano.Set(MatchNumber, match_num_buf);
  switch (state.match.type) {
  case OPP2::MatchType::TEAM:
    cyrano.Set(CompetitionType, "T");
    break;
  default:
    cyrano.Set(CompetitionType, "I");
    break;
  }

  // Priority: OPP2::Priority to Cyrano (L/R/N)
  switch (state.score.priority) {
  case OPP2::Priority::LEFT:
    cyrano.Set(Priority, "L");
    break;
  case OPP2::Priority::RIGHT:
    cyrano.Set(Priority, "R");
    break;
  default:
    cyrano.Set(Priority, "N");
    break;
  }

  // ── Right fencer fields ────────────────────────────────────────────────

  if (state.fencers.right.fencer.present) {
    cyrano.Set(RightFencerId, state.fencers.right.fencer.id);
    cyrano.Set(RightFencerName, state.fencers.right.fencer.name);
    cyrano.Set(RightFencerNation, state.fencers.right.fencer.nation);
  }

  // Right score
  char right_score_buf[8];
  snprintf(right_score_buf, sizeof(right_score_buf), "%d",
           state.score.right.score);
  cyrano.Set(RightScore, right_score_buf);

  // Right status (U=undefined/active, V=victory, D=defeat, A=abandonment,
  // E=exclusion)
  switch (state.score.right.status) {
  case OPP2::FencerStatus::VICTORY:
    cyrano.Set(RightStatus, "V");
    break;
  case OPP2::FencerStatus::DEFEAT:
    cyrano.Set(RightStatus, "D");
    break;
  case OPP2::FencerStatus::ABANDONMENT:
    cyrano.Set(RightStatus, "A");
    break;
  case OPP2::FencerStatus::EXCLUSION:
    cyrano.Set(RightStatus, "E");
    break;
  case OPP2::FencerStatus::DNS:
    cyrano.Set(RightStatus, "DNS");
    break;
  default:
    cyrano.Set(RightStatus, "U");
    break;
  }

  // Right cards
  cyrano.Set(RightYCard, state.score.right.yellow_card ? "1" : "0");
  char right_red_buf[8];
  snprintf(right_red_buf, sizeof(right_red_buf), "%u",
           state.score.right.red_cards);
  cyrano.Set(RightRCard, right_red_buf);

  // Right lights
  cyrano.Set(RightLight, state.lights.right.on_target ? "1" : "0");
  cyrano.Set(RightWhiteLight, state.lights.right.white ? "1" : "0");

  // Right medical and reserve (known gaps — 0/N for individual competitions)
  cyrano.Set(RightMedicalIntervention, "0");
  cyrano.Set(RightReserveIntroduction, "N");

  // Right P-cards
  char right_pcard_buf[8];
  snprintf(right_pcard_buf, sizeof(right_pcard_buf), "%u",
           state.uw2f.right.p_card);
  cyrano.Set(RightPCards, right_pcard_buf);

  // ── Left fencer fields ─────────────────────────────────────────────────

  if (state.fencers.left.fencer.present) {
    cyrano.Set(LeftFencerId, state.fencers.left.fencer.id);
    cyrano.Set(LeftFencerName, state.fencers.left.fencer.name);
    cyrano.Set(LeftFencerNation, state.fencers.left.fencer.nation);
  }

  // Left score
  char left_score_buf[8];
  snprintf(left_score_buf, sizeof(left_score_buf), "%d",
           state.score.left.score);
  cyrano.Set(LeftScore, left_score_buf);

  // Left status
  switch (state.score.left.status) {
  case OPP2::FencerStatus::VICTORY:
    cyrano.Set(LeftStatus, "V");
    break;
  case OPP2::FencerStatus::DEFEAT:
    cyrano.Set(LeftStatus, "D");
    break;
  case OPP2::FencerStatus::ABANDONMENT:
    cyrano.Set(LeftStatus, "A");
    break;
  case OPP2::FencerStatus::EXCLUSION:
    cyrano.Set(LeftStatus, "E");
    break;
  case OPP2::FencerStatus::DNS:
    cyrano.Set(LeftStatus, "DNS");
    break;
  default:
    cyrano.Set(LeftStatus, "U");
    break;
  }

  // Left cards
  cyrano.Set(LeftYCard, state.score.left.yellow_card ? "1" : "0");
  char left_red_buf[8];
  snprintf(left_red_buf, sizeof(left_red_buf), "%u",
           state.score.left.red_cards);
  cyrano.Set(LeftRCard, left_red_buf);

  // Left lights
  cyrano.Set(LeftLight, state.lights.left.on_target ? "1" : "0");
  cyrano.Set(LeftWhiteLight, state.lights.left.white ? "1" : "0");

  // Left medical and reserve (known gaps — 0/N for individual competitions)
  cyrano.Set(LeftMedicalIntervention, "0");
  cyrano.Set(LeftReserveIntroduction, "N");

  // Left P-cards
  char left_pcard_buf[8];
  snprintf(left_pcard_buf, sizeof(left_pcard_buf), "%u",
           state.uw2f.left.p_card);
  cyrano.Set(LeftPCards, left_pcard_buf);
}

// ════════════════════════════════════════════════════════════════════════════
// Cyrano to OPP2 Conversion (Phase 4)
// ════════════════════════════════════════════════════════════════════════════

OPP2::Fencers
Opp2Handler::convertCyranoToOpp2Fencers(const EFP1Message &cyrano) {
  OPP2::Fencers fencers = {};

  // ── Right fencer ──────────────────────────────────────────────────────
  const char *rightId = cyrano.Get(RightFencerId);
  const char *rightName = cyrano.Get(RightFencerName);
  const char *rightNation = cyrano.Get(RightFencerNation);

  if (!EFP1FieldEmpty(rightId) || !EFP1FieldEmpty(rightName) ||
      !EFP1FieldEmpty(rightNation)) {
    fencers.right.fencer.present = true;
    strncpy(fencers.right.fencer.id, rightId,
            sizeof(fencers.right.fencer.id) - 1);
    strncpy(fencers.right.fencer.name, rightName,
            sizeof(fencers.right.fencer.name) - 1);
    strncpy(fencers.right.fencer.nation, rightNation,
            sizeof(fencers.right.fencer.nation) - 1);
  } else {
    fencers.right.fencer.present = false;
  }

  // ── Left fencer ───────────────────────────────────────────────────────
  const char *leftId = cyrano.Get(LeftFencerId);
  const char *leftName = cyrano.Get(LeftFencerName);
  const char *leftNation = cyrano.Get(LeftFencerNation);

  if (!EFP1FieldEmpty(leftId) || !EFP1FieldEmpty(leftName) ||
      !EFP1FieldEmpty(leftNation)) {
    fencers.left.fencer.present = true;
    strncpy(fencers.left.fencer.id, leftId,
            sizeof(fencers.left.fencer.id) - 1);
    strncpy(fencers.left.fencer.name, leftName,
            sizeof(fencers.left.fencer.name) - 1);
    strncpy(fencers.left.fencer.nation, leftNation,
            sizeof(fencers.left.fencer.nation) - 1);
  } else {
    fencers.left.fencer.present = false;
  }

  return fencers;
}

OPP2::Match Opp2Handler::convertCyranoToOpp2Match(const EFP1Message &cyrano) {
  OPP2::Match match = {};

  // ── Weapon conversion: E/F/S → OPP2::Weapon ───────────────────────────
  const char *weaponStr = cyrano.Get(Weapon);
  if (strcmp(weaponStr, "E") == 0) {
    match.weapon = OPP2::Weapon::EPEE;
  } else if (strcmp(weaponStr, "F") == 0) {
    match.weapon = OPP2::Weapon::FOIL;
  } else if (strcmp(weaponStr, "S") == 0) {
    match.weapon = OPP2::Weapon::SABRE;
  } else {
    match.weapon = OPP2::Weapon::EPEE; // Default
  }

  // ── Round number ──────────────────────────────────────────────────────
  const char *roundStr = cyrano.Get(RoundNumber);
  if (!EFP1FieldEmpty(roundStr)) {
    match.round = static_cast<uint8_t>(std::atoi(roundStr));
  } else {
    match.round = 1; // Default
  }

  // Note: type and phase_type not present in Cyrano, leave as default
  return match;
}

OPP2::Clock Opp2Handler::convertCyranoToOpp2Clock(const EFP1Message &cyrano) {
  OPP2::Clock clock = {};
  clock.running = false; // Cyrano doesn't indicate if clock is running

  // ── Parse MM:SS format → milliseconds ─────────────────────────────────
  const char *stopwatchStr = cyrano.Get(StopWatch);
  if (!EFP1FieldEmpty(stopwatchStr)) {
    const char *colon = strchr(stopwatchStr, ':');
    if (colon) {
      // Format is "MM:SS"
      int minutes = std::atoi(stopwatchStr);
      int seconds = std::atoi(colon + 1);
      clock.time_ms = (minutes * 60 + seconds) * 1000;
    } else {
      // If no colon, assume it's just seconds
      int seconds = std::atoi(stopwatchStr);
      clock.time_ms = seconds * 1000;
    }
  } else {
    clock.time_ms = 0;
  }

  return clock;
}