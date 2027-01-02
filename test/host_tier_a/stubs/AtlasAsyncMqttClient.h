// The parts of the real class that TierAProvisioning uses, with a connection that
// test_tier_a.cpp switches on and off.
#pragma once
#include <cstdio>
#include <string>
struct AtlasAsyncMqttClient {
  bool link = false, tls = false, requestOnly = false;
  std::string cert, key;
  unsigned long anonymousSentAt = 0, linkUpSince = 0;
  std::string anonymousPayload;
  bool isConnected() { return link && !requestOnly; }
  bool isLinkUp() const { return link; }
  unsigned long getLinkUpSinceMs() const { return linkUpSince; }
  bool usesTls() const { return tls; }
  bool inAnonymousRequest() const { return requestOnly; }
  unsigned long getAnonymousRequestSentAtMs() const { return anonymousSentAt; }
  void subscribe(const char *, int = 0) {}
  void publish(const char *, int, bool, const char *payload) {
    if (isConnected())
      printf("PUBLISH %s\n", payload);
  }
  void beginAnonymousRequest(const char *, const std::string &,
                             const std::string &payload) {
    requestOnly = true;
    link = false;
    anonymousSentAt = 0;
    anonymousPayload = payload;
  }
  void endAnonymousRequest() { requestOnly = link = false; }
  void setTlsCerts(const char *c, const char *k, const char *) { cert = c; key = k; }
  void setTLS(bool on, const std::string & = "") { tls = on; }
  void setServer(const std::string, int) {}
  std::string getHost() const { return "broker"; }
  void reconnectWithNewSettings() {}
};
