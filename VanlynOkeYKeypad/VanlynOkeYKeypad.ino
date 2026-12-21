// =====================================================================
// VanlynOkeY Keypad (Full Fixed Version)
// - BLE HID priority (NimBLE, build flag -DUSE_NIMBLE)
// - WiFi Hotspot Fallback (WebSocket client para sa SongHub 48083)
// =====================================================================

#include <BleKeyboard.h>
#include <WiFi.h>
#include <esp_system.h>
#include "mbedtls/base64.h"
#include <string.h>

// ---------- PANGALAN NG BLE DEVICE ----------
BleKeyboard bleKeyboard("VanlynOkeY Keypad", "Jovanie and Eddielyn", 100);

// ---------- WIFI HOTSPOT (FALLBACK) ----------
const char* AP_SSID = "VanlynOkeYSpot";
const char* AP_PASS = "VanlynOkeY2026";
constexpr uint32_t WIFI_GRACE_MS = 3000;
bool wifiOn = false;
uint32_t btDownSince = 0;

// ---------- SONGHUB WEBSOCKET SETTINGS ----------
constexpr uint16_t SONGHUB_PORT = 48083;
constexpr uint8_t  WS_FIRST_HOST = 2;
constexpr uint8_t  WS_LAST_HOST  = 10;
constexpr uint8_t  WS_SLOTS      = WS_LAST_HOST - WS_FIRST_HOST + 1;

// Struct para sa WebSocket connection slots (Nasa taas para walang compile error)
struct WsSlot {
  WiFiClient client;
  uint32_t nextTryMs = 0;
};
WsSlot wsSlots[WS_SLOTS];
uint8_t nextWsHost = 0;
uint32_t nextWsAttemptMs = 0;
String wsRx = "";
int wifiVolume = 50;

// ---------- MATRIX PINS ----------
constexpr uint8_t ROW_COUNT = 5;
constexpr uint8_t COL_COUNT = 5;
constexpr uint32_t DEBOUNCE_MS = 30;
constexpr uint32_t TAP_TIMEOUT_MS = 700;

const uint8_t rowPins[ROW_COUNT] = {0, 1, 2, 3, 4}; // GPIO00-04: Rows (Input Pull-up)
const uint8_t colPins[COL_COUNT] = {5, 6, 7, 8, 9}; // GPIO05-09: Columns (Output Scan)

// LED Pin: Ginawang -1 dahil ang GPIO 8 ay ginagamit na ng Matrix Column 4
constexpr int8_t LED_PIN = -1;
constexpr bool LED_ACTIVE_LOW = true;

// Function Keys para sa BLE
const uint8_t BGV_KEY     = KEY_F1;
const uint8_t MELODY_KEY  = KEY_F7;
const uint8_t RESERVE_KEY = KEY_F3;

enum Kind : uint8_t { K_NONE, K_MEDIA, K_KEY, K_TAP, K_ENTER_DEL, K_STOP_SMART };

struct KeyAction {
  Kind kind;
  const uint8_t* media;
  uint8_t key;
  const char* chars;
};

#define MEDIA_K(m)  {K_MEDIA, (m), 0, nullptr}
#define HID_K(k)    {K_KEY, nullptr, (k), nullptr}
#define TAPS(s)     {K_TAP, nullptr, 0, (s)}
#define ENTER_K     {K_ENTER_DEL, nullptr, 0, nullptr}
#define STOP_K      {K_STOP_SMART, (KEY_MEDIA_STOP), 0, nullptr}

// Matrix Layout
const KeyAction KEYMAP[ROW_COUNT][COL_COUNT] = {
  // R1 (GPIO 0)
  { HID_K(BGV_KEY), TAPS("1ABC"), TAPS("2DEF"), TAPS("3GHI"), HID_K(MELODY_KEY) },
  // R2 (GPIO 1)
  { MEDIA_K(KEY_MEDIA_VOLUME_UP), TAPS("4JKL"), TAPS("5MNO"), TAPS("6PQR"), HID_K(KEY_F6) },
  // R3 (GPIO 2)
  { MEDIA_K(KEY_MEDIA_VOLUME_DOWN), TAPS("7STU"), TAPS("8VWX"), TAPS("9YZ"), HID_K(KEY_F5) },
  // R4 (GPIO 3)
  { MEDIA_K(KEY_MEDIA_NEXT_TRACK), STOP_K, TAPS("0 "), MEDIA_K(KEY_MEDIA_PLAY_PAUSE), HID_K(RESERVE_KEY) },
  // R5 (GPIO 4)
  { HID_K(KEY_LEFT_ARROW), HID_K(KEY_UP_ARROW), ENTER_K, HID_K(KEY_DOWN_ARROW), HID_K(KEY_RIGHT_ARROW) },
};

