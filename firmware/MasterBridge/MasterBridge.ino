/**
 * PowerSequencer Master Bridge
 * Firmware for Waveshare ESP32-P4-ETH / WT32-ETH01 / Olimex ESP32-POE
 *
 * All strip HTTP I/O (polling, commands, renames) runs on a background
 * FreeRTOS task so loop() stays free for the web server, buttons and LEDs.
 * Only that task writes powerStrips[]; everyone else reads under stateMutex.
 */
#define FW_VERSION "1.2.0"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <uri/UriBraces.h>
#include <Preferences.h>
#include <Adafruit_NeoPixel.h>
#include <ArduinoOTA.h>

#include "Config.h"
#include "Types.h"
#include "DiagLog.h"
#include "DliHttp.h"
#include "Dashboard.h"
#include "StatusAggregator.h"
#include "SequenceEngine.h"

#if USE_ETHERNET
#  include <ETH.h>
#  if ETH_BOARD == ETH_BOARD_ESP32_P4_ETH
     // Waveshare ESP32-P4-ETH: IP101 PHY, RMII, external 50MHz REF_CLK on GPIO50
#    define ETH_ADDR      1
#    define ETH_MDC_PIN   31
#    define ETH_MDIO_PIN  52
#    define ETH_POWER_PIN 51
#    define ETH_TYPE      ETH_PHY_IP101
#    undef  ETH_CLK_MODE  // the core's P4 variants define the same value
#    define ETH_CLK_MODE  ((eth_clock_mode_t)EMAC_CLK_EXT_IN)
#  else
     // WT32-ETH01 / Olimex ESP32-POE: LAN8720 PHY, RMII, REF_CLK on GPIO0
#    define ETH_ADDR      1
#    define ETH_POWER_PIN 16
#    define ETH_MDC_PIN   23
#    define ETH_MDIO_PIN  18
#    define ETH_TYPE      ETH_PHY_LAN8720
#    define ETH_CLK_MODE  ETH_CLOCK_GPIO0_IN
#  endif
#else
#  include <WiFi.h>
#endif

// --- System State ---
PowerStrip powerStrips[MAX_STRIPS];
uint8_t stripCount = 0;               // fixed after setup()
uint8_t rackPending[MAX_STRIPS] = {0}; // queued/in-flight commands per rack
WebServer server(80);
Preferences prefs;
volatile SystemState globalState = SystemState::Off;
const char* const SYS_STATE_NAMES[] = {"off", "on", "mixed", "error", "sequencing", "updating"};
const char* const STRIP_STATE_NAMES[] = {"off", "on", "mixed", "unknown"};
Adafruit_NeoPixel pixels(NUM_LEDS, LED_PIN, LED_TYPE);

// Runtime-configurable GPIO pins. Defaults come from Config.h for the
// selected board; the settings page can override them (stored in
// Preferences, applied after the restart that saving triggers).
uint8_t masterButtonPin = MASTER_BUTTON_PIN;
uint8_t ledPin = LED_PIN;
uint8_t rackButtonPins[MAX_STRIPS];
uint8_t rackButtonCount = 0;

// --- Async command processing (Command type lives in Types.h) ---
QueueHandle_t cmdQueue;
SemaphoreHandle_t stateMutex;  // guards powerStrips[] and rackPending[]
TaskHandle_t netTaskHandle = nullptr;
volatile uint32_t netHeartbeat = 0;  // last sign of life from the network task
volatile uint32_t restartAt = 0;     // deferred restart so responses flush first

// Set while an OTA flash is in progress; pauses strip I/O so the upload gets
// the CPU and network to itself.
volatile bool otaInProgress = false;

struct StateLock {
  StateLock() { xSemaphoreTake(stateMutex, portMAX_DELAY); }
  ~StateLock() { xSemaphoreGive(stateMutex); }
};

// --- Prototypes ---
void handleRoot();
void handleStatus();
void handleLog();
void handleSaveConfig();
void handleSavePins();
void handleSequence(bool turnOn);
void handleRackCommand();
void handleRename();
void handleNotFound();
void handleButtons();
void updateStateIndicator();
SystemState calculateGlobalStateLocked();
void recalcGlobalState();
void loadConfig();
void networkTask(void* arg);
bool networkUp();
String localIp();
void sendText(int code, const String& msg);

// Wraps a POST handler with the X-Requested-With check (see setup()).
std::function<void()> guarded(std::function<void()> handler) {
  return [handler]() {
    if (server.header("X-Requested-With").length() == 0) {
      sendText(403, "Missing X-Requested-With header (any value), e.g. "
                    "curl -X POST -H 'X-Requested-With: curl' http://<bridge>/off");
      return;
    }
    handler();
  };
}

