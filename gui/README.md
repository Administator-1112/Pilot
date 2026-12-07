# Pilot Manager (GUI)

Desktop companion tool for [Pilot](../README.md) on Windows 10 / 11 (x64), built with Tauri v2, React, Rust, and an embedded Python 3.13 runtime.

<table>
  <tr>
    <td width="50%"><img width="100%" alt="Module Community" src="assets/market.png" /></td>
    <td width="50%"><img width="100%" alt="Local Modules" src="assets/local_modules.jpg" /></td>
  </tr>
</table>

## Features

- **Devices & SD Card**: Fast USB Sony camera (`VID_054C`) detection, removable SD card management, and built-in `054C:0336` WinUSB driver check & one-click installation via `libwdi` (no separate Zadig download required).
- **Module Manager**: Enable/disable modules in `pilot/modules.json`, drag-and-drop `.so` files to install automatically, back up configuration, and inspect main/module logs.
- **Module Community**: Fetches official (`modules/modules.json`) and community (`community.json`) indexes, compares local SD card `.so` SHA-256 digests against latest releases, and supports one-click download + SHA-256 verification + install to SD card.
- **AP Patch & CP UIPC v4**: Wraps the official Pilot flashing toolchain (`tools/pilot.py`) with read-only verification (`prepare-ap` / `cp-check`) required before flashing, plus maintenance tools (`writer-check`, `update-pilot`, `restore`, `clean`).
- **Bilingual UI**: Switch between `简体中文` and `English` in **Settings**.

## Portable Release (Windows 10 / 11 x64)

Download `PilotManager-win64.zip` from [Releases](https://github.com/Himpq/Pilot/releases), extract, and run `pilot-gui.exe`.

- No local Python installation required (bundles official Python 3.13 Embeddable + `pyusb`, `pycryptodomex`, `libusb-package`).
- Does **not** bundle any Sony firmware files; all verification and pre-write backups are read directly from your own camera over USB.

## Build from Source

Requirements: Node.js 18+, Rust (MSVC toolchain), Python 3.13 (for portable packaging).

```powershell
cd gui
npm install
npm run tauri build

# Optional: build self-contained portable zip (dist-portable/PilotManager-win64.zip)
powershell -ExecutionPolicy Bypass -File .\package-portable.ps1
```
