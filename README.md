# PackSentinel - Smart IoT Backpack

BMS Institute of Technology and Management, Dept. of AIML - Mini Project BAI506 (2026-27)

**Team:** Manish K.V (1BY24AI078), Billava Nishka Gopal (1TD24AI048), Prateek N.S (1TD24AI132), S. Tejasvi (1TD24AI154)
**Guide:** Dr. Vani Krishnaswamy

## About
PackSentinel is an ESP32-based smart backpack that detects theft attempts, warns of
water exposure, and logs events. The anti-theft alarm only works when the bag is
ARMED, so the owner can open and carry the bag without false alarms.

## Hardware
| Component | Purpose | ESP32 pins |
|---|---|---|
| ESP32 DevKit | Controller | - |
| MPU6050 | Movement detection (I2C) | SDA 21, SCL 22 |
| RC522 RFID | Arm/disarm with a tag (SPI) | SS 5, SCK 18, MOSI 23, MISO 19, RST 13 |
| Reed switch + magnet | Zip open detection | GPIO 14 and GND |
| Water sensor | Moisture alert (analog) | AO 34, VCC 25 |
| Push button | Manual arm/disarm | GPIO 4 and GND |
| Buzzer (active) | Audible alert | GPIO 26 |
| LED + 220 ohm | Status indicator | GPIO 27 |
| NEO-6M GPS (optional) | Location | TX to 16, RX to 17 |

## How it works
States: DISARMED -> ARMING (5 s) -> ARMED -> ENTRY_DELAY (10 s) -> ALARM.
- DISARMED: zip and movement are only logged, no alerts.
- ARMED: movement or zip opening starts the entry delay. Tap the RFID tag, press the
  button, or use the phone page to disarm before the alarm sounds.
- Water alert is always active.
- Events are logged to a CSV file on the ESP32.

## Build and upload
1. Install VS Code and the PlatformIO IDE extension.
2. Open this folder, then click Build and Upload (hold the BOOT button if upload stalls).
3. Open the Serial Monitor at 115200 baud.
4. Tap your RFID tag once, copy the printed ID into `OWNER_UID` in `src/main.cpp`, re-upload.
5. Tune `WATER_THRESHOLD` and `WET_IS_HIGH` for your water sensor.

## Phone interface
Connect to the WiFi `PackSentinel` and open `http://192.168.4.1`
(arm/disarm, status, checklist, event history, CSV download).
Change the WiFi password in `src/main.cpp` before real use.

## Status
Working: movement, zip, water, RFID, button, buzzer, LED, phone page, logging.
In progress: GPS integration, data analysis (Python), mounting in the bag.
