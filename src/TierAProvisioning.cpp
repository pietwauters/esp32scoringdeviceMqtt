// Copyright (c) Piet Wauters 2026 <piet.wauters@gmail.com>
// platformio.ini sets -DLOG_LOCAL_LEVEL=0 (ESP_LOG_NONE) globally, silencing
// all ESP_LOGx output including errors. Overridden here, before any header that
// would otherwise lock it in first, so this file's Tier A logging is visible
// while debugging — does not affect any other file's log verbosity.
// #undef LOG_LOCAL_LEVEL
// #define LOG_LOCAL_LEVEL ESP_LOG_INFO

#include "TierAProvisioning.h"
#include "AbsoluteTime.h"
#include "AtlasAsyncMqttClient.h"
#include "BrokerDiscovery.h"
#include "FlashWriteGuard.h"
#include <ArduinoJson.h>
#include <Preferences.h>
#include <WiFi.h>
#include <cstring>
#include <esp_log.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/ecp.h>
#include <mbedtls/entropy.h>
#include <mbedtls/md.h>
#include <mbedtls/pem.h>
#include <mbedtls/pk.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/x509_csr.h>

static const char *TAG = "TIER_A";
static const char *NVS_NAMESPACE = "tier_a";

extern AtlasAsyncMqttClient
    &mqttClient; // shared singleton, defined in CyranoHandler.cpp

std::string TierAProvisioning::GetOrCreateDeviceId() {
  if (!m_deviceId.empty())
    return m_deviceId;

  Preferences prefs;
  prefs.begin(NVS_NAMESPACE, false);
  m_deviceId = prefs.getString("device_id", "").c_str();
  if (m_deviceId.empty()) {
    // Derive a stable id from the MAC address once, persist thereafter.
    // Sanitized to match the CMS's own device_id validation
    // (services/provisioning.js:
    // ^[a-zA-Z0-9_-]{1,64}$) — a raw MAC's colons wouldn't pass that.
    std::string mac = WiFi.macAddress().c_str();
    std::string sanitized;
    for (char c : mac)
      if (c != ':')
        sanitized += c;
    m_deviceId = "esp32-" + sanitized;
    prefs.putString("device_id", m_deviceId.c_str());
  }
  prefs.end();
  return m_deviceId;
}

bool TierAProvisioning::HasCertificate() {
  Preferences prefs;
  prefs.begin(NVS_NAMESPACE, true);
  bool has = prefs.getString("cert", "").length() > 0;
  prefs.end();
  return has;
}

TierAProvisioning::StorageDebugInfo TierAProvisioning::GetStorageDebugInfo() {
  Preferences prefs;
  prefs.begin(NVS_NAMESPACE, true);
  StorageDebugInfo info;
  info.certLen = prefs.getString("cert", "").length();
  info.privKeyLen = prefs.getString("priv_key", "").length();
  info.caCertLen = prefs.getString("ca_cert", "").length();
  prefs.end();
  info.requestPending = m_requestPending;
  info.requestAgeMs = m_requestPending ? (millis() - m_requestSentAtMs) : 0;
  return info;
}

std::string TierAProvisioning::GetCaFingerprint() {
  Preferences prefs;
  prefs.begin(NVS_NAMESPACE, true);
  String caCert = prefs.getString("ca_cert", "");
  prefs.end();
  if (caCert.isEmpty())
    return "";

  std::string result;
  mbedtls_pem_context pem;
  mbedtls_pem_init(&pem);
  size_t used = 0;
  unsigned char hash[32];
  if (mbedtls_pem_read_buffer(&pem, "-----BEGIN CERTIFICATE-----",
                              "-----END CERTIFICATE-----",
                              (const unsigned char *)caCert.c_str(), nullptr, 0,
                              &used) == 0 &&
      mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), pem.buf,
                 pem.buflen, hash) == 0) {
    char digits[5];
    for (int i = 0; i < 8; i += 2) {
      snprintf(digits, sizeof(digits), "%02x%02x", hash[i], hash[i + 1]);
      if (i > 0)
        result += ' ';
      result += digits;
    }
  }
  mbedtls_pem_free(&pem);
  return result;
}

