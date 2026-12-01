# Waveshare ESP32-P4-WIFI6-Touch-LCD-7B

- Experimental. Build verified for ESP32-P4 rev3.x. Hardware operation is
  untested.
- Values from Waveshare's board description (`waveshare_boards`,
  `esp32_p4_wifi6_touch_lcd_7b`) and Espressif's `esp_lcd_ek79007` 2.0.2.
- Panel: EK79007, 1024x600, shown as it is (180 degrees with
  `CONFIG_PCSX_LCD_ROTATE_180`). Two DSI lanes at 1000 Mbit/s, DPI 52 MHz,
  porches 160/10/160 and 23/1/12 (60.4 Hz). Reset GPIO 33, backlight GPIO 32
  (on when low, as the board's inverted PWM), D-PHY supply LDO channel 3 at
  2.5 V.
  - Games fill the 4:3 area 800x600 at x 112; 240 lines scale 2.5 times. The
    menu is 512x300 at 2x.
  - Three 1024x600 frame buffers take 3.5 MiB of PSRAM.
  - The virtual pad keeps its 800x480 layout: the left column at the left
    edge, the right column at the right edge, MENU in the middle, all in the
    middle 480 rows.
- Touch: GT911 at 0x5D or 0x14 (INT is not wired; both are tried after a
  reset on GPIO 23), polled at 100 kHz.
- Speaker, I2C and SD card: the P4 Nano pins. The card is powered through
  LDO channel 4 and the GPIO 45 switch (low: on).
- PSRAM at 200 MHz, as Waveshare's examples (the other P4 boards use 250).
- Wi-Fi is off: the ESP32-C6 co-processor ships with ESP-Hosted 1.4, and the
  menu needs a 2.x slave. The USB port is not used.

| Function | P4 GPIO |
| --- | --- |
| I2C SDA / SCL | 7 / 8 |
| ES8311 MCLK / BCLK / WS / DOUT | 13 / 12 / 10 / 9 |
| Speaker enable | 53 |
| DSI reset / backlight | 33 / 32 |
| Touch reset | 23 |
| SD D0-D3 / CLK / CMD, power | 39-42 / 43 / 44, 45 |