// ---------------------------------------------------------------------------
// Networking
// ---------------------------------------------------------------------------
#if USE_ETHERNET
// Events are only logged; networkUp() reads the live interface state, since
// a static-IP setup may never deliver a GOT_IP event.
void onNetworkEvent(arduino_event_id_t event) {
  switch (event) {
    case ARDUINO_EVENT_ETH_CONNECTED:    DiagLog.log("Ethernet link up"); break;
    case ARDUINO_EVENT_ETH_GOT_IP:       DiagLog.log("Ethernet got IP " + ETH.localIP().toString()); break;
    case ARDUINO_EVENT_ETH_LOST_IP:      DiagLog.log("Ethernet lost its IP address"); break;
    case ARDUINO_EVENT_ETH_DISCONNECTED: DiagLog.log("Ethernet link DOWN (cable or switch?)"); break;
    default: break;
  }
}
bool networkUp() { return ETH.linkUp() && ETH.localIP() != IPAddress(0, 0, 0, 0); }
String localIp() { return ETH.localIP().toString(); }
#else
bool networkUp() { return WiFi.status() == WL_CONNECTED; }
String localIp() { return WiFi.localIP().toString(); }
#endif

// Why did the device boot? An unexpected reset wipes status and the log,
// so record it as the first log entry.
const char* resetReasonStr() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "power-on";
    case ESP_RST_SW:        return "software restart";
    case ESP_RST_PANIC:     return "crash (panic)";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:       return "watchdog reset";
    case ESP_RST_BROWNOUT:  return "brownout (power dip)";
    default:                return "other";
  }
}

// ---------------------------------------------------------------------------
// Buttons: a press registers only after the input has been stable for
// BUTTON_DEBOUNCE_MS, so electrical noise on long button wires in a rack
// can't switch power. A button already held at boot is ignored until it is
// released, so a stuck button can't toggle racks after a power blip.
// ---------------------------------------------------------------------------
DebouncedButton masterBtn;
DebouncedButton rackBtns[MAX_STRIPS];

void initButton(DebouncedButton& b, uint8_t pin, const String& label) {
  b.pin = pin;
  b.lastRaw = b.stable = digitalRead(pin) == LOW;
  b.lastChange = millis();
  if (b.stable) DiagLog.log(label + " (GPIO" + String(pin) + ") reads pressed at boot - ignored until released. Stuck button or wiring fault?");
  if (!pinHasPullup(pin)) DiagLog.log(label + " is on GPIO" + String(pin) + ", which has no internal pull-up: wire a 10k resistor to 3.3V");
}

bool buttonPressed(DebouncedButton& b, uint32_t now) {
  bool raw = digitalRead(b.pin) == LOW;
  if (raw != b.lastRaw) {
    b.lastRaw = raw;
    b.lastChange = now;
    return false;
  }
  if (raw != b.stable && now - b.lastChange >= BUTTON_DEBOUNCE_MS) {
    b.stable = raw;
    return raw;
  }
  return false;
}

// ---------------------------------------------------------------------------
// Setup / loop
// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  DiagLog.begin();
  DiagLog.log(String("PowerSequencer " FW_VERSION " on " BOARD_NAME ", reset reason: ") + resetReasonStr());

  stateMutex = xSemaphoreCreateMutex();
  cmdQueue = xQueueCreate(16, sizeof(Command));
  if (!stateMutex || !cmdQueue) {
    Serial.println("FATAL: could not allocate RTOS objects, restarting");
    delay(1000);
    ESP.restart();
  }

  loadConfig();  // also loads the pin assignments used below

  pinMode(masterButtonPin, INPUT_PULLUP);
  for (uint8_t i = 0; i < rackButtonCount; i++) pinMode(rackButtonPins[i], INPUT_PULLUP);
  delay(5);  // let the pull-ups settle before taking the boot-time reading
  initButton(masterBtn, masterButtonPin, "Master button");
  for (uint8_t i = 0; i < rackButtonCount; i++) initButton(rackBtns[i], rackButtonPins[i], "Rack " + String(i + 1) + " button");

  pixels.setPin(ledPin);
  pixels.begin();
  pixels.setBrightness(LED_BRIGHTNESS);
  pixels.clear();
  pixels.show();

#if USE_ETHERNET
  Network.onEvent(onNetworkEvent);
  ETH.setHostname(OTA_HOSTNAME);
  // arduino-esp32 3.x signature: (type, phy_addr, mdc, mdio, power, clock_mode)
  if (!ETH.begin(ETH_TYPE, ETH_ADDR, ETH_MDC_PIN, ETH_MDIO_PIN, ETH_POWER_PIN, ETH_CLK_MODE)) {
    DiagLog.log("Ethernet init FAILED - PHY not detected? Check ETH_BOARD in Config.h");
  }
