// VanlynOkeY Keypad
// - Number-first multi-tap (1 -> A -> B -> C, 0 -> Space)
// - BLE HID ang may priority (NimBLE, build flag -DUSE_NIMBLE)
// - WiFi hotspot ang fallback: naka-on kapag walang Bluetooth host,
//   naka-off kapag may konektadong Bluetooth host (hindi sabay sa iisang radyo)

#include <BleKeyboard.h>
#include <WiFi.h>
#include <esp_system.h>
#include "mbedtls/sha1.h"
#include "mbedtls/base64.h"
#include <string.h>

BleKeyboard bleKeyboard("VanlynOkeY Keypad", "Jovanie and Eddielyn", 100);

// ---------- WiFi hotspot (fallback) ----------
const char* AP_SSID = "VanlynOkeYSpot";
const char* AP_PASS = "VanlynOkeY2026";
constexpr uint32_t WIFI_GRACE_MS = 3000;   // hintay bago buksan ang WiFi pagkatapos mag-disconnect ang BLE

bool wifiOn = false;
uint32_t btDownSince = 0;

void wifiStart() {
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);
  WiFi.softAP(AP_SSID, AP_PASS, 6, false, 4);
  wifiOn = true;
  Serial.println("WiFi fallback ON");
}

void wifiStop() {
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  wifiOn = false;
  Serial.println("WiFi fallback OFF (BLE connected)");
}

// ---------- Matrix ----------
constexpr uint8_t ROW_COUNT = 5;
constexpr uint8_t COL_COUNT = 5;
constexpr uint32_t DEBOUNCE_MS = 30;
constexpr uint32_t TAP_TIMEOUT_MS = 700;

const uint8_t rowPins[ROW_COUNT] = {0, 1, 2, 3, 4};  // GPIO00-04: input (pull-up)
const uint8_t colPins[COL_COUNT] = {5, 6, 7, 8, 9};  // GPIO05-09: output (scanned)

// ---------- Function keys para sa BGV, Melody, Reserve ----------
// Android kilala lang ang F1-F12. Ang F13+ ay hindi umaabot sa app.
const uint8_t BGV_KEY = KEY_F1;      // BGV
const uint8_t MELODY_KEY = KEY_F7;   // Melody (F7: libre sa SongHub Controls, hindi Netflix)
const uint8_t RESERVE_KEY = KEY_F3;  // Reserve

// ---------- Key definitions ----------
enum Kind : uint8_t { K_NONE, K_MEDIA, K_KEY, K_TAP, K_ENTER_DEL, K_STOP_SMART };

struct KeyAction {
  Kind kind;
  const uint8_t* media;  // KEY_MEDIA_* (kapag K_MEDIA)
  uint8_t key;           // HID key code (kapag K_KEY)
  const char* chars;     // multi-tap cycle (kapag K_TAP)
};

#define MEDIA_K(m)  {K_MEDIA, (m), 0, nullptr}
#define HID_K(k)    {K_KEY, nullptr, (k), nullptr}
#define TAPS(s)     {K_TAP, nullptr, 0, (s)}
#define ENTER_K     {K_ENTER_DEL, nullptr, 0, nullptr}
#define STOP_K      {K_STOP_SMART, (KEY_MEDIA_STOP), 0, nullptr}

// Row = GPIO00-04, Column = GPIO05-09
const KeyAction KEYMAP[ROW_COUNT][COL_COUNT] = {
  // R1 (GPIO00)
  { HID_K(BGV_KEY), TAPS("1ABC"), TAPS("2DEF"), TAPS("3GHI"), HID_K(MELODY_KEY) },
  // R2 (GPIO01)
  { MEDIA_K(KEY_MEDIA_VOLUME_UP), TAPS("4JKL"), TAPS("5MNO"), TAPS("6PQR"), HID_K(KEY_F6) },
  // R3 (GPIO02)
  { MEDIA_K(KEY_MEDIA_VOLUME_DOWN), TAPS("7STU"), TAPS("8VWX"), TAPS("9YZ"), HID_K(KEY_F5) },
  // R4 (GPIO03)
  { MEDIA_K(KEY_MEDIA_NEXT_TRACK), STOP_K, TAPS("0 "),
    MEDIA_K(KEY_MEDIA_PLAY_PAUSE), HID_K(RESERVE_KEY) },
  // R5 (GPIO04)
  { HID_K(KEY_LEFT_ARROW), HID_K(KEY_UP_ARROW), ENTER_K,
    HID_K(KEY_DOWN_ARROW), HID_K(KEY_RIGHT_ARROW) },
};

