#include "CyranoHandler.h"
#include "AbsoluteTime.h"
#include "BrokerDiscovery.h"
#include "EFP1Message.h"
#include "Opp2Handler.h"
#include "RTOSSettings.h"
#include "TaskDiagnostics.h"
#include <esp_log.h>
#include <string>

extern const char ca_cert_pem[];
extern const size_t ca_cert_pem_len;

static const char *CYRANO_TAG = "Cyrano";

// Set true to broadcast INFO on the subnet so CMS software can discover online
// pistes without prior configuration. Disabled: we send unicast only, which
// avoids unnecessary traffic. Some commercial CMS products rely on broadcast
// discovery — re-enable here if needed.
static constexpr bool kCyranoBroadcastEnabled = false;
const char *mdnsName = "openpiste";
CyranoHandler::CyranoHandler() : m_CachedStatusValid(false) {
  // ctor
  // Note: State now managed by OPP2::SystemState in Opp2Handler
  // Cached status will be populated on first state update
  m_CompetitionId[0] = '\0';
  m_CachedCyranoString[0] = '\0';
  m_CachedNextCyrano[0] = '\0';
  m_CachedPrevCyrano[0] = '\0';
}

auto &mqttClient = AtlasAsyncMqttClient::getInstance();
char mqttServer[16];           // MQTT Broker address
const int mqttPort = 1883;     // MQTT Broker port (testing: no TLS)
const char *mqttUser = "";     // MQTT username (optional)
const char *mqttPassword = ""; // MQTT password (optional)
char *mqttClientId;            // MQTT Client ID
// ════════════════════════════════════════════════════════════════════════════
// Cache Management (Phase 6 stack safety fix)
// ════════════════════════════════════════════════════════════════════════════

void CyranoHandler::updateCachedStatus(const EFP1Message &status) {
  // Store the base state from Opp2Handler
  m_CachedStatus = status;

  // Rebuild the cached strings with current CompetitionId
  RebuildCachedStrings();
}

void CyranoHandler::RebuildCachedStrings() {
  // Mutate m_CachedStatus in place rather than copying to a local EFP1Message
  // (~1.3KB on the stack) — this runs in UDP callback context (async_udp
  // task, ~4KB stack) via updateFromCyranoMessage()->updateCachedStatus().
  // Command is unconditionally overwritten here on every call.
  // CompetitionId comes from canonical state (set by DISP, via
  // convertOpp2ToCyrano()); the HELLO value is only a default until a DISP
  // has supplied one. (Issue #8)
  m_CachedStatus.Set(Command, "INFO");
  if (m_CachedStatus.Get(CompetitionId)[0] == '\0')
    m_CachedStatus.Set(CompetitionId, m_CompetitionId);

  // Build and cache the INFO, NEXT, PREV Cyrano wire strings
  // CRITICAL: MakeNext/PrevMessageString() use CompetitionId, so it must be set above
  m_CachedStatus.ToString(m_CachedCyranoString, sizeof(m_CachedCyranoString));
  m_CachedStatus.MakeNextMessageString(m_CachedNextCyrano,
                                       sizeof(m_CachedNextCyrano));
  m_CachedStatus.MakePrevMessageString(m_CachedPrevCyrano,
                                       sizeof(m_CachedPrevCyrano));

  // Mark cache as valid
  m_CachedStatusValid = true;
}

