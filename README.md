# ESP32 Firmware

Open `SmartParking.ino` with Arduino IDE. Select the appropriate ESP32 board and port, then upload.

The sketch creates a Wi-Fi access point:
- SSID: `SmartParking-Setup`
- Password: `12345678`
- Dashboard: `http://192.168.4.1`

The pin assignments are defined at the top of the sketch. Check your actual wiring before powering the circuit. The HC-SR04 ECHO output may be 5 V; use an appropriate voltage divider before connecting it to an ESP32 GPIO.