// ---------- Sending (press + releaseAll na may delay) ----------
void sendCode(uint8_t code, bool shift = false) {
  bleKeyboard.releaseAll();
  delay(20);
  if (shift) bleKeyboard.press(KEY_LEFT_SHIFT);
  // press() na < 128 ay ASCII mapping sa library. Ang raw HID code ay +136 para dumiretso.
  bleKeyboard.press(code < 136 ? (uint8_t)(code + 136) : code);
  delay(40);
  bleKeyboard.releaseAll();
  delay(40);
}

void sendMedia(const uint8_t* m) {
  bleKeyboard.releaseAll();
  delay(20);
  bleKeyboard.press(m);
  delay(40);
  bleKeyboard.releaseAll();
  delay(40);
}

// ASCII -> tamang HID keycode
void sendChar(char c) {
  if (c == ' ')             { sendCode(0x2C); return; }                 // Space
  if (c == '0')             { sendCode(0x27); return; }                 // 0
  if (c >= '1' && c <= '9') { sendCode(0x1E + (c - '1')); return; }     // 1-9
  if (c >= 'A' && c <= 'Z') { sendCode(0x04 + (c - 'A'), true); return; }
  if (c >= 'a' && c <= 'z') { sendCode(0x04 + (c - 'a')); return; }
}

// ---------- Multi-tap ----------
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

// Number-first: 1 -> A -> B -> C
void handleTap(const char* chars, uint8_t r, uint8_t c, uint32_t now) {
  if (isSameTapKey(r, c, now)) {
    sendCode(KEY_BACKSPACE);             // burahin ang naunang character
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

// OK/Select: unang pindot = Enter, sunod-sunod = Backspace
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

// ---------- Text mode (Stop = Backspace habang may text input) ----------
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
      textMode = false;                  // media key = tapos na ang text input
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
        sendCode(KEY_BACKSPACE);         // may search bar: Backspace
        lastTextMs = now;
      } else {
        resetTap();
        sendMedia(a.media);              // walang text input: Stop
      }
      break;
    default:
      break;
  }
}

// ---------- Matrix scan + debounce ----------
struct ButtonState {
  bool rawPressed = false;
  bool stablePressed = false;
  uint32_t changedAt = 0;
};

ButtonState buttons[ROW_COUNT][COL_COUNT];
bool pressedNow[ROW_COUNT][COL_COUNT];
bool wasConnected = false;
uint32_t lastStatusAt = 0;

void scanMatrix() {
  for (uint8_t col = 0; col < COL_COUNT; ++col) {
    digitalWrite(colPins[col], LOW);
    pinMode(colPins[col], OUTPUT);
    delayMicroseconds(30);

    for (uint8_t row = 0; row < ROW_COUNT; ++row) {
      pressedNow[row][col] = digitalRead(rowPins[row]) == LOW;
    }

    pinMode(colPins[col], INPUT_PULLUP);
  }
}

// ---------- WiFi mode: keypad ay WebSocket CLIENT ng SongHub (phone at Android TV) ----------
// Ang SongHub app ang server (Remote Broadcasting): ws://<IP ng device>:<port>
// Kumokonekta ang keypad sa 192.168.4.2 hanggang .10 sa port na ito.
constexpr uint16_t SONGHUB_PORT = 48083;   // dapat tumugma sa "Server Port" ng SongHub
constexpr uint8_t WS_FIRST_HOST = 2;
constexpr uint8_t WS_LAST_HOST = 10;
constexpr uint8_t WS_SLOTS = WS_LAST_HOST - WS_FIRST_HOST + 1;
constexpr uint32_t WS_RETRY_MS = 3000;

int wifiVolume = 50;  // tinatandaang level; nagsi-sync sa connect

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

// Kumonekta sa ws://192.168.4.<host>:<port> at mag-handshake
bool wsConnect(uint8_t host, WiFiClient& c) {
  IPAddress ip(192, 168, 4, host);
  if (!c.connect(ip, SONGHUB_PORT, 150)) return false;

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
  req += "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n";
  req += "Sec-WebSocket-Key: ";
  req += (const char*)keyB64;
  req += "\r\nSec-WebSocket-Version: 13\r\n\r\n";
  c.print(req);

  String status = "";
  uint32_t start = millis();
  while (c.connected() && millis() - start < 500) {
    if (!c.available()) { delay(1); continue; }
    String line = c.readStringUntil('\n');
    line.trim();
    if (status.length() == 0) status = line;
    if (line.length() == 0) break;          // blank line = tapos ang headers
  }
  if (status.indexOf(" 101") < 0) {
    c.stop();
    return false;
  }
  return true;
}

