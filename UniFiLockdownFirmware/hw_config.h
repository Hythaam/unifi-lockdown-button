// hw_config.h - build-time hardware and storage constants.
//
// !!! VERIFY BLOCK !!!
// Everything between the VERIFY markers depends on the exact revision of the
// M5Stack M5UnitPoEP4 you have in hand. Check the schematic / M5Stack board
// package before the first flash. The rest of the firmware does not care what
// these values are, so fixing them is a one-file change.

#pragma once

#include <Arduino.h>

#define FW_NAME "UniFi Access Lockdown Controller"
#define FW_VERSION "1.3.1"

// ---------------------------------------------------------------- VERIFY ----

// Lockdown button. Wired to G44 per the requirement. Uses the internal pull-up,
// so the other side of the contact goes to GND.
#define PIN_BUTTON 44

// Status LED. Per M5Stack's published Unit PoE-P4 pin map the onboard RGB LED
// is three plain GPIOs - G15 green, G16 blue, G17 red - not an addressable
// part, and G45 is the onboard user button. We drive the green channel. Flip
// STATUS_LED_ACTIVE_HIGH to 0 if it reads inverted on your unit.
#define STATUS_LED_GPIO 0
#define STATUS_LED_RGB 1
#define STATUS_LED_MODE STATUS_LED_GPIO
#define PIN_STATUS_LED 15
#define STATUS_LED_ACTIVE_HIGH 1  // only used when STATUS_LED_MODE == STATUS_LED_GPIO
#define STATUS_LED_RGB_R 0        // colour used when STATUS_LED_MODE == STATUS_LED_RGB
#define STATUS_LED_RGB_G 40
#define STATUS_LED_RGB_B 0

// Ethernet. The ESP32-P4 has a built-in EMAC, so RMII is the expected path.
// Switch to ETH_IFACE_SPI if your unit fronts the PHY over SPI (W5500 etc.).
#define ETH_IFACE_RMII 0
#define ETH_IFACE_SPI 1
#define ETH_IFACE_MODE ETH_IFACE_RMII

#if ETH_IFACE_MODE == ETH_IFACE_RMII
#define ETH_PHY_KIND ETH_PHY_IP101
// Auto-detect: the strap address on this unit is unverified, and a scan of the
// MDIO bus finds it either way.
#define ETH_PHY_ADDRESS ETH_PHY_ADDR_AUTO
#define ETH_PIN_MDC 31
#define ETH_PIN_MDIO 52
#define ETH_PIN_POWER 51
// ESP32-P4's eth_clock_mode_t is emac_rmii_clock_mode_t, not the classic
// ESP32 GPIO-numbered enum: only EMAC_CLK_EXT_IN / EMAC_CLK_OUT exist here.
// EMAC_CLK_EXT_IN means the PHY drives the RMII clock and the P4 reads it in
// (the same intent as the classic ESP32's ETH_CLOCK_GPIO0_IN).
#define ETH_CLOCK_MODE EMAC_CLK_EXT_IN
#else
#define ETH_PHY_KIND ETH_PHY_W5500
#define ETH_PHY_ADDRESS 1
#define ETH_PIN_SPI_SCK 12
#define ETH_PIN_SPI_MISO 13
#define ETH_PIN_SPI_MOSI 11
#define ETH_PIN_SPI_CS 10
#define ETH_PIN_SPI_IRQ 14
#define ETH_PIN_SPI_RST 9
#define ETH_SPI_FREQ_MHZ 20
#endif

// ------------------------------------------------------------ END VERIFY ----

// UniFi Access developer API listens on 12445 by default.
#define UNIFI_API_PORT 12445
#define UNIFI_API_BASE_PATH "/api/v1/developer"
#define UNIFI_HTTP_TIMEOUT_MS 15000

// Door lock-rule calls take 1-7 s each on the live controller (policy calls
// take ~0.3 s), so a lockdown issues them, and the policy writes, from a pool
// of worker tasks. Each in-flight call holds a TLS session, budgeted at
// UNIFI_TLS_HEAP_BYTES, and the pool shrinks to what free heap allows (logged
// once when it does). A worker's stack carries an mbedTLS handshake plus
// HTTPClient.
#define UNIFI_DOOR_WORKERS 8
#define UNIFI_DOOR_WORKER_STACK 12288
// Measured 2026-10-31 without PSRAM: six sessions at once took free heap from
// 365 KB to 11 KB and some handshakes failed; five held. 80 KB per session
// gives four workers on that heap.
#define UNIFI_TLS_HEAP_BYTES (80UL * 1024UL)
// Per worker, always from internal RAM: its stack, socket buffers and the
// small allocations below the PSRAM malloc threshold.
#define UNIFI_WORKER_INTERNAL_BYTES (32UL * 1024UL)

// While a lockdown holds, every door is re-checked this often so an unlock
// schedule window that opens mid-lockdown is ended again.
#define LOCKDOWN_SUPERVISE_MS 30000UL

// Hub-bound door list with each door's relay state, refreshed on a background
// task so a press does not wait on GET /doors (2-6 s measured) and knows which
// doors are open. A press within DOOR_RELAY_TRUST_MS of the last refresh skips
// the per-door relay read for a door the list shows unlocked.
#define DOOR_CACHE_REFRESH_MS 60000UL
#define DOOR_RELAY_TRUST_MS 90000UL

// Reopening a door whose unlock window is still running when a lockdown lifts.
// The full remaining time is requested. The UniFi Access API reference gives no
// maximum for a "custom" unlock; 8 hours, the fallback if the controller
// refuses a longer one, is the limit third-party documentation for the same
// API states (Home Assistant's UniFi Access integration - not used here). A
// recorded window end more than UNIFI_REOPEN_MAX_MIN away is not trusted and
// the door stays locked.
#define UNIFI_CUSTOM_UNLOCK_FALLBACK_MIN 480
#define UNIFI_REOPEN_MAX_MIN (24 * 60)

// Persistent log, held in LittleFS as a rotating set of files under LOG_DIR.
// The newest file is appended to; once LOG_MAX_FILES exist the oldest is
// deleted, so the log rolls off at roughly LOG_CAPACITY_BYTES.
//
// 128 KiB x 8 was measured on real hardware: append and rotation cost bottoms
// out around 64-128 KiB files. Smaller files mean more directory entries for
// LittleFS to scan (32 KiB/32 files cost ~2x the append time of 128 KiB/8),
// larger files make each append more expensive again. Do not implement this as
// random-access writes into one big file - LittleFS is copy-on-write, and an
// in-place write mid-file took ~5 s for 200 bytes. See README.
#define LOG_DIR "/logs"
#define LOG_FILE_BYTES (128UL * 1024UL)
#define LOG_MAX_FILES 8
#define LOG_CAPACITY_BYTES (LOG_FILE_BYTES * LOG_MAX_FILES)
#define SNAPSHOT_PATH "/policies.json"
#define SNAPSHOT_TMP_PATH "/policies.tmp"

// Blink patterns, in milliseconds.
#define BLINK_ACTIVE_ON 500
#define BLINK_ACTIVE_OFF 3000
#define BLINK_UNCONFIGURED_ON 250
#define BLINK_UNCONFIGURED_OFF_SHORT 250
#define BLINK_UNCONFIGURED_OFF_LONG 1000

#define BUTTON_DEBOUNCE_MS 50
#define SERIAL_BAUD 115200
// USB serial transmit buffer. The core's default is 256 bytes, less than two
// log lines; this lets a burst of lines from the door workers reach a reader.
#define SERIAL_TX_BUFFER_BYTES 4096
