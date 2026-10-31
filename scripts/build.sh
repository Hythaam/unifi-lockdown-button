#!/usr/bin/env bash
# Compile and/or upload UniFiLockdownFirmware via arduino-cli.
# Run scripts/setup-arduino-cli.sh first if arduino-cli or the esp32 core
# aren't installed yet.
#
# Usage:
#   ./scripts/build.sh compile
#   ./scripts/build.sh upload <port>      compile + flash, e.g. /dev/cu.usbmodem2101
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."

# There is no dedicated M5UnitPoEP4 board definition in the esp32 core, and
# this firmware has no M5Stack SDK dependency (no M5Unified.h / M5.begin()) --
# see README.md -- so the generic ESP32-P4 target is the correct FQBN.
#
# Board options, and why:
#   CDCOnBoot=cdc     Required for Serial to appear on the native USB port at
#                     boot, matching the "USB CDC On Boot" step in README.md.
#   USBMode=hwcdc     The P4 default is USB-OTG (TinyUSB), which routes Serial
#                     to the OTG controller nothing is wired to; hwcdc puts it
#                     on the USB-Serial-JTAG port the USB-C actually exposes.
#                     Verified on hardware: with the OTG default the console
#                     is silent.
#   PartitionScheme   The board's own default (4M, ~1.5MB filesystem) is below
#                     the >= 2MB the README requires for the logs. noota_3g
#                     (1MB APP / 3MB SPIFFS) met that but the firmware grew to
#                     91% of its 1MB app slot. esp_sr_16 has room but its
#                     upload step demands an ESP-SR srmodels.bin this sketch
#                     does not build, so no_ota (2MB APP / 2MB SPIFFS) it is:
#                     app at ~46%, filesystem still comfortably above the
#                     ~1.22MB the retained log measures. First boot after
#                     switching schemes reformats LittleFS, wiping old logs.
FQBN="esp32:esp32:esp32p4:CDCOnBoot=cdc,USBMode=hwcdc,PartitionScheme=no_ota,PSRAM=enabled"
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
    # Compile as part of the upload: a bare `arduino-cli upload` flashes
    # whatever was compiled last, which on 2026-10-31 was a different branch.
    arduino-cli compile --upload -p "$PORT" --fqbn "$FQBN" "$SKETCH_DIR"
    ;;
  *)
    echo "usage: $0 {compile|upload <port>}" >&2
    exit 1
    ;;
esac