#if USE_STATIC_IP
  // Must follow ETH.begin(): the interface doesn't exist before it.
  if (!ETH.config(IPAddress(STATIC_IP), IPAddress(STATIC_GATEWAY), IPAddress(STATIC_SUBNET), IPAddress(STATIC_DNS))) {
    DiagLog.log("Static IP config FAILED - falling back to DHCP");
  }
#endif
  uint32_t start = millis();
  while (!networkUp() && millis() - start < 10000) { delay(250); }
  DiagLog.log(networkUp() ? "Network up, IP: " + localIp()
                          : String("Ethernet not connected after 10s - will keep trying"));
#else
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(OTA_HOSTNAME);
  WiFi.setAutoReconnect(true);
#if USE_STATIC_IP
  if (!WiFi.config(IPAddress(STATIC_IP), IPAddress(STATIC_GATEWAY), IPAddress(STATIC_SUBNET), IPAddress(STATIC_DNS))) {
    DiagLog.log("Static IP config FAILED - falling back to DHCP");
  }
#endif
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  uint32_t start = millis();
  while (!networkUp() && millis() - start < 20000) { delay(250); }
  DiagLog.log(networkUp() ? "Wi-Fi up, IP: " + localIp()
                          : String("Wi-Fi not connected after 20s - will keep trying"));
#endif

  ArduinoOTA.setHostname(OTA_HOSTNAME);
  if (strlen(OTA_PASSWORD) > 0) ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.onStart([]() {
    otaInProgress = true;
    globalState = SystemState::Updating;
    DiagLog.log("OTA update started");
  });
  // ArduinoOTA.handle() blocks for the whole upload; refresh LEDs from here.
  ArduinoOTA.onProgress([](unsigned int, unsigned int) { updateStateIndicator(); });
  ArduinoOTA.onEnd([]() { DiagLog.log("OTA update complete, rebooting"); });
  ArduinoOTA.onError([](ota_error_t error) {
    DiagLog.log("OTA update FAILED, error " + String((int)error));
    StateLock lock;
    otaInProgress = false;
    globalState = calculateGlobalStateLocked();
  });
  ArduinoOTA.begin();

  // Every POST must carry an X-Requested-With header. A web page from another
  // site can't add one without a CORS preflight, which this server never
  // approves, so a malicious page open on a LAN machine can't switch racks or
  // rewrite the config ("simple" cross-site POSTs need no preflight).
  static const char* collected[] = { "X-Requested-With" };
  server.collectHeaders(collected, 1);

  server.on("/", HTTP_GET, handleRoot);
  server.on("/status", HTTP_GET, handleStatus);
  server.on("/log", HTTP_GET, handleLog);
  server.on("/save_config", HTTP_POST, guarded(handleSaveConfig));
  server.on("/save_pins", HTTP_POST, guarded(handleSavePins));
  server.on("/on", HTTP_POST, guarded([]() { handleSequence(true); }));
  server.on("/off", HTTP_POST, guarded([]() { handleSequence(false); }));
  server.on(UriBraces("/rack/{}/outlet/{}/rename"), HTTP_POST, guarded(handleRename));
  server.on(UriBraces("/rack/{}/{}"), HTTP_POST, guarded(handleRackCommand));
  server.onNotFound(handleNotFound);
  server.begin();

  netHeartbeat = millis();
  xTaskCreatePinnedToCore(networkTask, "net", 12288, nullptr, 1, &netTaskHandle, 0);
  DiagLog.log("Ready, " + String(stripCount) + " rack(s) configured");
}

void loop() {
  ArduinoOTA.handle();
  if (otaInProgress) {
    updateStateIndicator();
    return;
  }
  server.handleClient();
  handleButtons();
  updateStateIndicator();

  uint32_t now = millis();
  if (restartAt != 0 && (int32_t)(now - restartAt) >= 0) ESP.restart();

  // A hung HTTP call or a dead task would freeze status silently; the racks
  // keep their state across a bridge reboot, so restarting is the safe fix.
  if (now - netHeartbeat > NET_STALL_RESTART_MS) {
    DiagLog.log("Network task stalled for " + String((now - netHeartbeat) / 1000) + "s - restarting");
    delay(200);
    ESP.restart();
  }
  delay(1);  // yield; buttons are still sampled ~1000x per second
}

// ---------------------------------------------------------------------------
// Command queue
// ---------------------------------------------------------------------------
const char* sourceName(CmdSource s) { return s == CmdSource::Button ? "button" : "web"; }

bool enqueue(const Command& cmd) {
  if (xQueueSend(cmdQueue, &cmd, 0) == pdTRUE) return true;
  DiagLog.log("Command DROPPED: queue full (too many commands at once)");
  return false;
}

