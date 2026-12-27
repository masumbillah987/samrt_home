#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>
#include <EEPROM.h>
#include <IRremoteESP8266.h>
#include <IRrecv.h>
#include <IRutils.h>
#include <PubSubClient.h>
#include <WiFiClientSecure.h>
#include <user_interface.h>

// ========== US_TO_RTC_TIMER_TICKS ম্যাক্রো ==========
#ifndef US_TO_RTC_TIMER_TICKS
#define US_TO_RTC_TIMER_TICKS(us) ((us) * (F_CPU / 1000000L) / 16)
#endif

// ========== EEPROM ADDRESSES ==========
#define EEPROM_SIZE 1024
#define WIFI_SSID_ADDR 0
#define WIFI_PASS_ADDR 32
#define STATE_DATA_ADDR 64
#define IR_CONFIG_ADDR 128
#define MQTT_CONFIG_ADDR 520        // ✅ সরানো হয়েছে: টোকেনের জন্য জায়গা (আগে 200)
#define WIFI_SAFE_ADDR 500
#define MEMORY_SAVE_ADDR 501
#define MQTT_CFG_VERSION_ADDR 502
#define MQTT_CFG_VERSION 4          // ✅ বাড়ানো হয়েছে: পুরোনো EMQX কনফিগ ওভাররাইট হবে

char wifi_ssid[32];
char wifi_pass[32];

// ===== MQTT CONFIG STRUCTURE =====
struct MQTTConfig {
  char host[64];
  uint16_t port;
  char user[96];                    // ✅ 32 → 96: flespi টোকেন (64 অক্ষর) ধরবে
  char pass[32];
  char statusTopic[64];
  char controlTopic[64];
  uint32_t checksum;
} mqttConfig;

// ===== STATE STRUCTURE =====
struct StateData {
  int delayMicros;
  bool fanEnabled;
  bool light1State;
  bool light2State;
  uint32_t checksum;
} stateData;

// ===== IR CONFIG STRUCTURE =====
struct IRConfigData {
  uint32_t fanToggle;
  uint32_t speedUp;
  uint32_t speedDown;
  uint32_t light1Toggle;
  uint32_t light2Toggle;
  uint32_t checksum;
} irConfig;

// ===== HOTSPOT =====
const char* ap_ssid = "Smart Home";
const char* ap_pass = "12345678";

// ===== PINS =====
#define ZC_PIN D1
#define TRIAC_PIN D6
#define IR_PIN D5
#define LIGHT1_PIN D2
#define LIGHT2_PIN D8

#define BTN_FAN_ON D0
#define BTN_SPEED_UP D3
#define BTN_SPEED_DOWN D4
#define BTN_LIGHT1 3
#define BTN_LIGHT2 1

// ===== TRIAC / ZERO-CROSS (DYNAMIC) =====
const int MIN_DELAY = 1500;
const int OFF_DELAY = 20000;
const int PULSE_US  = 25;

volatile uint32_t measuredHalfCycle = 10000;
volatile uint32_t lastZCTime        = 0;

int ICACHE_RAM_ATTR getMaxDelay() {
  uint32_t hc = measuredHalfCycle;
  int m = (int)((hc * 80UL) / 100UL);
  if (m > 8500) m = 8500;
  if (m < 2500) m = 2500;
  return m;
}

// ===== SPEED =====
volatile int delayMicros          = 2500;
volatile int effectiveDelayMicros = OFF_DELAY;
volatile bool fanEnabled          = false;

// ===== LIGHT STATES =====
bool light1State = false;
bool light2State = false;

// ===== EEPROM SMART TIMER =====
bool stateSavePending = false;
unsigned long lastStateChangeTime = 0;
const unsigned long EEPROM_WRITE_DELAY = 10000;

// ===== STATE CHANGE FLAG =====
volatile bool stateChangedByIR = false;
bool hasPendingLongPoll = false;
unsigned long longPollStartTime = 0;
const unsigned long LONG_POLL_TIMEOUT = 20000;

// ===== LIVE IR CAPTURE =====
volatile bool remoteLearningActive = false;
volatile uint32_t lastCapturedIRCode = 0;
volatile bool newIRCodeCaptured = false;

// ===== IR =====
IRrecv irrecv(IR_PIN);
decode_results results;

// ===== SERVER =====
ESP8266WebServer server(80);

// ===== MQTT CLIENT (flespi + TLS) =====
WiFiClientSecure espClient;
PubSubClient mqttClient(espClient);
unsigned long lastMqttRetryTime = 0;
const unsigned long MQTT_RETRY_INTERVAL = 5000;
bool mqttConnected = false;

// ===== TIMING =====
unsigned long lastIRCheckTime = 0;
const unsigned long IR_CHECK_INTERVAL = 50;
unsigned long lastMDNSUpdateTime = 0;
const unsigned long MDNS_UPDATE_INTERVAL = 1000;
unsigned long lastButtonCheckTime = 0;
const unsigned long BUTTON_CHECK_INTERVAL = 20;
unsigned long lastClampTime = 0;
const unsigned long CLAMP_INTERVAL = 1000;

// ===== MEMORY SAVE FEATURE =====
bool memorySaveEnabled = false;
bool stateDirty = false;

// ===== WIFI MODE FEATURE =====
bool wifiSafeEnabled = false;
unsigned long wifiConnectStartTime = 0;

// ===== NON-BLOCKING RESET =====
bool resetPending = false;
unsigned long resetStartTime = 0;
const unsigned long RESET_DELAY_MS = 500;

// ===== বাটন স্টেট ট্র্যাকিং =====
bool lastBtnFanOn = HIGH;
bool lastBtnSpeedUp = HIGH;
bool lastBtnSpeedDown = HIGH;
bool lastBtnLight1 = HIGH;
bool lastBtnLight2 = HIGH;
unsigned long lastDebounceTime = 0;
const unsigned long DEBOUNCE_DELAY = 50;

// ===== CLAMP FUNCTION =====
void clampDelayMicros() {
  if (delayMicros < MIN_DELAY) delayMicros = MIN_DELAY;
  int maxD = getMaxDelay();
  if (delayMicros > maxD) delayMicros = maxD;
}

// Forward declarations
String getStateJSON();
void publishMqttStatus();
void connectToMqtt();
void saveStateToEEPROM();
void saveWiFiSafeToEEPROM();
void masterReset();
String webpageMain();
String wifiPage();
String remotePage();
String settingsPage();
void updateEffectiveDelay();
void apiSetSpeed();

// ===== CHECKSUM FUNCTIONS =====
uint32_t calculateChecksum(StateData& data) {
  uint32_t sum = 0;
  sum += data.delayMicros;
  sum += data.fanEnabled ? 1 : 0;
  sum += data.light1State ? 2 : 0;
  sum += data.light2State ? 4 : 0;
  return sum * 31;
}

uint32_t calculateIRChecksum(IRConfigData& data) {
  uint32_t sum = 0;
  sum += data.fanToggle;
  sum += data.speedUp;
  sum += data.speedDown;
  sum += data.light1Toggle;
  sum += data.light2Toggle;
  return sum * 17;
}

