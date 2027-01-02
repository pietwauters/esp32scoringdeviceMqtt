#pragma once
struct AbsoluteTime {
  static AbsoluteTime &getInstance() { static AbsoluteTime a; return a; }
  unsigned long long getTimestamp() { return 1715539200000ULL; }
};