TierAProvisioning::RequestResult TierAProvisioning::GetRequestResult() const {
  RequestResult result = m_result;
  if (result == RequestResult::Waiting && IsWaitOver())
    return RequestResult::NoAnswer;
  return result;
}

bool TierAProvisioning::IsWaitOver() const {
  unsigned long sentAt = m_requestSentAtMs;
  bool sent = !m_requestStaged;
  if (mqttClient.inAnonymousRequest()) {
    unsigned long anonymousSentAt = mqttClient.getAnonymousRequestSentAtMs();
    sent = anonymousSentAt != 0;
    if (sent)
      sentAt = anonymousSentAt;
  }
  const unsigned long now = millis();
  if (now - sentAt < PENDING_TIMEOUT_MS)
    return false;
  if (!sent || now - m_requestStartedAtMs >= LOST_LINK_TIMEOUT_MS)
    return true;
  // The connection dropped: wait for the next one, on which the request is sent again.
  return mqttClient.isLinkUp() &&
         now - mqttClient.getLinkUpSinceMs() >= PENDING_TIMEOUT_MS;
}

void TierAProvisioning::LoadStoredCertsIntoClient() {
  Preferences prefs;
  prefs.begin(NVS_NAMESPACE, true);
  std::string cert = prefs.getString("cert", "").c_str();
  std::string key = prefs.getString("priv_key", "").c_str();
  std::string caCert = prefs.getString("ca_cert", "").c_str();
  prefs.end();

  if (cert.empty() || key.empty()) {
    ESP_LOGI(TAG,
             "No stored Tier A certificate — connecting anonymously as before");
    return;
  }

  ESP_LOGI(TAG, "Loaded Tier A certificate from NVS — enabling mTLS");
  mqttClient.setTlsCerts(cert.c_str(), key.c_str(), caCert.c_str());
  mqttClient.setTLS(true, caCert);
  mqttClient.setServer(mqttClient.getHost(), 8883);
}

// SHA-256 of the DER encoding of a public key (SubjectPublicKeyInfo), in lowercase
// hexadecimal: `key_fingerprint` in deployment.md §8. Empty on an error.
static std::string publicKeyFingerprint(mbedtls_pk_context *pk) {
  unsigned char der[128]; // 91 bytes for P-256; written at the end of the buffer
  int len = mbedtls_pk_write_pubkey_der(pk, der, sizeof(der));
  unsigned char hash[32];
  if (len <= 0 ||
      mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                 der + sizeof(der) - len, len, hash) != 0)
    return "";
  std::string result;
  char digits[3];
  for (unsigned char b : hash) {
    snprintf(digits, sizeof(digits), "%02x", b);
    result += digits;
  }
  return result;
}

static std::string certificateKeyFingerprint(const std::string &certPem) {
  mbedtls_x509_crt crt;
  mbedtls_x509_crt_init(&crt);
  std::string result;
  // For PEM the length includes the terminating zero.
  if (mbedtls_x509_crt_parse(&crt, (const unsigned char *)certPem.c_str(),
                             certPem.size() + 1) == 0)
    result = publicKeyFingerprint(&crt.pk);
  mbedtls_x509_crt_free(&crt);
  return result;
}