bool enqueueSequence(bool turnOn, CmdSource src) {
  Command c{};
  c.type = CmdType::SequenceAll;
  c.source = src;
  c.turnOn = turnOn;
  if (!enqueue(c)) return false;
  globalState = SystemState::Sequencing;  // immediate UI feedback
  DiagLog.log(String("Sequence all ") + (turnOn ? "ON" : "OFF") + " requested (" + sourceName(src) + ")");
  return true;
}

bool enqueueRack(uint8_t i, bool turnOn, CmdSource src) {
  Command c{};
  c.type = CmdType::SingleRack;
  c.source = src;
  c.rackIndex = i;
  c.turnOn = turnOn;
  { StateLock lock; rackPending[i]++; }
  if (!enqueue(c)) {
    StateLock lock;
    rackPending[i]--;
    return false;
  }
  DiagLog.log("Rack '" + powerStrips[i].name + "' " + (turnOn ? "ON" : "OFF") + " requested (" + sourceName(src) + ")");
  return true;
}

bool enqueueRename(uint8_t i, uint8_t outlet, const String& name) {
  Command c{};
  c.type = CmdType::RenameOutlet;
  c.source = CmdSource::Web;
  c.rackIndex = i;
  c.outlet = outlet;
  strlcpy(c.name, name.c_str(), sizeof(c.name));
  return enqueue(c);
}

// ---------------------------------------------------------------------------
// Network task: the only writer of powerStrips[]
// ---------------------------------------------------------------------------
// Copies every poll result field. name/ip are fixed after setup() and read
// without the lock elsewhere, so they are deliberately never rewritten.
// Keep in sync with PowerStrip in Types.h.
void publishStrip(PowerStrip& dst, const PowerStrip& src) {
  dst.workingEndpoint = src.workingEndpoint;
  dst.state = src.state;
  dst.amps = src.amps;
  dst.ampsValid = src.ampsValid;
  dst.online = src.online;
  dst.everPolled = src.everPolled;
  dst.failCount = src.failCount;
  dst.outletCount = src.outletCount;
  dst.nextAmpsProbeMs = src.nextAmpsProbeMs;
  dst.ampsProbeLogged = src.ampsProbeLogged;
  dst.lastError = src.lastError;
  dst.ampsDebug = src.ampsDebug;
  for (uint8_t j = 0; j < MAX_OUTLETS; j++) dst.outlets[j] = src.outlets[j];
}

// Polls a private copy without holding the lock, then publishes the result.
void pollStripSafe(uint8_t i, bool recalc) {
  PowerStrip tmp;
  { StateLock lock; tmp = powerStrips[i]; }
  pollStrip(tmp, networkUp());
  { StateLock lock; publishStrip(powerStrips[i], tmp); }
  netHeartbeat = millis();
  if (recalc) recalcGlobalState();
}

void runSequence(bool turnOn) {
  globalState = SystemState::Sequencing;
  uint8_t accepted = 0;
  for (uint8_t k = 0; k < stripCount; k++) {
    // OFF runs in reverse order so the last rack powered on (typically the
    // amplifiers) is the first powered off, avoiding speaker thumps.
    uint8_t i = turnOn ? k : stripCount - 1 - k;
    String name, ip;
    bool online;
    { StateLock lock; name = powerStrips[i].name; ip = powerStrips[i].ip; online = powerStrips[i].online; }
    if (sendBatchCommand(name, ip, turnOn, online)) accepted++;
    netHeartbeat = millis();
    if (k + 1 < stripCount) vTaskDelay(pdMS_TO_TICKS(SEQUENCE_DELAY_MS));
  }
  for (uint8_t i = 0; i < stripCount; i++) pollStripSafe(i, false);
  DiagLog.log(String("Sequence ") + (turnOn ? "ON" : "OFF") + " finished: " + String(accepted) + "/" +
              String(stripCount) + " racks accepted the command");
  recalcGlobalState();
}

void runCommand(const Command& cmd) {
  if (cmd.type == CmdType::SequenceAll) {
    runSequence(cmd.turnOn);
    return;
  }
  uint8_t i = cmd.rackIndex;
  if (i >= stripCount) return;
  String name, ip;
  bool online;
  { StateLock lock; name = powerStrips[i].name; ip = powerStrips[i].ip; online = powerStrips[i].online; }

  if (cmd.type == CmdType::SingleRack) {
    sendBatchCommand(name, ip, cmd.turnOn, online);
    pollStripSafe(i, false);
    { StateLock lock; if (rackPending[i] > 0) rackPending[i]--; }
    recalcGlobalState();
  } else {
    renameOutlet(name, ip, cmd.outlet, String(cmd.name));
    pollStripSafe(i, true);
  }
}