void CyranoHandler::Begin() {

  networkpreferences.begin("credentials", false);
  uint32_t PisteNr = networkpreferences.getInt("pisteNr", 304);
  String pisteName = networkpreferences.getString("Pistename", "");
  CyranoPort = networkpreferences.getUShort("CyranoPort", CYRANO_PORT);
  CyranoBroadcastPort =
      networkpreferences.getUShort("CyranoBcPort", CYRANO_BROADCAST_PORT);
  // Note: Piste ID now managed by Opp2Handler, loaded from preferences there

  NextPeriodicalUpdate = millis() + 10000;
  strncpy(mqttServer,
          networkpreferences.getString("MqttBroker", "10.154.1.130").c_str(),
          16);
  mqttServer[15] = '\0'; // strncpy does not guarantee NUL-termination when the source is >= 16 bytes
  networkpreferences.end();

  // PisteNr is uint32_t; NVS getInt() returning -1 (unset) wraps to
  // 4294967295, a 10-digit value -- "Piste_001"-sized alloc overflowed the
  // heap for any PisteNr >= 10000, including that unset case. 24 bytes
  // covers "Piste_" (6) + up to 10 digits + NUL with margin.
  mqttClientId = (char *)malloc(24);
  snprintf(mqttClientId, 24, "Piste_%.3u", PisteNr);

  // NOTE: MQTT callbacks, connection, and NTP now managed by Opp2Handler
  // CyranoHandler still uses the shared mqttClient for publishing

  IPAddress theBroker;
  uint16_t resolvedPort = mqttPort; // Default port

  theBroker.fromString(mqttServer);

  // Static/configured IP first, no waiting -- it's already a concrete
  // address with zero resolution latency, and many deployments have no
  // mDNS responder on the network at all (see 2026-09-18 discussion).
  // BrokerDiscovery races a background mDNS lookup against the MQTT
  // client's own built-in reconnect against this address, and switches
  // over if mDNS wins; it stops entirely once connected.
  mqttClient.setServer(theBroker, resolvedPort);
  mqttClient.setTLS(false);
  mqttClient.setCredentials(mqttUser, mqttPassword);
  mqttClient.setClientId(mqttClientId);
  BrokerDiscovery::getInstance().Begin(mdnsName, resolvedPort);

  // NOTE: LWT set by Opp2Handler (OPP2 is primary protocol)

  // ── CMS packet queue + dedicated task (stack safety) ──────────────────
  // See the m_RxSlots comment in CyranoHandler.h. Must exist before
  // CheckConnection() binds the UDP socket and installs the callback.
  m_RxQueue = xQueueCreate(kRxSlots - 1, sizeof(uint8_t));
  TaskHandle_t rxTaskHandle = nullptr;
  xTaskCreatePinnedToCore(rxTask, "cyrano_rx", STACK_CYRANO_RX, this,
                          PRIORITY_CYRANO_RX, &rxTaskHandle, CORE_CYRANO_RX);
  TaskDiagnostics::Register(rxTaskHandle, "cyrano_rx");
}

bool CyranoHandler::EnqueueSoftwarePacket(const uint8_t *data, size_t len) {
  if (!m_RxQueue)
    return false;
  if (len >= EFP1Message::kMaxWireMessageLength)
    len = EFP1Message::kMaxWireMessageLength - 1; // keep room for the NUL
  const uint8_t slot = m_RxHead;
  memcpy(m_RxSlots[slot], data, len);
  m_RxSlots[slot][len] = '\0';
  if (xQueueSend(m_RxQueue, &slot, 0) != pdTRUE) {
    ESP_LOGW(CYRANO_TAG, "[Cyrano] RX queue full, dropping packet");
    return false;
  }
  m_RxHead = (m_RxHead + 1) % kRxSlots;
  return true;
}

void CyranoHandler::rxTask(void *pvParam) {
  CyranoHandler *self = static_cast<CyranoHandler *>(pvParam);
  uint8_t slot;
  while (true) {
    if (xQueueReceive(self->m_RxQueue, &slot, portMAX_DELAY) == pdTRUE)
      self->ProcessMessageFromSoftware(EFP1Message(self->m_RxSlots[slot]));
  }
}

CyranoHandler::~CyranoHandler() {
  // dtor
}

void CyranoHandler::SetPisteID(const std::string &ID) {
  // Update canonical state in Opp2Handler
  Opp2Handler::getInstance().SetPisteID(ID.c_str());
}

void CyranoHandler::ClearOnACK() {
  // Note: State now managed by OPP2::SystemState in Opp2Handler
  // Clearing is handled when software sends new fencer data via DISP
}

// Level 1: mirror the raw EFP1.1 INFO to MQTT. Retained, so the broker
// holds the current INFO for late-joining subscribers; published only when
// the content changes (state change or DISP), not on HELLO replies or the
// 17 s periodic resend, which add nothing to a retained topic (issue #11).
// NEXT/PREV are published non-retained, which leaves this retained INFO in
// place (official level1.md §4.6/§5, issue #16).
static void PublishInfoToMqtt(const char *msg, size_t len) {
  if (!mqttClient.isConnected())
    return;
  char efp1Topic[64];
  char pisteId[OPP2::PISTE_ID_MAX];
  Opp2Handler::getInstance().getPisteId(pisteId);
  snprintf(efp1Topic, sizeof(efp1Topic), "openpiste/%s/apparatus/efp1",
           pisteId);
  mqttClient.publish(efp1Topic, 0, true, msg, len);
}

