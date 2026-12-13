#include <WiFi.h>
#include <WiFiUdp.h>
#include <WebServer.h>
#include <Preferences.h>
#include <esp_now.h>
#include <esp_wifi.h>

// ================= USER CONFIGURATION =================
// 1. Default Phone Provisioning Hotspot (Exact lowercase match)
#define PROV_SSID "ntcustoms"
#define PROV_PASS "123456789"

// 2. Fallback Host SoftAP Credentials (Starts after 1 minute if no hotspot found)
#define AP_SSID "NT_CUSTOMS_SETUP"
#define AP_PASS "ntcustoms123"

// 3. Discovery & Network Settings
#define PROVISION_WAIT_MS  60000UL  // 1-minute search window before hosting fallback AP
#define UDP_DISCOVERY_PORT 4210
#define UDP_BEACON_MS      2000
#define DEFAULT_AP_CHANNEL 1

// 4. ESP32-C3 SuperMini Hardware Pinout (Conflict-Free)
#define IN1_PIN     5
#define IN2_PIN     6
#define IN3_PIN     7
#define IN4_PIN     10    // Safe non-strapping GPIO
#define BTN_PIN     3     // Tactile push button wired between GPIO 3 and GND
#define ONBOARD_LED 8     // Dedicated onboard blue status LED (active-LOW)

#define RELAY_ON  LOW
#define RELAY_OFF HIGH

// 5. Button & LED Timing Settings
#define DEBOUNCE_MS        40
#define LONG_PRESS_MS      2000
#define SETUP_BLINK_MS     650    // State 1: Slow blink in fallback AP mode
#define HOTSPOT_BLINK_MS   2500   // State 3: Super-slow blink when connected to hotspot
#define MASTER_TX_PULSE_MS 45     // State 4: Brief flash on each Master ESP-NOW TX
#define TOTAL_MODES        9
// ======================================================

uint8_t currentMode = 0;
const char* const modeNames[TOTAL_MODES] = {
  "ARC LIGHTNING",
  "TAKEDOWN STROBE",
  "VORTEX SWEEP",
  "AVIATION BEACON",
  "HYPER-ACCELERATOR",
  "GRAVITY WAVE",
  "FIGURE-8 APEX",
  "CYBER GLITCH",
  "NITRO PULSE"
};

// Fixed Fallback Host IP Configuration (192.168.4.1)
const IPAddress apLocalIP(192, 168, 4, 1);
const IPAddress apGateway(192, 168, 4, 1);
const IPAddress apSubnet(255, 255, 255, 0);