void networkTask(void*) {
  netHeartbeat = millis();
  // Poll everything once right away so status and LEDs fill in quickly.
  for (uint8_t i = 0; i < stripCount; i++) pollStripSafe(i, false);
  recalcGlobalState();

  uint8_t next = 0;
  uint32_t lastPoll = millis();
  Command cmd;
  for (;;) {
    netHeartbeat = millis();
    if (otaInProgress) {
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }
    if (xQueueReceive(cmdQueue, &cmd, pdMS_TO_TICKS(50)) == pdTRUE) {
      runCommand(cmd);
    } else if (millis() - lastPoll >= POLL_INTERVAL_MS) {
      lastPoll = millis();
      pollStripSafe(next, true);
      next = (next + 1) % stripCount;
    }
  }
}

// ---------------------------------------------------------------------------
// Global state
// ---------------------------------------------------------------------------
SystemState calculateGlobalStateLocked() {
  bool anyOn = false, anyOff = false, anyError = false;
  for (uint8_t i = 0; i < stripCount; i++) {
    const PowerStrip& s = powerStrips[i];
    if (!s.everPolled) continue;
    if (!s.online) { anyError = true; continue; }
    if (s.state == StripState::On) anyOn = true;
    else if (s.state == StripState::Off) anyOff = true;
    else if (s.state == StripState::Mixed) { anyOn = true; anyOff = true; }
  }
  if (anyError) return SystemState::Error;
  if (anyOn && anyOff) return SystemState::Mixed;
  if (anyOn) return SystemState::On;
  return SystemState::Off;
}

// Recomputes the system state unless more commands are waiting (keep showing
// Sequencing until they're done). Logs every transition, with each offline
// rack's reason when entering the error state, so /log explains every flip.
void recalcGlobalState() {
  if (otaInProgress || uxQueueMessagesWaiting(cmdQueue) > 0) return;
  String msg;
  {
    StateLock lock;
    SystemState next = calculateGlobalStateLocked();
    if (next == globalState) return;
    msg = String("System state: ") + SYS_STATE_NAMES[(uint8_t)globalState] + " -> " + SYS_STATE_NAMES[(uint8_t)next];
    if (next == SystemState::Error) {
      for (uint8_t i = 0; i < stripCount; i++) {
        if (powerStrips[i].everPolled && !powerStrips[i].online) {
          msg += " | '" + powerStrips[i].name + "' offline: " + powerStrips[i].lastError;
        }
      }
    }
    globalState = next;
  }
  DiagLog.log(msg);
}

// Master button: if any reachable rack has power, sequence everything OFF;
// otherwise sequence ON. Unlike toggling on the system state, this still
// works when one rack is offline (system state "error").
bool anyRackOn() {
  StateLock lock;
  for (uint8_t i = 0; i < stripCount; i++) {
    if (powerStrips[i].online &&
        (powerStrips[i].state == StripState::On || powerStrips[i].state == StripState::Mixed)) return true;
  }
  return false;
}

