// ============================================================================
// VanlynOkeY Keypad (Fixed & Unified Firmware)
// - Bluetooth HID (BLE) May Priority
// - WiFi Hotspot (SoftAP) + WebSocket Client para sa SongHub (TV / Phone)
// - Fixed: Vol+, Vol-, D-Pad Arrows, OK/Select, at Matrix GPIO Conflict
// ============================================================================

#include <BleKeyboard.h>
#include <WiFi.h>
#include <esp_system.h>
#include "mbedtls/sha1.h"
#include "mbedtls/base64.h"
#include <string.h>

// BLE HID Setup
BleKeyboard bleKeyboard("VanlynOkeY Keypad", "Jovanie and Eddielyn", 100);

// ---------- WiFi Hotspot Settings ----------
const char* AP_SSID = "VanlynOkeYSpot";
const char* AP_PASS = "VanlynOkeY2026";
constexpr uint32_t WIFI_GRACE_MS = 3000;
bool wifiOn = false;
uint32_t btDownSince = 0;

void wifiStart() {
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);
  WiFi.softAP(AP_SSID, AP_PASS, 6, false, 4);
  wifiOn = true;
  Serial.println(">>> WiFi fallback ON (Hotspot active)");
}

void wifiStop() {
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  wifiOn = false;
  Serial.println(">>> WiFi fallback OFF (BLE connected)");
}

// ---------- Matrix Pins & Debounce ----------
constexpr uint8_t ROW_COUNT = 5;
constexpr uint8_t COL_COUNT = 5;
constexpr uint32_t DEBOUNCE_MS = 30;
constexpr uint32_t TAP_TIMEOUT_MS = 700;

// GPIO Matrix Mapping:
// Rows (Inputs with Pull-up): GPIO 0, 1, 2, 3, 4
// Cols (Outputs scan):        GPIO 5, 6, 7, 8, 9
const uint8_t rowPins[ROW_COUNT] = {0, 1, 2, 3, 4};
const uint8_t colPins[COL_COUNT] = {5, 6, 7, 8, 9};

// TANDAAN: Kung GPIO 8 ang Column 3, huwag itong gagamitin bilang LED indicator
// upang hindi mag-conflict sa Matrix.
#define USE_STATUS_LED false
constexpr uint8_t LED_PIN = 8; 

// ---------- Function Keys para sa BGV, Melody, Reserve ----------
const uint8_t BGV_KEY     = KEY_F1;
const uint8_t MELODY_KEY  = KEY_F7;
const uint8_t RESERVE_KEY = KEY_F3;

// ---------- Key Action Structure ----------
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

// Row 0-4 x Col 0-4 Keymap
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

// ---------- BLE HID Sending Utilities ----------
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
  bleKeyboard.releaseAll();
  delay(25);
}

void sendChar(char c) {
  if (c == ' ')              { sendCode(0x2C); return; }
  if (c == '0')              { sendCode(0x27); return; }
  if (c >= '1' && c <= '9')  { sendCode(0x1E + (c - '1')); return; }
  if (c >= 'A' && c <= 'Z')  { sendCode(0x04 + (c - 'A'), true); return; }
  if (c >= 'a' && c <= 'z')  { sendCode(0x04 + (c - 'a')); return; }
}

// ---------- Multi-Tap Manager ----------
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

// ---------- BLE Key Dispatcher ----------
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

// ---------- Matrix Scanner ----------
struct ButtonState {
  bool rawPressed = false;
  bool stablePressed = false;
  uint32_t changedAt = 0;
};
ButtonState buttons[ROW_COUNT][COL_COUNT];
bool pressedNow[ROW_COUNT][COL_COUNT];

void scanMatrix() {
  for (uint8_t col = 0; col < COL_COUNT; ++col) {
    pinMode(colPins[col], OUTPUT);
    digitalWrite(colPins[col], LOW);
    delayMicroseconds(35);

    for (uint8_t row = 0; row < ROW_COUNT; ++row) {
      pressedNow[row][col] = (digitalRead(rowPins[row]) == LOW);
    }

    digitalWrite(colPins[col], HIGH);
    pinMode(colPins[col], INPUT_PULLUP);
  }
}