// Sends INFO over UDP: unicast to the CMS and, if enabled, broadcast. The
// MQTT mirror is separate (PublishInfoToMqtt), so periodic resends and HELLO
// replies don't republish an unchanged retained message.
void CyranoHandler::SendInfoMessage() {
  if (!bOKToSend)
    return;

  // ── Use cached strings - NO string building in callback ───────────────
  // Strings pre-built by RebuildCachedStrings() when state/CompetitionId
  // changes
  if (!m_CachedStatusValid) {
    // Cache not yet initialized - skip this send
    return;
  }

  // Logged here, not at the EVENT_CYRANO_SEND_INFO call site -- moved
  // 2026-08-14: that call site logged "Sending INFO message"
  // unconditionally, before either of the two early-returns above, so it
  // fired (misleadingly) on every state change even with no CMS ever
  // connected (bOKToSend stays false until a real HELLO arrives) --
  // nothing was actually going out despite the log claiming otherwise.
  ESP_LOGI(CYRANO_TAG, "[Opp2→Cyrano] Sending INFO message");

  // Use cached string directly - zero stack allocations
  const char *pCyranoMsg = m_CachedCyranoString;
  size_t cyranoLen = strlen(m_CachedCyranoString);

  // Unicast only while the CMS is live (a HELLO within the last 40 s). A
  // silent CMS stops getting INFO at its old address, which may by now be
  // another machine or software that moved this piste elsewhere (issue
  // #11). The next HELLO is answered with an INFO, so it resyncs at once.
  // Broadcast keeps going regardless, for repeaters and displays while the
  // CMS is briefly away (bOKToSend stays set for that reason).
  if (bSoftwareIsLive)
    CyranoHandlerudpRcv.writeTo((uint8_t *)pCyranoMsg, cyranoLen,
                                SoftwareIPAddress(), CyranoPort,
                                TCPIP_ADAPTER_IF_STA);
  if (kCyranoBroadcastEnabled)
    CyranoHandlerudpBroadcast.broadcastTo((uint8_t *)pCyranoMsg, cyranoLen,
                                          CyranoBroadcastPort,
                                          TCPIP_ADAPTER_IF_STA);

  return;
}

void CyranoHandler::ProcessMessageFromSoftware(const EFP1Message &input,
                                               bool bVerifyPisteID) {
  if (bVerifyPisteID) {
    // Get piste ID from canonical OPP2 state (stack-efficient)
    char pisteId[OPP2::PISTE_ID_MAX];
    Opp2Handler::getInstance().getPisteId(pisteId);
    if (strcmp(input.Get(PisteId), pisteId) != 0)
      return; // wrong Piste
  }
  switch (input.GetType()) {
  case HELLO:
    bOKToSend = true;
    bSoftwareIsLive = true;
    LastHelloReception = millis();
    {
      // If the cached id is the previous HELLO's default (no DISP id in
      // canonical state), clear it so RebuildCachedStrings() picks up the
      // new HELLO value. A DISP-supplied id is left alone. (Issue #8)
      const bool cachedIsHelloDefault =
          strcmp(m_CachedStatus.Get(CompetitionId), m_CompetitionId) == 0;
      strncpy(m_CompetitionId, input.Get(CompetitionId),
              sizeof(m_CompetitionId) - 1);
      m_CompetitionId[sizeof(m_CompetitionId) - 1] = '\0';
      if (cachedIsHelloDefault)
        m_CachedStatus.Set(CompetitionId, "");
    }

    if (m_CachedStatusValid) {
      RebuildCachedStrings();
    }
    SendInfoMessage();
    break;

  case DISP: {

    OPP2::ApparatusState apparatusState;
    Opp2Handler::getInstance().updateFromCyranoMessage(input, apparatusState);
    StateChanged(EVENT_CYRANO_STATE_LOCKED); // Lock FSM — only BEGIN can unlock
    SendInfoMessage();                       // Reply to CMS with current state
    if (bOKToSend && m_CachedStatusValid)    // DISP changed the content
      PublishInfoToMqtt(m_CachedCyranoString, strlen(m_CachedCyranoString));
  } break;

  case ACK:
    ClearOnACK();
    Opp2Handler::getInstance().ProcessCyranoACK(); // ENDING → WAITING
    break;

  case NAK:
    // The software doesn't accept the "END" message: E → H in canonical
    // state. The transition sends INFO (state H) and the resulting
    // EVENT_CYRANO_STATE_H sets m_State. Outside ENDING the NAK is ignored
    // and nothing is sent, so a NAK can never start an INFO/NAK loop.
    Opp2Handler::getInstance().ProcessCyranoNAK();
    break;
    ESP_LOGE(CYRANO_TAG, "%s", "Interesting, I should never ever get here");
  }
  // Note: Cache is push-updated by Opp2Handler when state changes
}

