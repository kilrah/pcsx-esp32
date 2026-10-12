# PCSX ESP32

- ESP-IDF v6.1 project for ESP32-P4 with 32 MiB PSRAM.
- The ESP-EMU firmware initializes PSRAM and prints a startup message.
- Upstream: [notaz/pcsx_rearmed](https://github.com/notaz/pcsx_rearmed).

## Layout

- `main/`: startup code.
- `boards/espemu/`: ESP-EMU board backend.
- `tools/`: ESP-EMU run script.

## Build

- Requires ESP-IDF v6.1 and ESP-EMU.

```sh
idf.py -B build-espemu build merge-bin
tools/run-espemu.sh --timeout 30s --exit-on 'PCSX ESP32 scaffold ready'
```

## License

- The original port code is licensed under GPL-3.0-or-later. See
  [COPYING](COPYING).
