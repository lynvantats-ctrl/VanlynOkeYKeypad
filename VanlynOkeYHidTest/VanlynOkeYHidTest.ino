// HID test: nagpapadala ng "A" bawat 3 segundo kapag naka-connect.
// Walang kinalaman sa keypad matrix. Kung walang lumalabas sa phone/TV,
// problema ito sa Bluetooth pairing o HID, hindi sa wiring.
#include <BleKeyboard.h>

BleKeyboard bleKeyboard("VanlynOkeY Keypad", "Jovanie and Eddielyn", 100);

void setup() {
  bleKeyboard.begin();
}

void loop() {
  static uint32_t lastSend = 0;
  if (bleKeyboard.isConnected() && millis() - lastSend >= 3000) {
    lastSend = millis();
    bleKeyboard.print("A");
  }
  delay(10);
}
