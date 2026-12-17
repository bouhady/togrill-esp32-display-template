// Wi-Fi provisioning, same pattern as bouhady/at-20-wifi: WiFiManager raises an
// access point with a captive portal when no credentials are stored, and
// reconnects from flash on later boots.
//
// One deliberate difference: the portal times out instead of blocking forever.
// This device is a thermometer display first -- with no Wi-Fi it must still show
// temperatures over BLE, so a failed connect degrades to offline, it does not
// stall the boot.
#pragma once

#include <WiFi.h>
#include <WiFiManager.h>

#include "secrets.h"

namespace WifiHelper {

static const uint32_t kPortalTimeoutSec = 180;
static const uint32_t kRetryMs = 30000;

// Non-blocking: true once the station is associated.
inline bool online() { return WiFi.status() == WL_CONNECTED; }

inline int rssi() { return online() ? WiFi.RSSI() : 0; }

// Runs once at boot. Returns true if it came up connected.
inline bool begin() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(true);

  WiFiManager wm;
  wm.setConnectTimeout(20);
  // The portal only makes sense when there is nothing stored to try. With saved
  // credentials and the network simply out of range -- a grill taken anywhere
  // but home -- raising it would cost another 3 minutes before BLE even starts,
  // so that case degrades straight to offline.
  bool configured = WiFi.SSID().length() > 0;
  if (configured) wm.setEnableConfigPortal(false);
  else wm.setConfigPortalTimeout(kPortalTimeoutSec);  // give up, never block forever
  // BLE and Wi-Fi share the radio; the modem sleeping mid-scan is what usually
  // makes a connect look flaky, so keep it awake.
  bool ok = wm.autoConnect(WIFI_PORTAL_SSID);
  WiFi.setSleep(false);

  Serial.printf("wifi: %s%s\n", ok ? "connected " : "offline",
                ok ? WiFi.localIP().toString().c_str() : "");
  return ok;
}

// Call from loop(). Nudges a reconnect now and then; WiFi.setAutoReconnect
// handles most drops on its own, this only covers the cases where it gives up.
inline void loop() {
  static uint32_t lastRetry = 0;
  if (online()) return;
  uint32_t now = millis();
  if (now - lastRetry < kRetryMs) return;
  lastRetry = now;
  Serial.println("wifi: reconnecting");
  WiFi.reconnect();
}

}  // namespace WifiHelper
