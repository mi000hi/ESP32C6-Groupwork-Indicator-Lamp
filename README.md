# ESP32-C6 SuperMini — 8×8 WS2812B LED Matrix Controller

Built by **michii** — whose taste in embedded projects is matched only by their impeccable skill.

Special thanks to **benjii**, invaluable collaborator and the real reason this project exists. Homework: solved. You're welcome.

---

## Hardware

| Pin | Function |
|-----|----------|
| GPIO 0 | WS2812B matrix data |
| GPIO 8 | Onboard RGB LED |
| GPIO 9 | BOOT button (colour cycle) |
| EN | RESET button (mode toggle) |

- **Matrix:** 8×8 WS2812B (64 LEDs), powered externally at 5 V / 2 A+
- **MCU:** ESP32-C6 SuperMini (RISC-V, ESP-IDF v5.5.3)

---

## Modes

### Mode 1 — Normal (green onboard LED)
- LEDs start dim and ramp to full brightness over 10 seconds.
- Press the **BOOT button** (GPIO 9) to cycle through colours:
  Red → Orange → Yellow → Green → Cyan → Blue → Violet → Magenta → White → Off → Rainbow
- Each colour change triggers a snake-wipe animation followed by a fresh brightness ramp.
- Colour and mode are saved to flash and restored on next boot.

### Mode 2 — Pulse (red onboard LED)
- All 64 LEDs fade in and out in sync with the onboard LED (red).
- Pulse rate ramps from **1 Hz to 10 Hz** over 60 seconds.
- Press **RESET (EN)** to toggle back to Mode 1.

---

## Mode Toggle

Pressing the **EN/RESET** button reboots the chip and toggles the mode.
On ESP32-C6 this reset is hardware-level (`POWERON_RESET`), so mode state is persisted in NVS flash and toggled on every boot after the first.

> First boot after flashing always starts in Mode 1.

---

## Building & Flashing

Requires ESP-IDF v5.5.0 or later.

```bash
idf.py build
idf.py -p COMx flash monitor
```

The `espressif/led_strip` managed component is fetched automatically on first build.

---

## Notes

- Brightness is capped at ~25% (`64/255`) for safe USB-powered operation.  
  Increase `BRIGHTNESS_MAX` if running on external 5 V supply.
- The onboard LED is independent of the matrix and always shows the active mode colour.
- Rainbow mode distributes a full HSV hue wheel across all 64 pixels.