void handleButtons() {
  uint32_t now = millis();

  if (buttonPressed(masterBtn, now)) {
    if (globalState == SystemState::Sequencing) {
      DiagLog.log("Master button ignored: a sequence is already running");
    } else {
      enqueueSequence(!anyRackOn(), CmdSource::Button);
    }
  }

  for (uint8_t i = 0; i < stripCount && i < rackButtonCount; i++) {
    if (buttonPressed(rackBtns[i], now)) {
      bool turnOn;
      { StateLock lock; turnOn = powerStrips[i].state != StripState::On; }
      enqueueRack(i, turnOn, CmdSource::Button);
    }
  }
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------
bool validHost(const String& h) {
  if (h.length() == 0 || h.length() > 64) return false;
  if (h[0] == '.' || h[0] == '-' || h[0] == ':') return false;
  for (unsigned int i = 0; i < h.length(); i++) {
    char c = h[i];
    if (!isalnum((unsigned char)c) && c != '.' && c != '-' && c != ':') return false;
  }
  return true;
}

String usablePinList() {
  String out;
  for (uint8_t p : USABLE_PINS) {
    if (out.length()) out += ", ";
    out += String(p);
  }
  return out;
}

// Returns an error message, or "" if the pin set is safe to apply.
String validatePins(int master, int led, const int* rack, uint8_t rackCount) {
  int all[MAX_STRIPS + 2];
  uint8_t n = 0;
  all[n++] = master;
  all[n++] = led;
  for (uint8_t i = 0; i < rackCount; i++) all[n++] = rack[i];

  for (uint8_t i = 0; i < n; i++) {
    if (!pinUsable(all[i])) {
      return "GPIO " + String(all[i]) + " can't be used on " BOARD_NAME ". Usable: " + usablePinList();
    }
    for (uint8_t j = 0; j < i; j++) {
      if (all[i] == all[j]) return "GPIO " + String(all[i]) + " is assigned more than once";
    }
  }
  if (!pinCanOutput(led)) return "GPIO " + String(led) + " is input-only and can't drive the LEDs";
  return "";
}

void loadConfig() {
  rackButtonCount = min((size_t)MAX_STRIPS, sizeof(RACK_BUTTON_PINS));
  memcpy(rackButtonPins, RACK_BUTTON_PINS, rackButtonCount);

  prefs.begin("sequencer", true);
  String json = prefs.getString("config", "");
  String pinJson = prefs.getString("pins", "");
  prefs.end();

  if (json.length() > 0) {
    JsonDocument doc;
    if (!deserializeJson(doc, json) && doc.is<JsonArray>()) {
      for (JsonVariant v : doc.as<JsonArray>()) {
        if (stripCount >= MAX_STRIPS) break;
        String ip = v["ip"] | "";
        ip.trim();
        if (!validHost(ip)) {
          DiagLog.log("Skipping saved rack with invalid address '" + ip + "'");
          continue;
        }
        String name = v["name"] | "";
        name.trim();
        if (name.length() == 0) name = "Rack " + String(stripCount + 1);
        powerStrips[stripCount].name = name;
        powerStrips[stripCount].ip = ip;
        stripCount++;
      }
    } else {
      DiagLog.log("Saved rack config is corrupt - using default");
    }
  }
  if (stripCount == 0) {
    powerStrips[0].name = "Rack 1";
    powerStrips[0].ip = "192.168.0.101";
    stripCount = 1;
  }

  if (pinJson.length() > 0) {
    JsonDocument doc;
    String err = "unreadable";
    if (!deserializeJson(doc, pinJson)) {
      int master = doc["master"] | -1;
      int led = doc["led"] | -1;
      int rack[MAX_STRIPS];
      uint8_t n = 0;
      for (JsonVariant v : doc["rack"].as<JsonArray>()) {
        if (n < MAX_STRIPS) rack[n++] = v | -1;
      }
      err = validatePins(master, led, rack, n);
      if (err.length() == 0) {
        masterButtonPin = master;
        ledPin = led;
        rackButtonCount = n;
        for (uint8_t i = 0; i < n; i++) rackButtonPins[i] = rack[i];
      }
    }
    if (err.length()) DiagLog.log("Saved pin config rejected (" + err + ") - using defaults");
  }

  String pinList;
  for (uint8_t i = 0; i < rackButtonCount; i++) {
    if (i) pinList += ",";
    pinList += String(rackButtonPins[i]);
  }
  DiagLog.log("Pins: master=" + String(masterButtonPin) + " led=" + String(ledPin) + " rack=" + pinList);
}

// ---------------------------------------------------------------------------
// Web handlers
// ---------------------------------------------------------------------------
void sendText(int code, const String& msg) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "text/plain", msg);
}

void sendOk() {
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", "{\"success\":true}");
}

// Strict decimal index parse: "abc" or "1x" must not silently become 0.
int parseIndex(const String& s, int limit) {
  if (s.length() == 0 || s.length() > 3) return -1;
  for (unsigned int i = 0; i < s.length(); i++) {
    if (!isdigit((unsigned char)s[i])) return -1;
  }
  int v = s.toInt();
  return v < limit ? v : -1;
}

void handleSequence(bool turnOn) {
  if (globalState == SystemState::Updating) { sendText(503, "Firmware update in progress"); return; }
  if (globalState == SystemState::Sequencing) { sendText(409, "A sequence is already running"); return; }
  if (!enqueueSequence(turnOn, CmdSource::Web)) { sendText(503, "Bridge is busy, try again"); return; }
  sendOk();
}

void handleRackCommand() {
  int i = parseIndex(server.pathArg(0), stripCount);
  if (i < 0) { sendText(404, "No such rack"); return; }
  String cmd = server.pathArg(1);
  bool turnOn;
  if (cmd.equalsIgnoreCase("on")) turnOn = true;
  else if (cmd.equalsIgnoreCase("off")) turnOn = false;
  else { sendText(400, "Command must be 'on' or 'off'"); return; }
  if (!enqueueRack(i, turnOn, CmdSource::Web)) { sendText(503, "Bridge is busy, try again"); return; }
  sendOk();
}

void handleRename() {
  int i = parseIndex(server.pathArg(0), stripCount);
  int outlet = parseIndex(server.pathArg(1), MAX_OUTLETS);
  if (i < 0 || outlet < 0) { sendText(404, "No such rack or outlet"); return; }
  {
    StateLock lock;
    if (outlet >= powerStrips[i].outletCount) outlet = -1;
  }
  if (outlet < 0) { sendText(404, "No such outlet"); return; }

  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain"))) { sendText(400, "Invalid JSON"); return; }
  String name = doc["name"] | "";
  name.trim();
  if (name.length() == 0 || name.length() > MAX_OUTLET_NAME) {
    sendText(400, "Name must be 1-" + String(MAX_OUTLET_NAME) + " characters");
    return;
  }
  for (unsigned int k = 0; k < name.length(); k++) {
    if (name[k] < 0x20 || name[k] > 0x7E) { sendText(400, "Name may only use plain ASCII characters"); return; }
  }
  if (!enqueueRename(i, outlet, name)) { sendText(503, "Bridge is busy, try again"); return; }
  server.send(202, "application/json", "{\"queued\":true}");
}