// ESP-NOW Broadcast Address
const uint8_t broadcastAddress[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

typedef struct __attribute__((packed)) struct_sync_msg {
  uint8_t msgType;     // 1 = Sync State, 2 = Master Claim, 3 = Master Release
  bool stormOn;
  uint8_t mode;
  uint8_t intervalSec;
  bool flr;
  bool frr;
  bool blr;
  bool brr;
} struct_sync_msg;

struct_sync_msg outgoingMsg;
struct_sync_msg incomingMsg;

Preferences prefs;
WebServer server(80);
WiFiUDP udp;

String savedSSID = "";
String savedPASS = "";
char activeNetwork[64] = "SEARCHING nt_customs...";
char deviceMac[18] = "";
bool isSetupMode = false;
bool isSearchingHotspot = true;
bool isCustomAssigned = false;

bool stormEnabled = true;
uint8_t maxPauseSeconds = 3;

// Brotherhood Sync State
bool brotherhoodJoined = true;
bool brotherhoodMaster = false;
unsigned long lastSyncRxTime = 0;
unsigned long lastHeartbeatTime = 0;
volatile bool pendingSyncApply = false;

// Current Relay States
bool curFLR = false, curFRR = false, curBLR = false, curBRR = false;

// Non-Blocking Pattern State Machine
enum StormState : uint8_t { IDLE_WAIT, FLASH_ON, FLASH_OFF };
StormState currentState = IDLE_WAIT;
unsigned long stateStartTime = 0;
unsigned long currentDuration = 200;
uint8_t remainingFlashes = 0;
uint8_t patternStep = 0;

// Tactile Button State Tracking
int lastBtnReading = HIGH;
int stableBtnState = HIGH;
unsigned long lastDebounceTime = 0;
unsigned long btnPressStartTime = 0;
bool longPressHandled = false;

// Independent Blue Status LED & UDP Timer State
unsigned long lastStatusBlinkTime = 0;
bool statusLedState = false;
unsigned long masterTxFlashUntil = 0;
unsigned long lastUdpBeaconTime = 0;

// Forward Declarations
void setRelays(bool flr, bool frr, bool blr, bool brr, bool forceTx = false);
void sendEspNowPacket(uint8_t type);

inline bool isFollowingBrotherhood() {
  return (brotherhoodJoined && !brotherhoodMaster && lastSyncRxTime > 0 && (millis() - lastSyncRxTime < 3000));
}

void flashLedQuickThreeAndOff() {
  for (uint8_t i = 0; i < 3; i++) {
    digitalWrite(ONBOARD_LED, LOW);   // ON (active-LOW)
    delay(90);
    digitalWrite(ONBOARD_LED, HIGH);  // OFF
    delay(90);
  }
  statusLedState = false;
  digitalWrite(ONBOARD_LED, HIGH);
}

void updateStatusLED() {
  unsigned long now = millis();

  // Feature 4: In Brotherhood Mode acting as Master -> flash on ESP-NOW TX
  if (brotherhoodJoined && brotherhoodMaster) {
    digitalWrite(ONBOARD_LED, (now < masterTxFlashUntil) ? LOW : HIGH);
    return;
  }

  // Keep LED off during initial 1-minute search unless actively flashing 3x
  if (isSearchingHotspot) {
    return;
  }

  // Feature 1 (Fallback Setup Mode: slow blink) vs Feature 3 (Hotspot Connected: super-slow blink)
  unsigned long blinkInterval = isSetupMode ? SETUP_BLINK_MS : HOTSPOT_BLINK_MS;
  if (now - lastStatusBlinkTime >= blinkInterval) {
    lastStatusBlinkTime = now;
    statusLedState = !statusLedState;
    digitalWrite(ONBOARD_LED, statusLedState ? LOW : HIGH);
  }
}

void onDataRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (len == sizeof(struct_sync_msg)) {
    memcpy(&incomingMsg, data, sizeof(struct_sync_msg));
    pendingSyncApply = true;
  }
}

void sendEspNowPacket(uint8_t type) {
  outgoingMsg.msgType     = type;
  outgoingMsg.stormOn     = stormEnabled;
  outgoingMsg.mode        = currentMode;
  outgoingMsg.intervalSec = maxPauseSeconds;
  outgoingMsg.flr         = curFLR;
  outgoingMsg.frr         = curFRR;
  outgoingMsg.blr         = curBLR;
  outgoingMsg.brr         = curBRR;

  esp_err_t res = esp_now_send(broadcastAddress, (const uint8_t *)&outgoingMsg, sizeof(outgoingMsg));
  lastHeartbeatTime = millis();

  if (res == ESP_OK && brotherhoodJoined && brotherhoodMaster) {
    masterTxFlashUntil = millis() + MASTER_TX_PULSE_MS;
  }
}

void initEspNow() {
  if (esp_now_init() != ESP_OK) return;
  esp_now_register_recv_cb(onDataRecv);

  esp_now_peer_info_t peerInfo = {};
  memcpy(peerInfo.peer_addr, broadcastAddress, 6);
  peerInfo.channel = 0;
  peerInfo.ifidx   = isSetupMode ? WIFI_IF_AP : WIFI_IF_STA;
  peerInfo.encrypt = false;
  esp_now_add_peer(&peerInfo);
}

void setRelays(bool flr, bool frr, bool blr, bool brr, bool forceTx) {
  bool stateChanged = (flr != curFLR) || (frr != curFRR) || (blr != curBLR) || (brr != curBRR);

  curFLR = flr;
  curFRR = frr;
  curBLR = blr;
  curBRR = brr;

  digitalWrite(IN1_PIN, flr ? RELAY_ON : RELAY_OFF);
  digitalWrite(IN2_PIN, frr ? RELAY_ON : RELAY_OFF);
  digitalWrite(IN3_PIN, blr ? RELAY_ON : RELAY_OFF);
  digitalWrite(IN4_PIN, brr ? RELAY_ON : RELAY_OFF);

  if (brotherhoodMaster && brotherhoodJoined && (stateChanged || forceTx)) {
    sendEspNowPacket(1);
  }
}