// Forward function declarations
void wsAction(const char* action, const char* payloadJson);
void wsSendText(const String& msg);
bool wsConnect(uint8_t host, uint8_t slotIdx);
void wsPollSlot(uint8_t slotIdx);

// =====================================================================
// WIFI CONTROLS
// =====================================================================
void wifiStart() {
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);
  WiFi.softAP(AP_SSID, AP_PASS, 6, false, 4);
  wifiOn = true;
  Serial.println("WiFi Hotspot Fallback: ON");
}

void wifiStop() {
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  wifiOn = false;
  Serial.println("WiFi Hotspot Fallback: OFF (BLE connected)");
}

// =====================================================================
// BLE HID SENDING
// =====================================================================
void sendCode(uint8_t code, bool shift = false) {
  bleKeyboard.releaseAll();
  delay(15);
  if (shift) bleKeyboard.press(KEY_LEFT_SHIFT);
  bleKeyboard.press(code < 136 ? (uint8_t)(code + 136) : code);
  delay(35);
  bleKeyboard.releaseAll();
  delay(25);
}

void sendMedia(const uint8_t* m) {
  bleKeyboard.releaseAll();
  delay(15);
  bleKeyboard.press(m);
  delay(35);
  bleKeyboard.release(m);
  bleKeyboard.releaseAll();
  delay(25);
}

void sendChar(char c) {
  if (c == ' ')             { sendCode(0x2C); return; }
  if (c == '0')             { sendCode(0x27); return; }
  if (c >= '1' && c <= '9') { sendCode(0x1E + (c - '1')); return; }
  if (c >= 'A' && c <= 'Z') { sendCode(0x04 + (c - 'A'), true); return; }
  if (c >= 'a' && c <= 'z') { sendCode(0x04 + (c - 'a')); return; }
}

// =====================================================================
// MULTI-TAP ENGINE
// =====================================================================
struct TapState {
  int8_t   row = -1;
  int8_t   col = -1;
  uint16_t count = 0;
  uint32_t lastMs = 0;
};
TapState tap;

void resetTap() {
  tap.row = -1;
  tap.col = -1;
  tap.count = 0;
}

bool isSameTapKey(uint8_t r, uint8_t c, uint32_t now) {
  return r == tap.row && c == tap.col && (now - tap.lastMs) < TAP_TIMEOUT_MS;
}

void handleTap(const char* chars, uint8_t r, uint8_t c, uint32_t now) {
  if (isSameTapKey(r, c, now)) {
    sendCode(KEY_BACKSPACE);
    tap.count++;
  } else {
    tap.count = 1;
    tap.row = r;
    tap.col = c;
  }
  tap.lastMs = now;
  size_t len = strlen(chars);
  sendChar(chars[(tap.count - 1) % len]);
}

void handleEnterDel(uint8_t r, uint8_t c, uint32_t now) {
  if (isSameTapKey(r, c, now)) {
    tap.count++;
    sendCode(KEY_BACKSPACE);
  } else {
    tap.count = 1;
    tap.row = r;
    tap.col = c;
    sendCode(KEY_RETURN);
  }
  tap.lastMs = now;
}

// =====================================================================
// TEXT MODE & BUTTON ROUTING
// =====================================================================
constexpr uint32_t TEXT_IDLE_MS = 15000;
bool textMode = false;
uint32_t lastTextMs = 0;

void setTextMode(uint32_t now) {
  textMode = true;
  lastTextMs = now;
}

void sendButton(uint8_t r, uint8_t c, uint32_t now) {
  const KeyAction& a = KEYMAP[r][c];
  switch (a.kind) {
    case K_MEDIA:
      textMode = false;
      resetTap();
      sendMedia(a.media);
      break;
    case K_KEY:
      resetTap();
      if (a.key == KEY_UP_ARROW || a.key == KEY_DOWN_ARROW ||
          a.key == KEY_LEFT_ARROW || a.key == KEY_RIGHT_ARROW) {
        setTextMode(now);
      }
      sendCode(a.key);
      break;
    case K_TAP:
      setTextMode(now);
      handleTap(a.chars, r, c, now);
      break;
    case K_ENTER_DEL:
      setTextMode(now);
      handleEnterDel(r, c, now);
      break;
    case K_STOP_SMART:
      if (textMode) {
        sendCode(KEY_BACKSPACE);
        lastTextMs = now;
      } else {
        resetTap();
        sendMedia(a.media);
      }
      break;
    default:
      break;
  }
}