uint32_t calculateMQTTChecksum(MQTTConfig& data) {
  uint32_t sum = 0;
  for (int i = 0; i < (int)sizeof(data.host); i++) sum += data.host[i];
  sum += data.port;
  for (int i = 0; i < (int)sizeof(data.user); i++) sum += data.user[i];   // ✅ 96 বাইট
  for (int i = 0; i < (int)sizeof(data.pass); i++) sum += data.pass[i];
  for (int i = 0; i < (int)sizeof(data.statusTopic); i++) sum += data.statusTopic[i];
  for (int i = 0; i < (int)sizeof(data.controlTopic); i++) sum += data.controlTopic[i];
  return sum * 13;
}

// ===== LOAD / SAVE MQTT CONFIG =====
void saveMQTTConfig() {
  mqttConfig.checksum = calculateMQTTChecksum(mqttConfig);
  for (int i = 0; i < sizeof(MQTTConfig); i++) {
    EEPROM.write(MQTT_CONFIG_ADDR + i, ((byte*)&mqttConfig)[i]);
  }
  EEPROM.commit();
}

void loadMQTTConfig() {
  for (int i = 0; i < sizeof(MQTTConfig); i++) {
    ((byte*)&mqttConfig)[i] = EEPROM.read(MQTT_CONFIG_ADDR + i);
  }
  uint32_t calc = calculateMQTTChecksum(mqttConfig);
  byte ver = EEPROM.read(MQTT_CFG_VERSION_ADDR);
  if (calc != mqttConfig.checksum || ver != MQTT_CFG_VERSION) {
    memset(&mqttConfig, 0, sizeof(mqttConfig));
    // ===== flespi ডিফল্ট =====
    strcpy(mqttConfig.host, "mqtt.flespi.io");
    mqttConfig.port = 8883;
    strcpy(mqttConfig.user, "hH6WB1C9Doci4VHJuXa1372gdPhpDbkerM4ZEwQiadM8ghAWnWyEBdmMXTUTXKZp");
    mqttConfig.pass[0] = 0;   // flespi-তে পাসওয়ার্ড খালি
    strcpy(mqttConfig.statusTopic, "devices/device-01/status");
    strcpy(mqttConfig.controlTopic, "devices/device-01/control");
    saveMQTTConfig();
    EEPROM.write(MQTT_CFG_VERSION_ADDR, MQTT_CFG_VERSION);
    EEPROM.commit();
  }
}

void loadState() {
  for (int i = 0; i < sizeof(StateData); i++) {
    ((byte*)&stateData)[i] = EEPROM.read(STATE_DATA_ADDR + i);
  }
  uint32_t calc = calculateChecksum(stateData);
  if (memorySaveEnabled && calc == stateData.checksum) {
    delayMicros = stateData.delayMicros;
    clampDelayMicros();
    fanEnabled = stateData.fanEnabled;
    light1State = stateData.light1State;
    light2State = stateData.light2State;
  } else {
    delayMicros = 2500;
    clampDelayMicros();
    fanEnabled = false;
    light1State = false;
    light2State = false;
  }
  effectiveDelayMicros = fanEnabled ? delayMicros : OFF_DELAY;
}

void triggerStateStorage() {
  if (!memorySaveEnabled) return;
  stateDirty = true;
}

void commitStateIfPending() {
  if (stateSavePending && (millis() - lastStateChangeTime >= EEPROM_WRITE_DELAY)) {
    stateSavePending = false;
    saveStateToEEPROM();
  }
}

void saveStateToEEPROM() {
  StateData newData;
  newData.delayMicros = delayMicros;
  newData.fanEnabled = fanEnabled;
  newData.light1State = light1State;
  newData.light2State = light2State;
  newData.checksum = calculateChecksum(newData);
  for (int i = 0; i < sizeof(StateData); i++) {
    EEPROM.write(STATE_DATA_ADDR + i, ((byte*)&newData)[i]);
  }
  EEPROM.commit();
  memcpy(&stateData, &newData, sizeof(StateData));
}

void loadIRConfig() {
  for (int i = 0; i < sizeof(IRConfigData); i++) {
    ((byte*)&irConfig)[i] = EEPROM.read(IR_CONFIG_ADDR + i);
  }
  uint32_t calc = calculateIRChecksum(irConfig);
  if (calc != irConfig.checksum) {
    irConfig.speedDown = 0x807F0AF5;
    irConfig.speedUp = 0x807F8A75;
    irConfig.fanToggle = 0x807F30CF;
    irConfig.light1Toggle = 0x807F728D;
    irConfig.light2Toggle = 0x807FB04F;
    saveIRConfig();
  }
}

void saveIRConfig() {
  irConfig.checksum = calculateIRChecksum(irConfig);
  bool changed = false;
  for (int i = 0; i < sizeof(IRConfigData); i++) {
    byte oldByte = EEPROM.read(IR_CONFIG_ADDR + i);
    byte newByte = ((byte*)&irConfig)[i];
    if (oldByte != newByte) {
      EEPROM.write(IR_CONFIG_ADDR + i, newByte);
      changed = true;
    }
  }
  if (changed) {
    EEPROM.commit();
  }
}

void loadWiFi() {
  for (int i = 0; i < 32; i++) wifi_ssid[i] = EEPROM.read(WIFI_SSID_ADDR + i);
  for (int i = 0; i < 32; i++) wifi_pass[i] = EEPROM.read(WIFI_PASS_ADDR + i);
}

void saveWiFi(String ssid, String pass) {
  bool changed = false;
  for (int i = 0; i < 32; i++) {
    char currentS = (i < ssid.length()) ? ssid[i] : 0;
    char currentP = (i < pass.length()) ? pass[i] : 0;
    if (EEPROM.read(WIFI_SSID_ADDR + i) != currentS) {
      EEPROM.write(WIFI_SSID_ADDR + i, currentS);
      changed = true;
    }
    if (EEPROM.read(WIFI_PASS_ADDR + i) != currentP) {
      EEPROM.write(WIFI_PASS_ADDR + i, currentP);
      changed = true;
    }
  }
  if (changed) EEPROM.commit();
}

void loadWiFiSafe() {
  byte val = EEPROM.read(WIFI_SAFE_ADDR);
  wifiSafeEnabled = (val == 1);
}

void saveWiFiSafeToEEPROM() {
  byte val = wifiSafeEnabled ? 1 : 0;
  if (EEPROM.read(WIFI_SAFE_ADDR) != val) {
    EEPROM.write(WIFI_SAFE_ADDR, val);
    EEPROM.commit();
  }
}

void loadMemorySave() {
  byte val = EEPROM.read(MEMORY_SAVE_ADDR);
  memorySaveEnabled = (val == 1);
}

void saveMemorySaveToEEPROM() {
  byte val = memorySaveEnabled ? 1 : 0;
  if (EEPROM.read(MEMORY_SAVE_ADDR) != val) {
    EEPROM.write(MEMORY_SAVE_ADDR, val);
    EEPROM.commit();
  }
}

void applySavedStates() {
  digitalWrite(LIGHT1_PIN, light1State ? HIGH : LOW);
  digitalWrite(LIGHT2_PIN, light2State ? HIGH : LOW);
}

