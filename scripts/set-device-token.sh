#!/usr/bin/env bash
# Writes the UniFi Access API token from the macOS Keychain (service
# "unifi-access-token") onto the device as unifi_api_key, over the USB console.
# The token is read by Python directly from `security`, so it never appears in
# argv, shell history or this script's output; the console's echo of the
# command is masked before printing.
#
# The port is opened with DTR high / RTS low: any other order trips the
# USB-Serial-JTAG reset and often drops the board into ROM download mode.
#
# Usage: ./scripts/set-device-token.sh [port]     (default /dev/cu.usbmodem2201)
set -euo pipefail

PORT="${1:-/dev/cu.usbmodem2201}"

python3 - "$PORT" <<'PY'
import serial, subprocess, sys, time

port = sys.argv[1]
try:
    token = subprocess.run(
        ["security", "find-generic-password", "-a", subprocess.getoutput("id -un"),
         "-s", "unifi-access-token", "-w"],
        check=True, capture_output=True, text=True).stdout.strip()
except subprocess.CalledProcessError:
    sys.exit("error: no 'unifi-access-token' item in the Keychain")
if not token or any(c.isspace() for c in token):
    sys.exit("error: Keychain token is empty or contains whitespace")
print(f"read token from Keychain ({len(token)} characters)")

s = serial.Serial()
s.port, s.baudrate, s.timeout, s.write_timeout = port, 115200, 0.2, 1
s.dtr, s.rts = True, False          # before open(): never trips the JTAG reset
s.open()
time.sleep(1.5)
if b"waiting for download" in s.read(65536):
    sys.exit("error: device is in ROM download mode; nothing was sent")
s.reset_input_buffer()

def run(cmd, wait=3.0):
    s.write((cmd + "\r\n").encode())
    out, end = b"", time.time() + wait
    while time.time() < end:
        out += s.read(8192)
    return out.decode(errors="replace").replace(token, "<hidden>")

print(run(f"config set unifi_api_key {token}").rstrip())
print(run("config get unifi_api_key").rstrip())
s.close()
PY