// ---------- WiFi WebSocket Client Engine ----------
constexpr uint16_t SONGHUB_PORT = 48083;
constexpr uint8_t WS_FIRST_HOST = 2;
constexpr uint8_t WS_LAST_HOST = 10;
constexpr uint8_t WS_SLOTS = WS_LAST_HOST - WS_FIRST_HOST + 1;

int wifiVolume = 50;

struct WsSlot {
  WiFiClient client;
  uint32_t nextTryMs = 0;
};
WsSlot wsSlots[WS_SLOTS];

bool wsHasClients() {
  for (uint8_t i = 0; i < WS_SLOTS; ++i) {
    if (wsSlots[i].client.connected()) return true;
  }
  return false;
}

bool wsConnect(uint8_t host, WiFiClient& c) {
  IPAddress ip(192, 168, 4, host);
  if (!c.connect(ip, SONGHUB_PORT, 120)) return false;

  unsigned char raw[16];
  for (uint8_t i = 0; i < 16; ++i) raw[i] = esp_random() & 0xFF;
  unsigned char keyB64[40];
  size_t kl = 0;
  mbedtls_base64_encode(keyB64, sizeof(keyB64), &kl, raw, sizeof(raw));
  keyB64[kl] = 0;

  String req = "GET / HTTP/1.1\r\nHost: ";
  req += ip.toString() + ":" + String(SONGHUB_PORT) + "\r\n";
  req += "Upgrade: websocket\r\nConnection: Upgrade\r\n";
  req += "Sec-WebSocket-Key: " + String((const char*)keyB64) + "\r\n";
  req += "Sec-WebSocket-Version: 13\r\n\r\n";

  c.print(req);

  String status = "";
  uint32_t start = millis();
  while (c.connected() && millis() - start < 400) {
    if (!c.available()) { delay(1); continue; }
    String line = c.readStringUntil('\n');
    line.trim();
    if (status.length() == 0) status = line;
    if (line.length() == 0) break;
  }

  if (status.indexOf(" 101") < 0) {
    c.stop();
    return false;
  }
  return true;
}

String wsRx = "";
void wsRxAppend(char ch) {
  if (ch == '{') wsRx = "";
  wsRx += ch;
  if (wsRx.length() > 512) wsRx = wsRx.substring(wsRx.length() - 256);

  int idx = wsRx.indexOf("\"volume\"");
  if (idx >= 0) {
    int colon = wsRx.indexOf(':', idx);
    if (colon >= 0) {
      int v = atoi(wsRx.c_str() + colon + 1);
      if (v >= 0 && v <= 100) {
        wifiVolume = v;
        Serial.printf("[WS SYNC] Volume: %d\n", wifiVolume);
      }
    }
    wsRx = "";
  }
}

uint32_t nextWsAttemptMs = 0;
uint8_t nextWsHost = 0;

void wsClientLoop(uint32_t now, uint32_t lastPressMs) {
  if (wsHasClients()) {
    for (uint8_t i = 0; i < WS_SLOTS; ++i) {
      while (wsSlots[i].client.connected() && wsSlots[i].client.available()) {
        wsRxAppend((char)wsSlots[i].client.read());
      }
    }
    return;
  }

  if (now - lastPressMs < 1000) return;
  if (now < nextWsAttemptMs) return;
  nextWsAttemptMs = now + 400;

  uint8_t i = nextWsHost;
  nextWsHost = (nextWsHost + 1) % WS_SLOTS;

  WsSlot& s = wsSlots[i];
  s.client.stop();
  if (wsConnect(WS_FIRST_HOST + i, s.client)) {
    Serial.printf("[WS CONNECTED] 192.168.4.%u:%u\n", WS_FIRST_HOST + i, SONGHUB_PORT);
  }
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
    hdr[hl++] = 0x81;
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
  Serial.printf("[WS TX] %s\n", msg.c_str());
  wsSendText(msg);
}

// ============================================================================
// MGA INAYOS NA COMMANDS PARA SA WEBSOCKET (VOL, ARROWS, OK)
// ============================================================================