// ===== updateEffectiveDelay =====
void updateEffectiveDelay() {
  noInterrupts();
  if (fanEnabled) {
    int maxD = getMaxDelay();
    if (delayMicros > maxD) delayMicros = maxD;
    if (delayMicros < MIN_DELAY) delayMicros = MIN_DELAY;
    effectiveDelayMicros = delayMicros;
  } else {
    effectiveDelayMicros = OFF_DELAY;
  }
  interrupts();
}

// ===== TRIAC CONTROL =====
volatile bool timerArmed = false;

void ICACHE_RAM_ATTR onTimerISR() {
  digitalWrite(TRIAC_PIN, HIGH);
  delayMicroseconds(PULSE_US);
  digitalWrite(TRIAC_PIN, LOW);
  timer1_disable();
  timerArmed = false;
}

void ICACHE_RAM_ATTR zcISR() {
  uint32_t now = system_get_time();
  if (lastZCTime != 0) {
    uint32_t diff = now - lastZCTime;
    if (diff > 3000 && diff < 15000) {
      measuredHalfCycle = (measuredHalfCycle * 3 + diff) / 4;
    }
  }
  lastZCTime = now;

  int d = effectiveDelayMicros;
  if (!fanEnabled || d >= OFF_DELAY) {
    if (timerArmed) { timer1_disable(); timerArmed = false; }
    digitalWrite(TRIAC_PIN, LOW);
    return;
  }

  int maxD = getMaxDelay();
  if (d > maxD) {
    if (timerArmed) { timer1_disable(); timerArmed = false; }
    digitalWrite(TRIAC_PIN, LOW);
    return;
  }

  if (timerArmed) timer1_disable();
  timer1_write(US_TO_RTC_TIMER_TICKS(d));
  timer1_enable(TIM_DIV16, TIM_EDGE, TIM_SINGLE);
  timerArmed = true;
}

// ===== JSON STATE STRING =====
String getStateJSON() {
  int percent = 0;
  if (fanEnabled) {
    int maxD = getMaxDelay();
    int safeDelay = constrain(effectiveDelayMicros, MIN_DELAY, maxD);
    percent = map(safeDelay, maxD, MIN_DELAY, 0, 100);
  }
  String json = "{";
  json += "\"fanEnabled\":" + String(fanEnabled ? "true" : "false") + ",";
  json += "\"light1State\":" + String(light1State ? "true" : "false") + ",";
  json += "\"light2State\":" + String(light2State ? "true" : "false") + ",";
  json += "\"fanSpeed\":" + String(percent);
  json += "}";
  return json;
}

void sendLongPollResponse(bool changed) {
  int percent = 0;
  if (fanEnabled) {
    int maxD = getMaxDelay();
    int safeDelay = constrain(effectiveDelayMicros, MIN_DELAY, maxD);
    percent = map(safeDelay, maxD, MIN_DELAY, 0, 100);
  }
  String json = "{";
  json += "\"fanEnabled\":" + String(fanEnabled ? "true" : "false") + ",";
  json += "\"light1State\":" + String(light1State ? "true" : "false") + ",";
  json += "\"light2State\":" + String(light2State ? "true" : "false") + ",";
  json += "\"fanSpeed\":" + String(percent) + ",";
  json += "\"changed\":" + String(changed ? "true" : "false");
  json += "}";
  server.send(200, "application/json", json);
  hasPendingLongPoll = false;
}

// ===== MQTT PUBLISH =====
void publishMqttStatus() {
  if (mqttClient.connected()) {
    mqttClient.publish(mqttConfig.statusTopic, getStateJSON().c_str(), true);
  }
}

// ===== বাটন হ্যান্ডলিং =====
void handleButtons() {
  bool readingFanOn = digitalRead(BTN_FAN_ON);
  bool readingSpeedUp = digitalRead(BTN_SPEED_UP);
  bool readingSpeedDown = digitalRead(BTN_SPEED_DOWN);
  bool readingLight1 = digitalRead(BTN_LIGHT1);
  bool readingLight2 = digitalRead(BTN_LIGHT2);

  if (millis() - lastDebounceTime > DEBOUNCE_DELAY) {

    if (readingFanOn == LOW && lastBtnFanOn == HIGH) {
      fanEnabled = !fanEnabled;
      updateEffectiveDelay();
      triggerStateStorage();
      stateChangedByIR = true;
      publishMqttStatus();
    }

    if (readingSpeedUp == LOW && lastBtnSpeedUp == HIGH) {
      if (fanEnabled && delayMicros > MIN_DELAY) {
        delayMicros -= 500;
        clampDelayMicros();
        updateEffectiveDelay();
        triggerStateStorage();
        stateChangedByIR = true;
        publishMqttStatus();
      }
    }

    if (readingSpeedDown == LOW && lastBtnSpeedDown == HIGH) {
      if (fanEnabled && delayMicros < getMaxDelay()) {
        delayMicros += 500;
        clampDelayMicros();
        updateEffectiveDelay();
        triggerStateStorage();
        stateChangedByIR = true;
        publishMqttStatus();
      }
    }

    if (readingLight1 == LOW && lastBtnLight1 == HIGH) {
      light1State = !light1State;
      digitalWrite(LIGHT1_PIN, light1State ? HIGH : LOW);
      triggerStateStorage();
      stateChangedByIR = true;
      publishMqttStatus();
    }

    if (readingLight2 == LOW && lastBtnLight2 == HIGH) {
      light2State = !light2State;
      digitalWrite(LIGHT2_PIN, light2State ? HIGH : LOW);
      triggerStateStorage();
      stateChangedByIR = true;
      publishMqttStatus();
    }

    lastBtnFanOn = readingFanOn;
    lastBtnSpeedUp = readingSpeedUp;
    lastBtnSpeedDown = readingSpeedDown;
    lastBtnLight1 = readingLight1;
    lastBtnLight2 = readingLight2;
    lastDebounceTime = millis();
  }
}

// ===== WEB PAGES =====
String wifiPage() {
  return "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'><style>*{margin:0;padding:0;box-sizing:border-box;}body{background:#0f172a;font-family:'Segoe UI',Arial,sans-serif;color:#fff;height:100vh;display:flex;align-items:center;justify-content:center;padding:20px;}.card{background:#1e293b;border-radius:18px;padding:30px;width:100%;max-width:360px;box-shadow:0 8px 32px rgba(0,0,0,0.4);}.title{font-size:24px;font-weight:bold;text-align:center;margin-bottom:20px;color:#60a5fa;}input{width:100%;padding:12px;margin:10px 0;border:2px solid #334155;background:#0f172a;border-radius:10px;color:#fff;}input:focus{outline:none;border-color:#60a5fa;}label{display:block;font-weight:600;margin-top:10px;}button{width:100%;padding:12px;background:#f59e0b;color:white;border:none;border-radius:10px;margin-top:20px;cursor:pointer;}.back-btn{background:#475569;margin-top:10px;}</style></head><body><div class='card'><div class='title'>WiFi Settings</div><form action='/save'><label>SSID</label><input type='text' name='s' placeholder='Network name' required><label>Password</label><input type='password' name='p' placeholder='Password' required><button type='submit'>Save</button></form><button class='back-btn' onclick=\"location.href='/'\">Back</button></div></body></html>";
}

