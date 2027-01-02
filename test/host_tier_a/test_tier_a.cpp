// A box without hardware: reads commands from stdin, see test.js.
#include "AtlasAsyncMqttClient.h"
#include "Preferences.h"
#include "TierAProvisioning.h"
#include <iostream>
#include <mbedtls/pk.h>
#include <mbedtls/x509_crt.h>

static unsigned long now = 1000;
unsigned long millis() { return now; }
std::map<std::string, std::string> nvs;
static AtlasAsyncMqttClient client;
AtlasAsyncMqttClient &mqttClient = client;

// Independent of the code under test: does the stored key belong to the certificate?
static bool storedPairMatches() {
  mbedtls_x509_crt crt;
  mbedtls_pk_context pk;
  mbedtls_x509_crt_init(&crt);
  mbedtls_pk_init(&pk);
  const std::string &c = nvs["cert"], &k = nvs["priv_key"];
  bool ok = mbedtls_x509_crt_parse(&crt, (const unsigned char *)c.c_str(), c.size() + 1) == 0 &&
            mbedtls_pk_parse_key(&pk, (const unsigned char *)k.c_str(), k.size() + 1, nullptr, 0) == 0 &&
            mbedtls_pk_check_pair(&crt.pk, &pk) == 0;
  mbedtls_pk_free(&pk);
  mbedtls_x509_crt_free(&crt);
  return ok;
}

int main() {
  static const char *const names[] = {"None",    "NotConnected", "KeyError",   "Waiting",
                                      "NoAnswer", "Granted",      "DeniedCode", "DeniedOther"};
  TierAProvisioning &box = TierAProvisioning::getInstance();
  std::string line;
  while (std::getline(std::cin, line)) {
    const std::string cmd = line.substr(0, line.find(' '));
    const std::string arg = line.size() > cmd.size() ? line.substr(cmd.size() + 1) : "";
    if (cmd == "connect") {
      client.link = true;
      client.linkUpSince = now;
      if (client.requestOnly) { // as handleRequestOnlyEvent() in AtlasAsyncMqttClient.cpp
        client.anonymousSentAt = now;
        printf("PUBLISH %s\n", client.anonymousPayload.c_str());
      } else {
        box.ResendAfterReconnect();
      }
    } else if (cmd == "drop") {
      client.link = false;
    } else if (cmd == "wait") {
      now += std::stoul(arg) * 1000;
    } else if (cmd == "request") {
      printf("SENT %d\n", box.GenerateAndRequest(arg.c_str(), "apparatus"));
    } else if (cmd == "service") {
      box.ServiceAnonymousRequest();
    } else if (cmd == "answer") {
      box.HandleResponse(arg.c_str(), arg.size());
    } else if (cmd == "forget") {
      box.ForgetCredentials();
    }
    printf("DONE %s %s %s\n", names[(int)box.GetRequestResult()],
           !nvs.count("cert") ? "none" : storedPairMatches() ? "pair" : "BROKEN",
           client.requestOnly ? "anonymous" : "normal");
    fflush(stdout);
  }
}
