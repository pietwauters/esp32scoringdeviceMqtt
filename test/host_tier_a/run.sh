#!/bin/bash
# Usage: test/host_tier_a/run.sh <folder of OpenPiste/authenticator, after npm ci>
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd); src="$here/../../src"
authenticator=$(cd "${1:?folder of the authenticator}" && pwd)
# The versions of the firmware: ESP-IDF 4.4 (mbedtls 2.28) and ArduinoJson 6.
mbedtls=$(ls -d ~/.platformio/packages/framework-espidf@3.404*/components/mbedtls/mbedtls | tail -1)
json=$(ls -d "$here"/../../.pio/libdeps/esp32dev/ArduinoJson@6*/src | tail -1)
build=$(mktemp -d); trap 'rm -rf "$build"' EXIT
# A copy: next to the real headers, the stubs would not be used.
cp "$src"/TierAProvisioning.{cpp,h} "$src/Singleton.h" "$here"/stubs/* "$here/test_tier_a.cpp" "$build"
mkdir "$build/mbed"
(cd "$build/mbed" && printf '%s\0' "$mbedtls"/library/*.c | xargs -0 -P 4 -n 8 gcc -O1 -w -c -I "$mbedtls/include")
g++ -std=c++17 -g -fsanitize=address,undefined -include Arduino.h -I "$build" -I "$json" -I "$mbedtls/include" \
  "$build"/*.cpp "$build"/mbed/*.o -o "$build/box"
TIER_A_PROGRAM="$build/box" AUTHENTICATOR="$authenticator" node --test "$here/test.js"
