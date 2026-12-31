# 98Pi Zero2W

![98Pi Zero2W](98Pi_Zero2W_logo.png)

![98Pi Zero2W menu](98Pi_Zero2W_menu.png)

A **PC-9801 emulator for the Raspberry Pi Zero 2 W**. My own "98TAB5" for the M5Stack TAB5,
ported to run on a minimal Linux. Picture and sound go out through HDMI.

日本語: [README.jp.md](README.jp.md) / English: [README.en.md](README.en.md)

---

## 1. Features

### Compatible ROMs built in

A simple BIOS and a public-domain font are built in.
**It boots from the SD card set alone — no ROM from real hardware is needed.**
The so-called NEC protection is not supported. To use NEC's MS-DOS or games
that include it, dump the BIOS from a real machine and use that. N88(86)-BASIC
is not included for copyright reasons.

### HDMI output

Picture and sound go out through HDMI.

### Keyboard / mouse / gamepad

USB devices (on the board's USB port, through an OTG adapter) and Bluetooth devices.
Pair Bluetooth devices from **Bluetooth** in the menu.

### Menu

**F11, F12, Pause or the mouse's middle button** opens the built-in menu.
It works with the mouse and with the keyboard.

### State save

**Tools → State Save** in the menu saves the running machine to the SD card, up to 10 states, and loads them back.
They are kept in `98Pi_Zero2W/STATE/` on the card.

### Screenshots

Saves a hard copy of the screen to the SD card as a PNG.

### SD Card Reader / Disk Image Reader

With the board's USB port plugged into a PC, the whole SD card, or the contents of a mounted disk image,
shows up on the PC as a USB disk. Ejecting it on the PC ends the mode.

### Simple support for 386 instructions

With **CPU: 80286 + 386** in the menu, some real-mode software that uses 386 instructions runs.
Protected mode is not supported.

### Sound modes

**FM Sound** offers **Original, Hall, Synthesizer, Orchestra, Symphony**, in that order.
Symphony uses `98Pi_Zero2W/SYMPHONY.BNK` on the SD card (included in the SD card set).

### CD-ROM

A CD image (`.ISO` or `.CUE`) can be put in the CD-ROM drive.

### Real floppy drives (FDD Link)

With the FDD Link board on the 40-pin header, real drives on its 34-pin connector (up to two) work as FDD1 / FDD2.
When the board is found, **FDD Link 1 / FDD Link 2** appear at the top of the FDD image list. Reads, writes and
formats go to the real disk.

- Power the drives from a supply of their own (ground shared with the Pi).
- For two drives, use a straight two-drive cable and set the drives' jumpers to different numbers (DS0 and DS1, ...).
- 98Windrose, the emulator for Windows, can use the real drives (FDD Link) over USB: when it starts using them, the
  98Pi Zero2W stops its own machine and hands them over (nothing to do on the Pi).

---

## 2. Setting it up

1. Format a microSD card as FAT32 (one partition).
2. Unpack `98Pi_Zero2W-1.4.0-sd.zip` from [Releases](https://github.com/mochimochi-man/98Pi_Zero2W/releases) into the root of the card, as it is.
3. Put disk images (`.NFD` `.D88` `.HDM` `.NHD` `.HDI` and so on) in the `98Pi_Zero2W/` folder on the card.

If `98Pi_Zero2W/HDD.NHD` is there, the first start uses it as the HDD.

---

## 3. Running it

Put the SD card in a Raspberry Pi Zero 2 W, connect HDMI and switch on: the built-in compatible simple BIOS starts.

Choose disk images for FDD1 / FDD2 / HDD / CD-ROM in **Disks** in the menu and press **Reset**: the
machine restarts with those images mounted.

If you have a `BIOS.ROM` or `FONT.ROM` dumped from real hardware, put it in `98Pi_Zero2W/` and select
it in **System** in the menu. It takes precedence over the built-in ROMs.

To switch off, use **Power Off** in the menu and unplug once the screen has gone dark.

---

## 4. Rebuilding

On Linux (WSL included), with Buildroot 2026.02.3:

```sh
tar xf buildroot-2026.02.3.tar.xz
cd buildroot-2026.02.3
make O=$HOME/98pi_out BR2_EXTERNAL=/path/to/98Pi_Zero2W_1.4.0/os 98pi_zero2w_release_defconfig
make O=$HOME/98pi_out
```

The files for the SD card are made in `$HOME/98pi_out/images/sdcard/`.
`SYMPHONY.BNK` is made with `python3 tools/generate_symphony_bank.py --cache DIR --output DIR` and goes in
`98Pi_Zero2W/` on the card (it downloads VSCO 2 Community Edition; NumPy and SciPy are needed).

To build and test the program alone on a PC:

```sh
cmake -S . -B build && cmake --build build && (cd build && ctest)
```

---

## 5. Notes

- It has been checked on the Raspberry Pi Zero 2 W only.
- MIDI is not supported.

---

## 6. Licence

The licence specific to this program, including the built-in compatible simple
BIOS, is the **MIT licence**.

The SD card set, however, contains Linux and other software under their own
licences, the GPL among them. Their source code is in
`98Pi_Zero2W-1.4.0-os-sources.zip` in [Releases](https://github.com/mochimochi-man/98Pi_Zero2W/releases).
See **[LICENSE.md](LICENSE.md)** (English, the authoritative version) or
**[LICENSE.jp.md](LICENSE.jp.md)** (Japanese) for the details.

---

Copyright 2026 mochimochi-man / X: [@MochimochimanEX](https://x.com/MochimochimanEX)