// Standard mbedtls EC keypair + PKCS#10 CSR generation — the private key stays
// in keyPemOut/pk the whole time; only the CSR (public information) is ever
// published.
static bool generateKeyAndCsr(std::string &keyPemOut, std::string &csrPemOut,
                              std::string &fingerprintOut) {
  mbedtls_pk_context pk;
  mbedtls_entropy_context entropy;
  mbedtls_ctr_drbg_context ctr_drbg;
  mbedtls_x509write_csr csr;

  mbedtls_pk_init(&pk);
  mbedtls_entropy_init(&entropy);
  mbedtls_ctr_drbg_init(&ctr_drbg);
  mbedtls_x509write_csr_init(&csr);

  bool ok = false;
  const char *pers = "tier_a_provisioning";

  do {
    if (mbedtls_ctr_drbg_seed(&ctr_drbg, mbedtls_entropy_func, &entropy,
                              (const unsigned char *)pers, strlen(pers)) != 0) {
      ESP_LOGE(TAG, "ctr_drbg_seed failed");
      break;
    }
    if (mbedtls_pk_setup(&pk, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) !=
        0) {
      ESP_LOGE(TAG, "pk_setup failed");
      break;
    }
    if (mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(pk),
                            mbedtls_ctr_drbg_random, &ctr_drbg) != 0) {
      ESP_LOGE(TAG, "ecp_gen_key failed");
      break;
    }

    unsigned char keyBuf[1024] = {0};
    if (mbedtls_pk_write_key_pem(&pk, keyBuf, sizeof(keyBuf)) != 0) {
      ESP_LOGE(TAG, "pk_write_key_pem failed");
      break;
    }
    keyPemOut = (const char *)keyBuf;

    fingerprintOut = publicKeyFingerprint(&pk);
    if (fingerprintOut.empty()) {
      ESP_LOGE(TAG, "key fingerprint failed");
      break;
    }

    // Subject is irrelevant — the CMS discards it and re-issues with its own
    // CN (role-device_id), same reasoning as services/provisioning.js's
    // signCertificate. Only the public key inside this CSR matters.
    mbedtls_x509write_csr_set_md_alg(&csr, MBEDTLS_MD_SHA256);
    mbedtls_x509write_csr_set_key(&csr, &pk);
    if (mbedtls_x509write_csr_set_subject_name(&csr, "CN=openpiste-device") !=
        0) {
      ESP_LOGE(TAG, "set_subject_name failed");
      break;
    }

    unsigned char csrBuf[1024] = {0};
    if (mbedtls_x509write_csr_pem(&csr, csrBuf, sizeof(csrBuf),
                                  mbedtls_ctr_drbg_random, &ctr_drbg) != 0) {
      ESP_LOGE(TAG, "x509write_csr_pem failed");
      break;
    }
    csrPemOut = (const char *)csrBuf;
    ok = true;
  } while (0);

  mbedtls_x509write_csr_free(&csr);
  mbedtls_ctr_drbg_free(&ctr_drbg);
  mbedtls_entropy_free(&entropy);
  mbedtls_pk_free(&pk);
  return ok;
}

bool TierAProvisioning::GenerateAndRequest(const char *code, const char *role,
                                           const char *deviceLabel) {
  unsigned long now = millis();
  if (m_requestPending && !IsWaitOver()) {
    // A prior request is still awaiting a response — e.g. a browser
    // resubmitting the /provision form on refresh. Reject rather than overwrite
    // m_pendingKeyPem, which would silently corrupt whichever response arrives
    // (this is exactly the failure mode a real device hit: the earlier grant
    // for the first request was discarded because a refresh-triggered second
    // request had already clobbered the pending key).
    ESP_LOGW(TAG,
             "Tier A: a request is already in flight — ignoring this one");
    return false;
  }

  if (HasAnonymousRequest()) {
    ESP_LOGW(TAG, "Tier A: the previous anonymous request is being closed");
    return false;
  }

  // The broker may refuse the stored certificate, e.g. because it was revoked. That
  // can look like any other connection failure, so the reason doesn't matter here:
  // the request then goes over an anonymous connection, as on first use (deployment.md
  // §10). Without a certificate the normal connection already is anonymous.
  const bool anonymous = !mqttClient.isConnected();
  if (anonymous && !mqttClient.usesTls()) {
    ESP_LOGW(TAG, "Tier A: not connected to the broker, request not sent");
    m_result = RequestResult::NotConnected;
    return false;
  }

  m_requestPending = false; // an old one: ResendAfterReconnect() must not use it now
  std::string csrPem;
  if (!generateKeyAndCsr(m_pendingKeyPem, csrPem, m_pendingKeyFingerprint)) {
    m_result = RequestResult::KeyError;
    ESP_LOGE(TAG, "Key/CSR generation failed — aborting provisioning request");
    return false;
  }

  std::string deviceId = GetOrCreateDeviceId();
  std::string responseTopic = TIER_A_RESPONSE_PREFIX + deviceId;

  // DynamicJsonDocument (heap), not StaticJsonDocument<N> (stack) -- this
  // holds a CSR PEM (a few hundred bytes) and this function's caller
  // (network.cpp) doesn't run in a stack-constrained context, but sizing a
  // multi-KB buffer on the stack here would still be the wrong default.
  // This whole path fires at most once per device lifetime (or on cert
  // renewal) -- a rare one-time allocation, unlike the OPP2/Cyrano publish
  // paths this ArduinoJson v6 pin exists to fix (see
  // docs/HEAP_MEMORY_ANALYSIS.md), which fire on every state change.
  DynamicJsonDocument doc(2048);
  doc["protocol"] = "OPP2";
  doc["version"] = "1.0";
  doc["seq"] = 1;
  doc["ts"] = AbsoluteTime::getInstance().getTimestamp();
  doc["code"] = code;
  doc["role"] = role;
  doc["device_id"] = deviceId;
  if (deviceLabel)
    doc["device_label"] = deviceLabel;
  doc["csr"] = csrPem;

  m_requestPayload.clear();
  serializeJson(doc, m_requestPayload);
  m_pendingRole = role;
  // Before publishing: the answer can arrive before publish() returns.
  m_requestStartedAtMs = now;
  m_requestSentAtMs = now;
  m_result = RequestResult::Waiting;
  m_requestStaged = anonymous; // from here on, another task may act on it
  m_requestPending = true;
  if (anonymous) {
    BrokerDiscovery::getInstance().OnDisconnected(); // its task sends it
    return true;
  }
  mqttClient.subscribe(responseTopic.c_str(), 1);
  mqttClient.publish(TIER_A_REQUEST_TOPIC, 1, false, m_requestPayload.c_str());
  ESP_LOGI(TAG,
           "Tier A provisioning request published for device_id=%s role=%s",
           deviceId.c_str(), role);
  return true;
}