// Navigation Handler: Nagpapadala ng Named Action AT Android Key Event
void wsSendNav(const char* nameAction, uint8_t androidKey) {
  // 1. Direct SongHub Named Action (up, down, left, right, ok)
  wsAction(nameAction, "null");

  // 2. Android Hardware Key Injector (Fallback para sa Android TV low-level driver)
  char kBuf[8];
  snprintf(kBuf, sizeof(kBuf), "%u", androidKey);
  wsAction("key_down", kBuf);
  delay(10);
  wsAction("key_up", kBuf);
}

// Fixed Volume Handler: Tiyak ang response at hindi na sumusubok ng modulo/candidate
void sendVolume(bool up) {
  if (up) {
    wifiVolume = (wifiVolume <= 95) ? wifiVolume + 5 : 100;
    wsAction("vol_up", "null");
    wsAction("volume_up", "null");
  } else {
    wifiVolume = (wifiVolume >= 5) ? wifiVolume - 5 : 0;
    wsAction("vol_down", "null");
    wsAction("volume_down", "null");
  }

  // Ipadala ang absolute level
  char vBuf[8];
  snprintf(vBuf, sizeof(vBuf), "%d", wifiVolume);
  wsAction("volume", vBuf);

  // Ipadala rin bilang Android Volume Key Code (24 = UP, 25 = DOWN)
  char kBuf[8];
  snprintf(kBuf, sizeof(kBuf), "%u", up ? 24 : 25);
  wsAction("key_down", kBuf);
  delay(10);
  wsAction("key_up", kBuf);
}

char wifiDigits[9] = "";
uint8_t wifiDigitLen = 0;

void wifiDigitAppend(char d) {
  if (wifiDigitLen < 8) {
    wifiDigits[wifiDigitLen++] = d;
    wifiDigits[wifiDigitLen] = 0;
  }
}

void sendWifiKey(uint8_t r, uint8_t c) {
  // Row 0
  if (r == 0 && c == 0) { wsAction("bgv", "null"); return; }
  if (r == 0 && c == 4) { wsAction("melody", "null"); return; }

  // Media / Playback
  if (r == 3 && c == 3) { wsAction("play_pause", "null"); return; }
  if (r == 3 && c == 0) { wsAction("next", "null"); return; }
  if (r == 3 && c == 1) { 
    wsAction("stop", "null"); 
    wifiDigitLen = 0;
    wifiDigits[0] = 0;
    return; 
  }

  // Fixed Volume Keys
  if (r == 1 && c == 0) { sendVolume(true); return; }   // Vol+
  if (r == 2 && c == 0) { sendVolume(false); return; }  // Vol-

  // Tempo Keys
  if (r == 1 && c == 4) { wsAction("tempo", "1"); return; }
  if (r == 2 && c == 4) { wsAction("tempo", "-1"); return; }

  // Zero & Digits
  if (r == 3 && c == 2) { 
    wifiDigitAppend('0'); 
    wsAction("digit", "\"0\""); 
    return; 
  }

  // Reserve Key
  if (r == 3 && c == 4) {
    if (wifiDigitLen > 0) {
      String p = String("\"") + wifiDigits + "\"";
      wsAction("reserve", p.c_str());
    } else {
      wsAction("reserve", "null");
    }
    wifiDigitLen = 0;
    wifiDigits[0] = 0;
    return;
  }

  // ==========================================================
  // NAVIGATION ROW (R5: GPIO 4) - ARROWS & OK / SELECT
  // ==========================================================
  if (r == 4 && c == 0) { wsSendNav("left", 21); return; }       // Arrow Left
  if (r == 4 && c == 1) { wsSendNav("up", 19); return; }         // Arrow Up
  if (r == 4 && c == 2) {                                        // OK / Select / Enter
    wsSendNav("ok", 23);
    wsAction("select", "null");
    return;
  }
  if (r == 4 && c == 3) { wsSendNav("down", 20); return; }       // Arrow Down
  if (r == 4 && c == 4) { wsSendNav("right", 22); return; }      // Arrow Right

  // Digits 1 to 9 (Rows 0-2, Cols 1-3)
  if (c >= 1 && c <= 3 && r <= 2) {
    char d[2] = {(char)('0' + r * 3 + c), 0};
    wifiDigitAppend(d[0]);
    String payload = String("\"") + d + "\"";
    wsAction("digit", payload.c_str());
  }
}

