#pragma once

#include <cstdint>

#include "IPAddress.h"
#include "WString.h"
#include "WiFiClient.h"

enum wl_status_t {
  WL_NO_SHIELD = 255,
  WL_IDLE_STATUS = 0,
  WL_NO_SSID_AVAIL = 1,
  WL_SCAN_COMPLETED = 2,
  WL_CONNECTED = 3,
  WL_CONNECT_FAILED = 4,
  WL_CONNECTION_LOST = 5,
  WL_DISCONNECTED = 6
};

enum wifi_mode_t { WIFI_OFF = 0, WIFI_MODE_NULL = 0, WIFI_STA = 1, WIFI_AP = 2, WIFI_AP_STA = 3 };

enum wifi_auth_mode_t {
  WIFI_AUTH_OPEN = 0,
  WIFI_AUTH_WEP,
  WIFI_AUTH_WPA_PSK,
  WIFI_AUTH_WPA2_PSK,
  WIFI_AUTH_WPA_WPA2_PSK,
  WIFI_AUTH_WPA2_ENTERPRISE
};

#define WIFI_SCAN_RUNNING (-1)
#define WIFI_SCAN_FAILED (-2)

class WiFiClass {
 public:
  bool mode(wifi_mode_t m) {
    (void)m;
    return true;
  }
  // Playdate OS owns the Wi-Fi radio outside CrossPoint's heap and associates
  // lazily inside tcp->open(): status() reports WL_CONNECTED so pre-socket
  // activity checks proceed, while getMode() reports WIFI_MODE_NULL so ESP32
  // driver-teardown and heap-defrag restarts stay disabled on exit.
  wifi_mode_t getMode() const { return WIFI_MODE_NULL; }

  wl_status_t begin(const char* ssid = nullptr, const char* passphrase = nullptr) {
    if (ssid) ssid_ = ssid;
    (void)passphrase;
    return WL_CONNECTED;
  }

  bool disconnect(bool wifioff = false, bool eraseap = false) {
    (void)wifioff;
    (void)eraseap;
    return true;
  }

  wl_status_t status() const { return WL_CONNECTED; }
  String SSID() const { return ssid_.isEmpty() ? String("Playdate Net") : ssid_; }
  IPAddress localIP() const { return IPAddress(127, 0, 0, 1); }
  String macAddress() const { return String("02:00:50:44:00:01"); }
  int32_t RSSI() const { return -50; }
  bool setSleep(bool enabled) {
    (void)enabled;
    return true;
  }
  bool setHostname(const char* hostname) {
    (void)hostname;
    return true;
  }

  int16_t scanNetworks(bool async = false, bool showHidden = false) {
    (void)async;
    (void)showHidden;
    return 1;
  }
  int16_t scanComplete() const { return 1; }
  void scanDelete() {}
  String SSID(uint8_t i) const {
    (void)i;
    return String("Playdate Host Wi-Fi");
  }
  int32_t RSSI(uint8_t i) const {
    (void)i;
    return -45;
  }
  wifi_auth_mode_t encryptionType(uint8_t i) const {
    (void)i;
    return WIFI_AUTH_OPEN;
  }

  bool softAP(const char* ssid, const char* passphrase = nullptr, int channel = 1, int ssidHidden = 0,
              int maxConnection = 4) {
    (void)ssid;
    (void)passphrase;
    (void)channel;
    (void)ssidHidden;
    (void)maxConnection;
    return false;
  }
  bool softAPDisconnect(bool wifioff = false) {
    (void)wifioff;
    return true;
  }
  IPAddress softAPIP() const { return IPAddress(0, 0, 0, 0); }
  uint8_t softAPgetStationNum() const { return 0; }

 private:
  String ssid_ = "Playdate Host Wi-Fi";
};

inline WiFiClass WiFi;
