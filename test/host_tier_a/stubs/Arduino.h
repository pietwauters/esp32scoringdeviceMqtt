#pragma once
#include <string>
unsigned long millis();
struct String : std::string {
  String(const char *s = "") : std::string(s) {}
  String(const std::string &s) : std::string(s) {}
  bool isEmpty() const { return empty(); }
};