String remotePage() {
  return "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'><style>*{margin:0;padding:0;box-sizing:border-box;}body{background:#0f172a;font-family:'Segoe UI',Arial,sans-serif;color:#fff;min-height:100vh;display:flex;align-items:center;justify-content:center;padding:20px;}.card{background:#1e293b;border-radius:18px;padding:25px;width:100%;max-width:400px;box-shadow:0 8px 32px rgba(0,0,0,0.4);}.title{font-size:22px;font-weight:bold;text-align:center;margin-bottom:5px;color:#60a5fa;}.desc{font-size:13px;color:#a3e635;text-align:center;margin-bottom:15px;font-weight:600;}.input-wrapper{position:relative;margin-bottom:12px;}input{width:100%;padding:10px;margin:4px 0 0 0;border:2px solid #334155;background:#0f172a;border-radius:10px;font-size:14px;color:#fff;font-family:monospace;}input:focus{outline:none;border-color:#3b82f6;}.focused-field{border-color:#22c55e !important;box-shadow:0 0 10px rgba(34,197,94,0.3);}label{display:block;font-weight:600;font-size:13px;color:#e2e8f0;}button{width:100%;padding:12px;background:#8b5cf6;color:white;border:none;border-radius:10px;margin-top:10px;cursor:pointer;}.back-btn{background:#475569;margin-top:8px;}.master-btn{background:#ef4444;margin-top:15px;}.popup{position:fixed;top:20px;left:50%;transform:translateX(-50%);background:#22c55e;color:white;padding:12px 24px;border-radius:8px;font-weight:bold;box-shadow:0 4px 12px rgba(0,0,0,0.3);z-index:1000;animation:fadeInOut 2s ease-in-out;}@keyframes fadeInOut{0%{opacity:0;top:0;}15%{opacity:1;top:20px;}85%{opacity:1;top:20px;}100%{opacity:0;top:0;}}</style><script>let activeInputId='ft';function setTarget(id){document.querySelectorAll('input').forEach(el=>el.classList.remove('focused-field'));activeInputId=id;document.getElementById(id).classList.add('focused-field');}async function poolLiveRemoteCodes(){while(true){try{let res=await fetch('/api/get_live_ir');if(res.ok){let data=await res.json();if(data.captured&&data.code!=='0x0'){document.getElementById(activeInputId).value=data.code;}}}catch(e){}await new Promise(r=>setTimeout(r,300));}}let masterClicks=0;let masterTimer=null;function masterKeyClick(){masterClicks++;if(masterClicks===1){masterTimer=setTimeout(()=>{masterClicks=0;},5000);}if(masterClicks>=3){clearTimeout(masterTimer);masterClicks=0;if(confirm('RESET all settings except MQTT?')){fetch('/api/masterreset').then(()=>{alert('Device rebooting...');setTimeout(()=>{location.href='/';},2000);});}}}function showPopup(message){let popup=document.createElement('div');popup.className='popup';popup.textContent=message;document.body.appendChild(popup);setTimeout(()=>{popup.remove();},2000);}async function saveRemoteConfig(event){event.preventDefault();let ft=document.getElementById('ft').value;let su=document.getElementById('su').value;let sd=document.getElementById('sd').value;let l1=document.getElementById('l1').value;let l2=document.getElementById('l2').value;let response=await fetch('/save_remote?ft='+encodeURIComponent(ft)+'&su='+encodeURIComponent(su)+'&sd='+encodeURIComponent(sd)+'&l1='+encodeURIComponent(l1)+'&l2='+encodeURIComponent(l2),{method:'GET'});if(response.ok){showPopup('IR Configuration Saved!');setTimeout(()=>{location.href='/';},1500);}else{showPopup('Save Failed!');}}window.addEventListener('load',()=>{setTarget('ft');poolLiveRemoteCodes();document.getElementById('remoteForm').addEventListener('submit',saveRemoteConfig);});</script></head><body><div class='card'><div class='title'>Remote Setup</div><div class='desc'>Tap an input, then press remote button!</div><form id='remoteForm'><label>Fan Toggle Code</label><div class='input-wrapper'><input type='text' id='ft' name='ft' onfocus='setTarget(\"ft\")' value='0x" + String(irConfig.fanToggle, HEX) + "' readonly required></div><label>Fan Speed Down Code</label><div class='input-wrapper'><input type='text' id='sd' name='sd' onfocus='setTarget(\"sd\")' value='0x" + String(irConfig.speedDown, HEX) + "' readonly required></div><label>Fan Speed Up Code</label><div class='input-wrapper'><input type='text' id='su' name='su' onfocus='setTarget(\"su\")' value='0x" + String(irConfig.speedUp, HEX) + "' readonly required></div><label>Light 1 Toggle Code</label><div class='input-wrapper'><input type='text' id='l1' name='l1' onfocus='setTarget(\"l1\")' value='0x" + String(irConfig.light1Toggle, HEX) + "' readonly required></div><label>Light 2 Toggle Code</label><div class='input-wrapper'><input type='text' id='l2' name='l2' onfocus='setTarget(\"l2\")' value='0x" + String(irConfig.light2Toggle, HEX) + "' readonly required></div><button type='submit'>Save IR Configuration</button><button type='button' class='back-btn' onclick=\"location.href='/'\">Back</button><button type='button' class='master-btn' onclick='masterKeyClick()'>MASTER KEY (3x in 5s)</button></form></div></body></html>";
}

String settingsPage() {
  return "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'><style>*{margin:0;padding:0;box-sizing:border-box;}body{background:#0f172a;font-family:'Segoe UI',Arial,sans-serif;color:#fff;min-height:100vh;display:flex;align-items:center;justify-content:center;padding:20px;}.card{background:#1e293b;border-radius:18px;padding:25px;width:100%;max-width:400px;box-shadow:0 8px 32px rgba(0,0,0,0.4);}.title{font-size:24px;font-weight:bold;text-align:center;margin-bottom:20px;color:#60a5fa;}.button-group{display:flex;flex-direction:column;gap:15px;}button{padding:14px;border:none;border-radius:10px;font-size:16px;font-weight:600;cursor:pointer;transition:all 0.2s;}.btn-primary{background:#8b5cf6;color:white;}.btn-toggle{background:#475569;color:#94a3b8;}.active-on{background:#22c55e !important;color:white !important;box-shadow:0 4px 12px rgba(34,197,94,0.3);}.back-btn{background:#475569;color:white;margin-top:10px;}</style><script>let memoryEnabled=false;let wifiModeEnabled=false;async function toggleMemory(){let newState=!memoryEnabled;let endpoint=newState?'/api/memoryon':'/api/memoryoff';await fetch(endpoint);memoryEnabled=newState;const btn=document.getElementById('memBtn');if(memoryEnabled) btn.classList.add('active-on'); else btn.classList.remove('active-on');}async function toggleWiFiMode(){let newState=!wifiModeEnabled;let endpoint=newState?'/api/wifisafeon':'/api/wifisafeoff';await fetch(endpoint);wifiModeEnabled=newState;const btn=document.getElementById('wifiModeBtn');if(wifiModeEnabled) btn.classList.add('active-on'); else btn.classList.remove('active-on');}async function updateStatuses(){let mem=await(await fetch('/api/memorystatus')).json();let wfm=await(await fetch('/api/wifisafestatus')).json();memoryEnabled=mem.enabled;wifiModeEnabled=wfm.enabled;if(memoryEnabled) document.getElementById('memBtn').classList.add('active-on');if(wifiModeEnabled) document.getElementById('wifiModeBtn').classList.add('active-on');}window.addEventListener('load',()=>{updateStatuses();});</script></head><body><div class='card'><div class='title'>Settings</div><div class='button-group'><button class='btn-primary' onclick=\"location.href='/remote'\">Remote Settings</button><button id='memBtn' class='btn-toggle' onclick='toggleMemory()'>Memory Save</button><button id='wifiModeBtn' class='btn-toggle' onclick='toggleWiFiMode()'>WiFi Mode</button><button class='back-btn' onclick=\"location.href='/'\">Back to Home</button></div></div></body></html>";
}

