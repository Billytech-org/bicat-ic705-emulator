<!-- SPDX-License-Identifier: MIT -->
# IC-705 emulator on Windows

`IC-705-Emulator-Setup-VERSION.exe` installs the emulator for your Windows user account (no administrator rights):
QEMU with the IC-705 main board machine (`qemu\`), a private Python (`python\`), the front panel (`host\panel\`) and
the firmware importer (`host\tools\ic705_flash.py`), in `%LOCALAPPDATA%\Programs\IC-705 Emulator`. 64-bit Windows 10
or 11. It contains nothing from Icom.

1. Run the installer. It asks you to confirm that you bring your own firmware file.
2. Start **IC-705 Emulator** (Start menu or Desktop). The front panel opens in an Edge app window (or your browser).
3. The first time, it asks for your own copy of Icom's IC-705 firmware update file (for example `705E140.dat` from
   Icom's download page for owners of the radio). The file is checked and decoded on your computer into a flash
   image and a blank settings memory in `%LOCALAPPDATA%\ic705-emulator\images\<name>\`; nothing is sent anywhere.
4. The radio starts with factory settings. **The first screen takes several minutes**: the emulated radio runs
   slower than the real one (on a fast PC about a third of real time once it runs). The settings you make are kept
   for the next start.

Using it: click or drag on the screen to touch it; turn the knobs with the mouse wheel or by dragging up/down,
click a knob to push it; turn the main dial with the wheel or by dragging round it; the keys work like the radio's
(hold for a long press). The theme list and **Colours** change how the radio looks; your choice is kept in the browser.
Closing the window stops the emulator.

Silent install: `IC-705-Emulator-Setup-VERSION.exe /S [/NODESKTOP] [/D=C:\path]`. Uninstall from Windows Settings
or `Uninstall.exe /S [/PURGE]` (`/PURGE` also deletes the data folder with your images and settings).

Licences: `LICENSE`, `NOTICE.md`, `THIRD_PARTY\README.txt` (QEMU GPL-2.0, the MinGW-w64 DLLs, CPython PSF) and
`SOURCE.txt` (where the complete corresponding source is). Not affiliated with Icom Inc.
