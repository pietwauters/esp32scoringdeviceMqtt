
// Copyright (c) Piet Wauters 2022 <piet.wauters@gmail.com>
// platformio.ini sets -DLOG_LOCAL_LEVEL=0 (ESP_LOG_NONE) globally, silencing
// all ESP_LOGx output including errors. Overridden here (before
// AtlasAsyncMqttClient.h, which pulls in esp_log.h) so this file's own logging
// — including the new Tier A fragment-reassembly/mTLS logging — is visible
// while debugging.
// #undef LOG_LOCAL_LEVEL
// #define LOG_LOCAL_LEVEL ESP_LOG_INFO

#include "AtlasAsyncMqttClient.h"
#include "RTOSSettings.h"
#include "TaskDiagnostics.h"
#include "esp_task_wdt.h"
#include <Preferences.h>
#include <cstring>
#include <iostream>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509.h>

bool AtlasAsyncMqttClient::isConnected() { return m_connected; }

static const char *TAG = "ATLAS_MQTT";

AtlasAsyncMqttClient::AtlasAsyncMqttClient() {}

AtlasAsyncMqttClient::~AtlasAsyncMqttClient() {
  if (client) {
    esp_mqtt_client_stop(client);
    esp_mqtt_client_destroy(client);
    client = nullptr;
  }
}

void AtlasAsyncMqttClient::setServer(IPAddress ip, uint16_t port) {
  m_host = std::string(ip.toString().c_str());
  m_port = port;
}

void AtlasAsyncMqttClient::setServer(const std::string host, uint16_t port) {
  m_host = host;
  m_port = port;
}

void AtlasAsyncMqttClient::setCredentials(const char *username,
                                          const char *password) {
  m_username = username ? username : "";
  m_password = password ? password : "";
}

void AtlasAsyncMqttClient::setClientId(const char *clientId) {
  m_clientId = clientId ? clientId : "";
}
void AtlasAsyncMqttClient::onConnect(mqtt_connect_cb_t cb) {
  connectCb = std::move(cb);
}

void AtlasAsyncMqttClient::onDisconnect(mqtt_disconnect_cb_t cb) {
  disconnectCb = std::move(cb);
}

void AtlasAsyncMqttClient::onMessage(mqtt_message_cb_t cb) {
  messageCb = std::move(cb);
}

void AtlasAsyncMqttClient::onSubscribe(mqtt_subscribe_cb_t cb) {
  subscribeCb = std::move(cb);
}

void AtlasAsyncMqttClient::publish(const char *topic, int qos, bool retain,
                                   const char *payload) {
  publish(topic, qos, retain, payload, payload ? strlen(payload) : 0);
}

void AtlasAsyncMqttClient::publish(const char *topic, int qos, bool retain,
                                   const void *payload, size_t length) {
  if (!client || !isConnected())
    return;
  enqueuePublish(topic, qos, retain, payload, length, 0);
}

void AtlasAsyncMqttClient::publishWaitForSlot(const char *topic, int qos,
                                              bool retain, const char *payload,
                                              TickType_t wait) {
  if (!client || !isConnected())
    return;
  enqueuePublish(topic, qos, retain, payload, payload ? strlen(payload) : 0,
                 wait);
}

// ── Outbox ─────────────────────────────────────────────────────────────────
// esp_mqtt_client_publish() blocks its caller: it takes esp-mqtt's internal
// API lock, which mqtt_task holds during socket writes (up to
// network_timeout_ms on a degraded link) and during the whole (re)connect /
// TLS handshake, and then writes to the socket itself. Calling it from the
// FSM/scoring path could therefore stall scoring for seconds. Every publish
// is instead copied into a fixed slot and sent by outboxTask, the only task
// that ever waits on the network.
//
// Fragmentation: slots, queues and the task stack are all static (.bss), so
// the outbox never touches the heap. Slot indices (not the ~612-byte slots
// themselves) go through the queues, so callers fill the slot in place and
// put nothing large on their own stack.
namespace {
constexpr size_t OUTBOX_TOPIC_MAX = 96;    // longest real topic is ~50 chars
constexpr size_t OUTBOX_PAYLOAD_MAX = 512; // = Opp2Handler's payloadBuf[512]

struct OutboxSlot {
  uint8_t qos;
  bool retain;
  uint16_t len;
  char topic[OUTBOX_TOPIC_MAX];
  char payload[OUTBOX_PAYLOAD_MAX];
};

OutboxSlot s_Slots[QUEUE_DEPTH_MQTT_OUTBOX];
StaticQueue_t s_FreeSlotsQueue;
StaticQueue_t s_ReadySlotsQueue;
uint8_t s_FreeSlotsStorage[QUEUE_DEPTH_MQTT_OUTBOX];
uint8_t s_ReadySlotsStorage[QUEUE_DEPTH_MQTT_OUTBOX];
StaticTask_t s_OutboxTaskTcb;
StackType_t s_OutboxTaskStack[STACK_MQTT_OUTBOX];
} // namespace