String webpageMain() {
  if (mqttConnected) {
    return "<!DOCTYPE html><html><head><meta http-equiv='refresh' content='0;url=/settings'><script>window.location.replace('/settings');</script></head><body>Loading settings...</body></html>";
  } else {
    return "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width, initial-scale=1, maximum-scale=1, user-scalable=no'><style>*{margin:0;padding:0;box-sizing:border-box;}body{background:#0f172a;font-family:'Segoe UI',Arial,sans-serif;color:#fff;height:100vh;width:100vw;overflow:hidden;display:flex;justify-content:center;align-items:center;padding:10px;}.container{width:100%;max-width:420px;height:100%;display:flex;flex-direction:column;justify-content:space-between;padding:5px 0;}.header{text-align:center;font-size:24px;font-weight:bold;letter-spacing:1px;color:#fff;flex:0 0 auto;}.card{background:#1e293b;border-radius:16px;padding:15px;margin:5px 0;box-shadow:0 8px 32px rgba(0,0,0,0.4);color:#fff;display:flex;flex-direction:column;justify-content:center;}.fan-card{flex:0 1 auto;min-height:200px;max-height:55vh;overflow-y:auto;}.lights-card{flex:0 0 auto;}.wifi-card{flex:0 0 auto;background:transparent;box-shadow:none;padding:0;margin:5px 0 0 0;}.card-title{font-size:16px;font-weight:600;margin-bottom:10px;color:#60a5fa;}.button-group{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin:8px 0;}button{padding:12px 15px;border:none;border-radius:10px;font-size:14px;font-weight:600;cursor:pointer;text-transform:uppercase;letter-spacing:0.5px;user-select:none;}.btn-state{background:#475569;color:#94a3b8;}.active-on{background:#22c55e !important;color:white !important;box-shadow:0 4px 12px rgba(34,197,94,0.3);}.active-off{background:#ef4444 !important;color:white !important;box-shadow:0 4px 12px rgba(239,68,68,0.2);}.btn-row{display:grid;grid-template-columns:1fr 1fr;gap:10px;}.btn-wifi{background:#f59e0b;color:white;width:100%;padding:12px;box-shadow:0 4px 12px rgba(245,158,11,0.2);}.btn-remote{background:#8b5cf6;color:white;width:100%;padding:12px;box-shadow:0 4px 12px rgba(139,92,246,0.2);}.fan-container{display:flex;justify-content:center;align-items:center;flex:1;min-height:60px;}.fan-icon{width:80px;height:80px;fill:#475569;transition:fill 0.3s ease;}.fan-icon.spinning{animation:spin 0.8s linear infinite;fill:#22c55e;}@keyframes spin{0%{transform:rotate(0deg);}100%{transform:rotate(360deg);}}.status{text-align:center;font-size:14px;font-weight:600;color:#60a5fa;margin:5px 0;}.slider-container{padding:10px 0;display:flex;flex-direction:column;gap:5px;}.slider-label{display:flex;justify-content:space-between;font-size:12px;color:#94a3b8;}input[type=range]{-webkit-appearance:none;width:100%;background:transparent;}input[type=range]:focus{outline:none;}input[type=range]::-webkit-slider-runnable-track{width:100%;height:8px;cursor:pointer;background:#334155;border-radius:10px;}input[type=range]::-webkit-slider-thumb{-webkit-appearance:none;height:20px;width:20px;border-radius:50%;background:#22c55e;cursor:pointer;margin-top:-6px;box-shadow:0 0 8px rgba(34,197,94,0.5);}input[type=range]:disabled::-webkit-slider-thumb{background:#475569;box-shadow:none;cursor:not-allowed;}.light-item{background:#0f172a;border-radius:12px;padding:10px 12px;margin:5px 0;border:1px solid #334155;display:flex;flex-direction:column;}.light-label{font-size:14px;font-weight:600;color:#e2e8f0;margin-bottom:5px;}.light-active{color:#22c55e !important;}</style><script>let currentSpeed=50;let isUpdatingSlider=false;let memoryEnabled=false;let wifiModeEnabled=false;async function updateState(action){try{const response=await fetch('/api/'+action);if(response.ok){const data=await response.json();updateUI(data);}}catch(e){console.error('Error:',e);}}async function handleSliderChange(val){if(isUpdatingSlider)return;isUpdatingSlider=true;let target=parseInt(val);document.getElementById('speedLabel').textContent=target+'%';try{const response=await fetch('/api/speed?value='+target);if(response.ok){const data=await response.json();updateUI(data);}}catch(e){console.error('Error:',e);}isUpdatingSlider=false;}function updateUI(data){currentSpeed=data.fanSpeed;document.getElementById('fanStatus').textContent='Fan is '+(data.fanEnabled?'ON':'OFF');document.getElementById('light1Status').textContent='Light 1: '+(data.light1State?'ON':'OFF');document.getElementById('light2Status').textContent='Light 2: '+(data.light2State?'ON':'OFF');if(!isUpdatingSlider){document.getElementById('fanSlider').value=data.fanSpeed;document.getElementById('speedLabel').textContent=data.fanSpeed+'%';}document.getElementById('fanSlider').disabled=!data.fanEnabled;const fanIcon=document.getElementById('fanIcon');if(data.fanEnabled){fanIcon.classList.add('spinning');document.getElementById('btnFanOn').classList.add('active-on');document.getElementById('btnFanOff').classList.remove('active-off');}else{fanIcon.classList.remove('spinning');document.getElementById('btnFanOn').classList.remove('active-on');document.getElementById('btnFanOff').classList.add('active-off');}if(data.light1State){document.getElementById('light1Status').classList.add('light-active');document.getElementById('btnL1On').classList.add('active-on');document.getElementById('btnL1Off').classList.remove('active-off');}else{document.getElementById('light1Status').classList.remove('light-active');document.getElementById('btnL1On').classList.remove('active-on');document.getElementById('btnL1Off').classList.add('active-off');}if(data.light2State){document.getElementById('light2Status').classList.add('light-active');document.getElementById('btnL2On').classList.add('active-on');document.getElementById('btnL2Off').classList.remove('active-off');}else{document.getElementById('light2Status').classList.remove('light-active');document.getElementById('btnL2On').classList.remove('active-on');document.getElementById('btnL2Off').classList.add('active-off');}}async function listenForIRChanges(){while(true){try{const response=await fetch('/api/changed');if(response.ok){const data=await response.json();if(data.changed){updateUI(data);}}}catch(e){await new Promise(r=>setTimeout(r,2000));}}}async function toggleMemory(){let newState=!memoryEnabled;let endpoint=newState?'/api/memoryon':'/api/memoryoff';await fetch(endpoint);memoryEnabled=newState;document.getElementById('memBtn').classList.toggle('active-on',memoryEnabled);}async function toggleWiFiMode(){let newState=!wifiModeEnabled;let endpoint=newState?'/api/wifisafeon':'/api/wifisafeoff';await fetch(endpoint);wifiModeEnabled=newState;document.getElementById('wifiModeBtn').classList.toggle('active-on',wifiModeEnabled);}async function checkMqttAndReload(){try{let res=await fetch('/api/mqttstatus');let data=await res.json();if(data.connected){location.reload();}}catch(e){}}window.addEventListener('load',()=>{fetch('/api/memorystatus').then(r=>r.json()).then(d=>{memoryEnabled=d.enabled;if(memoryEnabled) document.getElementById('memBtn').classList.add('active-on');});fetch('/api/wifisafestatus').then(r=>r.json()).then(d=>{wifiModeEnabled=d.enabled;if(wifiModeEnabled) document.getElementById('wifiModeBtn').classList.add('active-on');});fetch('/api/status').then(r=>r.json()).then(d=>{updateUI(d);});listenForIRChanges();setInterval(checkMqttAndReload,3000);});</script></head><body><div class='container'><div class='header'>Smart Home</div><div class='card fan-card'><div class='card-title'>Fan Control</div><div class='fan-container'><svg id='fanIcon' class='fan-icon' viewBox='0 0 100 100'><circle cx='50' cy='50' r='6' fill='white'/><path d='M50 10 Q70 30 50 50 Q30 30 50 10'/><path d='M90 50 Q70 70 50 50 Q70 30 90 50'/><path d='M50 90 Q30 70 50 50 Q70 70 50 90'/><path d='M10 50 Q30 30 50 50 Q30 70 10 50'/></svg></div><div class='status' id='fanStatus'>Fan is OFF</div><div class='button-group'><button id='btnFanOn' class='btn-state' onclick='updateState(\"on\")'>On</button><button id='btnFanOff' class='btn-state' onclick='updateState(\"off\")'>Off</button></div><div class='slider-container'><div class='slider-label'><span>Speed</span><span id='speedLabel'>50%</span></div><input type='range' id='fanSlider' min='0' max='100' value='50' oninput='handleSliderChange(this.value)'></div></div><div class='card lights-card'><div class='card-title'>Lights Control</div><div class='light-item'><div class='light-label' id='light1Status'>Light 1: OFF</div><div class='button-group'><button id='btnL1On' class='btn-state' onclick='updateState(\"l1on\")'>On</button><button id='btnL1Off' class='btn-state' onclick='updateState(\"l1off\")'>Off</button></div></div><div class='light-item'><div class='light-label' id='light2Status'>Light 2: OFF</div><div class='button-group'><button id='btnL2On' class='btn-state' onclick='updateState(\"l2on\")'>On</button><button id='btnL2Off' class='btn-state' onclick='updateState(\"l2off\")'>Off</button></div></div></div><div class='card' style='padding:10px; margin-top:5px;'><div class='card-title'>System Settings</div><div class='button-group'><button id='memBtn' class='btn-state' onclick='toggleMemory()'>Memory Save</button><button id='wifiModeBtn' class='btn-state' onclick='toggleWiFiMode()'>WiFi Mode</button></div></div><div class='card wifi-card'><div class='btn-row'><button class='btn-wifi' onclick=\"location.href='/wifi'\">WiFi Setup</button><button class='btn-remote' onclick=\"location.href='/settings'\">Settings</button></div></div></div></body></html>";
  }
}

