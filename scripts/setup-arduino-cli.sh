#!/usr/bin/env bash
# Installs everything needed to compile and upload UniFiLockdownFirmware from
# the command line with arduino-cli, as an alternative to the Arduino IDE.
#
# Usage: ./scripts/setup-arduino-cli.sh
#
# Safe to re-run; every step is idempotent.
set -euo pipefail

ESP32_CORE_VERSION="3.3.11"     # README requires >= 3.1.0 for ESP32-P4 support
ARDUINOJSON_VERSION="7.4.3"     # README requires ArduinoJson v7.x

if ! command -v arduino-cli >/dev/null 2>&1; then
  if ! command -v brew >/dev/null 2>&1; then
    echo "error: Homebrew not found. Install arduino-cli manually: https://arduino.github.io/arduino-cli/latest/installation/" >&2
    exit 1
  fi
  echo "==> Installing arduino-cli via Homebrew"
  brew install arduino-cli
fi

arduino-cli config init >/dev/null 2>&1 || true  # no-op if a config file already exists

echo "==> Updating board index"
arduino-cli core update-index

echo "==> Installing esp32 core ${ESP32_CORE_VERSION} (this downloads a large toolchain, may take a few minutes)"
arduino-cli core install "esp32:esp32@${ESP32_CORE_VERSION}"

echo "==> Installing ArduinoJson ${ARDUINOJSON_VERSION}"
arduino-cli lib install "ArduinoJson@${ARDUINOJSON_VERSION}"

echo "==> Done. Connected boards:"
arduino-cli board list

cat <<'EOF'

Next steps:
  ./scripts/build.sh compile          # compile only
  ./scripts/build.sh upload <port>    # compile + flash, e.g.:
  ./scripts/build.sh upload /dev/cu.usbmodem2101

See scripts/build.sh for the board FQBN and options used, and README.md for
why they're set the way they are.
EOF
