<!-- SPDX-License-Identifier: MIT -->
# B-ICAT IC-705 emulator

A QEMU machine for the Renesas RZ/A1H in the Icom IC-705, and the host tools that drive it: USB (CI-V and audio),
front panel, SD card, GPS, flash writes, touch and keys. It boots Icom's own, unmodified IC-705 firmware, which you
supply. It is the emulator B-ICAT is developed against (https://billytech.org/ham/icom/ic705/; source of B-ICAT:
https://github.com/Billytech-org/bicat-ic705). This repository: https://github.com/Billytech-org/bicat-ic705-emulator.

It started from jeskko's IC-7300 machine (https://github.com/jeskko/ic7300-homebrew), which this repository credits
in `LICENSE` and `NOTICE.md`.

## Build

You need git, a C compiler, Python 3 with its `venv` module, ninja, pkg-config, and the glib-2.0 and pixman
development files (the usual QEMU build dependencies; QEMU's configure sets up its own Python environment). The host
tools expect the repository at `~/ic705-emu`.

```sh
git clone https://github.com/Billytech-org/bicat-ic705-emulator.git ~/ic705-emu
cd ~/ic705-emu/qemu-machine
./setup.sh            # clones QEMU v11.1.1 into qemu-machine/qemu-src, links the device models in, builds qemu-system-arm
qemu-src/build/qemu-system-arm -M help | grep rz-a1h
```

## Run

The machine boots a flash image made from your own copy of Icom's firmware update file for the IC-705 (for example
`705E140.dat`, from Icom's download page for owners of the radio). `host/tools/ic705_flash.py` makes it, and the four
blank settings EEPROM blocks (the firmware writes its defaults into them on the first boot):

```sh
cd ~/ic705-emu
python3 host/tools/ic705_flash.py flash /path/to/705E140.dat ic705_E140_flash.bin
python3 host/tools/ic705_flash.py eeprom ee
EE705=~/ic705-emu/ee VNC=1 python3 host/usb-model/usbhost.py 20 \
  'pin 3.9=1;wait 2;pin 3.9=0;wait 8;usbwait 180;enum 3;listen 864000'
```

`usbhost.py` starts `qemu-machine/qemu-src/build/qemu-system-arm` on `~/ic705-emu/ic705_E140_flash.bin` (`FLASH=`
another image), presses the power key, sets up the USB link, and then runs the commands you append to
`~/ic705-emu/live_cmd.txt` (keys, touch, CI-V, screenshots: see the command list in `usbhost.py`). `VNC=1` shows the
screen on VNC display 0 (127.0.0.1:5900); `SDIMG=card.img` adds an SD card (`host/tools/mksdimg.py` makes one). The
emulated radio runs slower than real time: the main screen takes several minutes on a typical PC.

Everything these tools write (flash image, EEPROM, SD card) contains Icom's firmware or data made by it: keep it on
your computer. `.gitignore` keeps it out of the repository.

`qemu-machine/README.md` is jeskko's description of the machine (written for the IC-7300); `qemu-machine/tools/`
holds his IC-7300 tools as he wrote them (some need his repository). `host/tools/test_ic705_flash.py` tests the
flash builder on synthetic files, and `tools/release_check.sh` is the privacy and firmware check of this repository.

## Front panel (Linux, macOS, Windows)

`host/panel/panel.py` (Python standard library only) is the emulator with a face: it serves one local page on
127.0.0.1 that draws the IC-705 front (our own vector drawing, no logo; eight colour themes and your own colours),
shows the live touch screen, and has every front key, the three knobs and the main dial. The page imports your
own firmware file (`.dat`) into a data folder (`~/.ic705-emulator`, on Windows `%LOCALAPPDATA%\ic705-emulator`),
starts QEMU on it and powers the radio on the way `usbhost.py` does (power key, USB enumeration, CI-V `18 01`).
The radio's settings are kept between runs.

The panel runs QEMU with `-icount shift=2` (4 ns per instruction, a 250 MIPS CPU) by default: the firmware's timed
waits then cost half the host work, and the first screen comes in about 2 minutes instead of 5 on our test host.
`--icount-shift 1` (or `IC705_ICOUNT_SHIFT=1`) gives the 2 ns per instruction of the tools above. 3 is too slow for
the firmware: it no longer answers the power-on command.

```sh
qemu-machine/setup.sh                       # or QEMU_FROM=qemu-11.1.1.tar.xz qemu-machine/setup.sh
python3 host/panel/panel.py --open          # http://127.0.0.1:6705/
python3 host/panel/art/build_faces.py       # redraws host/panel/art/faces/ic705.{svg,json} and themes.json
python3 host/panel/panel_test.py 705E140.dat /tmp/out --boot 1800   # Chromium end-to-end test
```

## Windows

`IC-705-Emulator-Setup-VERSION.exe` is a per-user installer (no administrator rights) with `qemu-system-arm.exe`,
the MinGW-w64 DLLs it needs, the CPython embeddable package and the front panel; see
[docs/INSTALL_WINDOWS.md](docs/INSTALL_WINDOWS.md). It is built on Linux:

```sh
QEMU_CROSS=x86_64-w64-mingw32- qemu-machine/setup.sh        # needs mingw64 gcc, glib2, pixman, zlib
tools/win64-installer.sh out/win64                          # needs makensis, unzip, rpm (THIRD_PARTY list)
```

On Windows the panel talks to QEMU over QEMU's own stdin/stdout (`-monitor stdio`), never over a network socket.

## Licence

MIT for the device models, tools and the front panel, GPL-2.0-or-later for the patches to QEMU; see `NOTICE.md`.
The Windows installer carries QEMU (GPL-2.0) and lists every bundled binary's licence and the source offer
(`THIRD_PARTY\\README.txt`, `SOURCE.txt`).
This repository has 143 files and was made on 2026-12-23.