void CyranoHandler::ProcessUIEvents(uint32_t const event) {
  // ────────────────────────────────────────────────────────────────────────
  // Button handling moved to Opp2Handler (canonical state owner)
  // Opp2Handler fires EVENT_CYRANO_SEND_XXX events to trigger message sends
  // This method kept for compatibility but does nothing
  // ────────────────────────────────────────────────────────────────────────
}

void CyranoHandler::update(Opp2Handler *subject, uint32_t eventtype) {
  // Handle message send requests from Opp2Handler
  switch (eventtype) {
  case EVENT_CYRANO_SEND_INFO:
    // Send INFO message with current state -- SendInfoMessage() itself
    // logs, only once it knows it's actually past the bOKToSend gate.
    SendInfoMessage();
    // A state change: the only INFO (besides DISP) that goes to MQTT.
    if (bOKToSend && m_CachedStatusValid)
      PublishInfoToMqtt(m_CachedCyranoString, strlen(m_CachedCyranoString));
    break;

  case EVENT_CYRANO_SEND_NEXT:
    // Send NEXT message (WAITING state only per Cyrano spec)
    ESP_LOGI(CYRANO_TAG, "[Opp2→Cyrano] Sending NEXT message");
    if (!m_CachedStatusValid) {
      ESP_LOGW(CYRANO_TAG, "[Opp2→Cyrano] NEXT: Cache not valid yet");
      return;
    }
    {
      const char *pCyranoMsg = m_CachedNextCyrano;
      size_t cyranoLen = strlen(m_CachedNextCyrano);
      CyranoHandlerudpRcv.writeTo((uint8_t *)pCyranoMsg, cyranoLen,
                                  SoftwareIPAddress(), CyranoPort,
                                  TCPIP_ADAPTER_IF_STA);
      if (mqttClient.isConnected()) {
        char efp1Topic[64];
        char pisteId[OPP2::PISTE_ID_MAX];
        Opp2Handler::getInstance().getPisteId(pisteId);
        snprintf(efp1Topic, sizeof(efp1Topic), "openpiste/%s/apparatus/efp1", pisteId);
        mqttClient.publish(efp1Topic, 0, false, pCyranoMsg, cyranoLen);
      }
    }
    break;

  case EVENT_CYRANO_SEND_PREV:
    // Send PREV message (WAITING state only per Cyrano spec)
    ESP_LOGI(CYRANO_TAG, "[Opp2→Cyrano] Sending PREV message");
    if (!m_CachedStatusValid) {
      ESP_LOGW(CYRANO_TAG, "[Opp2→Cyrano] PREV: Cache not valid yet");
      return;
    }
    {
      const char *pCyranoMsg = m_CachedPrevCyrano;
      size_t cyranoLen = strlen(m_CachedPrevCyrano);
      CyranoHandlerudpRcv.writeTo((uint8_t *)pCyranoMsg, cyranoLen,
                                  SoftwareIPAddress(), CyranoPort,
                                  TCPIP_ADAPTER_IF_STA);
      if (mqttClient.isConnected()) {
        char efp1Topic[64];
        char pisteId[OPP2::PISTE_ID_MAX];
        Opp2Handler::getInstance().getPisteId(pisteId);
        snprintf(efp1Topic, sizeof(efp1Topic), "openpiste/%s/apparatus/efp1", pisteId);
        mqttClient.publish(efp1Topic, 0, false, pCyranoMsg, cyranoLen);
      }
    }
    break;

  case EVENT_CYRANO_STATE_H:
    m_State = HALT;
    StateChanged(eventtype); // relay bout state to FSM (issue #15)
    break;
  case EVENT_CYRANO_STATE_W:
    m_State = WAITING;
    StateChanged(eventtype);
    break;
  case EVENT_CYRANO_STATE_F:
    m_State = FENCING;
    StateChanged(eventtype);
    break;
  case EVENT_CYRANO_STATE_P:
    m_State = PAUSE;
    StateChanged(eventtype);
    break;
  case EVENT_CYRANO_STATE_E:
    m_State = ENDING;
    StateChanged(eventtype); // FSM blocks stopwatch start while Ending
    break;

  case EVENT_CYRANO_STATE_UNLOCKED:
    // FSM observes CyranoHandler (not Opp2Handler), so relay unlock to FSM
    StateChanged(EVENT_CYRANO_STATE_UNLOCKED);
    break;

  default:
    // Other events not handled
    break;
  }
}