bool TierAProvisioning::HasAnonymousRequest() const {
  return m_requestStaged || mqttClient.inAnonymousRequest();
}

void TierAProvisioning::ServiceAnonymousRequest() {
  if (mqttClient.inAnonymousRequest()) {
    RequestResult result = GetRequestResult();
    if (result == RequestResult::Waiting)
      return;
    if (result == RequestResult::NoAnswer) {
      m_result = RequestResult::NoAnswer;
      m_requestPending = false;
    }
    // Granted: HandleResponse() has already given the client the new certificate.
    // Otherwise it goes on retrying with the one it had.
    m_reconnectPending = false;
    mqttClient.endAnonymousRequest();
    return;
  }
  if (!m_requestStaged)
    return;
  std::string responseTopic = TIER_A_RESPONSE_PREFIX + GetOrCreateDeviceId();
  if (mqttClient.isConnected()) { // the normal connection came back meanwhile
    mqttClient.subscribe(responseTopic.c_str(), 1);
    mqttClient.publish(TIER_A_REQUEST_TOPIC, 1, false,
                       m_requestPayload.c_str());
  } else {
    mqttClient.beginAnonymousRequest(TIER_A_REQUEST_TOPIC, responseTopic,
                                     m_requestPayload);
    m_requestPayload.clear(); // the client has its own copy, and sends it again itself
  }
  m_requestStaged = false;
}

void TierAProvisioning::ResendAfterReconnect() {
  if (!m_requestPending || m_requestStaged || m_requestPayload.empty() ||
      GetRequestResult() != RequestResult::Waiting)
    return;
  ESP_LOGI(TAG, "Tier A: connected again, sending the same request again");
  m_requestSentAtMs = millis();
  std::string responseTopic = TIER_A_RESPONSE_PREFIX + GetOrCreateDeviceId();
  mqttClient.subscribe(responseTopic.c_str(), 1);
  mqttClient.publish(TIER_A_REQUEST_TOPIC, 1, false, m_requestPayload.c_str());
}

void TierAProvisioning::ClearPendingRequest() {
  m_requestPending = false;
  m_pendingKeyPem.clear();
  m_pendingKeyFingerprint.clear();
  m_pendingRole.clear();
  m_requestPayload.clear();
}