void AtlasAsyncMqttClient::createOutbox() {
  if (m_FreeSlots) // once per boot; survives disconnect()/reconnect
    return;
  m_FreeSlots = xQueueCreateStatic(QUEUE_DEPTH_MQTT_OUTBOX, sizeof(uint8_t),
                                   s_FreeSlotsStorage, &s_FreeSlotsQueue);
  m_ReadySlots = xQueueCreateStatic(QUEUE_DEPTH_MQTT_OUTBOX, sizeof(uint8_t),
                                    s_ReadySlotsStorage, &s_ReadySlotsQueue);
  for (uint8_t i = 0; i < QUEUE_DEPTH_MQTT_OUTBOX; i++)
    xQueueSend(m_FreeSlots, &i, 0);
  TaskHandle_t handle = xTaskCreateStaticPinnedToCore(
      outboxTask, "mqtt_outbox", STACK_MQTT_OUTBOX, this, PRIORITY_MQTT_OUTBOX,
      s_OutboxTaskStack, &s_OutboxTaskTcb, CORE_MQTT_OUTBOX);
  TaskDiagnostics::Register(handle, "mqtt_outbox");
}

void AtlasAsyncMqttClient::enqueuePublish(const char *topic, int qos,
                                          bool retain, const void *payload,
                                          size_t length, TickType_t wait) {
  size_t topicLen = strlen(topic);
  if (!m_FreeSlots || topicLen >= OUTBOX_TOPIC_MAX ||
      length >= OUTBOX_PAYLOAD_MAX) {
    // Doesn't fit a slot (e.g. the Tier A provisioning request -- rare, never
    // on the scoring path): direct, blocking publish as before.
    ESP_LOGW(TAG, "Outbox bypass (%u bytes): %s", (unsigned)length, topic);
    esp_mqtt_client_publish(client, topic, static_cast<const char *>(payload),
                            length, qos, retain);
    return;
  }
  uint8_t idx;
  if (xQueueReceive(m_FreeSlots, &idx, wait) != pdTRUE) {
    ESP_LOGW(TAG, "Outbox full, dropped: %s", topic);
    return;
  }
  OutboxSlot &slot = s_Slots[idx];
  slot.qos = qos;
  slot.retain = retain;
  slot.len = length;
  memcpy(slot.topic, topic, topicLen + 1);
  if (length)
    memcpy(slot.payload, payload, length);
  slot.payload[length] = '\0';
  xQueueSend(m_ReadySlots, &idx, 0); // can't fail: depth == slot count
}

void AtlasAsyncMqttClient::outboxTask(void *pvParam) {
  auto *self = static_cast<AtlasAsyncMqttClient *>(pvParam);
  uint8_t idx;
  while (true) {
    if (xQueueReceive(self->m_ReadySlots, &idx, portMAX_DELAY) != pdTRUE)
      continue;
    const OutboxSlot &slot = s_Slots[idx];
    // Re-check: the link may have dropped while this sat in the outbox.
    if (self->client && self->isConnected())
      esp_mqtt_client_publish(self->client, slot.topic, slot.payload, slot.len,
                              slot.qos, slot.retain);
    xQueueSend(self->m_FreeSlots, &idx, 0);
  }
}

void AtlasAsyncMqttClient::publishString(const char *topic, int qos,
                                         bool retain,
                                         const std::string &payload) {
  publish(topic, qos, retain, payload.c_str(), payload.length());
}

