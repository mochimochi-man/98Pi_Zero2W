# 98Pi Zero2W — Licensing and Third-Party Notices

98Pi Zero2W is a PC-9801 emulator for the **Raspberry Pi Zero 2 W**.

- Author: **mochimochi-man**
- Contact: **X [@MochimochimanEX](https://x.com/MochimochimanEX)**

This document is the authoritative statement of what this distribution
contains and under what terms it may be redistributed. `LICENSE.jp.md` is a
convenience translation; where the two differ, this document governs.

Verbatim copies of the licences referred to below are in [`licenses/`](licenses/)
and, for the operating system, in `LICENSES/` inside the SD card set.

---

## 1. Summary

| | |
|---|---|
| Code written for this project | **MIT** — see §2 |
| Fonts, libraries and recordings built into the program | permissive or public domain — see §4 |
| The operating system on the SD card (Linux, BusyBox, BlueZ, glibc, …) | each its own licence, **GPL and LGPL among them** — see §5 |
| Source code of the operating system | `98Pi_Zero2W-1.3.5-os-sources.zip` on the 1.3.5 release page — see §5 |
| NEC PC-9801 ROM, BIOS or font data | **none** — see §3 |

The SD card set is a collection of separate works. The emulator program is the
author's own and is MIT; it runs on the Linux system as an ordinary program and
links dynamically with its C library and with alsa-lib and libdrm. Every other
part keeps the licence of its own author.

---

## 2. Code written for this project

> MIT License
>
> Copyright (c) 2026 mochimochi-man / Uh
>
> Permission is hereby granted, free of charge, to any person obtaining a copy
> of this software and associated documentation files (the "Software"), to deal
> in the Software without restriction, including without limitation the rights
> to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
> copies of the Software, and to permit persons to whom the Software is
> furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included in
> all copies or substantial portions of the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
> IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
> FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
> AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
> LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
> OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
> SOFTWARE.

**What this covers:** `app/`, `core/` (the whole emulated machine: CPU,
devices, video, sound, disk media), `pal/`, `rom_src/`, `os/` (the Buildroot
external tree: configuration, start-up scripts, package recipe), `tests/`,
`tools/` and the top-level `CMakeLists.txt`.

**What this does not cover:** `third_party/` (§4.1, §4.2) and the instrument
recordings (§4.4).

---

## 3. What this project deliberately does **not** contain

- **No NEC PC-9801 BIOS, ITF or CGROM data**, in any form.
  - The BIOS built into the program (`rom/PC98N.ROM`) is an independent
    implementation, built from `rom_src/pc98_bios_native/pc98n.asm`, which
    reproduces it byte for byte. It contains no NEC code, and none from any
    other vendor's BIOS either: compared against a genuine EPSON BIOS.ROM, no
    run of 16 bytes or longer is common to the two images and it carries no
    vendor copyright notice but its own.
  - The IDE option ROM (`rom/HDDROM.BIN`) is built from
    `rom_src/hddrom/hddrom.asm`, written for this project.
  - The font built into the program (`rom/FONT_ESP.ROM`) is generated from the
    public-domain Shinonome bitmap fonts by `rom_src/mkfont_esp.py` (§4.3). It
    is not a dump of any real machine's character generator.
  - The menu can still be pointed at a real dumped ROM on the card, which then
    takes precedence; supplying such a dump is the user's own affair.
- **No disk images, games or other software** for the emulated machine.

---

## 4. Third-party material built into the program

### 4.1 M+ FONTS (M PLUS 1p) — SIL Open Font License 1.1

`third_party/fonts/MPLUS1p-Regular.ttf` and `MPLUS1p-Medium.ttf`, the menu
font, built into the program. Copyright 2016 The M+ Project Authors. See
`licenses/OFL-1.1-MPLUS.txt`.

### 4.2 stb_truetype, stb_image_write — Sean Barrett

`third_party/stb/`. Public domain, or MIT at your choice. See `licenses/stb.txt`.

### 4.3 Shinonome bitmap fonts (東雲フォント) — public domain

Used by `rom_src/mkfont_esp.py` to generate the built-in `FONT_ESP.ROM`.
Author: Yasuyuki Furukawa; 2001-2004 /efont/ Project. See
`licenses/Shinonome.txt`.

### 4.4 VSCO 2 Community Edition — CC0-1.0

The instrument recordings of the Orchestra sound (`core/sound/samples/`, built
into the program) and of the Symphony sound (`98Pi_Zero2W/SYMPHONY.BNK` in the
SD card set) are processed from VSCO 2 Community Edition
(<https://github.com/sgossner/VSCO-2-CE>). CC0-1.0: modification and
redistribution need no permission or attribution. The text and the pinned
revision are in `core/sound/samples/` and `symphony/`.

---

## 5. The operating system in the SD card set

The SD card set (`98Pi_Zero2W-1.3.5-sd.zip` on the 1.3.5 release page, https://github.com/mochimochi-man/98Pi_Zero2W/releases) holds a minimal Linux
system built with Buildroot 2026.02.3 from
`os/configs/98pi_zero2w_release_defconfig`.

### 5.1 Software with source code

| Package | Version | Licence |
|---|---|---|
| Linux kernel (Raspberry Pi tree) | 6.12.61, commit 21b41014 | GPL-2.0 |
| BusyBox | 1.37.0 | GPL-2.0 |
| glibc (C library) | 2.41 | LGPL-2.1+ (library), GPL-2.0+ (programs) |
| GCC runtime (libgcc, libstdc++, libatomic) | 14.3.0 | GPL-3.0 with the GCC Runtime Library Exception |
| BlueZ | 5.79 | GPL-2.0+, LGPL-2.1+ |
| D-Bus | 1.14.10 | AFL-2.1 or GPL-2.0+ |
| GLib | 2.86.5 | LGPL-2.1+ |
| readline | 8.3 | GPL-3.0+ |
| ncurses | 6.6-20251231 | MIT with advertising clause |
| alsa-lib | 1.2.15.3 | LGPL-2.1+ |
| alsa-utils | 1.2.15.2 | GPL-2.0 |
| libdrm | 2.4.131 | MIT |
| eudev | 3.2.14 | GPL-2.0+ (programs), LGPL-2.1+ (libraries) |
| kmod | 33 | LGPL-2.1+ (library), GPL-2.0+ (tools) |
| util-linux | 2.41.4 | GPL-2.0+, LGPL-2.1+, BSD and others |
| xz | 5.8.3 | 0BSD, public domain, GPL-2.0+, LGPL-2.1+ |
| zlib | 1.3.2 | Zlib |
| expat | 2.8.1 | MIT |
| libffi | 3.4.8 | MIT |
| PCRE2 | 10.47 | BSD-3-Clause |
| libpthread-stubs | 0.5 | MIT |

The complete corresponding source code of all of these, with the patches and
the build configuration, is in **`98Pi_Zero2W-1.3.5-os-sources.zip`** on the same release page,
published alongside the SD card set. It also holds Buildroot 2026.02.3 itself
and the record of the toolchain (Bootlin aarch64 glibc stable 2025.08-1) that
the C library and the GCC runtime come from.

### 5.2 Firmware without source code

- **Raspberry Pi boot firmware** (`bootcode.bin`, `start.elf`, `fixup.dat`),
  Copyright Raspberry Pi Ltd / Broadcom. Redistributable in binary form, for use
  with Raspberry Pi devices only, under the terms in
  `LICENSES/os/rpi-firmware-*/boot/LICENCE.broadcom`.
- **Wi-Fi / Bluetooth chip firmware** (`brcmfmac_sdio-firmware-rpi`),
  Copyright Broadcom Corporation, Cypress Semiconductor Corporation and
  Synaptics. Redistributable complete and unmodified, for use with their chips,
  under the terms in `LICENSES/os/brcmfmac_sdio-firmware-rpi-*/LICENSE`.

---

## 6. If you redistribute this

1. **Keep this file and `licenses/`** with whatever you pass on, and keep
   `LICENSES/` in the SD card set.
2. **If you pass on the SD card set, or anything built from it, make the
   operating system's source code available too** — the simplest way is to
   pass on `98Pi_Zero2W-1.3.5-os-sources.zip` with it. This is what the GPL and
   the LGPL ask.
3. **Keep the copyright notices** in any source you redistribute.

---

## 7. Trademarks

PC-9801, PC-98 and NEC are trademarks of NEC Corporation. Raspberry Pi is a
trademark of Raspberry Pi Ltd. Bluetooth is a trademark of Bluetooth SIG, Inc.
HDMI is a trademark of HDMI Licensing Administrator, Inc. They are used here
only to say what this software runs on and what it emulates. This project is
not affiliated with, endorsed by, or sponsored by any of them.

## 8. No warranty

Every licence above disclaims all warranties, and so does this project. This is
a hobby emulator; run it at your own risk.