// ===== ROUTES =====
void root() {
  remoteLearningActive = false;
  String page = webpageMain();
  server.setContentLength(page.length());
  server.send(200, "text/html", "");
  const size_t CHUNK = 512;
  for (size_t i = 0; i < page.length(); i += CHUNK) {
    server.sendContent(page.substring(i, i + CHUNK));
    yield();
  }
  server.sendContent("");
}
void apiStatus() { server.send(200, "application/json", getStateJSON()); }
void apiChanged() {
  if (stateChangedByIR) {
    stateChangedByIR = false;
    sendLongPollResponse(true);
  } else {
    hasPendingLongPoll = true;
    longPollStartTime = millis();
  }
}
void apiOn() { fanEnabled = true; updateEffectiveDelay(); triggerStateStorage(); publishMqttStatus(); server.send(200, "application/json", getStateJSON()); }
void apiOff() { fanEnabled = false; updateEffectiveDelay(); triggerStateStorage(); publishMqttStatus(); server.send(200, "application/json", getStateJSON()); }
void apiSetSpeed() {
  if (server.hasArg("value")) {
    int targetPercent = server.arg("value").toInt();
    targetPercent = constrain(targetPercent, 0, 100);
    int maxD = getMaxDelay();
    delayMicros = map(targetPercent, 0, 100, maxD, MIN_DELAY);
    clampDelayMicros();
    updateEffectiveDelay();
    triggerStateStorage();
    publishMqttStatus();
    server.send(200, "application/json", getStateJSON());
  } else {
    server.send(400, "application/json", "{\"error\":\"Missing value\"}");
  }
}
void apiSpeedUp() {
  if (delayMicros > MIN_DELAY) delayMicros -= 500;
  clampDelayMicros();
  updateEffectiveDelay();
  triggerStateStorage();
  publishMqttStatus();
  server.send(200, "application/json", getStateJSON());
}
void apiSpeedDown() {
  if (delayMicros < getMaxDelay()) delayMicros += 500;
  clampDelayMicros();
  updateEffectiveDelay();
  triggerStateStorage();
  publishMqttStatus();
  server.send(200, "application/json", getStateJSON());
}
void apiL1On() { light1State = true; digitalWrite(LIGHT1_PIN, HIGH); triggerStateStorage(); publishMqttStatus(); server.send(200, "application/json", getStateJSON()); }
void apiL1Off() { light1State = false; digitalWrite(LIGHT1_PIN, LOW); triggerStateStorage(); publishMqttStatus(); server.send(200, "application/json", getStateJSON()); }
void apiL2On() { light2State = true; digitalWrite(LIGHT2_PIN, HIGH); triggerStateStorage(); publishMqttStatus(); server.send(200, "application/json", getStateJSON()); }
void apiL2Off() { light2State = false; digitalWrite(LIGHT2_PIN, LOW); triggerStateStorage(); publishMqttStatus(); server.send(200, "application/json", getStateJSON()); }
void wifi() { server.send(200, "text/html", wifiPage()); }
void remote() {
  lastCapturedIRCode = 0;
  newIRCodeCaptured = false;
  remoteLearningActive = true;
  server.send(200, "text/html", remotePage());
}
void apiGetLiveIR() {
  String json = "{ \"captured\":" + String(newIRCodeCaptured ? "true" : "false") + ", \"code\":\"0x" + String(lastCapturedIRCode, HEX) + "\" }";
  newIRCodeCaptured = false;
  server.send(200, "application/json", json);
}
void handleMemoryOn() {
  memorySaveEnabled = true;
  saveMemorySaveToEEPROM();
  saveStateToEEPROM();
  server.send(200, "application/json", "{\"success\":true}");
}
void handleMemoryOff() {
  memorySaveEnabled = false;
  saveMemorySaveToEEPROM();
  server.send(200, "application/json", "{\"success\":true}");
}
void handleMemoryStatus() { String json = "{\"enabled\":" + String(memorySaveEnabled ? "true" : "false") + "}"; server.send(200, "application/json", json); }
void handleWiFiSafeOn() { wifiSafeEnabled = true; saveWiFiSafeToEEPROM(); wifiConnectStartTime = millis(); wifi_station_disconnect(); wifi_station_connect(); server.send(200, "application/json", "{\"success\":true}"); }
void handleWiFiSafeOff() { wifiSafeEnabled = false; saveWiFiSafeToEEPROM(); wifi_station_disconnect(); wifiConnectStartTime = 0; server.send(200, "application/json", "{\"success\":true}"); }
void handleWiFiSafeStatus() { String json = "{\"enabled\":" + String(wifiSafeEnabled ? "true" : "false") + "}"; server.send(200, "application/json", json); }
void apiMqttStatus() { String json = "{\"connected\":" + String(mqttConnected ? "true" : "false") + "}"; server.send(200, "application/json", json); }
void apiDebug() {
  String json = "{";
  json += "\"halfCycle\":" + String(measuredHalfCycle) + ",";
  json += "\"maxDelay\":" + String(getMaxDelay()) + ",";
  json += "\"minDelay\":" + String(MIN_DELAY) + ",";
  json += "\"delayMicros\":" + String(delayMicros) + ",";
  json += "\"effective\":" + String(effectiveDelayMicros) + ",";
  json += "\"learning\":" + String(remoteLearningActive ? "true" : "false") + ",";
  json += "\"freeHeap\":" + String(ESP.getFreeHeap());
  json += "}";
  server.send(200, "application/json", json);
}