void resetToProvisioningMode() {
  isSetupMode = true;
  setRelays(false, false, false, false);
  flashLedQuickThreeAndOff();

  prefs.begin("wifi-config", false);
  prefs.clear();
  prefs.end();

  delay(200);
  ESP.restart();
}

void cycleFlashMode() {
  if (isFollowingBrotherhood()) return;

  currentMode = (currentMode + 1) % TOTAL_MODES;
  patternStep = 0;
  currentState = IDLE_WAIT;
  currentDuration = 0;
  setRelays(false, false, false, false, true);
}

void handleTactileButton() {
  int reading = digitalRead(BTN_PIN);

  if (reading != lastBtnReading) {
    lastDebounceTime = millis();
  }

  if ((millis() - lastDebounceTime) > DEBOUNCE_MS) {
    if (reading != stableBtnState) {
      stableBtnState = reading;
      if (stableBtnState == LOW) {
        btnPressStartTime = millis();
        longPressHandled = false;
      } else if (!longPressHandled) {
        cycleFlashMode();
      }
    }
  }

  if (stableBtnState == LOW && !longPressHandled) {
    if ((millis() - btnPressStartTime) >= LONG_PRESS_MS) {
      longPressHandled = true;
      resetToProvisioningMode();
    }
  }

  lastBtnReading = reading;
}

void triggerRandomFlash() {
  uint8_t patternType = random(1, 5);
  bool flr = false, frr = false, blr = false, brr = false;

  switch (patternType) {
    case 1: {
      uint8_t r = random(0, 4);
      if (r == 0) flr = true;
      else if (r == 1) frr = true;
      else if (r == 2) blr = true;
      else brr = true;
      break;
    }
    case 2: {
      uint8_t r = random(0, 6);
      if (r == 0)      { flr = true; frr = true; }
      else if (r == 1) { blr = true; brr = true; }
      else if (r == 2) { flr = true; blr = true; }
      else if (r == 3) { frr = true; brr = true; }
      else if (r == 4) { flr = true; brr = true; }
      else             { frr = true; blr = true; }
      break;
    }
    case 3: {
      uint8_t r = random(0, 4);
      if (r == 0)      { flr = true; frr = true; blr = true; }
      else if (r == 1) { flr = true; frr = true; brr = true; }
      else if (r == 2) { flr = true; blr = true; brr = true; }
      else             { frr = true; blr = true; brr = true; }
      break;
    }
    case 4:
      flr = true; frr = true; blr = true; brr = true;
      break;
  }
  setRelays(flr, frr, blr, brr);
}

void startNewStrike() {
  remainingFlashes = random(2, 8);
  triggerRandomFlash();
  currentState = FLASH_ON;
  stateStartTime = millis();
  currentDuration = random(20, 65);
}

void handleBrotherhoodRadio() {
  if (pendingSyncApply) {
    pendingSyncApply = false;
    if (!brotherhoodJoined) return;

    if (incomingMsg.msgType == 2) {
      brotherhoodMaster = false;
    } else if (incomingMsg.msgType == 3) {
      lastSyncRxTime = 0;
      setRelays(false, false, false, false);
    } else if (incomingMsg.msgType == 1) {
      brotherhoodMaster = false;
      lastSyncRxTime = millis();
      stormEnabled = incomingMsg.stormOn;
      currentMode = incomingMsg.mode % TOTAL_MODES;
      maxPauseSeconds = constrain(incomingMsg.intervalSec, 2, 15);
      setRelays(incomingMsg.flr, incomingMsg.frr, incomingMsg.blr, incomingMsg.brr);
    }
  }

  if (brotherhoodMaster && brotherhoodJoined && (millis() - lastHeartbeatTime >= 400)) {
    sendEspNowPacket(1);
  }
}

