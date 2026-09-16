#!/usr/bin/env bash
# Compile and/or upload UniFiLockdownFirmware via arduino-cli.
# Run scripts/setup-arduino-cli.sh first if arduino-cli or the esp32 core
# aren't installed yet.
#
# Usage:
#   ./scripts/build.sh compile
#   ./scripts/build.sh upload <port>      e.g. /dev/cu.usbmodem2101
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."

# There is no dedicated M5UnitPoEP4 board definition in the esp32 core, and
# this firmware has no M5Stack SDK dependency (no M5Unified.h / M5.begin()) --
# see README.md -- so the generic ESP32-P4 target is the correct FQBN.
#
# Board options, and why:
#   CDCOnBoot=cdc     Required for Serial to appear on the native USB port at
#                     boot, matching the "USB CDC On Boot" step in README.md.
#   PartitionScheme   The board's own default (4M, ~1.5MB filesystem) is below
#                     the >= 2MB the README requires for the log ring. noota_3g
#                     (1MB APP / 3MB SPIFFS) meets that -- but see the KNOWN
#                     ISSUE note below before relying on it.
FQBN="esp32:esp32:esp32p4:CDCOnBoot=cdc,PartitionScheme=noota_3g"
SKETCH_DIR="UniFiLockdownFirmware"

case "${1:-}" in
  compile)
    arduino-cli compile --fqbn "$FQBN" "$SKETCH_DIR"
    ;;
  upload)
    PORT="${2:-}"
    if [ -z "$PORT" ]; then
      echo "usage: $0 upload <port>" >&2
      echo "connected boards:" >&2
      arduino-cli board list >&2
      exit 1
    fi
    arduino-cli upload -p "$PORT" --fqbn "$FQBN" "$SKETCH_DIR"
    ;;
  *)
    echo "usage: $0 {compile|upload <port>}" >&2
    exit 1
    ;;
esac