// Tier A (OpenPiste/protocols level2.md §30.5) mTLS. cert_pem/key_pem are this device's own
// provisioned certificate + private key (TierAProvisioning persists both in
// NVS); ca_pem, if given, overrides whatever setTLS() already set — both are
// equally valid ways to supply the same broker CA, kept as separate parameters
// only because that's the signature already declared in the header.
void AtlasAsyncMqttClient::setTlsCerts(const char *cert_pem,
                                       const char *key_pem,
                                       const char *ca_pem) {
  m_client_cert = cert_pem ? cert_pem : "";
  m_client_key = key_pem ? key_pem : "";
  if (ca_pem)
    m_ca_cert = ca_pem;
  m_connectError = ConnectError::None; // it was about the previous certificate
}

void AtlasAsyncMqttClient::setWill(const char *topic, const char *message,
                                   int qos, bool retain) {
  m_lwtTopic = topic;
  m_lwtMessage = message;
  m_lwtQos = qos;
  m_lwtRetain = retain;
  m_lwtEnabled = true;
}

void AtlasAsyncMqttClient::subscribe(const char *topic, int qos) {
  if (!client || !isConnected())
    return;
  esp_mqtt_client_subscribe(client, topic, qos);
}

void AtlasAsyncMqttClient::unsubscribe(const char *topic) {
  // Not connected: nothing to undo -- clean session (the default here)
  // already dropped every subscription along with the old connection.
  if (!client || !isConnected())
    return;
  esp_mqtt_client_unsubscribe(client, topic);
}

esp_err_t
AtlasAsyncMqttClient::mqttEventHandlerCb(esp_mqtt_event_handle_t event) {
  auto *instance = static_cast<AtlasAsyncMqttClient *>(event->user_context);
  if (instance) {
    instance->handleEvent(event);
  }
  return ESP_OK;
}

void AtlasAsyncMqttClient::collectMessage(esp_mqtt_event_handle_t event) {
  // A message larger than esp-mqtt's internal buffer (default 1024 bytes)
  // arrives split across several MQTT_EVENT_DATA events — current_data_offset
  // == 0 marks the first fragment (the only one carrying the topic);
  // reassemble until current_data_offset + data_len reaches total_data_len.
  if (event->current_data_offset == 0) {
    m_incomingTopic.assign(event->topic, event->topic_len);
    m_incomingPayload.clear();
    m_incomingPayload.reserve(event->total_data_len);
  }
  m_incomingPayload.append(event->data, event->data_len);

  if (event->current_data_offset + event->data_len >= event->total_data_len) {
    ESP_LOGI(TAG, "MQTT_EVENT_DATA complete (%d bytes, topic %s)",
             event->total_data_len, m_incomingTopic.c_str());
    if (messageCb)
      messageCb(m_incomingTopic.c_str(), m_incomingPayload.c_str(),
                m_incomingPayload.size());
  }
}

void AtlasAsyncMqttClient::handleRequestOnlyEvent(
    esp_mqtt_event_handle_t event) {
  switch (event->event_id) {
  case MQTT_EVENT_CONNECTED:
    m_requestSent = false;
    esp_mqtt_client_subscribe(event->client, m_responseTopic.c_str(), 1);
    break;
  case MQTT_EVENT_SUBSCRIBED:
    if (m_requestSent)
      break;
    m_requestSent = true;
    m_requestSentAtMs = millis();
    esp_mqtt_client_publish(event->client, m_requestTopic.c_str(),
                            m_requestPayload.c_str(), m_requestPayload.size(),
                            1, false);
    break;
  case MQTT_EVENT_DATA:
    collectMessage(event);
    break;
  default:
    break;
  }
}