// =====================================================================
// WEBSOCKET CLIENT IMPLEMENTATION PARA SA SONGHUB
// =====================================================================
bool wsHasClients() {
  for (uint8_t i = 0; i < WS_SLOTS; ++i) {
    if (wsSlots[i].client.connected()) return true;
  }
  return false;
}

void wsSendText(const String& msg) {
  size_t len = msg.length();
  for (uint8_t i = 0; i < WS_SLOTS; ++i) {
    WiFiClient& c = wsSlots[i].client;
    if (!c.connected()) continue;

    uint8_t mask[4];
    for (uint8_t k = 0; k < 4; ++k) mask[k] = esp_random() & 0xFF;

    uint8_t hdr[8];
    size_t hl = 0;
    hdr[hl++] = 0x81; // FIN + Text frame
    if (len < 126) {
      hdr[hl++] = 0x80 | (uint8_t)len;
    } else {
      hdr[hl++] = 0x80 | 126;
      hdr[hl++] = (len >> 8) & 0xFF;
      hdr[hl++] = len & 0xFF;
    }
    memcpy(hdr + hl, mask, 4);
    hl += 4;
    c.write(hdr, hl);

    uint8_t buf[128];
    for (size_t off = 0; off < len; off += sizeof(buf)) {
      size_t n = (len - off < sizeof(buf)) ? (len - off) : sizeof(buf);
      for (size_t k = 0; k < n; ++k) {
        buf[k] = (uint8_t)msg[off + k] ^ mask[(off + k) & 3];
      }
      c.write(buf, n);
    }
  }
}

void wsAction(const char* action, const char* payloadJson) {
  String msg = String("{\"action\":\"") + action + "\",\"payload\":" + payloadJson + "}";
  Serial.printf("WS TX: %s\n", msg.c_str());
  wsSendText(msg);
}

bool wsConnect(uint8_t host, uint8_t slotIdx) {
  WsSlot& s = wsSlots[slotIdx];
  IPAddress ip(192, 168, 4, host);
  s.client.stop();

  if (!s.client.connect(ip, SONGHUB_PORT, 120)) return false;

  unsigned char raw[16];
  for (uint8_t i = 0; i < 16; ++i) raw[i] = esp_random() & 0xFF;
  unsigned char keyB64[40];
  size_t kl = 0;
  mbedtls_base64_encode(keyB64, sizeof(keyB64), &kl, raw, sizeof(raw));
  keyB64[kl] = 0;

  String req = "GET / HTTP/1.1\r\nHost: ";
  req += ip.toString();
  req += ":";
  req += String(SONGHUB_PORT);
  req += "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: ";
  req += (const char*)keyB64;
  req += "\r\nSec-WebSocket-Version: 13\r\n\r\n";
  s.client.print(req);

  String status = "";
  uint32_t start = millis();
  while (s.client.connected() && millis() - start < 600) {
    if (!s.client.available()) { delay(2); continue; }
    String line = s.client.readStringUntil('\n');
    line.trim();
    if (status.length() == 0) status = line;
    if (line.length() == 0) break;
  }

  if (status.indexOf(" 101") < 0) {
    s.client.stop();
    return false;
  }
  s.client.setNoDelay(true);
  return true;
}

void wsRxAppend(char ch) {
  if (wsRx.length() > 500) wsRx = "";
  wsRx += ch;
  if (ch == '}') {
    Serial.printf("WS RX: %s\n", wsRx.c_str());
    int idx = wsRx.indexOf("\"volume\"");
    if (idx >= 0) {
      int colon = wsRx.indexOf(':', idx);
      if (colon >= 0) {
        int v = atoi(wsRx.c_str() + colon + 1);
        if (v >= 0 && v <= 100) {
          wifiVolume = v;
          Serial.printf("VOLUME SYNC: %d\n", wifiVolume);
        }
      }
    }
    wsRx = "";
  }
}

void wsPollSlot(uint8_t slotIdx) {
  WiFiClient& c = wsSlots[slotIdx].client;
  while (c.connected() && c.available()) {
    wsRxAppend((char)c.read());
  }
}

