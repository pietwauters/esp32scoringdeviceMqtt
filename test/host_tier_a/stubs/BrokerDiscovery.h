#pragma once
struct BrokerDiscovery {
  static BrokerDiscovery &getInstance() { static BrokerDiscovery b; return b; }
  void OnDisconnected() {}
};
