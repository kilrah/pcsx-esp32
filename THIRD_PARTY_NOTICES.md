# Third-party notices

- The original port code is licensed under GPL-3.0-or-later; see
  [COPYING](COPYING).
- The parts below keep their own copyright and license notices. This file
  is an index; the files and links named here hold the full texts.
- Firmware builds link the PCSX core, the components in this repository,
  ESP-IDF, the registry packages and the toolchain runtime. With a firmware
  binary, give copies of the copyright notices and license texts of the
  parts it contains, and the corresponding source of that binary.

## PCSX ReARMed core

- `components/pcsx/core/`: a snapshot of
  [notaz/pcsx_rearmed](https://github.com/notaz/pcsx_rearmed) at
  `8b6c163575e6ce9a0537553e0d4ed4225315955e`, with port changes.
- Each file keeps its own notice. Authors: `components/pcsx/core/AUTHORS`.
  GPLv2 text: `components/pcsx/core/COPYING`.
- Port changes: 31 core files, by Midworld Kim, 2026-10-14 through
  2026-11-29. The Git history lists each change.
- `libpcsxcore/database.c`, `libpcsxcore/psxevents.c`,
  `plugins/dfsound/out.c` and `plugins/gpulib/prim.c` are included in the
  upstream snapshot and have no file-level license notice.
- `libpcsxcore/lightrec/mem.h` and `plugin.h` (headers only; the lightrec
  runtime is not built): LGPL-2.1-or-later, Copyright (C) 2022 Paul
  Cercueil. Text:
  <https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html>.
- The DFSound headers refer to a `license.txt`; it is not in the
  upstream snapshot.

### GTE divider

- `libpcsxcore/gte_divider.c`, by smf, BSD-3-Clause:

```
Copyright 2003-2013 smf

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are
met:

1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.
2. Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in the
   documentation and/or other materials provided with the distribution.
3. Neither the name of the copyright holder nor the names of its
   contributors may be used to endorse or promote products derived from
   this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS
IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR
CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

### GPU Unai polygons

- Files in `plugins/gpu_unai/` keep their own notices. The polygon
  routines are adapted from the GPU plugin by Dr.Hell (Copyright 2002-2004
  Dr.Hell); see `plugins/gpu_unai/README_senquack.txt`.
- Original: version 0.8,
  <https://drhell.web.fc2.com/archives/gpuhellgdi08.7z>, from
  <https://drhell.web.fc2.com/archives/index.html>.
- In the original's `ABOUT.TXT` the author states no particular limits on
  distribution, no source disclosure duty for the original, and asks
  that reuse name the source. The adapted files keep their GPL notices.

### DFSound

- Files in `plugins/dfsound/` keep their own notices.
- `gauss_i.h` retains its copyright (Copyright (C) 2003 Chris Moeller),
  GPL-2.0-or-later notice, and table credits.
  - Its 1024 coefficients match the SPU table of Mednafen, Copyright (C)
    2011-2016 Mednafen Team, GPL-2.0-or-later:
    <https://github.com/TASEmulators/mednafen/blob/740d63996fc7cebffd39ee253a29ee434965db21/src/psx/spu_fir_table.inc>,
    with the license notice in `spu.cpp` of the same directory.
- The SPU noise and ADSR code follow Dr.Hell and shalma; see upstream
  commits `b1094d0ef5dce90b6c344e7616ca0acd10050c7e` and
  `1ab7621a76d1ef82fde77322c12d4076889bed01`.

### Fonts

- `libpcsxcore/sjisfont.h` (HLE BIOS font): Shinonome 14-dot font, from
  k14goth by Yasuyuki Furukawa, in the public domain; the file keeps the
  original credits.
- `components/p4_shared/p4_font.c` (status text): printable ASCII from the
  X11 misc-fixed 7x13 font, in the public domain.

## Submodules

- `components/pcsx/core/deps/libretro-common`
  (`f0173cc9c0d354c0a97ab4c4d075dc560ccc5988`): the headers used are
  MIT-style, The RetroArch team; see each header.
- `components/pcsx/core/deps/libchdr`
  (`9ccd3a78e239246ee6e1166e1be82ab0ff0dcddb`): only its miniz 3.1.2
  (`deps/miniz-3.1.2/`) is built. MIT (Copyright 2013-2014 RAD Game Tools
  and Valve Software; Copyright 2010-2014 Rich Geldreich and Tenacious
  Software LLC), with parts under the Unlicense; the texts are in
  `miniz.c`.

## Bundled code in this repository

- `components/p4_usb_pad/third_party/hid_report_parser/`: MIT, Copyright
  (c) 2022 Istvan Pasztor; see its `LICENSE.txt` (P4C5).
- `boards/osptek_p4c5/p4c5_init.h`: 18 panel initialization entries under
  CC BY 4.0, Copyright (c) 2026 OSPTEK 鱼鹰光电; see
  `boards/osptek_p4c5/LICENSE.osptek-display` (P4C5).
- `boards/waveshare_p4_7b/ws7b_panel.c`: the EK79007 initialization entries
  of Espressif's `esp_lcd_ek79007` 2.0.2 (esp-iot-solution
  `bd85f52467353dae3bd5f551054795287b0042a4`), Copyright 2023-2024 Espressif
  Systems (Shanghai) CO LTD, Apache-2.0; see
  `boards/waveshare_p4_7b/LICENSE.esp_lcd_ek79007`. The link timing and pins
  follow Waveshare's board description in
  [waveshare_boards](https://github.com/waveshareteam/waveshare_boards)
  (Apache-2.0) (Waveshare 7B).
- `boards/guition_jc1060p470/jc1060_panel.c`: the JD9165 initialization
  sequence and timing of Guition's demo for the JC1060P470, which states no
  license. The panel reset follows Espressif's `esp_lcd_jd9165` 2.0.2
  (Apache-2.0), which the demo drives the panel with (JC1060P470).

## ESP-IDF, registry packages and toolchain

- ESP-IDF v6.1 (`fff9895c82d744c7237be8847347bdd1b07c6643`): Apache-2.0,
  with components under their own licenses. See `LICENSE` and
  [COPYRIGHT](https://docs.espressif.com/projects/esp-idf/en/v6.1/esp32p4/COPYRIGHT.html)
  in ESP-IDF, and the notices in each linked component.
- Registry packages, as pinned in `dependencies.lock` and
  `dependencies.osptek_p4c5.lock`: `espressif/esp_hosted` 2.12.13,
  `espressif/esp_wifi_remote` 1.6.4, `espressif/eppp_link` 1.1.6,
  `espressif/esp_serial_slave_link` 1.1.2,
  `espressif/wifi_remote_over_eppp` 0.3.3 and, for the P4C5,
  `espressif/usb` 1.5.0. See their package notices under
  `managed_components/`.
  - `wifi_remote_over_eppp` 0.3.3 has no `LICENSE` file; its manifest names
    Apache-2.0. Text:
    <https://github.com/espressif/esp-wifi-remote/blob/2d26d32f863cc1bcc8acf9ef93e05d5bf9e00519/LICENSE>.
- Toolchain `esp-15.2.0_20251204`: the GCC runtime (`libgcc`,
  `libstdc++`) under the GPL with the GCC Runtime Library Exception, and
  Picolibc `libc` under its BSD-style licenses. See the license files of
  the toolchain release.