void updatePatterns() {
  if (isFollowingBrotherhood()) return;

  if (!stormEnabled) {
    if (curFLR || curFRR || curBLR || curBRR) {
      setRelays(false, false, false, false);
    }
    currentState = IDLE_WAIT;
    return;
  }

  unsigned long now = millis();
  if (now - stateStartTime < currentDuration) return;
  stateStartTime = now;

  switch (currentMode) {
    case 0: // ARC LIGHTNING
      switch (currentState) {
        case IDLE_WAIT:
          startNewStrike();
          break;
        case FLASH_ON:
          setRelays(false, false, false, false);
          remainingFlashes--;
          if (remainingFlashes > 0) {
            currentState = FLASH_OFF;
            currentDuration = random(20, 125);
          } else {
            currentState = IDLE_WAIT;
            currentDuration = random(1000, maxPauseSeconds * 1000L);
          }
          break;
        case FLASH_OFF:
          triggerRandomFlash();
          currentState = FLASH_ON;
          currentDuration = random(20, 65);
          break;
      }
      break;

    case 1: { // TAKEDOWN STROBE
      unsigned long altGap = maxPauseSeconds * 80UL;
      switch (patternStep) {
        case 0: setRelays(true, true, false, false);  currentDuration = 55;     break;
        case 1: setRelays(false, false, false, false); currentDuration = 65;     break;
        case 2: setRelays(true, true, false, false);  currentDuration = 55;     break;
        case 3: setRelays(false, false, false, false); currentDuration = altGap; break;
        case 4: setRelays(false, false, true, true);  currentDuration = 55;     break;
        case 5: setRelays(false, false, false, false); currentDuration = 65;     break;
        case 6: setRelays(false, false, true, true);  currentDuration = 55;     break;
        case 7: setRelays(false, false, false, false); currentDuration = altGap; break;
      }
      patternStep = (patternStep + 1) % 8;
      break;
    }

    case 2: { // VORTEX SWEEP
      unsigned long stepDelay = maxPauseSeconds * 30UL;
      switch (patternStep) {
        case 0: setRelays(true, false, false, false); currentDuration = stepDelay; break;
        case 1: setRelays(false, true, false, false); currentDuration = stepDelay; break;
        case 2: setRelays(false, false, false, true); currentDuration = stepDelay; break;
        case 3: setRelays(false, false, true, false); currentDuration = stepDelay; break;
      }
      patternStep = (patternStep + 1) % 4;
      break;
    }

    case 3: // AVIATION BEACON
      if (patternStep == 0) {
        setRelays(true, true, true, true);
        currentDuration = 60;
        patternStep = 1;
      } else {
        setRelays(false, false, false, false);
        currentDuration = maxPauseSeconds * 400UL;
        patternStep = 0;
      }
      break;

    case 4: // HYPER-ACCELERATOR
      if (patternStep < 14) {
        bool diagA = (patternStep % 2 == 0);
        setRelays(diagA, !diagA, !diagA, diagA);
        uint8_t pairIdx = patternStep / 2;
        unsigned long scaled = (maxPauseSeconds * 140UL) >> pairIdx;
        currentDuration = (scaled < 50UL) ? 50UL : scaled;
        patternStep++;
      } else {
        setRelays(false, false, false, false);
        currentDuration = 400;
        patternStep = 0;
      }
      break;

    case 5: // GRAVITY WAVE
      switch (patternStep) {
        case 0: setRelays(true, true, false, false);  currentDuration = 65;  break;
        case 1: setRelays(true, true, true, true);    currentDuration = 55;  break;
        case 2: setRelays(false, false, true, true);  currentDuration = 75;  break;
        case 3: setRelays(false, false, false, false); currentDuration = 65;  break;
        case 4: setRelays(false, false, true, true);  currentDuration = 50;  break;
        case 5: setRelays(false, false, false, false); currentDuration = maxPauseSeconds * 180UL; break;
      }
      patternStep = (patternStep + 1) % 6;
      break;

    case 6: { // FIGURE-8 APEX
      unsigned long stepDelay = maxPauseSeconds * 35UL;
      switch (patternStep) {
        case 0: setRelays(true, false, false, false); currentDuration = stepDelay; break;
        case 1: setRelays(false, false, false, true); currentDuration = stepDelay; break;
        case 2: setRelays(false, true, false, false); currentDuration = stepDelay; break;
        case 3: setRelays(false, false, true, false); currentDuration = stepDelay; break;
      }
      patternStep = (patternStep + 1) % 4;
      break;
    }

    case 7: // CYBER GLITCH
      switch (patternStep) {
        case 0:  setRelays(true, false, true, false);  currentDuration = 50;  break;
        case 1:  setRelays(false, false, false, false); currentDuration = 55;  break;
        case 2:  setRelays(true, false, true, false);  currentDuration = 50;  break;
        case 3:  setRelays(false, false, false, false); currentDuration = 55;  break;
        case 4:  setRelays(true, false, true, false);  currentDuration = 50;  break;
        case 5:  setRelays(false, false, false, false); currentDuration = 160; break;
        case 6:  setRelays(false, true, true, false);  currentDuration = 60;  break;
        case 7:  setRelays(false, false, false, false); currentDuration = 60;  break;
        case 8:  setRelays(true, false, false, true);  currentDuration = 60;  break;
        case 9:  setRelays(false, false, false, false); currentDuration = maxPauseSeconds * 150UL; break;
      }
      patternStep = (patternStep + 1) % 10;
      break;

    case 8: // NITRO PULSE
      switch (patternStep) {
        case 0: setRelays(true, true, false, false);  currentDuration = 50;  break;
        case 1: setRelays(false, false, false, false); currentDuration = 75;  break;
        case 2: setRelays(true, true, true, true);    currentDuration = 90;  break;
        case 3: setRelays(false, false, false, false); currentDuration = maxPauseSeconds * 220UL; break;
      }
      patternStep = (patternStep + 1) % 4;
      break;
  }
}