void wsClientLoop(uint32_t now) {
  for (uint8_t i = 0; i < WS_SLOTS; ++i) {
    if (wsSlots[i].client.connected()) wsPollSlot(i);
  }

  if (wsHasClients()) return;
  if (WiFi.softAPgetStationNum() == 0) return; // Walang connected sa hotspot

  if (now < nextWsAttemptMs) return;
  nextWsAttemptMs = now + 400;

  uint8_t i = nextWsHost;
  nextWsHost = (nextWsHost + 1) % WS_SLOTS;

  if (wsConnect(WS_FIRST_HOST + i, i)) {
    Serial.printf("SongHub connected: 192.168.4.%u:%u\n", WS_FIRST_HOST + i, SONGHUB_PORT);
  }
}

// =====================================================================
// FIXED COMMANDS: VOLUME, ARROWS, SELECT PARA SA WIFI
// =====================================================================

// Navigation (Left, Up, Right, Down)
void wsSendNav(const char* actionName, uint8_t androidKeyCode) {
  // 1. Direct SongHub action name
  wsAction(actionName, "null");

  // 2. Android TV key code emulation
  char payload[8];
  snprintf(payload, sizeof(payload), "%u", androidKeyCode);
  wsAction("key_down", payload);
  delay(12);
  wsAction("key_up", payload);
}

// OK / Select / Enter
void wsSendSelect() {
  wsAction("ok", "null");
  wsAction("enter", "null");
  wsAction("select", "null");

  // 23 = DPAD Center, 66 = Enter
  wsAction("key_down", "23");
  delay(12);
  wsAction("key_up", "23");
}

// Volume Up / Volume Down (Fixed: Hindi na nagpa-palit-palit)
void wsSendVolume(bool up) {
  wifiVolume += (up ? 5 : -5);
  if (wifiVolume < 0) wifiVolume = 0;
  if (wifiVolume > 100) wifiVolume = 100;

  char buf[8];
  snprintf(buf, sizeof(buf), "%d", wifiVolume);

  Serial.printf("[VOLUME] %s -> %d\n", up ? "UP" : "DOWN", wifiVolume);

  // Ipadala pareho para gumana sa kahit anong app version:
  wsAction(up ? "vol_up" : "vol_down", "null");
  wsAction("volume", buf);

  // Android Volume Keycodes (24 = Vol Up, 25 = Vol Down)
  char keyPayload[8];
  snprintf(keyPayload, sizeof(keyPayload), "%u", up ? 24 : 25);
  wsAction("key_down", keyPayload);
  delay(10);
  wsAction("key_up", keyPayload);
}

// Reserve Digits Buffer
char wifiDigits[9] = "";
uint8_t wifiDigitLen = 0;

void wifiDigitAppend(char d) {
  if (wifiDigitLen < 8) {
    wifiDigits[wifiDigitLen++] = d;
    wifiDigits[wifiDigitLen] = 0;
  }
}

void wifiDigitsClear() {
  wifiDigitLen = 0;
  wifiDigits[0] = 0;
}

void sendWifiKey(uint8_t r, uint8_t c) {
  if (r == 0 && c == 0) { wsAction("bgv", "null"); return; }
  if (r == 0 && c == 4) { wsAction("melody", "null"); return; }
  if (r == 1 && c == 0) { wsSendVolume(true); return; }
  if (r == 2 && c == 0) { wsSendVolume(false); return; }
  if (r == 1 && c == 4) { wsAction("tempo", "1"); return; }
  if (r == 2 && c == 4) { wsAction("tempo", "-1"); return; }
  if (r == 3 && c == 0) { wsAction("next", "null"); return; }
  if (r == 3 && c == 1) { wsAction("stop", "null"); return; }
  if (r == 3 && c == 2) { wifiDigitAppend('0'); wsAction("digit", "\"0\""); return; }
  if (r == 3 && c == 3) { wsAction("play_pause", "null"); return; }

  // Reserve
  if (r == 3 && c == 4) {
    if (wifiDigitLen > 0) {
      char p[16];
      snprintf(p, sizeof(p), "\"%s\"", wifiDigits);
      wsAction("reserve", p);
    } else {
      wsAction("reserve", "null");
    }
    wifiDigitsClear();
    return;
  }

  // Row 5: Arrows at Select/OK
  if (r == 4 && c == 0) { wsSendNav("left", 21); return; }  // Left
  if (r == 4 && c == 1) { wsSendNav("up", 19); return; }    // Up
  if (r == 4 && c == 2) { wsSendSelect(); return; }         // OK / Select
  if (r == 4 && c == 3) { wsSendNav("down", 20); return; }  // Down
  if (r == 4 && c == 4) { wsSendNav("right", 22); return; } // Right

  // Digits 1-9 (R1-R3, C1-C3)
  if (c >= 1 && c <= 3 && r <= 2) {
    char d = '0' + (r * 3 + c);
    wifiDigitAppend(d);
    char p[4];
    snprintf(p, sizeof(p), "\"%c\"", d);
    wsAction("digit", p);
  }
}

