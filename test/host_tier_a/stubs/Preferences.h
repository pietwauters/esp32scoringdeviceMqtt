#pragma once
#include "Arduino.h"
#include <map>
extern std::map<std::string, std::string> nvs;
struct Preferences {
  void begin(const char *, bool) {}
  void end() {}
  String getString(const char *k, const char *d) { return nvs.count(k) ? String(nvs[k]) : String(d); }
  void putString(const char *k, const char *v) { nvs[k] = v; }
  void remove(const char *k) { nvs.erase(k); }
};