// ================= UDP AUTO-DISCOVERY FOR ANDROID APP =================

void sendUdpDiscoveryBeacon(IPAddress targetIp, uint16_t targetPort) {
  if (WiFi.status() != WL_CONNECTED) return;

  char beacon[220];
  snprintf(
    beacon, sizeof(beacon),
    "{\"brand\":\"NT_CUSTOM\",\"ip\":\"%s\",\"mac\":\"%s\",\"assigned\":%s,"
    "\"mode\":%u,\"modeName\":\"%s\",\"storm\":%s,\"master\":%s}",
    WiFi.localIP().toString().c_str(),
    deviceMac,
    isCustomAssigned ? "true" : "false",
    currentMode,
    modeNames[currentMode],
    stormEnabled ? "true" : "false",
    brotherhoodMaster ? "true" : "false"
  );

  udp.beginPacket(targetIp, targetPort);
  udp.write((const uint8_t*)beacon, strlen(beacon));
  udp.endPacket();
}

void handleUdpDiscovery() {
  if (WiFi.status() != WL_CONNECTED) return;

  int packetSize = udp.parsePacket();
  if (packetSize > 0) {
    char incoming[32];
    int len = udp.read(incoming, sizeof(incoming) - 1);
    if (len > 0) {
      incoming[len] = '\0';
      if (strstr(incoming, "DISCOVER_NT_CUSTOM") != nullptr) {
        sendUdpDiscoveryBeacon(udp.remoteIP(), udp.remotePort());
      }
    }
  }

  unsigned long now = millis();
  if (now - lastUdpBeaconTime >= UDP_BEACON_MS) {
    lastUdpBeaconTime = now;
    IPAddress bcast = WiFi.localIP();
    bcast[3] = 255;
    sendUdpDiscoveryBeacon(bcast, UDP_DISCOVERY_PORT);
  }
}

// ================= HEADLESS JSON & COMMAND API =================

void sendCORS() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
}

void handleOptions() {
  sendCORS();
  server.send(204);
}

void handleStatusJSON() {
  sendCORS();
  char json[340];
  snprintf(
    json, sizeof(json),
    "{\"storm\":%s,\"setup\":%s,\"assigned\":%s,\"mac\":\"%s\",\"mode\":%u,\"modeName\":\"%s\","
    "\"interval\":%u,\"joined\":%s,\"master\":%s,\"following\":%s,"
    "\"flr\":%s,\"frr\":%s,\"blr\":%s,\"brr\":%s,\"net\":\"%s\"}",
    stormEnabled ? "true" : "false",
    isSetupMode ? "true" : "false",
    isCustomAssigned ? "true" : "false",
    deviceMac,
    currentMode,
    modeNames[currentMode],
    maxPauseSeconds,
    brotherhoodJoined ? "true" : "false",
    brotherhoodMaster ? "true" : "false",
    isFollowingBrotherhood() ? "true" : "false",
    curFLR ? "true" : "false",
    curFRR ? "true" : "false",
    curBLR ? "true" : "false",
    curBRR ? "true" : "false",
    activeNetwork
  );
  server.send(200, "application/json", json);
}