#define MASK_ANY_ORANGE (MASK_ORANGE_L | MASK_ORANGE_R)

void CyranoHandler::ProcessLightsChange(uint32_t eventtype) {
  // Note: Lights already updated in Opp2Handler via updateLightsInternal
  // (Phase 2) No need to duplicate state here - just trigger Cyrano message
  // send (Handled in update() method which calls SendInfoMessage())
}

void ProcessCyranoPacket(AsyncUDPPacket packet) {

  // If Software is live, we know the IP address. If the received packet does
  // come from the Software, we can ignore it.
  CyranoHandler &MyCyranoHandler = CyranoHandler::getInstance();
  if (MyCyranoHandler.SoftwareIsLive()) {
    if (MyCyranoHandler.SoftwareIPAddress() != packet.remoteIP())
      return;
  } else {
    if (!strncmp((char *)packet.data() + 8, "HELLO", 5)) {
      MyCyranoHandler.SoftwareIPAddress(packet.remoteIP());
    } else
      return;
  }
  // ESP_LOGE(CYRANO_TAG, "%s",(char*)packet.data());
  // Runs in async_udp context (~4KB stack): no parsing here -- see
  // CyranoHandler::EnqueueSoftwarePacket().
  MyCyranoHandler.EnqueueSoftwarePacket(packet.data(), packet.length());
}

void CyranoHandler::CheckConnection() {
  // Detect WiFi drop and reset connection flags so sockets are re-bound on
  // reconnect.  Also restart the HELLO timeout clock so the 40 s countdown
  // does not fire for time the CMS was simply unreachable.
  if (WiFi.status() != WL_CONNECTED) {
    if (bWifiConnected) {
      ESP_LOGW(CYRANO_TAG, "[Cyrano] WiFi lost — resetting UDP/MQTT flags");
      bWifiConnected = false;
      budpCyranoConnected = false;
      bmqttCyranoConnected = false;
      bCyranoConnected = false;
      LastHelloReception = millis();
    }
    return;
  }

  if (bCyranoConnected) {
    if (bSoftwareIsLive) {
      if (LastHelloReception + 40000 < millis()) {
        bSoftwareIsLive = false;
        StateChanged(EVENT_CYRANO_STATE_W);
      }
    }
    if (budpCyranoConnected && bmqttCyranoConnected)
      return;
  }

  if (WiFi.status() == WL_CONNECTED) {
    if (!bWifiConnected) {
      bWifiConnected = true;
    }
    // NOTE: MQTT connection now managed by Opp2Handler
    // CyranoHandler just checks if MQTT is available
    if (!bCyranoConnected && mqttClient.isConnected()) {
      bmqttCyranoConnected = true;
      bCyranoConnected = true;
    }

    if (!budpCyranoConnected) {
      // budpCyranoConnected is only set true on an actual successful
      // listen() -- traced 2026-08-13: it was previously set unconditionally
      // here regardless of listen()'s return value, so a single failed
      // attempt (e.g. a timing race right after boot, before the network
      // stack is fully ready) permanently blocked this retry guard for the
      // rest of the boot session -- CheckConnection() runs every main-loop
      // iteration, but this block would never be entered again. Confirmed
      // on real hardware: nothing was bound to CyranoPort at all (verified
      // via ICMP port-unreachable), consistent with this exact failure mode.
      if (CyranoHandlerudpRcv.listen(CyranoPort)) {
        ESP_LOGI(CYRANO_TAG, "%s", "Cyrano Listening on IP: ");
        ESP_LOGI(CYRANO_TAG, "%s", (WiFi.localIP().toString()).c_str());
        CyranoHandlerudpRcv.onPacket(
            [](AsyncUDPPacket packet) { ProcessCyranoPacket(packet); });

        // NOTE: MQTT connection now started by Opp2Handler

        budpCyranoConnected = true;
        bCyranoConnected = true;
      } else {
        ESP_LOGW(CYRANO_TAG, "[Cyrano] listen(%u) failed, will retry", CyranoPort);
      }
    }
  }
}

void CyranoHandler::PeriodicallyBroadcastStatus() {
  if (!bOKToSend)
    return;
  if (NextPeriodicalUpdate > millis())
    return;
  NextPeriodicalUpdate = millis() + 17000;
  SendInfoMessage();
  return;
}