void AtlasAsyncMqttClient::handleEvent(esp_mqtt_event_handle_t event) {
  if (event->event_id == MQTT_EVENT_CONNECTED) {
    m_linkUpSinceMs = millis();
    m_linkUp = true;
  } else if (event->event_id == MQTT_EVENT_DISCONNECTED) {
    m_linkUp = false;
  }
  if (m_requestOnly) {
    handleRequestOnlyEvent(event);
    return;
  }
  switch (event->event_id) {
  case MQTT_EVENT_CONNECTED:
    ESP_LOGI(TAG, "MQTT_EVENT_CONNECTED");
    m_connected = true;
    m_connectError = ConnectError::None;
    if (connectCb)
      connectCb(event->session_present);
    break;
  case MQTT_EVENT_DISCONNECTED:
    ESP_LOGI(TAG, "MQTT_EVENT_DISCONNECTED");
    m_connected = false;
    if (disconnectCb)
      disconnectCb();
    break;
  case MQTT_EVENT_ERROR:
    m_lastEspError = event->error_handle->esp_tls_last_esp_err;
    m_lastTlsError = event->error_handle->esp_tls_stack_err;
    if (event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
      m_connectError = ConnectError::LoginRefused;
    } else if (event->error_handle->esp_tls_last_esp_err !=
               ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED) {
      m_connectError = ConnectError::Unreachable;
    } else {
      // mbedtls error codes are negative, esp-tls stores them as positive.
      switch (event->error_handle->esp_tls_stack_err) {
      // Mosquitto sends an alert ("certificate revoked") and closes at once, while
      // this side is still sending the rest of its handshake. The alert is then
      // usually lost and only a cut connection remains.
      case -MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE:
      case -MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY:
      case -MBEDTLS_ERR_SSL_CONN_EOF:
      case -MBEDTLS_ERR_NET_CONN_RESET:
      case -MBEDTLS_ERR_NET_SEND_FAILED:
      case -MBEDTLS_ERR_NET_RECV_FAILED:
        m_connectError = ConnectError::CertificateRefused;
        break;
      case -MBEDTLS_ERR_X509_CERT_VERIFY_FAILED:
        m_connectError = ConnectError::BrokerNotTrusted;
        break;
      default: // e.g. out of memory
        m_connectError = ConnectError::Unreachable;
      }
    }
    break;
  case MQTT_EVENT_DATA:
    collectMessage(event);
    break;
  case MQTT_EVENT_SUBSCRIBED:
    ESP_LOGI(TAG, "MQTT_EVENT_SUBSCRIBED, msg_id=%d", event->msg_id);
    if (subscribeCb)
      subscribeCb(event->msg_id, 1); // assume QoS 1
    break;
  default:
    break;
  }
}

