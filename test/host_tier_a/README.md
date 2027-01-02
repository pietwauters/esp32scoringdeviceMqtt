# Pairing (Tier A) without hardware

Compiles the real `src/TierAProvisioning.cpp` for this PC, with the firmware's own mbedtls and
ArduinoJson, and lets it pair with the real authenticator (OpenPiste/authenticator). Only the
MQTT connection, flash storage and the clock are replaced (`stubs/`).

It covers: the key fingerprint, a lost grant over a normal and over an anonymous connection,
answers for another key, refusals and the waiting times. It doesn't cover `AtlasAsyncMqttClient`
itself, so a real lost connection still has to be tried on a device.

Needs a firmware build first (for the libraries), Node 20.19 or later, and a folder with the
authenticator in which `npm ci` has been run:

```sh
test/host_tier_a/run.sh ~/authenticator
```
