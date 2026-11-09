// Copyright (c) Piet Wauters 2026 <piet.wauters@gmail.com>
// Thin wrapper around the ESP32 WiFi driver's own native credential
// persistence (esp_wifi_get_config()/WiFi.begin()) -- replaces
// WiFiManager's getWiFiIsSaved()/getWiFiSSID()/getWiFiPass(), which
// themselves just called straight into esp_wifi_get_config(WIFI_IF_STA,
// ...) (confirmed by reading WiFiManager's own source). No separate
// storage of its own: a successful WiFi.begin(ssid, pass) already
// persists the credentials in the driver's own NVS-backed config,
// independent of this project's Preferences namespaces -- nothing here
// needs to duplicate that.
//
// Used by network.cpp's ConnectToExternalNetwork() (boot-time reconnect)
// and CaptivePortal (connect+save from the scan/connect form).
#ifndef WIFICONNECT_H
#define WIFICONNECT_H
#include <WiFi.h>

namespace WiFiConnect {

// True if the WiFi driver has a non-empty persisted STA SSID.
bool HasSavedNetwork();

// The persisted STA SSID, or an empty string if none.
String SavedSSID();

// Resumes the last successful connection (WiFi.begin() with no
// arguments -- the driver reconnects using its own persisted config).
// Blocks up to timeoutMs. Returns true if connected before the timeout.
bool ConnectToSaved(uint32_t timeoutMs);

// Connects with explicit credentials. On success, the driver persists
// them automatically -- nothing else needs to be saved. Blocks up to
// timeoutMs. Returns true if connected before the timeout.
bool ConnectAndSave(const char *ssid, const char *pass, uint32_t timeoutMs);

// WiFi modem sleep (power save) must NEVER be active: in modem sleep the STA
// only wakes per DTIM beacon, so every packet towards the device waits up to
// a beacon interval -- measured 1..125 ms ping jitter and multi-second MQTT
// stalls (2026-11-09, Carlos). The Arduino core defaults to
// WIFI_PS_MIN_MODEM and re-applies its stored setting on every STA start.
// Three layers, all idempotent and cheap:
//   1. WiFi.setSleep(WIFI_PS_NONE) changes the core's stored setting, so
//      every later STA start applies NONE;
//   2. an event handler re-applies NONE on STA start / connect / got-IP;
//   3. EnforceNoModemSleep() reads the live driver value and corrects it --
//      called before each WiFi.begin() and every 5 s from loop().
// Call EnforceNoModemSleep() once before WiFi is started; it installs (2).
void EnforceNoModemSleep();

// Live driver power-save mode as text ("NONE", "MIN_MODEM", "MAX_MODEM",
// or "n/a" before WiFi is initialised), and how many times layer 3 had to
// correct a non-NONE value since boot. Shown on the web landing page so
// sleep state can be verified without a serial console.
const char *PowerSaveModeName();
uint32_t PowerSaveCorrections();

} // namespace WiFiConnect

#endif // WIFICONNECT_H