void masterReset() {
  for (int i = 0; i < sizeof(StateData); i++) EEPROM.write(STATE_DATA_ADDR + i, 0);
  for (int i = 0; i < sizeof(IRConfigData); i++) EEPROM.write(IR_CONFIG_ADDR + i, 0);
  for (int i = 0; i < 32; i++) EEPROM.write(WIFI_SSID_ADDR + i, 0);
  for (int i = 0; i < 32; i++) EEPROM.write(WIFI_PASS_ADDR + i, 0);
  EEPROM.write(WIFI_SAFE_ADDR, 0);
  EEPROM.write(MEMORY_SAVE_ADDR, 0);
  EEPROM.commit();
  server.send(200, "text/plain", "Resetting...");
  resetPending = true;
  resetStartTime = millis();
}
void handleMasterReset() { masterReset(); }

void save() {
  String s = server.arg("s");
  String p = server.arg("p");
  saveWiFi(s, p);
  strncpy(wifi_ssid, s.c_str(), 32);
  strncpy(wifi_pass, p.c_str(), 32);
  wifi_station_disconnect();
  struct station_config conf;
  memset(&conf, 0, sizeof(conf));
  strncpy((char*)conf.ssid, wifi_ssid, 32);
  strncpy((char*)conf.password, wifi_pass, 32);
  wifi_station_set_config(&conf);
  wifi_station_connect();
  server.sendHeader("Location", "/", true);
  server.send(302, "text/plain", "");
}
void saveRemote() {
  irConfig.fanToggle = strtoul(server.arg("ft").c_str(), NULL, 16);
  irConfig.speedUp = strtoul(server.arg("su").c_str(), NULL, 16);
  irConfig.speedDown = strtoul(server.arg("sd").c_str(), NULL, 16);
  irConfig.light1Toggle = strtoul(server.arg("l1").c_str(), NULL, 16);
  irConfig.light2Toggle = strtoul(server.arg("l2").c_str(), NULL, 16);
  saveIRConfig();
  remoteLearningActive = false;
  server.send(200, "text/html", "IR Config Saved. <a href='/'>Back to Home</a>");
}
void settings() {
  remoteLearningActive = false;
  server.send(200, "text/html", settingsPage());
}

// ===== MQTT CALLBACK =====
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String cmd;
  cmd.reserve(length + 1);
  for (unsigned int i = 0; i < length; i++) cmd += (char)payload[i];
  bool changed = false;
  if (cmd.startsWith("SPEED_")) {
    int val = cmd.substring(6).toInt();
    int maxD = getMaxDelay();
    delayMicros = map(val, 0, 100, maxD, MIN_DELAY);
    clampDelayMicros();
    changed = true;
  } else if (cmd == "FAN_ON") {
    fanEnabled = true;
    changed = true;
  } else if (cmd == "FAN_OFF") {
    fanEnabled = false;
    changed = true;
  } else if (cmd == "FAN_UP") {
    if (delayMicros > MIN_DELAY) delayMicros -= 500;
    clampDelayMicros();
    changed = true;
  } else if (cmd == "FAN_DOWN") {
    if (delayMicros < getMaxDelay()) delayMicros += 500;
    clampDelayMicros();
    changed = true;
  } else if (cmd == "L1_ON") {
    light1State = true;
    digitalWrite(LIGHT1_PIN, HIGH);
    changed = true;
  } else if (cmd == "L1_OFF") {
    light1State = false;
    digitalWrite(LIGHT1_PIN, LOW);
    changed = true;
  } else if (cmd == "L2_ON") {
    light2State = true;
    digitalWrite(LIGHT2_PIN, HIGH);
    changed = true;
  } else if (cmd == "L2_OFF") {
    light2State = false;
    digitalWrite(LIGHT2_PIN, LOW);
    changed = true;
  } else if (cmd == "REFRESH_STATE" || cmd == "GET_STATUS") {
    publishMqttStatus();
    return;
  }
  if (changed) {
    updateEffectiveDelay();
    triggerStateStorage();
    stateChangedByIR = true;
    publishMqttStatus();
  }
}

// ===== MQTT CONNECT (flespi + TLS) =====
void connectToMqtt() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (strlen(mqttConfig.host) == 0) return;
  if (ESP.getFreeHeap() < 10000) {
    Serial.println("Low heap, skip MQTT");
    return;
  }

  espClient.setBufferSizes(512, 512);
  espClient.setTimeout(7000);
  espClient.setInsecure();

  mqttClient.setServer(mqttConfig.host, mqttConfig.port);
  mqttClient.setCallback(mqttCallback);
  mqttClient.setBufferSize(512);
  mqttClient.setKeepAlive(30);
  mqttClient.setSocketTimeout(5);

  String clientId = "esp8266_" + String(ESP.getChipId(), HEX);
  Serial.printf("MQTT connecting %s:%u heap=%u\n", mqttConfig.host, mqttConfig.port, ESP.getFreeHeap());
  yield();
  ESP.wdtFeed();

  if (mqttClient.connect(clientId.c_str(), mqttConfig.user, mqttConfig.pass)) {
    mqttConnected = true;
    mqttClient.subscribe(mqttConfig.controlTopic, 1);
    publishMqttStatus();
    Serial.println("MQTT connected");
  } else {
    mqttConnected = false;
    Serial.printf("MQTT fail rc=%d\n", mqttClient.state());
    espClient.stop();
  }
  yield();
  ESP.wdtFeed();
}

