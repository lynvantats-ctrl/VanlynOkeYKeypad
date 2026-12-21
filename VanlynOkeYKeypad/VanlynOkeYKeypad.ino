// VanlynOkeY Keypad v2
// - BLE HID priority (NimBLE, build flag -DUSE_NIMBLE)
// - WiFi hotspot fallback: naka-on kapag walang Bluetooth host
// - WiFi mode: WebSocket client papunta sa SongHub (192.168.4.2-10 : 48083)

#include <BleKeyboard.h>
#include <WiFi.h>
#include <esp_system.h>
#include "mbedtls/base64.h"
#include <string.h>

BleKeyboard bleKeyboard("VanlynOkeY Keypad", "Jovanie and Eddielyn", 100);

// ---------- WiFi hotspot (fallback) ----------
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

// ---------- Function keys (BLE) ----------
const uint8_t BGV_KEY = KEY_F1;
const uint8_t MELODY_KEY = KEY_F7;
const uint8_t RESERVE_KEY = KEY_F3;

// ---------- Key definitions ----------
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

const KeyAction KEYMAP[ROW_COUNT][COL_COUNT] = {
  // R1
  { HID_K(BGV_KEY), TAPS("1ABC"), TAPS("2DEF"), TAPS("3GHI"), HID_K(MELODY_KEY) },
  // R2
  { MEDIA_K(KEY_MEDIA_VOLUME_UP), TAPS("4JKL"), TAPS("5MNO"), TAPS("6PQR"), HID_K(KEY_F6) },
  // R3
  { MEDIA_K(KEY_MEDIA_VOLUME_DOWN), TAPS("7STU"), TAPS("8VWX"), TAPS("9YZ"), HID_K(KEY_F5) },
  // R4
  { MEDIA_K(KEY_MEDIA_NEXT_TRACK), STOP_K, TAPS("0 "),
    MEDIA_K(KEY_MEDIA_PLAY_PAUSE), HID_K(RESERVE_KEY) },
  // R5
  { HID_K(KEY_LEFT_ARROW), HID_K(KEY_UP_ARROW), ENTER_K,
    HID_K(KEY_DOWN_ARROW), HID_K(KEY_RIGHT_ARROW) },
};

// ---------- BLE sending ----------
void sendCode(uint8_t code, bool shift = false) {
  bleKeyboard.releaseAll();
  delay(20);
  if (shift) bleKeyboard.press(KEY_LEFT_SHIFT);
  // Raw HID code +136 para dumiretso sa library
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
  bleKeyboard.release(m);        // FIX: tahasang i-release ang media key
  bleKeyboard.releaseAll();
  delay(40);
}