// =====================================================================
// MATRIX SCANNING & SLEEP
// =====================================================================
struct ButtonState {
  bool rawPressed = false;
  bool stablePressed = false;
  uint32_t changedAt = 0;
};
ButtonState buttons[ROW_COUNT][COL_COUNT];
bool pressedNow[ROW_COUNT][COL_COUNT];
bool wasConnected = false;
uint32_t lastStatusAt = 0;
uint32_t lastActivityMs = 0;
bool keysAsleep = false;
constexpr uint32_t IDLE_SLEEP_MS = 10000;

void scanMatrix() {
  for (uint8_t col = 0; col < COL_COUNT; ++col) {
    digitalWrite(colPins[col], LOW);
    pinMode(colPins[col], OUTPUT);
    delayMicroseconds(30);
    for (uint8_t row = 0; row < ROW_COUNT; ++row) {
      pressedNow[row][col] = (digitalRead(rowPins[row]) == LOW);
    }
    pinMode(colPins[col], INPUT_PULLUP);
  }
}

bool anyRowPressed() {
  for (uint8_t row = 0; row < ROW_COUNT; ++row) {
    if (digitalRead(rowPins[row]) == LOW) return true;
  }
  return false;
}

void enterKeySleep() {
  keysAsleep = true;
  Serial.println("Keys asleep (BLE/WiFi still on)");
  for (uint8_t col = 0; col < COL_COUNT; ++col) {
    pinMode(colPins[col], OUTPUT);
    digitalWrite(colPins[col], LOW);
  }
}

void wakeKeys(uint32_t now) {
  keysAsleep = false;
  lastActivityMs = now;
  Serial.println("Keys awake");
}

void updateRadioPriority(uint32_t now, bool connected) {
  if (connected) {
    btDownSince = 0;
    if (wifiOn) wifiStop();
    return;
  }
  if (btDownSince == 0) btDownSince = now;
  if (!wifiOn && (now - btDownSince >= WIFI_GRACE_MS)) {
    wifiStart();
  }
}

// =====================================================================
// SETUP AT LOOP
// =====================================================================
void setup() {
  Serial.begin(115200);
  delay(1000);

  lastActivityMs = millis();

  for (uint8_t row = 0; row < ROW_COUNT; ++row) {
    pinMode(rowPins[row], INPUT_PULLUP);
  }
  for (uint8_t col = 0; col < COL_COUNT; ++col) {
    pinMode(colPins[col], INPUT_PULLUP);
  }

  bleKeyboard.begin();
  Serial.println("VanlynOkeY Keypad v2.2 Ready");
}

void loop() {
  const uint32_t now = millis();

  if (keysAsleep && anyRowPressed()) wakeKeys(now);
  if (!keysAsleep) scanMatrix();

  const bool connected = bleKeyboard.isConnected();
  if (connected != wasConnected) {
    wasConnected = connected;
    Serial.println(connected ? "BLE connected" : "BLE disconnected");
  }

  if (textMode && (now - lastTextMs >= TEXT_IDLE_MS)) textMode = false;

  updateRadioPriority(now, connected);
  if (wifiOn) wsClientLoop(now);

  if (now - lastStatusAt >= 2000) {
    lastStatusAt = now;
    Serial.printf("BLE: %s | WiFi: %s | Vol: %d\n",
                  connected ? "connected" : "not connected",
                  wifiOn ? "on" : "off",
                  wifiVolume);
  }

  // Handle Key Press Events
  for (uint8_t row = 0; row < ROW_COUNT; ++row) {
    for (uint8_t col = 0; col < COL_COUNT; ++col) {
      ButtonState& button = buttons[row][col];
      const bool current = pressedNow[row][col];

      if (current != button.rawPressed) {
        button.rawPressed = current;
        button.changedAt = now;
      }

      if (button.stablePressed != button.rawPressed && (now - button.changedAt >= DEBOUNCE_MS)) {
        button.stablePressed = button.rawPressed;
        if (button.stablePressed) {
          lastActivityMs = now;
          Serial.printf("Button: row %u, column %u\n", row + 1, col + 1);
          if (connected) {
            sendButton(row, col, now);
          } else if (wifiOn) {
            sendWifiKey(row, col);
          }
        }
      }
    }
  }

  if (!keysAsleep && (now - lastActivityMs >= IDLE_SLEEP_MS)) {
    enterKeySleep();
  }

  delay(5);
}