void handleSaveConfig() {
  JsonDocument in;
  if (deserializeJson(in, server.arg("plain")) || !in.is<JsonArray>()) {
    sendText(400, "Expected a JSON list of racks");
    return;
  }
  JsonArray arr = in.as<JsonArray>();
  if (arr.size() == 0 || arr.size() > MAX_STRIPS) {
    sendText(400, "Configure between 1 and " + String(MAX_STRIPS) + " racks");
    return;
  }

  JsonDocument out;
  JsonArray outArr = out.to<JsonArray>();
  String seen[MAX_STRIPS];
  uint8_t n = 0;
  for (JsonVariant v : arr) {
    String label = "Rack " + String(n + 1);
    String name = v["name"] | "";
    String ip = v["ip"] | "";
    name.trim();
    ip.trim();
    if (name.length() == 0) name = label;
    if (name.length() > 32) { sendText(400, label + ": name is longer than 32 characters"); return; }
    if (!validHost(ip)) { sendText(400, label + ": '" + ip + "' is not a valid IP address or hostname"); return; }
    for (uint8_t k = 0; k < n; k++) {
      if (seen[k].equalsIgnoreCase(ip)) { sendText(400, label + ": " + ip + " is already used by rack " + String(k + 1)); return; }
    }
    seen[n++] = ip;
    JsonObject o = outArr.add<JsonObject>();
    o["name"] = name;
    o["ip"] = ip;
  }

  String body;
  serializeJson(out, body);
  prefs.begin("sequencer", false);
  size_t written = prefs.putString("config", body);
  prefs.end();
  if (written == 0) { sendText(500, "Could not write settings to flash"); return; }

  DiagLog.log("Rack config saved (" + String(n) + " racks) - restarting");
  sendOk();
  restartAt = millis() + 750;
}

void handleSavePins() {
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) || !doc.is<JsonObject>()) { sendText(400, "Invalid JSON"); return; }

  if (doc["reset"] | false) {
    prefs.begin("sequencer", false);
    prefs.remove("pins");
    prefs.end();
    DiagLog.log("Pin config reset to defaults - restarting");
    sendOk();
    restartAt = millis() + 750;
    return;
  }

  int master = doc["master"] | -1;
  int led = doc["led"] | -1;
  JsonArray rackArr = doc["rack"].as<JsonArray>();
  if (rackArr.isNull()) { sendText(400, "Need master, led and rack GPIO numbers"); return; }
  if (rackArr.size() > MAX_STRIPS) { sendText(400, "At most " + String(MAX_STRIPS) + " rack buttons"); return; }
  int rack[MAX_STRIPS];
  uint8_t n = 0;
  for (JsonVariant v : rackArr) rack[n++] = v | -1;

  String err = validatePins(master, led, rack, n);
  if (err.length()) { sendText(400, err); return; }

  JsonDocument out;
  out["master"] = master;
  out["led"] = led;
  JsonArray outRack = out["rack"].to<JsonArray>();
  for (uint8_t i = 0; i < n; i++) outRack.add(rack[i]);
  String body;
  serializeJson(out, body);

  prefs.begin("sequencer", false);
  size_t written = prefs.putString("pins", body);
  prefs.end();
  if (written == 0) { sendText(500, "Could not write settings to flash"); return; }

  DiagLog.log("Pin config saved - restarting");
  sendOk();
  restartAt = millis() + 750;
}

