#include <BleKeyboard.h>
#include <BLEDevice.h>
#include <WiFi.h>
#include <string.h>

// Base: Ralph25 (gumagana sa board). Dinagdagan ng multi-tap, WiFi hotspot, at keymap ng VanlynOkeY.
BleKeyboard bleKeyboard("VanlynOkeY Keypad", "Jovanie and Eddielyn", 100);

// ---------- WiFi hotspot ----------
const char* AP_SSID = "VanlynOkeYSpot";
const char* AP_PASS = "VanlynOkeY2026";

// ---------- Matrix ----------
constexpr uint8_t ROW_COUNT = 5;
constexpr uint8_t COL_COUNT = 5;
constexpr uint32_t DEBOUNCE_MS = 30;
constexpr uint32_t TAP_TIMEOUT_MS = 700;

const uint8_t rowPins[ROW_COUNT] = {0, 1, 2, 3, 4};  // GPIO00-04: input (pull-up)
const uint8_t colPins[COL_COUNT] = {5, 6, 7, 8, 9};  // GPIO05-09: output (scanned)

// ---------- Placeholder HID codes (F13-F15) ----------
const uint8_t HID_F13 = 0x68;  // BGV
const uint8_t HID_F14 = 0x69;  // Melody
const uint8_t HID_F15 = 0x6A;  // Reserve

// ---------- Key definitions ----------
enum Kind : uint8_t { NONE, MEDIA, KEY, TAP, ENTER_DEL };

struct Action {
  Kind kind;
  const uint8_t* media;  // KEY_MEDIA_* (kapag MEDIA)
  uint8_t key;           // HID key code (kapag KEY)
  const char* chars;     // multi-tap cycle (kapag TAP)
};

#define NA          {NONE, nullptr, 0, nullptr}
#define MEDIA_K(m)  {MEDIA, (m), 0, nullptr}
#define HID_K(k)    {KEY, nullptr, (k), nullptr}
#define TAPS(s)     {TAP, nullptr, 0, (s)}
#define ENTER_K     {ENTER_DEL, nullptr, 0, nullptr}

// Row = GPIO00-04, Column = GPIO05-09
const Action KEYMAP[ROW_COUNT][COL_COUNT] = {
  // R1 (GPIO00)
  { HID_K(HID_F13), TAPS("1ABC"), TAPS("2DEF"), TAPS("3GHI"), HID_K(HID_F14) },
  // R2 (GPIO01)
  { MEDIA_K(KEY_MEDIA_VOLUME_UP), TAPS("4JKL"), TAPS("5MNO"), TAPS("6PQR"), HID_K(KEY_F6) },
  // R3 (GPIO02)
  { MEDIA_K(KEY_MEDIA_VOLUME_DOWN), TAPS("7STU"), TAPS("8VWX"), TAPS("9YZ"), HID_K(KEY_F5) },
  // R4 (GPIO03)
  { MEDIA_K(KEY_MEDIA_NEXT_TRACK), MEDIA_K(KEY_MEDIA_STOP), TAPS("0 "),
    MEDIA_K(KEY_MEDIA_PLAY_PAUSE), HID_K(HID_F15) },
  // R5 (GPIO04)
  { HID_K(KEY_LEFT_ARROW), HID_K(KEY_UP_ARROW), ENTER_K,
    HID_K(KEY_DOWN_ARROW), HID_K(KEY_RIGHT_ARROW) },
};

// ---------- Sending (press + releaseAll na may delay, gaya ng gumaganang base) ----------
void sendCode(uint8_t code, bool shift = false) {
  bleKeyboard.releaseAll();
  delay(20);
  if (shift) bleKeyboard.press(KEY_LEFT_SHIFT);
  bleKeyboard.press(code);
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

// Ina-map ang ASCII sa tamang HID keycode (hindi raw ASCII value)
void sendChar(char c) {
  if (c == ' ')                       { sendCode(0x2C); return; }        // Space
  if (c == '0')                       { sendCode(0x27); return; }        // 0
  if (c >= '1' && c <= '9')           { sendCode(0x1E + (c - '1')); return; }
  if (c >= 'A' && c <= 'Z')           { sendCode(0x04 + (c - 'A'), true); return; }
  if (c >= 'a' && c <= 'z')           { sendCode(0x04 + (c - 'a')); return; }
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

// Number-first multi-tap: 1 -> A -> B -> C
void handleTap(const Action& a, uint8_t r, uint8_t c, uint32_t now) {
  if (isSameTapKey(r, c, now)) {
    sendCode(KEY_BACKSPACE);          // burahin ang naunang character
    tap.count++;
  } else {
    tap.count = 1;
    tap.row = r;
    tap.col = c;
  }
  tap.lastMs = now;

  size_t len = strlen(a.chars);
  sendChar(a.chars[(tap.count - 1) % len]);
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

void sendButton(uint8_t r, uint8_t c, uint32_t now) {
  const Action& a = KEYMAP[r][c];
  switch (a.kind) {
    case MEDIA:     resetTap(); sendMedia(a.media); break;
    case KEY:       resetTap(); sendCode(a.key); break;
    case TAP:       handleTap(a, r, c, now); break;
    case ENTER_DEL: handleEnterDel(r, c, now); break;
    default:        break;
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

void setup() {
  Serial.begin(115200);
  delay(1000);

  for (uint8_t row = 0; row < ROW_COUNT; ++row) {
    pinMode(rowPins[row], INPUT_PULLUP);
  }
  for (uint8_t col = 0; col < COL_COUNT; ++col) {
    pinMode(colPins[col], INPUT_PULLUP);
  }

  // WiFi hotspot (tumatakbo kasabay ng BLE)
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);
  WiFi.softAP(AP_SSID, AP_PASS, 6, false, 4);

  bleKeyboard.begin();

  Serial.print("Bluetooth MAC: ");
  Serial.println(BLEDevice::getAddress().toString().c_str());
  Serial.print("WiFi AP IP: ");
  Serial.println(WiFi.softAPIP());
}

void loop() {
  scanMatrix();
  const uint32_t now = millis();
  const bool connected = bleKeyboard.isConnected();

  if (connected != wasConnected) {
    wasConnected = connected;
    Serial.println(connected ? "BLE connected" : "BLE disconnected");
  }

  if (now - lastStatusAt >= 2000) {
    lastStatusAt = now;
    Serial.printf("BLE status: %s\n", connected ? "connected" : "not connected");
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
        if (button.stablePressed) {
          Serial.printf("Button: row %u, column %u; BLE %s\n",
                        row + 1, col + 1, connected ? "connected" : "not connected");
          if (connected) {
            sendButton(row, col, now);
          }
        }
      }
    }
  }

  delay(5);
}
