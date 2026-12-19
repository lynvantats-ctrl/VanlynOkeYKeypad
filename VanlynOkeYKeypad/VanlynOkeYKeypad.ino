#include <BleKeyboard.h>
#include <WiFi.h>
#include <string.h>

BleKeyboard bleKeyboard("VanlynOkeY Keypad", "Jovanie and Eddielyn", 100);

// ---------- WiFi hotspot ----------
const char* AP_SSID = "VanlynOkeYSpot";
const char* AP_PASS = "VanlynOkeY2026";

// ---------- Wiring ----------
const uint8_t ROW_PINS[5] = {0, 1, 2, 3, 4};   // GPIO00-GPIO04, outputs
const uint8_t COL_PINS[5] = {5, 6, 7, 8, 9};   // GPIO05-GPIO09, inputs (pull-up)

// ---------- Timing ----------
const uint32_t TAP_TIMEOUT_MS = 700;
const uint32_t DEBOUNCE_MS    = 20;

// ---------- HID codes na wala sa library (placeholder) ----------
const uint8_t HID_F13 = 0x68;   // BGV
const uint8_t HID_F14 = 0x69;   // Melody
const uint8_t HID_F15 = 0x6A;   // Reserve

// ---------- Key definitions ----------
enum Kind : uint8_t { NONE, MEDIA, KEY, TAP, ENTER_DEL };
enum Media : uint8_t { M_VOL_UP, M_VOL_DOWN, M_NEXT, M_PLAY_PAUSE, M_STOP };

struct Action {
  Kind kind;
  uint8_t code;        // Media ID o HID key code
  const char* chars;   // Multi-tap cycle (unang character ang numero)
};

#define NA {NONE, 0, nullptr}

// Row = GPIO00-04, Column = GPIO05-09
const Action KEYMAP[5][5] = {
  // R1 (GPIO00)
  { {KEY, HID_F13, nullptr}, {TAP, 0, "1ABC"}, {TAP, 0, "2DEF"}, {TAP, 0, "3GHI"}, {KEY, HID_F14, nullptr} },
  // R2 (GPIO01)
  { {MEDIA, M_VOL_UP, nullptr}, {TAP, 0, "4JKL"}, {TAP, 0, "5MNO"}, {TAP, 0, "6PQR"}, {KEY, KEY_F6, nullptr} },
  // R3 (GPIO02)
  { {MEDIA, M_VOL_DOWN, nullptr}, {TAP, 0, "7STU"}, {TAP, 0, "8VWX"}, {TAP, 0, "9YZ"}, {KEY, KEY_F5, nullptr} },
  // R4 (GPIO03)
  { {MEDIA, M_NEXT, nullptr}, {MEDIA, M_STOP, nullptr}, {TAP, 0, "0 "},
    {MEDIA, M_PLAY_PAUSE, nullptr}, {KEY, HID_F15, nullptr} },
  // R5 (GPIO04)
  { {KEY, KEY_LEFT_ARROW, nullptr}, {KEY, KEY_UP_ARROW, nullptr}, {ENTER_DEL, 0, nullptr},
    {KEY, KEY_DOWN_ARROW, nullptr}, {KEY, KEY_RIGHT_ARROW, nullptr} },
};

// ---------- Multi-tap state ----------
int8_t   tapRow = -1, tapCol = -1;
uint16_t tapCount = 0;
uint32_t lastTapMs = 0;

// ---------- Debounce state ----------
bool     rawState[5][5];
bool     stableState[5][5];
uint32_t lastChangeMs[5][5];

void sendMedia(uint8_t m) {
  switch (m) {
    case M_VOL_UP:     bleKeyboard.write(KEY_MEDIA_VOLUME_UP); break;
    case M_VOL_DOWN:   bleKeyboard.write(KEY_MEDIA_VOLUME_DOWN); break;
    case M_NEXT:       bleKeyboard.write(KEY_MEDIA_NEXT_TRACK); break;
    case M_PLAY_PAUSE: bleKeyboard.write(KEY_MEDIA_PLAY_PAUSE); break;
    case M_STOP:       bleKeyboard.write(KEY_MEDIA_STOP); break;
  }
}

