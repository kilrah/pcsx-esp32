# OSPTEK P4C5

- ESP32-P4 v3.x, 16 MiB flash, 32 MiB PSRAM; carrier V1.3.
- Panel YDP430BT009-V1, ST7102, two-lane MIPI DSI, native 480x800.
  - Shown as 800x480: the PPA scales and rotates each picture by 90 degrees
    (270 with `CONFIG_PCSX_LCD_ROTATE_180`) into one of three DPI frame buffers.
  - The buffers are written in turn; a buffer is written again only after two
    later presents. A present that times out stops the output.
  - Games: the 4:3 area of 640x480 at x 80, with the P4 Nano's fit. Menu and
    status bars: 400x240 scaled 2x.
  - Status bars are drawn across, turned into native strips and blended.
  - Scanout reads about 46 MB/s of PSRAM at 60 Hz.
  - D-PHY power: internal LDO channel 3, 2.5 V. Reset GPIO 5, backlight GPIO 20.
- Audio and SD card pins are the same as on the P4 Nano. The card takes the
  carrier's 3.3 V rail (`CONFIG_PCSX_SD_LDO_CHAN=-1`, no supply switch).
- ST7123 touch: shared I2C, address 0x55, polled every 8 ms on CPU0 with the GPU thread, else CPU1 (priority 6).
  - Virtual Pad: Off (default) or On in Settings; double tap the screen while
    Off to show it. Pad Opacity: 25% (default), 50% or 100%.
  - Buttons: D-pad, Triangle/Circle/Cross/Square, L1/L2/R1/R2, Select, Start
    and Menu (opens and closes the menu). They also work in the menu.
  - Drawing: the pad is drawn at half size into one picture; a press
    changes the fill color of its part. Over the game, the parts are kept at
    the size of the converted frame and blended into it before its scale
    (they show at the game's resolution). The borders take the picture
    scaled 2x by the PPA, blended only after a change of the pad, its
    opacity or the status text.
  - Menu: the dimmed screen, then the pad, then the menu (its own alpha). A
    pad change draws the menu again; in a game it shows with the next frame.
  - About 1.2 MiB of PSRAM for the pictures and up to about 0.3 MiB for the
    parts at the frame size; the menu layers (2.4 MiB) are allocated at the
    first menu shown with the pad.
- USB-A port (high-speed OTG): USB gamepads and USB Bluetooth adapters
  (`components/p4_usb_pad/`, on by default on this board).
  - Wired pads: XInput (Xbox 360 class), Xbox One, Switch Pro Controller,
    DualShock 4, DualSense, or their 2.4 GHz dongles.
  - Bluetooth (`CONFIG_PCSX_P4_USB_BT`): Classic HID pads through a standard
    USB HCI adapter, with the ESP-IDF Bluedroid host. Bluedroid runs only
    while an adapter is attached. Bonds are kept in NVS.
  - Buttons combine with serial and touch input outside the menu; buttons
    held when the menu closes reach the game after release. Home opens and
    closes the menu.
  - Settings > Bluetooth: Search, Controller, Pair / Connect, Disconnect /
    Cancel, Auto Reconnect, Forget Controller, Forget All (second A
    confirms within 5 s; B cancels). Leaving the page stops a search.
  - USB tasks run on CPU0 with the GPU thread (else CPU1), Bluetooth tasks
    on CPU1.
- `p4c5_init.h`: the panel initialization. Its 18 OSPTEK entries are under
  CC BY 4.0 (revision f930bcae; see `LICENSE.osptek-display`).

| Function | P4 GPIO |
| --- | --- |
| I2C SDA / SCL | 7 / 8 |
| ES8311 MCLK / BCLK / WS / DOUT | 13 / 12 / 10 / 9 |
| Speaker enable | 53 |
| DSI reset / backlight enable | 5 / 20 |
| SD D0-D3 / CLK / CMD | 39-42 / 43 / 44 |

## References

- [Carrier and schematic](https://github.com/osptek/esp32-p4c5-module-dev-board).
- [Panel initialization](https://github.com/osptek/display-tft-4.3inch-480x800/tree/f930bcae66135c5048af2ba31b1c58a35ce5f0d2/examples/esp32p4-idf6-st7102-mipi-lvgl-port-lvgl9-ppa).
