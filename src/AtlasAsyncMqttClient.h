// Copyright (c) Piet Wauters 2025 <piet.wauters@gmail.com>
#ifndef ATLAS_ASYNC_MQTT_CLIENT_H
#define ATLAS_ASYNC_MQTT_CLIENT_H
#include "IPAddress.h" // ESP-IDF's IPAddress or your wrapper
#include "MDNSResolver.h"
#include "Singleton.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "mqtt_client.h"
#include <Preferences.h>
#include <WiFi.h>
#include <atomic>
#include <functional>
#include <string>

typedef std::function<void(bool sessionPresent)> mqtt_connect_cb_t;
typedef std::function<void()> mqtt_disconnect_cb_t;
typedef std::function<void(const char *topic, const char *payload, size_t len)>
    mqtt_message_cb_t;
typedef std::function<void(uint16_t packetId, uint8_t qos)> mqtt_subscribe_cb_t;

class AtlasAsyncMqttClient : public SingletonMixin<AtlasAsyncMqttClient> {
public:
  virtual ~AtlasAsyncMqttClient();

  void begin();
  void setServer(IPAddress ip, uint16_t port);
  void setServer(const std::string host, uint16_t port);
  void setCredentials(const char *username, const char *password = nullptr);
  void setClientId(const char *clientId);

  void onConnect(mqtt_connect_cb_t);
  void onDisconnect(mqtt_disconnect_cb_t);
  void onMessage(mqtt_message_cb_t);
  void onSubscribe(mqtt_subscribe_cb_t);

  // Non-blocking: copies topic+payload into a free outbox slot and returns;
  // outboxTask does the (possibly blocking) esp-mqtt call. If no slot is free
  // the message is dropped. Messages too large for a slot fall back to a
  // direct, blocking esp_mqtt_client_publish() as before.
  void publish(const char *topic, int qos, bool retain, const char *payload);
  void publish(const char *topic, int qos, bool retain, const void *payload,
               size_t length);
  // Same, but waits up to `wait` for a free slot instead of dropping. Only for
  // callers running on their own task that may block (opp2_mqtt_pub).
  void publishWaitForSlot(const char *topic, int qos, bool retain,
                          const char *payload, TickType_t wait);

  // Optional: for safer string handling
  void publishString(const char *topic, int qos, bool retain,
                     const std::string &payload);

  void subscribe(const char *topic, int qos = 0);
  void unsubscribe(const char *topic);

  void disconnect();
  void reconnectWithNewSettings();

  // One provisioning request over an anonymous connection, for a box whose
  // certificate the broker refuses (deployment.md §8, §10). Replaces the normal
  // connection: there is no memory for a second one. Until endAnonymousRequest()
  // isConnected() stays false, so nothing else is published or subscribed, and there
  // is no Last Will. The same request is sent again on every new connection, because
  // the answer may have been lost with the previous one (deployment.md §8, "A lost
  // grant"). The answer arrives through onMessage(). Neither may run in the MQTT task.
  void beginAnonymousRequest(const char *requestTopic,
                             const std::string &responseTopic,
                             const std::string &payload);
  void endAnonymousRequest(); // back to the normal connection
  bool inAnonymousRequest() const { return m_requestOnly; }
  // millis() when it was last sent, 0 when not yet.
  unsigned long getAnonymousRequestSentAtMs() const { return m_requestSentAtMs; }
  // Also true during an anonymous request, unlike isConnected().
  bool isLinkUp() const { return m_linkUp; }
  unsigned long getLinkUpSinceMs() const { return m_linkUpSinceMs; }

  void setWill(const char *topic, const char *message, int qos = 0,
               bool retain = false);
  void clearWill();

  void setTlsCerts(const char *cert_pem, const char *key_pem = nullptr,
                   const char *ca_pem = nullptr);
  void setTLS(bool enable, const std::string &caCert = "") {
    m_tlsEnabled = enable;
    m_ca_cert = caCert;
    m_port = enable ? 8883 : 1883;
  };
  // Connection status
  bool isConnected();