void resetTap() {
  tapRow = -1;
  tapCol = -1;
  tapCount = 0;
}

bool isSameTapKey(uint8_t r, uint8_t c, uint32_t now) {
  return (r == tapRow && c == tapCol && (now - lastTapMs) < TAP_TIMEOUT_MS);
}

// Number-first multi-tap: 1 → A → B → C
void handleTap(const Action& a, uint8_t r, uint8_t c, uint32_t now) {
  if (isSameTapKey(r, c, now)) {
    bleKeyboard.write(KEY_BACKSPACE);   // burahin ang naunang character
    tapCount++;
  } else {
    tapCount = 1;
    tapRow = r;
    tapCol = c;
  }
  lastTapMs = now;

  size_t len = strlen(a.chars);
  bleKeyboard.write((uint8_t)a.chars[(tapCount - 1) % len]);
}

// OK/Select: unang pindot = Enter, sunod-sunod = Backspace
void handleEnterDel(uint8_t r, uint8_t c, uint32_t now) {
  if (isSameTapKey(r, c, now)) {
    tapCount++;
    bleKeyboard.write(KEY_BACKSPACE);
  } else {
    tapCount = 1;
    tapRow = r;
    tapCol = c;
    bleKeyboard.write(KEY_RETURN);
  }
  lastTapMs = now;
}

void onPress(uint8_t r, uint8_t c, uint32_t now) {
  const Action& a = KEYMAP[r][c];
  if (!bleKeyboard.isConnected()) return;

  switch (a.kind) {
    case MEDIA:
      sendMedia(a.code);
      resetTap();
      break;
    case KEY:
      bleKeyboard.write(a.code);
      resetTap();
      break;
    case TAP:
      handleTap(a, r, c, now);
      break;
    case ENTER_DEL:
      handleEnterDel(r, c, now);
      break;
    default:
      break;
  }
}

void setup() {
  Serial.begin(115200);
  delay(1500);
  Serial.println("VanlynOkeYKeypad debug start");
  for (uint8_t r = 0; r < 5; r++) {
    pinMode(ROW_PINS[r], OUTPUT);
    digitalWrite(ROW_PINS[r], HIGH);
  }
  for (uint8_t c = 0; c < 5; c++) {
    pinMode(COL_PINS[c], INPUT_PULLUP);
  }

  // WiFi hotspot: channel 6, hindi nakatago, max 4 clients
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);
  WiFi.softAP(AP_SSID, AP_PASS, 6, false, 4);

  // Bluetooth HID: tumatakbo nang sabay sa hotspot
  bleKeyboard.begin();
}

void loop() {
  uint32_t now = millis();
  static uint32_t lastBeat = 0;
  if (now - lastBeat >= 2000) {
    lastBeat = now;
    Serial.printf("alive connected=%d\n", (int)bleKeyboard.isConnected());
  }

  for (uint8_t r = 0; r < 5; r++) {
    digitalWrite(ROW_PINS[r], LOW);
    delayMicroseconds(5);

    for (uint8_t c = 0; c < 5; c++) {
      bool pressed = (digitalRead(COL_PINS[c]) == LOW);

      if (pressed != rawState[r][c]) {
        rawState[r][c] = pressed;
        lastChangeMs[r][c] = now;
      }

      if (pressed != stableState[r][c] && (now - lastChangeMs[r][c]) >= DEBOUNCE_MS) {
        stableState[r][c] = pressed;
        if (pressed) Serial.printf("PRESS r=%d c=%d connected=%d\n", r, c, (int)bleKeyboard.isConnected());
        if (pressed) {
          onPress(r, c, now);
        }
      }
    }

    digitalWrite(ROW_PINS[r], HIGH);
  }

  delay(1);
}