void sendChar(char c) {
  if (c == ' ')             { sendCode(0x2C); return; }
  if (c == '0')             { sendCode(0x27); return; }
  if (c >= '1' && c <= '9') { sendCode(0x1E + (c - '1')); return; }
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

// ---------- Text mode ----------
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

// =====================================================================
// WiFi mode: keypad ay WebSocket CLIENT ng SongHub (Remote Broadcasting)
// =====================================================================
constexpr uint16_t SONGHUB_PORT = 48083;
constexpr uint8_t  WS_FIRST_HOST = 2;
constexpr uint8_t  WS_LAST_HOST = 10;
constexpr uint8_t  WS_SLOTS = WS_LAST_HOST - WS_FIRST_HOST + 1;
constexpr size_t   WS_RX_MAX = 512;

// Pumili ng EISANG mode. Tingnan ang Serial log kung alin ang gumagana.
enum VolMode : uint8_t { VOL_STEP, VOL_ABSOLUTE, VOL_SB_ABSOLUTE };
constexpr VolMode WS_VOLUME_MODE = VOL_STEP;
// VOL_STEP  -> {"action":"vol_up"/"vol_down","payload":null}
// VOL_ABSOLUTE -> {"action":"volume","payload":<0-100>}
// VOL_SB_ABSOLUTE -> {"action":"sb_volume","payload":<0-100>}
constexpr int VOL_STEP_SIZE = 5;

int wifiVolume = 50;

int clampVol(int v) { return v < 0 ? 0 : (v > 100 ? 100 : v); }

struct WsSlot {
  WiFiClient client;
  uint8_t rx[WS_RX_MAX];
  size_t rxLen = 0;
};
WsSlot wsSlots[WS_SLOTS];
uint8_t nextWsHost = 0;
uint32_t nextWsAttemptMs = 0;

bool wsHasClients() {
  for (uint8_t i = 0; i < WS_SLOTS; ++i) {
    if (wsSlots[i].client.connected()) return true;
  }
  return false;
}

// Nagpapadala ng frame na naka-mask (required sa client -> server)
void wsWriteFrame(WiFiClient& c, uint8_t opcode, const uint8_t* data, size_t len) {
  uint8_t hdr[14];
  size_t hl = 0;
  hdr[hl++] = 0x80 | opcode;                  // FIN + opcode
  if (len < 126) {
    hdr[hl++] = 0x80 | (uint8_t)len;
  } else {
    hdr[hl++] = 0x80 | 126;
    hdr[hl++] = (len >> 8) & 0xFF;
    hdr[hl++] = len & 0xFF;
  }
  uint8_t mask[4];
  for (uint8_t k = 0; k < 4; ++k) mask[k] = esp_random() & 0xFF;
  memcpy(hdr + hl, mask, 4);
  hl += 4;
  c.write(hdr, hl);

  uint8_t buf[128];
  for (size_t off = 0; off < len; off += sizeof(buf)) {
    size_t n = (len - off < sizeof(buf)) ? (len - off) : sizeof(buf);
    for (size_t k = 0; k < n; ++k) {
      buf[k] = data[off + k] ^ mask[(off + k) & 3];
    }
    c.write(buf, n);
  }
}

void wsSendText(const String& msg) {
  for (uint8_t i = 0; i < WS_SLOTS; ++i) {
    if (wsSlots[i].client.connected()) {
      wsWriteFrame(wsSlots[i].client, 0x1, (const uint8_t*)msg.c_str(), msg.length());
    }
  }
}

// Kumonekta sa ws://192.168.4.<host>:<port> at mag-handshake
bool wsConnect(uint8_t host, WsSlot& s) {
  IPAddress ip(192, 168, 4, host);
  WiFiClient& c = s.client;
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
  while (c.connected() && millis() - start < 800) {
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
  c.setNoDelay(true);
  s.rxLen = 0;
  return true;
}

// Kumuha ng numero pagkatapos ng ':' na sumusunod sa 'from'
bool parseNumAfterColon(const char* from, int& out) {
  const char* p = strchr(from, ':');
  if (!p) return false;
  p++;
  while (*p == ' ' || *p == '"') p++;
  if (*p < '0' || *p > '9') return false;
  out = atoi(p);
  return true;
}

// Pinoproseso ang text message galing sa SongHub
void wsHandleText(const uint8_t* data, size_t n) {
  char tmp[256];
  size_t m = (n < sizeof(tmp) - 1) ? n : sizeof(tmp) - 1;
  memcpy(tmp, data, m);
  tmp[m] = 0;
  Serial.printf("WS RECV: %s\n", tmp);

  const char* k = strstr(tmp, "\"volume\"");
  int v = 0;
  if (k && parseNumAfterColon(k + 8, v) && v >= 0 && v <= 100) {
    wifiVolume = v;
    Serial.printf("VOLUME SYNC: %d\n", v);
  }
}

// Binabasa ang incoming data at pinoproseso ang kumpletong frames
void wsPollSlot(WsSlot& s) {
  WiFiClient& c = s.client;
  while (c.available() && s.rxLen < sizeof(s.rx)) {
    s.rx[s.rxLen++] = (uint8_t)c.read();
  }

  while (s.rxLen >= 2) {
    uint8_t opcode = s.rx[0] & 0x0F;
    size_t plen = s.rx[1] & 0x7F;
    size_t hl = 2;
    if (plen == 126) {
      if (s.rxLen < 4) break;
      plen = ((size_t)s.rx[2] << 8) | s.rx[3];
      hl = 4;
    } else if (plen == 127) {
      c.stop(); s.rxLen = 0; return;
    }
    if (hl + plen > sizeof(s.rx)) { c.stop(); s.rxLen = 0; return; }
    if (s.rxLen < hl + plen) break;          // kulang pa ang frame

    const uint8_t* payload = s.rx + hl;
    if (opcode == 0x1) {
      wsHandleText(payload, plen);
    } else if (opcode == 0x9) {
      wsWriteFrame(c, 0xA, payload, plen);   // ping -> pong
    } else if (opcode == 0x8) {
      c.stop(); s.rxLen = 0; return;         // close
    }

    size_t used = hl + plen;
    memmove(s.rx, s.rx + used, s.rxLen - used);
    s.rxLen -= used;
  }
}

// Hindi mag-a-attempt habang may pinipindot
void wsClientLoop(uint32_t now, uint32_t lastPressMs) {
  for (uint8_t i = 0; i < WS_SLOTS; ++i) {
    if (wsSlots[i].client.connected()) wsPollSlot(wsSlots[i]);
  }
  if (wsHasClients()) return;
  if (now - lastPressMs < 1000) return;
  if (now < nextWsAttemptMs) return;

  nextWsAttemptMs = now + 500;
  uint8_t i = nextWsHost;
  nextWsHost = (nextWsHost + 1) % WS_SLOTS;
  WsSlot& s = wsSlots[i];
  s.client.stop();
  if (wsConnect(WS_FIRST_HOST + i, s)) {
    Serial.printf("SongHub connected: 192.168.4.%u:%u\n", WS_FIRST_HOST + i, SONGHUB_PORT);
  }
}

// Format: {"action":"...","payload":...}
void wsAction(const char* action, const char* payloadJson) {
  String msg = String("{\"action\":\"") + action + "\",\"payload\":" + payloadJson + "}";
  Serial.printf("WS SEND: %s\n", msg.c_str());
  wsSendText(msg);
}

// Android KeyEvent codes: UP=19, DOWN=20, LEFT=21, RIGHT=22, CENTER/OK=23
// Isang kumpletong pindot = key_down + key_up
void wsSendAndroidKey(uint8_t code) {
  char p[8];
  snprintf(p, sizeof(p), "%u", code);
  wsAction("key_down", p);
  delay(10);
  wsAction("key_up", p);
}

// FIX: isang command lang bawat pindot (dati tatlo ang halo-halo)
void wsSendVolume(bool up) {
  wifiVolume = clampVol(wifiVolume + (up ? VOL_STEP_SIZE : -VOL_STEP_SIZE));

  if (WS_VOLUME_MODE == VOL_STEP) {
    wsAction(up ? "vol_up" : "vol_down", "null");
    return;
  }
  char buf[8];
  snprintf(buf, sizeof(buf), "%d", wifiVolume);
  wsAction(WS_VOLUME_MODE == VOL_ABSOLUTE ? "volume" : "sb_volume", buf);
}

// Digits para sa Reserve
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
  if (r == 3 && c == 4) {
    if (wifiDigitLen > 0) {
      char p[12];
      snprintf(p, sizeof(p), "\"%s\"", wifiDigits);
      wsAction("reserve", p);
    } else {
      wsAction("reserve", "null");
    }
    wifiDigitsClear();
    return;
  }

  // Navigation (R5)
  if (r == 4 && c == 0) { wsSendAndroidKey(21); return; }  // LEFT
  if (r == 4 && c == 1) { wsSendAndroidKey(19); return; }  // UP
  if (r == 4 && c == 2) { wsSendAndroidKey(23); return; }  // OK / Select
  if (r == 4 && c == 3) { wsSendAndroidKey(20); return; }  // DOWN
  if (r == 4 && c == 4) { wsSendAndroidKey(22); return; }  // RIGHT

  // Digits 1-9 (R1-R3, C2-C4)
  if (c >= 1 && c <= 3 && r <= 2) {
    char d = '0' + r * 3 + c;
    wifiDigitAppend(d);
    char p[4];
    snprintf(p, sizeof(p), "\"%c\"", d);
    wsAction("digit", p);
  }
}

// ---------- Radio priority ----------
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

// ---------- Key sleep ----------
constexpr uint32_t IDLE_SLEEP_MS = 10000;
constexpr uint8_t LED_PIN = 8;
constexpr bool LED_ACTIVE_LOW = true;
uint32_t lastActivityMs = 0;
bool keysAsleep = false;

void ledSet(bool on) {
  digitalWrite(LED_PIN, (on ^ LED_ACTIVE_LOW) ? HIGH : LOW);
}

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
    Serial.printf("BLE: %s | WiFi: %s | Vol: %d\n",
                  connected ? "connected" : "not connected",
                  wifiOn ? "on" : "off", wifiVolume);
  }

  for (uint8_t row = 0; row < ROW_COUNT; ++row) {
    for (uint8_t col = 0; col < COL_COUNT; ++col) {
      ButtonState& button = buttons[row][col];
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