void AtlasAsyncMqttClient::begin() {
  if (m_HasBegun)
    return;

  createOutbox();
  m_linkUp = false; // a stopped client doesn't report that it disconnected

  esp_mqtt_client_config_t mqtt_cfg = {};

  // ESP-IDF default (6144) overflows under real mTLS + publish load -- see
  // RTOSSettings.h's STACK_MQTT_TASK comment for the crash that found this.
  mqtt_cfg.task_stack = STACK_MQTT_TASK;

  mqtt_cfg.host = m_host.c_str();
  const bool useTls = m_tlsEnabled && !m_requestOnly;
  mqtt_cfg.port = m_requestOnly ? PLAIN_PORT : m_port;
  mqtt_cfg.transport =
      useTls ? MQTT_TRANSPORT_OVER_SSL : MQTT_TRANSPORT_OVER_TCP;

  mqtt_cfg.username = m_username.empty() ? nullptr : m_username.c_str();
  mqtt_cfg.password = m_password.empty() ? nullptr : m_password.c_str();
  mqtt_cfg.client_id = m_clientId.empty() ? nullptr : m_clientId.c_str();
  mqtt_cfg.event_handle = mqttEventHandlerCb;
  mqtt_cfg.user_context = this;
  if (m_lwtEnabled && !m_requestOnly) {
    mqtt_cfg.lwt_topic = m_lwtTopic.c_str();
    mqtt_cfg.lwt_msg = m_lwtMessage.c_str();
    mqtt_cfg.lwt_qos = m_lwtQos;
    mqtt_cfg.lwt_retain = m_lwtRetain;
  }
  // Fast disconnect/reconnect settings
  mqtt_cfg.keepalive = 5;               // seconds, fast dead peer detection
  mqtt_cfg.reconnect_timeout_ms = 2000; // ms, fast reconnect
  mqtt_cfg.network_timeout_ms = 5000;   // ms, fast socket timeout

  // TLS / CA certificate (optional, for server cert verification)
  if (useTls && !m_ca_cert.empty()) {
    mqtt_cfg.cert_pem = m_ca_cert.c_str();
    ESP_LOGE(TAG, "certificate set");

    // KNOWN TRADEOFF — decided deliberately 2026-07-14, revisit if this ever
    // needs tightening:
    //
    // This device connects via a resolved IP address (m_host, set from
    // MDNSResolver::resolveHostname()'s IPAddress result in
    // CyranoHandler::Begin()), never a hostname string. The broker's TLS
    // certificate (scripts/generate-tls-cert.sh, on the Atlas side) only lists
    // "openpiste.local" / "localhost" / "127.0.0.1" in its SAN — never an
    // arbitrary LAN IP. Confirmed on real hardware: without the line below,
    // every mTLS connection attempt fails the handshake with
    // "Failed to verify peer certificate!" (mbedtls -0x2700,
    // MBEDTLS_ERR_X509_CERT_VERIFY_FAILED), unconditionally, regardless of
    // whether the certificate is otherwise entirely valid.
    //
    // skip_cert_common_name_check disables ONLY the hostname/CN-vs-SAN match —
    // the certificate CHAIN is still fully verified against m_ca_cert above
    // (Atlas's own locally-generated CA; nothing else is trusted). A rogue
    // device still cannot pass this handshake without a certificate actually
    // signed by that CA. This was a deliberate choice, not an oversight: full
    // hostname verification would need CyranoHandler::Begin() to connect via
    // the "openpiste.local" hostname string instead of a pre-resolved IP —
    // that touches shared connection-setup code the existing anonymous/legacy
    // Cyrano path also depends on, judged a bigger/riskier change than this
    // narrower one for now. Revisit if that ever changes, or if this
    // trust-model tradeoff (OpenPiste/protocols level2.md §30.1: "physically-secured local
    // network... not bank-grade") stops being acceptable for a given
    // deployment.
    mqtt_cfg.skip_cert_common_name_check = true;
  }

  // Tier A (OpenPiste/protocols level2.md §30.5) mTLS — this device's own provisioned client
  // certificate, presented to the broker at the TLS handshake. Additive: a
  // never-provisioned device leaves these empty and connects exactly as before
  // (anonymous, whatever setCredentials()/username-password may separately
  // add).
  if (useTls && !m_client_cert.empty() && !m_client_key.empty()) {
    mqtt_cfg.client_cert_pem = m_client_cert.c_str();
    mqtt_cfg.client_key_pem = m_client_key.c_str();
    ESP_LOGI(TAG, "Tier A client certificate set");
  }

  client = esp_mqtt_client_init(&mqtt_cfg);
  if (client == nullptr) {
    return;
  }
  // Try to start the MQTT client and check the return value
  esp_err_t err = esp_mqtt_client_start(client);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to start MQTT client: %d", err);
    return;
  }
  esp_mqtt_client_register_event(
      client, static_cast<esp_mqtt_event_id_t>(ESP_EVENT_ANY_ID),
      &AtlasAsyncMqttClient::eventHandler, this);

  m_HasBegun = true;
}

void AtlasAsyncMqttClient::clearWill() {
  m_lwtTopic.clear();
  m_lwtMessage.clear();
  m_lwtQos = 0;
  m_lwtRetain = false;
  m_lwtEnabled = false;
}

void AtlasAsyncMqttClient::disconnect() {
  if (client) {
    esp_mqtt_client_stop(client);
    esp_mqtt_client_destroy(client);
    client = nullptr;
    m_HasBegun = false;
    ESP_LOGI(TAG, "MQTT client disconnected and destroyed");
  }
}
void AtlasAsyncMqttClient::reconnectWithNewSettings() {
  if (client) {
    esp_mqtt_client_stop(client);
    esp_mqtt_client_destroy(client);
    client = nullptr;
  }
  m_HasBegun = false;
  begin();
}

void AtlasAsyncMqttClient::beginAnonymousRequest(
    const char *requestTopic, const std::string &responseTopic,
    const std::string &payload) {
  disconnect();
  m_connected = false;
  m_requestTopic = requestTopic;
  m_responseTopic = responseTopic;
  m_requestPayload = payload;
  m_requestSent = false;
  m_requestSentAtMs = 0;
  m_requestOnly = true;
  begin();
}

void AtlasAsyncMqttClient::endAnonymousRequest() {
  disconnect();
  m_requestOnly = false;
  m_requestPayload.clear();
  begin();
}

void AtlasAsyncMqttClient::eventHandler(void *handler_args,
                                        esp_event_base_t base, int32_t event_id,
                                        void *event_data) {
  auto *instance = static_cast<AtlasAsyncMqttClient *>(handler_args);
  instance->handleEvent(static_cast<esp_mqtt_event_handle_t>(event_data));
}