// ---------- Basahin ang mensahe ng SongHub para malaman ang aktwal na volume ----------
String wsRx = "";
void wsRxAppend(char ch) {
  if (ch == '{') wsRx = "";
  wsRx += ch;
  if (wsRx.length() > 512) wsRx = wsRx.substring(wsRx.length() - 256);
  if (ch == '}') Serial.printf("WS RECV: %s\n", wsRx.c_str());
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
    wsRx = "";
  }
}

// Hindi mag-a-attempt habang may pinipindot, para hindi ma-block ang scan ng keys.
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
  if (now - lastPressMs < 1000) return;    // may kakapindot lang, hintay muna
  if (now < nextWsAttemptMs) return;
  nextWsAttemptMs = now + 500;

  uint8_t i = nextWsHost;
  nextWsHost = (nextWsHost + 1) % WS_SLOTS;
  WsSlot& s = wsSlots[i];
  s.client.stop();
  if (wsConnect(WS_FIRST_HOST + i, s.client)) {
    Serial.printf("SongHub connected: 192.168.4.%u:%u\n", WS_FIRST_HOST + i, SONGHUB_PORT);
  }
}

// Text frame mula client: dapat naka-mask
void wsSendText(const String& msg) {
  size_t len = msg.length();
  for (uint8_t i = 0; i < WS_SLOTS; ++i) {
    WiFiClient& c = wsSlots[i].client;
    if (!c.connected()) continue;

    uint8_t mask[4];
    for (uint8_t k = 0; k < 4; ++k) mask[k] = esp_random() & 0xFF;

    uint8_t hdr[8];
    size_t hl = 0;
    hdr[hl++] = 0x81;                        // FIN + text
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

// Format ng SongHub: {"action":"...","payload":...}
// Navigation uses key_down/key_up with Android DPAD key-code payloads (19-23).
// Note: confirm support against the exact SongHub server build; this command
// path is prepared in the keypad, but a live server test is still required.
void wsAction(const char* action, const char* payloadJson) {
  String msg = String("{\"action\":\"") + action + "\",\"payload\":" + payloadJson + "}";
  Serial.printf("WS SEND: %s\n", msg.c_str());
  wsSendText(msg);
}

// SongHub navigation key commands.
// Android key codes: LEFT=21, UP=19, CENTER/OK=23, DOWN=20, RIGHT=22.
// Send a complete key press (down + up) for each physical button tap.
// The JSON envelope remains the SongHub format: {"action":"...","payload":...}.
void wsSendAndroidKey(uint8_t androidKeyCode) {
  char payload[8];
  snprintf(payload, sizeof(payload), "%u", androidKeyCode);
  wsAction("key_down", payload);
  delay(12);
  wsAction("key_up", payload);
}

// Absolute volume level ang gamit ng SongHub na "volume". Tinatandaan natin ang level at inaayos nang paunti-unti.
void wifiVolumeStep(int delta) {
  wifiVolume += delta;
  if (wifiVolume < 0) wifiVolume = 0;
  if (wifiVolume > 100) wifiVolume = 100;
  char buf[8];
  snprintf(buf, sizeof(buf), "%d", wifiVolume);
  wsAction("volume", buf);
}

// Naka-type na numero sa WiFi mode. Ipinapadala kasama ng Reserve bilang payload.
char wifiDigits[9] = "";
uint8_t wifiDigitLen = 0;
void wifiDigitAppend(char d) {
  if (wifiDigitLen < 8) {
    wifiDigits[wifiDigitLen++] = d;
    wifiDigits[wifiDigitLen] = 0;
  }
}

// Volume test: bawat pindot ay sumusubok ng susunod na candidate.
// 0 = vol_up/vol_down (walang payload), 1 = volume <level>, 2 = sb_volume <level>.
uint8_t volCand[2] = {0, 0};
void sendVolume(bool up) {
  uint8_t &idx = up ? volCand[0] : volCand[1];
  uint8_t i = idx % 3;
  idx = (idx + 1) % 3;
  wifiVolume += up ? 5 : -5;
  if (wifiVolume < 0) wifiVolume = 0;
  if (wifiVolume > 100) wifiVolume = 100;
  char buf[8];
  snprintf(buf, sizeof(buf), "%d", wifiVolume);
  if (i == 0) wsAction(up ? "vol_up" : "vol_down", "null");
  else if (i == 1) wsAction("volume", buf);
  else wsAction("sb_volume", buf);
}

void sendWifiKey(uint8_t r, uint8_t c) {
  if (r == 0 && c == 0) { wsAction("bgv", "null"); return; }
  if (r == 0 && c == 4) { wsAction("melody", "null"); return; }
  if (r == 3 && c == 3) { wsAction("play_pause", "null"); return; }
  if (r == 1 && c == 0) { sendVolume(true); return; }
  if (r == 2 && c == 0) { sendVolume(false); return; }
  if (r == 1 && c == 4) { wsAction("tempo", "1"); return; }
  if (r == 2 && c == 4) { wsAction("tempo", "-1"); return; }
  if (r == 3 && c == 0) { wsAction("next", "null"); return; }
  if (r == 3 && c == 1) { wsAction("stop", "null"); return; }
  if (r == 3 && c == 2) { wifiDigitAppend('0'); wsAction("digit", "\"0\""); return; }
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
  // Navigation row: dedicated Android key-down/key-up commands.
  if (r == 4 && c == 0) { wsSendAndroidKey(21); return; } // Arrow Left
  if (r == 4 && c == 1) { wsSendAndroidKey(19); return; } // Arrow Up
  if (r == 4 && c == 2) { wsSendAndroidKey(23); return; } // OK / Select
  if (r == 4 && c == 3) { wsSendAndroidKey(20); return; } // Arrow Down
  if (r == 4 && c == 4) { wsSendAndroidKey(22); return; } // Arrow Right
  if (c >= 1 && c <= 3 && r <= 2) {          // 1-9 sa R1-R3, C2-C4
    char d[2] = {(char)('0' + r * 3 + c), 0};
    wifiDigitAppend(d[0]);
    String payload = String("\"") + d + "\"";
    wsAction("digit", payload.c_str());
  }
}

// Test: kapag true, laging naka-on ang WiFi kahit may Bluetooth host (sabay na BLE at hotspot).
constexpr bool WIFI_ALWAYS_ON = false;

// Priority: BLE muna. WiFi lang kapag walang Bluetooth host.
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

// ---------- Key sleep (BLE at WiFi nananatiling on) ----------
constexpr uint32_t IDLE_SLEEP_MS = 10000;   // 10 segundo na walang pindot -> tulog ang keys
constexpr uint8_t LED_PIN = 8;              // onboard blue LED ng Super Mini
constexpr bool LED_ACTIVE_LOW = true;       // baligtarin kung kabaligtaran sa board mo
uint32_t lastActivityMs = 0;
bool keysAsleep = false;

void ledSet(bool on) {
  digitalWrite(LED_PIN, (on ^ LED_ACTIVE_LOW) ? HIGH : LOW);
}

// Habang tulog ang keys: hindi na nag-i-scan ng buong matrix.
// Lahat ng columns LOW, at rows lang ang binabantayan. Kapag may row na LOW, may pinindot.
void enterKeySleep() {
  keysAsleep = true;
  ledSet(false);
  Serial.println("Keys asleep (BLE/WiFi still on)");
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
  ledSet(true);
  Serial.println("Keys awake");
}

void setup() {
  Serial.begin(115200);
  delay(1000);

  pinMode(LED_PIN, OUTPUT);
  ledSet(true);
  lastActivityMs = millis();

  for (uint8_t row = 0; row < ROW_COUNT; ++row) {
    pinMode(rowPins[row], INPUT_PULLUP);
  }
  for (uint8_t col = 0; col < COL_COUNT; ++col) {
    pinMode(colPins[col], INPUT_PULLUP);
  }

  bleKeyboard.begin();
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

  if (textMode && now - lastTextMs >= TEXT_IDLE_MS) textMode = false;
  updateRadioPriority(now, connected);
  if (wifiOn) wsClientLoop(now, lastActivityMs);

  if (now - lastStatusAt >= 2000) {
    lastStatusAt = now;
    Serial.printf("BLE: %s | WiFi: %s\n",
                  connected ? "connected" : "not connected",
                  wifiOn ? "on" : "off");
  }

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
        if (button.stablePressed) lastActivityMs = now;
        if (button.stablePressed) {
          Serial.printf("Button: row %u, column %u\n", row + 1, col + 1);
          if (connected) {
            sendButton(row, col, now);
          } else if (wsHasClients()) {
            sendWifiKey(row, col);
          }
        }
      }
    }
  }

  if (!keysAsleep && now - lastActivityMs >= IDLE_SLEEP_MS) enterKeySleep();
  delay(5);
}