void handleSave() {
  sendCORS();
  if (server.hasArg("ssid")) {
    savedSSID = server.arg("ssid");
    savedPASS = server.arg("pass");

    prefs.begin("wifi-config", false);
    prefs.putString("ssid", savedSSID);
    prefs.putString("pass", savedPASS);
    prefs.end();

    flashLedQuickThreeAndOff();

    char resp[128];
    snprintf(resp, sizeof(resp), "{\"saved\":true,\"ssid\":\"%s\"}", savedSSID.c_str());
    server.send(200, "application/json", resp);
    delay(600);
    ESP.restart();
  } else {
    server.send(400, "application/json", "{\"saved\":false,\"error\":\"Missing SSID\"}");
  }
}

bool tryConnectSTA(const char* ssid, const char* pass, unsigned long deadlineMs, uint8_t maxTicks = 20) {
  if (ssid == nullptr || strlen(ssid) == 0) return false;
  if ((long)(deadlineMs - millis()) <= 0) return false;

  flashLedQuickThreeAndOff();
  WiFi.disconnect(false);
  delay(100);

  Serial.print("[WIFI] Attempting connection to: ");
  Serial.println(ssid);
  WiFi.begin(ssid, pass);

  uint8_t attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < maxTicks && (long)(deadlineMs - millis()) > 0) {
    handleTactileButton();
    updatePatterns();
    delay(250);
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("[WIFI] Connected! IP: ");
    Serial.println(WiFi.localIP());
    return true;
  }

  Serial.print("[WIFI] Failed, status code: ");
  Serial.println(WiFi.status());
  return false;
}

void connectWiFiProvisioningFlow() {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setTxPower(WIFI_POWER_11dBm); // Optimal power for ESP32-C3 SuperMini antenna

  snprintf(deviceMac, sizeof(deviceMac), "%s", WiFi.macAddress().c_str());

  isSearchingHotspot = true;
  unsigned long searchDeadline = millis() + PROVISION_WAIT_MS; // Full 60-second search window

  while ((long)(searchDeadline - millis()) > 0) {
    // Priority 1: Check for assigned custom hotspot (if configured via /save)
    if (savedSSID.length() > 0) {
      if (tryConnectSTA(savedSSID.c_str(), savedPASS.c_str(), searchDeadline, 20)) {
        isSearchingHotspot = false;
        isSetupMode = false;
        isCustomAssigned = true;
        lastStatusBlinkTime = millis();
        statusLedState = false;
        digitalWrite(ONBOARD_LED, HIGH);
        snprintf(activeNetwork, sizeof(activeNetwork), "%s (%s)", savedSSID.c_str(), WiFi.localIP().toString().c_str());
        udp.begin(UDP_DISCOVERY_PORT);
        return;
      }
    }

    // Priority 2: Connect to phone provisioning hotspot ("nt_customs")
    if (tryConnectSTA(PROV_SSID, PROV_PASS, searchDeadline, 20)) {
      isSearchingHotspot = false;
      isSetupMode = false;
      isCustomAssigned = false;
      lastStatusBlinkTime = millis();
      statusLedState = false;
      digitalWrite(ONBOARD_LED, HIGH);
      snprintf(activeNetwork, sizeof(activeNetwork), "%s (%s)", PROV_SSID, WiFi.localIP().toString().c_str());
      udp.begin(UDP_DISCOVERY_PORT);
      return;
    }

    unsigned long pauseUntil = millis() + 1000UL;
    while ((long)(pauseUntil - millis()) > 0 && (long)(searchDeadline - millis()) > 0) {
      handleTactileButton();
      updatePatterns();
      delay(25);
    }
  }

  // Priority 3: After 1 minute with no hotspot found, host fallback SoftAP ("NT_CUSTOMS_SETUP" at 192.168.4.1)
  isSearchingHotspot = false;
  WiFi.disconnect(false);
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAPConfig(apLocalIP, apGateway, apSubnet);
  WiFi.softAP(AP_SSID, AP_PASS, DEFAULT_AP_CHANNEL, 0, 4);
  isSetupMode = true;
  isCustomAssigned = false;
  snprintf(activeNetwork, sizeof(activeNetwork), "HOST AP (192.168.4.1)");
}