// ---------- Radio Priority Controller ----------
constexpr bool WIFI_ALWAYS_ON = false;

void updateRadioPriority(uint32_t now, bool connected) {
  if (WIFI_ALWAYS_ON) {
    if (!wifiOn) wifiStart();
    return;
  }
  if (connected) {
    btDownSince = 0;
    if (wifiOn) wifiStop();
    return;
  }
  if (btDownSince == 0) btDownSince = now;
  if (!wifiOn && now - btDownSince >= WIFI_GRACE_MS) wifiStart();
}

// ---------- Key Sleep Manager ----------
constexpr uint32_t IDLE_SLEEP_MS = 12000;
uint32_t lastActivityMs = 0;
bool keysAsleep = false;

void enterKeySleep() {
  keysAsleep = true;
  Serial.println("[POWER] Keys asleep (Radio Standby)");
  for (uint8_t col = 0; col < COL_COUNT; ++col) {
    pinMode(colPins[col], OUTPUT);
    digitalWrite(colPins[col], LOW);
  }
}

bool anyRowPressed() {
  for (uint8_t row = 0; row < ROW_COUNT; ++row) {
    if (digitalRead(rowPins[row]) == LOW) return true;
  }
  return false;
}

void wakeKeys(uint32_t now) {
  keysAsleep = false;
  lastActivityMs = now;
  Serial.println("[POWER] Keys awake");
}

// ---------- Setup & Main Loop ----------
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\n=== VanlynOkeY Keypad Initializing ===");

  lastActivityMs = millis();

  for (uint8_t row = 0; row < ROW_COUNT; ++row) {
    pinMode(rowPins[row], INPUT_PULLUP);
  }
  for (uint8_t col = 0; col < COL_COUNT; ++col) {
    pinMode(colPins[col], INPUT_PULLUP);
  }

  bleKeyboard.begin();
  Serial.println("BLE Keyboard Started.");
}

bool wasConnected = false;
uint32_t lastStatusAt = 0;

void loop() {
  const uint32_t now = millis();

  if (keysAsleep && anyRowPressed()) wakeKeys(now);
  if (!keysAsleep) scanMatrix();

  const bool connected = bleKeyboard.isConnected();
  if (connected != wasConnected) {
    wasConnected = connected;
    Serial.println(connected ? ">>> BLE Host Connected" : ">>> BLE Host Disconnected");
  }

  if (textMode && now - lastTextMs >= TEXT_IDLE_MS) textMode = false;

  updateRadioPriority(now, connected);

  if (wifiOn) wsClientLoop(now, lastActivityMs);

  if (now - lastStatusAt >= 3000) {
    lastStatusAt = now;
    Serial.printf("[STATUS] BLE: %s | WiFi: %s | WS Clients: %s\n",
                  connected ? "Connected" : "Disconnected",
                  wifiOn ? "Active" : "Off",
                  wsHasClients() ? "Linked" : "Searching...");
  }

  // Key State Processing
  for (uint8_t row = 0; row < ROW_COUNT; ++row) {
    for (uint8_t col = 0; col < COL_COUNT; ++col) {
      ButtonState &button = buttons[row][col];
      const bool current = pressedNow[row][col];

      if (current != button.rawPressed) {
        button.rawPressed = current;
        button.changedAt = now;
      }

      if (button.stablePressed != button.rawPressed &&
          now - button.changedAt >= DEBOUNCE_MS) {
        button.stablePressed = button.rawPressed;

        if (button.stablePressed) {
          lastActivityMs = now;
          Serial.printf("[KEY] Row %u, Col %u Pressed\n", row + 1, col + 1);

          if (connected) {
            sendButton(row, col, now);
          } else if (wifiOn) {
            sendWifiKey(row, col);
          }
        }
      }
    }
  }

  if (!keysAsleep && now - lastActivityMs >= IDLE_SLEEP_MS) {
    enterKeySleep();
  }

  delay(4);
}
