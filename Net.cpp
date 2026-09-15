#include "Net.h"

#include <ETH.h>
#include <Network.h>
#include <SPI.h>
#include <time.h>

#include "Logger.h"
#include "hw_config.h"

namespace {

constexpr const char *kTag = "net";

bool g_linkUp = false;
bool g_hasAddress = false;
bool g_timeRequested = false;

void onNetworkEvent(arduino_event_id_t event, arduino_event_info_t info) {
  (void)info;
  switch (event) {
    case ARDUINO_EVENT_ETH_START:
      ETH.setHostname("unifi-lockdown");
      LOGI(kTag, "ethernet interface started");
      break;
    case ARDUINO_EVENT_ETH_CONNECTED:
      g_linkUp = true;
      LOGI(kTag, "link UP");
      break;
    case ARDUINO_EVENT_ETH_GOT_IP:
      g_hasAddress = true;
      LOGI(kTag, "got IPv4 %s, netmask %s, gateway %s, %u Mbps %s-duplex",
           ETH.localIP().toString().c_str(), ETH.subnetMask().toString().c_str(),
           ETH.gatewayIP().toString().c_str(), ETH.linkSpeed(),
           ETH.fullDuplex() ? "full" : "half");
      break;
    case ARDUINO_EVENT_ETH_LOST_IP:
      g_hasAddress = false;
      LOGW(kTag, "lost IPv4 address");
      break;
    case ARDUINO_EVENT_ETH_DISCONNECTED:
      g_linkUp = false;
      g_hasAddress = false;
      LOGW(kTag, "link DOWN");
      break;
    case ARDUINO_EVENT_ETH_STOP:
      g_linkUp = false;
      g_hasAddress = false;
      LOGW(kTag, "ethernet interface stopped");
      break;
    default:
      break;
  }
}

}  // namespace

void netBegin() {
  Network.onEvent(onNetworkEvent);

#if ETH_IFACE_MODE == ETH_IFACE_RMII
  bool ok = ETH.begin(ETH_PHY_KIND, ETH_PHY_ADDRESS, ETH_PIN_MDC, ETH_PIN_MDIO,
                      ETH_PIN_POWER, ETH_CLOCK_MODE);
#else
  SPI.begin(ETH_PIN_SPI_SCK, ETH_PIN_SPI_MISO, ETH_PIN_SPI_MOSI);
  bool ok = ETH.begin(ETH_PHY_KIND, ETH_PHY_ADDRESS, ETH_PIN_SPI_CS, ETH_PIN_SPI_IRQ,
                      ETH_PIN_SPI_RST, SPI, ETH_SPI_FREQ_MHZ);
#endif

  if (!ok) {
    LOGE(kTag, "ETH.begin() failed - check the pin map in hw_config.h");
  }
}

void netTick() {
  if (netIsUp() && !g_timeRequested) {
    // Timestamps make the persistent log far easier to correlate with UniFi
    // Access events; until this lands, lines carry boot id + uptime instead.
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");
    g_timeRequested = true;
    LOGI(kTag, "SNTP started (UTC)");
  }
}

bool netIsUp() { return g_linkUp && g_hasAddress; }

String netStatusLine() {
  if (netIsUp()) {
    return String("UP ") + ETH.localIP().toString() + " (" + ETH.linkSpeed() + " Mbps)";
  }
  if (g_linkUp) return "LINK UP, no IP address yet";
  return "DOWN";
}
