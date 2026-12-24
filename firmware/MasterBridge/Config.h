#ifndef CONFIG_H
#define CONFIG_H

#include <Arduino.h>

// --- Networking Mode ---
#define USE_ETHERNET 1  // 1 for wired Ethernet boards, 0 for Wi-Fi

// --- Ethernet Board Selection (only used when USE_ETHERNET == 1) ---
// ETH_BOARD_WT32_ETH01_OLIMEX : WT32-ETH01 / Olimex ESP32-POE (classic ESP32, LAN8720 PHY)
// ETH_BOARD_ESP32_P4_ETH      : Waveshare ESP32-P4-ETH (ESP32-P4, IP101 PHY)
// Requires arduino-esp32 core 3.x or newer.
#define ETH_BOARD_WT32_ETH01_OLIMEX 1
#define ETH_BOARD_ESP32_P4_ETH      2
#define ETH_BOARD ETH_BOARD_ESP32_P4_ETH

// --- Wi-Fi Settings ---
const char* WIFI_SSID = "YOUR_WIFI_SSID";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";

// --- Static IP (applies to both Ethernet and Wi-Fi) ---
// Set USE_STATIC_IP to 1 to use the addresses below; 0 uses DHCP.
#define USE_STATIC_IP 0
#define STATIC_IP      192, 168, 0, 50
#define STATIC_GATEWAY 192, 168, 0, 1
#define STATIC_SUBNET  255, 255, 255, 0
#define STATIC_DNS     192, 168, 0, 1

// --- DLI Credentials ---
const char* DLI_USER = "admin";
const char* DLI_PASS = "1234";

// --- OTA Updates (Arduino IDE / arduino-cli "Network Port") ---
#define OTA_HOSTNAME "powersequencer"
// Leave empty to allow unauthenticated OTA on the LAN.
#define OTA_PASSWORD ""

// --- Hardware ---
#define NUM_LEDS 8  // One pixel per rack, up to 8 racks

// LED color order + data rate. Most NeoPixels (including Adafruit's RGB
// thru-hole 5mm/8mm pixels) are WS2812-compatible at 800 KHz; only the
// color order differs from the GRB SMD norm. If colors are stuck/garbled
// rather than just swapped, try NEO_KHZ400 instead.
#define LED_TYPE (NEO_RGB + NEO_KHZ800)
#define LED_BRIGHTNESS 50  // 0-255, applied to every color below

#if USE_ETHERNET && (ETH_BOARD == ETH_BOARD_ESP32_P4_ETH)
#define BOARD_NAME "Waveshare ESP32-P4-ETH"
#define MASTER_BUTTON_PIN 15
#define LED_PIN           14
const uint8_t RACK_BUTTON_PINS[] = {16, 17, 18, 19, 20, 21, 22};

// GPIOs broken out on the P4-ETH header that are safe to reassign. The
// Ethernet RMII/MDIO pins (28-31, 34, 35, 49-52) are not on the header,
// and GPIO24/25 are the USB D-/D+ pair used for flashing and Serial.
const uint8_t USABLE_PINS[] = {2, 3, 4, 5, 6, 7, 8, 14, 15, 16, 17, 18, 19,
                               20, 21, 22, 23, 26, 27, 32, 33, 46, 47, 48, 54};
inline bool pinHasPullup(int) { return true; }
inline bool pinCanOutput(int) { return true; }

#else
#if USE_ETHERNET
#define BOARD_NAME "WT32-ETH01 / Olimex ESP32-POE"
#else
#define BOARD_NAME "ESP32 (Wi-Fi)"
#endif
#define MASTER_BUTTON_PIN 12
#define LED_PIN           14
// GPIOs 35, 36 and 39 are input-only and have NO internal pull-up: buttons
// on them need an external 10k resistor to 3.3V.
const uint8_t RACK_BUTTON_PINS[] = {35, 36, 39, 15, 4, 32, 33};

// Excludes flash (6-11), UART0 (1, 3), pins the classic ESP32 doesn't have,
// and in Ethernet mode the LAN8720 RMII/MDIO/clock/power pins.
const uint8_t USABLE_PINS[] = {
#if USE_ETHERNET
    2, 4, 5, 12, 13, 14, 15, 17, 32, 33, 34, 35, 36, 39
#else
    0, 2, 4, 5, 12, 13, 14, 15, 16, 17, 18, 19, 21, 22, 23, 25, 26, 27,
    32, 33, 34, 35, 36, 39
#endif
};
inline bool pinHasPullup(int p) { return p < 34; }
inline bool pinCanOutput(int p) { return p < 34; }
#endif

inline bool pinUsable(int p) {
  for (uint8_t u : USABLE_PINS) if (u == p) return true;
  return false;
}

// --- Timing ---
const uint32_t SEQUENCE_DELAY_MS      = 1500;  // stagger between racks
const uint32_t POLL_INTERVAL_MS       = 1000;  // one rack polled per interval
const uint8_t  OFFLINE_AFTER_FAILURES = 3;     // consecutive failed polls before OFFLINE
const uint32_t AMPS_REPROBE_MS        = 60000; // retry finding a current sensor
const uint32_t BUTTON_DEBOUNCE_MS     = 40;    // input must be stable this long
const uint32_t NET_STALL_RESTART_MS   = 120000; // watchdog for the network task

const uint16_t POLL_CONNECT_TIMEOUT_MS = 1000;
const uint16_t POLL_READ_TIMEOUT_MS    = 2000;
const uint16_t CMD_CONNECT_TIMEOUT_MS  = 1500;
const uint16_t CMD_READ_TIMEOUT_MS     = 5000;

#endif