void TierAProvisioning::HandleResponse(const char *payload, size_t length) {
  // DynamicJsonDocument (heap) -- this response carries two PEM
  // certificates (cert + ca_cert), a few KB combined, and this function
  // runs inside the MQTT client's own event-handler task (see the
  // ApplyReconnectIfPending() comment below); sizing that on the stack
  // isn't a safe default here regardless of the task's actual budget. Same
  // "rare, one-time" reasoning as GenerateAndRequest()'s doc above.
  DynamicJsonDocument doc(4096);
  DeserializationError err = deserializeJson(doc, payload, length);
  if (err) {
    ESP_LOGE(TAG, "Tier A response: JSON parse error: %s", err.c_str());
    return;
  }

  if (m_pendingKeyPem.empty()) {
    // No request is waiting — e.g. a second delivery after this device already
    // finished provisioning. Ignore.
    ESP_LOGW(TAG, "Tier A: response with no pending request — ignored");
    return;
  }

  // Another device can have the same device_id, and then receives our answers and we its
  // (deployment.md §8, "Which request an answer belongs to"). An older authenticator
  // doesn't send the fingerprint; the certificate itself is checked below.
  const char *fingerprint = doc["key_fingerprint"] | "";
  if (*fingerprint && m_pendingKeyFingerprint != fingerprint) {
    ESP_LOGW(TAG, "Tier A: response for another key — ignored");
    return;
  }

  const char *status = doc["status"] | "";
  if (strcmp(status, "granted") != 0) {
    const char *reason = doc["reason"] | "unknown";
    ESP_LOGW(TAG, "Tier A provisioning denied: %s", reason);
    ClearPendingRequest();
    m_result = strcmp(reason, "invalid_or_expired_code") == 0
                   ? RequestResult::DeniedCode
                   : RequestResult::DeniedOther;
    return;
  }

  std::string cert = doc["cert"] | "";
  std::string caCert = doc["ca_cert"] | "";
  if (cert.empty() || caCert.empty() || m_pendingRole != (doc["role"] | "")) {
    ESP_LOGE(TAG, "Tier A: granted response incomplete or for another role");
    ClearPendingRequest();
    m_result = RequestResult::DeniedOther;
    return;
  }
  // Never replace a working certificate by one that this device can't use.
  if (certificateKeyFingerprint(cert) != m_pendingKeyFingerprint) {
    ESP_LOGE(TAG, "Tier A: certificate for another key — ignored");
    return;
  }

  ESP_LOGI(TAG, "Tier A provisioning granted — persisting certificate to NVS");
  Preferences prefs;
  prefs.begin(NVS_NAMESPACE, false);
  prefs.putString("cert", cert.c_str());
  prefs.putString("priv_key", m_pendingKeyPem.c_str());
  prefs.putString("ca_cert", caCert.c_str());
  prefs.end();

  ESP_LOGI(
      TAG,
      "Certificate applied — reconnect staged for the next main-loop tick");
  mqttClient.setTlsCerts(cert.c_str(), m_pendingKeyPem.c_str(), caCert.c_str());
  mqttClient.setTLS(true, caCert);
  mqttClient.setServer(mqttClient.getHost(), 8883);
  ClearPendingRequest();
  // Deliberately NOT calling reconnectWithNewSettings() here — this function
  // runs inside the MQTT client's own event-handler task, and
  // esp_mqtt_client_stop()/_destroy() must not be called from that context. See
  // ApplyReconnectIfPending()'s doc comment.
  m_reconnectPending = true;
  // Last: ServiceAnonymousRequest() acts on it from another task.
  m_result = RequestResult::Granted;
}

void TierAProvisioning::ForgetCredentials() {
  {
    FlashWriteGuard guard;
    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, false);
    prefs.remove("cert");
    prefs.remove("priv_key");
    prefs.remove("ca_cert");
    prefs.end();
  }
  ClearPendingRequest();
  m_reconnectPending = false;
  ESP_LOGI(TAG, "Tier A credentials discarded (explicit reset)");
}

void TierAProvisioning::ApplyReconnectIfPending() {
  if (!m_reconnectPending || mqttClient.inAnonymousRequest())
    return; // ServiceAnonymousRequest() reconnects after an anonymous request
  m_reconnectPending = false;
  ESP_LOGI(TAG, "Switching to mTLS on port 8883 and reconnecting...");
  mqttClient.reconnectWithNewSettings();
}