// ===== IR HANDLING =====
void handleIR() {
  if (!irrecv.decode(&results)) return;
  uint32_t code = results.value;
  irrecv.resume();
  if (code == 0xFFFFFFFF || code == 0x0) return;

  if (remoteLearningActive) {
    lastCapturedIRCode = code;
    newIRCodeCaptured = true;
    return;
  }

  bool targetHit = false;
  if (code == irConfig.speedDown && delayMicros > MIN_DELAY) {
    delayMicros -= 500;
    clampDelayMicros();
    targetHit = true;
  } else if (code == irConfig.speedUp && delayMicros < getMaxDelay()) {
    delayMicros += 500;
    clampDelayMicros();
    targetHit = true;
  } else if (code == irConfig.fanToggle) {
    fanEnabled = !fanEnabled;
    targetHit = true;
  } else if (code == irConfig.light1Toggle) {
    light1State = !light1State;
    digitalWrite(LIGHT1_PIN, light1State);
    targetHit = true;
  } else if (code == irConfig.light2Toggle) {
    light2State = !light2State;
    digitalWrite(LIGHT2_PIN, light2State);
    targetHit = true;
  }
  if (targetHit) {
    updateEffectiveDelay();
    triggerStateStorage();
    stateChangedByIR = true;
    publishMqttStatus();
  }
}

// ===== NON-BLOCKING WIFI START =====
void startWiFi() {
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(ap_ssid, ap_pass);
  wifi_station_set_auto_connect(0);
  struct station_config conf;
  memset(&conf, 0, sizeof(conf));
  strncpy((char*)conf.ssid, wifi_ssid, 32);
  strncpy((char*)conf.password, wifi_pass, 32);
  wifi_station_set_config(&conf);
}

// ===== SETUP =====
void setup() {
  Serial.begin(115200);
  EEPROM.begin(EEPROM_SIZE);
  pinMode(ZC_PIN, INPUT_PULLUP);
  pinMode(TRIAC_PIN, OUTPUT);
  pinMode(LIGHT1_PIN, OUTPUT);
  pinMode(LIGHT2_PIN, OUTPUT);

  pinMode(BTN_FAN_ON, INPUT_PULLUP);
  pinMode(BTN_SPEED_UP, INPUT_PULLUP);
  pinMode(BTN_SPEED_DOWN, INPUT_PULLUP);
  pinMode(BTN_LIGHT1, INPUT_PULLUP);
  pinMode(BTN_LIGHT2, INPUT_PULLUP);

  digitalWrite(LIGHT1_PIN, LOW);
  digitalWrite(LIGHT2_PIN, LOW);
  digitalWrite(TRIAC_PIN, LOW);

  attachInterrupt(digitalPinToInterrupt(ZC_PIN), zcISR, FALLING);
  timer1_attachInterrupt(onTimerISR);

  irrecv.enableIRIn();
  loadWiFi();
  loadMQTTConfig();
  loadMemorySave();
  loadState();
  loadIRConfig();
  loadWiFiSafe();
  startWiFi();
  if (wifiSafeEnabled) {
    wifiConnectStartTime = millis();
    wifi_station_connect();
  }
  applySavedStates();
  updateEffectiveDelay();
  MDNS.begin("smarthome");
  MDNS.addService("http", "tcp", 80);

  mqttClient.setCallback(mqttCallback);

  server.on("/", root);
  server.on("/api/status", apiStatus);
  server.on("/api/changed", apiChanged);
  server.on("/api/on", apiOn);
  server.on("/api/off", apiOff);
  server.on("/api/speed", apiSetSpeed);
  server.on("/api/up", apiSpeedUp);
  server.on("/api/down", apiSpeedDown);
  server.on("/api/l1on", apiL1On);
  server.on("/api/l1off", apiL1Off);
  server.on("/api/l2on", apiL2On);
  server.on("/api/l2off", apiL2Off);
  server.on("/wifi", wifi);
  server.on("/remote", remote);
  server.on("/settings", settings);
  server.on("/api/get_live_ir", apiGetLiveIR);
  server.on("/save", save);
  server.on("/save_remote", saveRemote);
  server.on("/api/memoryon", handleMemoryOn);
  server.on("/api/memoryoff", handleMemoryOff);
  server.on("/api/memorystatus", handleMemoryStatus);
  server.on("/api/wifisafeon", handleWiFiSafeOn);
  server.on("/api/wifisafeoff", handleWiFiSafeOff);
  server.on("/api/wifisafestatus", handleWiFiSafeStatus);
  server.on("/api/mqttstatus", apiMqttStatus);
  server.on("/api/masterreset", handleMasterReset);
  server.on("/api/debug", apiDebug);
  server.begin();

  Serial.println("Smart Home Started (flespi)");
  Serial.printf("Default half-cycle: %u us\n", measuredHalfCycle);
}

void loop() {
  unsigned long currentMillis = millis();

  if (resetPending && (currentMillis - resetStartTime >= RESET_DELAY_MS)) {
    ESP.restart();
  }

  if (currentMillis - lastIRCheckTime >= IR_CHECK_INTERVAL) {
    lastIRCheckTime = currentMillis;
    handleIR();
  }

  if (currentMillis - lastButtonCheckTime >= BUTTON_CHECK_INTERVAL) {
    lastButtonCheckTime = currentMillis;
    handleButtons();
  }

  if (currentMillis - lastClampTime >= CLAMP_INTERVAL) {
    lastClampTime = currentMillis;
    clampDelayMicros();
    updateEffectiveDelay();
  }

  commitStateIfPending();

  if (memorySaveEnabled && stateDirty) {
    saveStateToEEPROM();
    stateDirty = false;
  }

  if (wifiSafeEnabled && WiFi.status() != WL_CONNECTED) {
    if (wifiConnectStartTime == 0) wifiConnectStartTime = millis();
  }
  if (WiFi.status() == WL_CONNECTED) {
    wifiConnectStartTime = 0;
  }

  if (WiFi.status() == WL_CONNECTED) {
    if (mqttClient.connected()) {
      mqttConnected = true;
      mqttClient.loop();
    } else {
      mqttConnected = false;
      if (currentMillis - lastMqttRetryTime >= MQTT_RETRY_INTERVAL) {
        lastMqttRetryTime = currentMillis;
        connectToMqtt();
      }
    }
  } else {
    mqttConnected = false;
  }

  if (hasPendingLongPoll) {
    if (stateChangedByIR) {
      stateChangedByIR = false;
      sendLongPollResponse(true);
    } else if (currentMillis - longPollStartTime >= LONG_POLL_TIMEOUT) {
      sendLongPollResponse(false);
    }
  }

  server.handleClient();
  yield();

  if (currentMillis - lastMDNSUpdateTime >= MDNS_UPDATE_INTERVAL) {
    lastMDNSUpdateTime = currentMillis;
    MDNS.update();
  }
}
