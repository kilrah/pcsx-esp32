# Guition JC1060P470-V2 / V3

- V3 (chip rev 3.2) tested on the board: display, controls and sound work,
  full speed. The V2 build is experimental: built, not run on the board.
- Values from a firmware that runs on the V2 (display, touch, speaker,
  ESP-Hosted) and the vendor schematic `JC1060P470C_I_W_Y-V1.0`.
- Not the V1: it has another display.
- Chip:
  - V2: pre-production ESP32-P4 rev 1.3. The build is for rev 1.x
    (`CONFIG_ESP32P4_SELECTS_REV_LESS_V3`): CPU at 360 MHz.
  - V3: production rev 3.x. Add `sdkconfig.guition_jc1060p470_v3.defaults`
    after the board file: CPU at 400 MHz, PSRAM at 250 MHz. A V2 build
    does not run on a V3, nor a V3 build on a V2.
  - PSRAM at 200 MHz on the V2: rev 1.x does not allow 250. 16 MB BOYA
    flash (`CONFIG_SPI_FLASH_SUPPORT_BOYA_CHIP`).
- Panel: JD9165, 1024x600, shown as it is (180 degrees with
  `CONFIG_PCSX_LCD_ROTATE_180`). Two DSI lanes at 750 Mbit/s, DPI 52 MHz
  asked (48 MHz: 240 MHz over 5), front porch/sync/back porch 160/24/136
  pixels and 12/2/21 lines (60.9 Hz).
  The vendor's initialization sequence. Reset GPIO 5, as the vendor demo
  (the schematic has GPIO 0). Backlight GPIO 23, the MP3202 boost enable
  (high: on), D-PHY supply LDO channel 3 at 2.5 V.
  - Games fill the 4:3 area 800x600 at x 112, as on the Waveshare 7B.
- Touch: GT911 at 0x5D (0x14 tried too), polled at 400 kHz. Its INT and
  reset (GPIO 21 and 22 in the schematic) are left alone, as the vendor
  demo.
- Speaker: ES8311 and NS4150 on the P4 Nano pins, but the amplifier enable is
  GPIO 11 (`CONFIG_PCSX_P4_AUDIO_AMPLIFIER_GPIO`). GPIO 53 is the battery
  voltage input here.
- SD card: the P4 Nano pins, powered from LDO channel 4 directly (the GPIO 45
  switch is not fitted).
- Wi-Fi: the ESP32-C6 in the module on SDMMC slot 1, the P4 Nano pins and
  reset GPIO 54. It ships with ESP-Hosted 2.12.13, the host's version, so
  Wi-Fi is on.
- Console: USB Serial/JTAG on the full-speed USB-C port ("USB1"), the
  flashing port. UART0 (GPIO 37/38) is only on connector CN2.
- Not used: Ethernet, camera, microphone, RTC, RS-485, the high-speed USB
  port, the battery sense.

```sh
idf.py -B build-jc1060 -D PCSX_BOARD=guition_jc1060p470 build
# V3
idf.py -B build-jc1060-v3 -D PCSX_BOARD=guition_jc1060p470 \
  -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.p4.defaults;sdkconfig.guition_jc1060p470.defaults;sdkconfig.guition_jc1060p470_v3.defaults" \
  build
```

| Function | P4 GPIO |
| --- | --- |
| I2C SDA / SCL | 7 / 8 |
| ES8311 MCLK / BCLK / WS / DOUT | 13 / 12 / 10 / 9 |
| Speaker enable | 11 |
| DSI reset / backlight | 5 / 23 |
| SD D0-D3 / CLK / CMD | 39-42 / 43 / 44 |
| ESP32-C6 SDIO D0-D3 / CLK / CMD, reset | 14-17 / 18 / 19, 54 |