  // Why the last connection attempt failed, for the /provision page. None once
  // connected, or before the first attempt has failed.
  enum class ConnectError : uint8_t {
    None,
    Unreachable,        // no broker at that address, or the link dropped
    CertificateRefused, // the broker ended the TLS handshake: e.g. revoked
    BrokerNotTrusted,   // the broker's certificate isn't from our CA
    LoginRefused        // MQTT connection refused by the broker
  };
  ConnectError getConnectError() const { return m_connectError; }
  // The raw codes behind it (esp-tls, mbedtls), 0 before the first error. Kept after
  // connecting, for diagnosis.
  int getLastEspError() const { return m_lastEspError; }
  int getLastTlsError() const { return m_lastTlsError; }
  bool usesTls() const { return m_tlsEnabled; }

  // For Tier A provisioning (TierAProvisioning), which needs to switch to port
  // 8883/mTLS on the same broker host without otherwise touching the connection.
  std::string getHost() const { return m_host; }
  // BrokerDiscovery switches the host only and keeps this port: 8883 once Tier A
  // credentials are loaded, the configured port otherwise.
  uint16_t getPort() const { return m_port; }

private:
  AtlasAsyncMqttClient(); // singleton protected

  friend class SingletonMixin<AtlasAsyncMqttClient>;

  static constexpr uint16_t PLAIN_PORT = 1883;

  void handleRequestOnlyEvent(esp_mqtt_event_handle_t event);
  void collectMessage(esp_mqtt_event_handle_t event);

  bool m_HasBegun = false;
  std::atomic<bool> m_requestOnly{false};
  bool m_requestSent = false; // on the present connection
  std::atomic<unsigned long> m_requestSentAtMs{0};
  std::atomic<bool> m_linkUp{false};
  std::atomic<unsigned long> m_linkUpSinceMs{0};
  std::string m_requestTopic;
  std::string m_responseTopic;
  std::string m_requestPayload;
  esp_mqtt_client_handle_t client = nullptr;

  std::string m_host;
  uint16_t m_port = 1883;
  bool m_tlsEnabled = false;
  // Connection status flag
  bool m_connected = false;
  // Written by the MQTT task, read by the web server's task.
  std::atomic<ConnectError> m_connectError{ConnectError::None};
  std::atomic<int> m_lastEspError{0};
  std::atomic<int> m_lastTlsError{0};
  std::string m_username;
  std::string m_password;
  std::string m_clientId;

  mqtt_connect_cb_t connectCb;
  mqtt_disconnect_cb_t disconnectCb;
  mqtt_message_cb_t messageCb;
  mqtt_subscribe_cb_t subscribeCb;

  // --- Last Will and Testament (LWT) ---
  std::string m_lwtTopic;
  std::string m_lwtMessage;
  int m_lwtQos = 0;
  bool m_lwtRetain = false;
  bool m_lwtEnabled = false;

  std::string m_ca_cert;     // For TLS server verification (PEM format)
  std::string m_client_cert; // Tier A (OpenPiste/protocols level2.md §30.5) mTLS client certificate
  std::string m_client_key;  // and its matching private key — set via setTlsCerts()

  // esp-mqtt delivers any message larger than its internal buffer (default 1024
  // bytes — see MQTT_EVENT_DATA's total_data_len/current_data_offset) across
  // multiple MQTT_EVENT_DATA callbacks, each with a fragment of the payload and
  // only the first carrying the topic. Everything up to now (OPP2 score/clock/etc.
  // messages) has stayed comfortably under that limit, so this was never hit
  // before Tier A's provisioning response (two PEM certificates, ~1.3KB) needed it.
  std::string m_incomingTopic;
  std::string m_incomingPayload;

  // Outbox: two queues of slot indices into a static slot pool (see .cpp).
  // m_FreeSlots holds unused indices, m_ReadySlots filled ones in FIFO order.
  QueueHandle_t m_FreeSlots = nullptr;
  QueueHandle_t m_ReadySlots = nullptr;
  void createOutbox();
  void enqueuePublish(const char *topic, int qos, bool retain,
                      const void *payload, size_t length, TickType_t wait);
  static void outboxTask(void *pvParam);

  static esp_err_t mqttEventHandlerCb(esp_mqtt_event_handle_t event);
  static void eventHandler(void *handler_args, esp_event_base_t base,
                           int32_t event_id, void *event_data);
  void handleEvent(esp_mqtt_event_handle_t event);
};

#endif // ATLAS_ASYNC_MQTT_CLIENT_H
