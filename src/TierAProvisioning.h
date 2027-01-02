// Copyright (c) Piet Wauters 2026 <piet.wauters@gmail.com>
// Tier A (certificate-based) provisioning, OpenPiste/protocols deployment.md §8. Generates this
// device's own keypair + CSR locally (the private key never leaves the device),
// exchanges it for a signed certificate over MQTT, and persists both for future
// mTLS connections to the broker. See Atlas's services/provisioning.js for the
// CMS-side counterpart of this exchange.
#ifndef TIER_A_PROVISIONING_H
#define TIER_A_PROVISIONING_H
#include "Singleton.h"
#include <atomic>
#include <string>

// Reserved topics of the deployment (deployment.md §3). The response is followed by this
// device's id. Only the authenticator may publish under _system/authenticator/.
constexpr char TIER_A_REQUEST_TOPIC[] = "openpiste/_system/provision/request";
constexpr char TIER_A_RESPONSE_PREFIX[] =
    "openpiste/_system/authenticator/response/";

class TierAProvisioning : public SingletonMixin<TierAProvisioning> {
public:
  // Stable per-device id, derived from the MAC address on first call and
  // persisted thereafter (NVS namespace "tier_a"). Also the provisioning
  // response topic's correlation segment.
  std::string GetOrCreateDeviceId();

  // Whether a previously-granted certificate is stored in NVS.
  bool HasCertificate();

  // Diagnostic-only: byte lengths of each NVS entry ("cert"/"priv_key"/
  // "ca_cert"), plus whether a request is currently pending — so the /provision
  // page can show real ground truth instead of just a yes/no summary. Never
  // exposes the actual key/cert contents.
  struct StorageDebugInfo {
    size_t certLen;
    size_t privKeyLen;
    size_t caCertLen;
    bool requestPending;
    unsigned long requestAgeMs; // only meaningful if requestPending
  };
  StorageDebugInfo GetStorageDebugInfo();

  // SHA-256 of the stored deployment CA (deployment.md §8), so the operator can compare
  // it with the CMS: the first 16 hexadecimal digits in groups of four. Empty without a
  // stored CA.
  std::string GetCaFingerprint();

  // Outcome of the last request since boot, for the /provision page.
  enum class RequestResult : uint8_t {
    None,
    NotConnected, // not sent: no connection to the broker
    KeyError,     // not sent: key generation failed
    Waiting,
    NoAnswer, // see IsWaitOver()
    Granted,
    DeniedCode, // wrong, expired, used or cancelled code
    DeniedOther
  };
  RequestResult GetRequestResult() const;

  // Applies whatever is currently stored in NVS to the shared MQTT client
  // (setTlsCerts + setTLS(true, ...)) — call before AtlasAsyncMqttClient::begin()
  // if HasCertificate() is true. No-op if nothing is stored.
  void LoadStoredCertsIntoClient();

  // Generates a fresh EC keypair + CSR, subscribes to this device's own response
  // topic, and publishes the provisioning request. `role` is one of
  // apparatus|scoresheet|remote|var. Returns false immediately when nothing was
  // sent (no connection to the broker, a request already in flight, key
  // generation failure); the actual grant/deny arrives later via
  // HandleResponse(), asynchronously.
  bool GenerateAndRequest(const char *code, const char *role,
                          const char *deviceLabel = nullptr);

  // Sends a request that GenerateAndRequest() staged because the box has no
  // connection with its certificate, and restores the normal connection after the
  // answer or the timeout. Called by BrokerDiscovery's task, which runs whenever there
  // is no connection: stopping the client can block for seconds, too long for the
  // main loop.
  void ServiceAnonymousRequest();
  bool HasAnonymousRequest() const;

  // Called in the MQTT task on every new normal connection. Sends the waiting request
  // once more: the answer may have been lost with the previous connection. The same
  // request, with the same key, gets the same answer (deployment.md §8, "A lost grant").
  void ResendAfterReconnect();

  // Called by Opp2Handler::OnMqttMessageStatic when a message arrives on this
  // device's response topic (TIER_A_RESPONSE_PREFIX + device_id). On a grant, this
  // applies the certificate to the MQTT client and stages a reconnect — it does
  // NOT perform the reconnect itself. See ApplyReconnectIfPending().
  void HandleResponse(const char *payload, size_t length);

  // Must be called once per main-loop iteration, from a context outside the MQTT
  // client's own event handler (Opp2Handler::CheckConnection(), called from
  // loop() in main.cpp, qualifies). No-op unless HandleResponse() staged a
  // reconnect. Split out from HandleResponse() because
  // esp_mqtt_client_stop()/_destroy() (which the actual reconnect needs) MUST
  // NOT be called from inside the MQTT client's own task — confirmed on real
  // hardware: doing so logs "Client cannot be stopped from MQTT task" and then
  // crashes with a FreeRTOS mutex assertion failure shortly after.
  void ApplyReconnectIfPending();

  // Explicit reset (deployment.md §10): discards the certificate, private key and
  // CA, and any request in flight. Keeps device_id (PR #72: the same id for all
  // requests) and every other setting. The caller reboots afterwards, so the box
  // connects without a certificate. Only reached through LocalConfirm.
  void ForgetCredentials();

private:
  friend class SingletonMixin<TierAProvisioning>;
  TierAProvisioning() = default;

  std::string m_deviceId;
  // The private key generated by the most recent GenerateAndRequest() call,
  // held in memory only until HandleResponse() confirms a grant and persists it
  // (or a denial discards it) — never written to NVS before that.
  std::string m_pendingKeyPem;
  // SHA-256 of its public key, in hexadecimal: which answers are for this request.
  std::string m_pendingKeyFingerprint;
  std::string m_pendingRole;
  std::string m_requestPayload; // kept until the answer, to send it again

  // Guards against a second GenerateAndRequest() call clobbering m_pendingKeyPem
  // while a request is still in flight — e.g. a browser resubmitting the
  // /provision form on refresh. Auto-expires (IsWaitOver()) so a response that never
  // arrives (CMS unreachable) doesn't permanently lock the device out of retrying.
  std::atomic<bool> m_requestPending{false};
  unsigned long m_requestStartedAtMs = 0;
  std::atomic<unsigned long> m_requestSentAtMs{0};
  // How long to wait for an answer on a connection that works.
  static const unsigned long PENDING_TIMEOUT_MS = 30000;
  // How long to wait in all when the connection drops after sending. Less than the five
  // minutes in which our authenticator repeats a grant.
  static const unsigned long LOST_LINK_TIMEOUT_MS = 240000;
  bool IsWaitOver() const;
  void ClearPendingRequest();

  // Written by the web server's and the MQTT client's task. Never NoAnswer:
  // GetRequestResult() derives that from the time.
  std::atomic<RequestResult> m_result{RequestResult::None};

  // Set by HandleResponse() on a grant, consumed by ApplyReconnectIfPending() —
  // see the comment on that method for why this hand-off exists at all.
  bool m_reconnectPending = false;

  // Hand-off from the web server's task to ServiceAnonymousRequest().
  std::atomic<bool> m_requestStaged{false};
};

#endif // TIER_A_PROVISIONING_H