void handleStatus() {
  JsonDocument doc;
  doc["power"] = SYS_STATE_NAMES[(uint8_t)globalState];
  doc["fw"] = FW_VERSION;
  doc["board"] = BOARD_NAME;
  doc["uptime_s"] = uptimeSeconds();
  doc["ip"] = localIp();
  doc["network_up"] = networkUp();
  doc["heap_free"] = ESP.getFreeHeap();
  doc["heap_min"] = ESP.getMinFreeHeap();
  if (netTaskHandle) doc["net_stack_free"] = uxTaskGetStackHighWaterMark(netTaskHandle);

  JsonArray strips = doc["strips"].to<JsonArray>();
  float totalCurrent = 0;
  {
    StateLock lock;
    for (uint8_t i = 0; i < stripCount; i++) {
      const PowerStrip& p = powerStrips[i];
      JsonObject s = strips.add<JsonObject>();
      s["name"] = p.name;
      s["ip"] = p.ip;
      s["state"] = p.everPolled ? STRIP_STATE_NAMES[(uint8_t)p.state] : "unknown";
      s["online"] = p.online;
      s["polled"] = p.everPolled;
      s["busy"] = rackPending[i] > 0;
      s["current"] = p.amps;
      s["amps_valid"] = p.ampsValid;
      s["current_available"] = p.online;  // kept for older clients
      s["last_error"] = p.lastError;
      s["amps_debug"] = p.ampsDebug;
      if (p.online && p.ampsValid) totalCurrent += p.amps;
      JsonArray outlets = s["outlets"].to<JsonArray>();
      for (uint8_t j = 0; j < p.outletCount; j++) {
        JsonObject o = outlets.add<JsonObject>();
        o["name"] = p.outlets[j].name;
        o["state"] = p.outlets[j].state;
      }
    }
  }
  doc["total_current"] = totalCurrent;

  JsonObject pins = doc["pins"].to<JsonObject>();
  pins["master"] = masterButtonPin;
  pins["led"] = ledPin;
  JsonArray rackPins = pins["rack"].to<JsonArray>();
  for (uint8_t i = 0; i < rackButtonCount; i++) rackPins.add(rackButtonPins[i]);
  JsonArray usable = pins["usable"].to<JsonArray>();
  for (uint8_t p : USABLE_PINS) usable.add(p);

  // The document grows on the heap; never send a silently truncated status.
  if (doc.overflowed()) {
    DiagLog.log("Out of memory building /status (free heap " + String(ESP.getFreeHeap()) + ")");
    sendText(503, "Bridge is low on memory");
    return;
  }
  String res;
  serializeJson(doc, res);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", res);
}

void handleLog() {
  sendText(200, DiagLog.dump());
}

void handleRoot() {
  // no-cache: after an OTA update the browser must fetch the new dashboard.
  server.sendHeader("Cache-Control", "no-cache");
  server.send_P(200, "text/html", (const char*)INDEX_HTML, INDEX_HTML_SIZE);
}

void handleNotFound() {
  String uri = server.uri();
  // Power controls are POST-only so link previews, browser prefetching or a
  // revisited bookmark can never switch equipment.
  if (server.method() == HTTP_GET && (uri == "/on" || uri == "/off" || uri.startsWith("/rack/"))) {
    sendText(405, "Use POST for power commands");
    return;
  }
  sendText(404, "Not found");
}

// ---------------------------------------------------------------------------
// Status LEDs
// ---------------------------------------------------------------------------
void updateStateIndicator() {
  static uint32_t lastUpdate = 0;
  uint32_t now = millis();
  if (now - lastUpdate < 20) return;
  lastUpdate = now;
  bool flash = (now / 300) % 2;

  struct Snap { bool online, polled, busy; StripState state; } snap[NUM_LEDS];
  uint8_t n = min((uint8_t)NUM_LEDS, stripCount);
  {
    StateLock lock;
    for (uint8_t i = 0; i < n; i++) {
      snap[i] = {powerStrips[i].online, powerStrips[i].everPolled, rackPending[i] > 0, powerStrips[i].state};
    }
  }
  SystemState sys = globalState;

  uint32_t colors[NUM_LEDS] = {0};
  for (uint8_t i = 0; i < n; i++) {
    const Snap& s = snap[i];
    if (sys == SystemState::Updating) {
      colors[i] = flash ? pixels.Color(255, 0, 255) : 0;      // flashing purple
    } else if (sys == SystemState::Sequencing || s.busy) {
      colors[i] = flash ? pixels.Color(0, 0, 255) : 0;        // flashing blue: command in progress
    } else if (!s.polled) {
      colors[i] = pixels.Color(60, 60, 60);                   // dim white: connecting
    } else if (!s.online) {
      colors[i] = flash ? pixels.Color(255, 0, 0) : 0;        // flashing red: offline
    } else {
      switch (s.state) {
        case StripState::On:    colors[i] = pixels.Color(0, 255, 0);   break; // green
        case StripState::Off:   colors[i] = pixels.Color(90, 0, 0);    break; // dim red
        case StripState::Mixed: colors[i] = pixels.Color(255, 100, 0); break; // orange
        default:                colors[i] = pixels.Color(60, 60, 60);  break; // dim white
      }
    }
  }

  // pixels.show() is slow and interrupt-sensitive; only push when changed.
  static uint32_t prevColors[NUM_LEDS];
  static bool firstShow = true;
  if (firstShow || memcmp(colors, prevColors, sizeof(colors)) != 0) {
    for (uint8_t i = 0; i < NUM_LEDS; i++) pixels.setPixelColor(i, colors[i]);
    pixels.show();
    memcpy(prevColors, colors, sizeof(colors));
    firstShow = false;
  }
}