void setup() {
  Serial.begin(115200);

  pinMode(BTN_PIN, INPUT_PULLUP);

  gpio_reset_pin((gpio_num_t)IN1_PIN);
  gpio_reset_pin((gpio_num_t)IN2_PIN);
  gpio_reset_pin((gpio_num_t)IN3_PIN);
  gpio_reset_pin((gpio_num_t)IN4_PIN);
  gpio_reset_pin((gpio_num_t)ONBOARD_LED);

  pinMode(IN1_PIN, OUTPUT);
  pinMode(IN2_PIN, OUTPUT);
  pinMode(IN3_PIN, OUTPUT);
  pinMode(IN4_PIN, OUTPUT);
  pinMode(ONBOARD_LED, OUTPUT);
  digitalWrite(ONBOARD_LED, HIGH);

  setRelays(false, false, false, false);
  randomSeed(esp_random());

  prefs.begin("wifi-config", true);
  savedSSID = prefs.getString("ssid", "");
  savedPASS = prefs.getString("pass", "");
  prefs.end();

  startNewStrike();
  connectWiFiProvisioningFlow();
  initEspNow();

  // API Routes & CORS Preflight
  server.on("/", HTTP_GET, handleStatusJSON);
  server.on("/status", HTTP_GET, handleStatusJSON);
  server.on("/save", HTTP_POST, handleSave);

  server.on("/", HTTP_OPTIONS, handleOptions);
  server.on("/status", HTTP_OPTIONS, handleOptions);
  server.on("/save", HTTP_OPTIONS, handleOptions);
  server.on("/reset", HTTP_OPTIONS, handleOptions);
  server.on("/mode", HTTP_OPTIONS, handleOptions);
  server.on("/toggle", HTTP_OPTIONS, handleOptions);
  server.on("/strike", HTTP_OPTIONS, handleOptions);
  server.on("/speed", HTTP_OPTIONS, handleOptions);
  server.on("/brotherhood", HTTP_OPTIONS, handleOptions);
  server.on("/join_toggle", HTTP_OPTIONS, handleOptions);

  server.on("/reset", HTTP_GET, []() {
    sendCORS();
    server.send(200, "application/json", "{\"reset\":true}");
    delay(300);
    resetToProvisioningMode();
  });

  server.on("/mode", HTTP_GET, []() {
    sendCORS();
    cycleFlashMode();
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/toggle", HTTP_GET, []() {
    sendCORS();
    if (!isFollowingBrotherhood()) {
      stormEnabled = !stormEnabled;
      if (!stormEnabled) setRelays(false, false, false, false);
      if (brotherhoodMaster && brotherhoodJoined) sendEspNowPacket(1);
    }
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/strike", HTTP_GET, []() {
    sendCORS();
    if (!isFollowingBrotherhood()) {
      startNewStrike();
    }
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/speed", HTTP_GET, []() {
    sendCORS();
    if (!isFollowingBrotherhood() && server.hasArg("sec")) {
      maxPauseSeconds = constrain(server.arg("sec").toInt(), 2, 15);
      currentDuration = 0;
      if (brotherhoodMaster && brotherhoodJoined) sendEspNowPacket(1);
    }
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/brotherhood", HTTP_GET, []() {
    sendCORS();
    if (!brotherhoodJoined || isFollowingBrotherhood()) {
      server.send(200, "application/json", "{\"ok\":false,\"locked\":true}");
      return;
    }
    brotherhoodMaster = !brotherhoodMaster;
    lastSyncRxTime = 0;
    if (brotherhoodMaster) {
      sendEspNowPacket(2);
      delay(10);
      sendEspNowPacket(1);
    } else {
      sendEspNowPacket(3);
    }
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.on("/join_toggle", HTTP_GET, []() {
    sendCORS();
    brotherhoodJoined = !brotherhoodJoined;
    if (!brotherhoodJoined) {
      if (brotherhoodMaster) {
        sendEspNowPacket(3);
        brotherhoodMaster = false;
      }
      lastSyncRxTime = 0;
    }
    server.send(200, "application/json", "{\"ok\":true}");
  });

  server.begin();
}

void loop() {
  handleTactileButton();
  server.handleClient();
  handleUdpDiscovery();
  handleBrotherhoodRadio();
  updatePatterns();
  updateStatusLED();
}
