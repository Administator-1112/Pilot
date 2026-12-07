# Pilot

English · [中文](README.zh-CN.md)

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/Platform-AArch64%20%2F%20BIONZ%20XR-blue)](docs/USAGE.md)

Pilot is a modular extension framework for Sony cameras. It supports runtime access to AP / CP memory, writing to code regions, and loading feature modules from the SD card.

<table>
  <tr>
    <td width="50%"><img width="100%" alt="Pilot Manager GUI" src="gui/assets/market.png" /></td>
    <td width="50%"><img width="100%" alt="De-Squeeze live view" src="modules/desqueeze/assets/desqueeze_view.png" /></td>
  </tr>
  <tr>
    <td width="50%"><img width="100%" alt="Video Mode menu" src="docs/assets/screenshots/videoMode_menu.png" /></td>
    <td width="50%"><img width="100%" alt="Live view waveform" src="docs/assets/screenshots/canvas_waveform_v2.png" /></td>
  </tr>
</table>

## Modules

ABI 2 · A6700 FW 2.00 — see [modules/README.md](modules/README.md) for load order & build details, and [community.json](community.json) for community ports & modules.

| Module | Description | Release |
|---|---|---|
| [menu_ui](modules/menu_ui/) | Camera menu entry, module list & state | [v0.3.0](https://github.com/Himpq/Pilot/releases/tag/menu-ui-v0.3.0) |
| [desqueeze](modules/desqueeze/) | Hardware VDF anamorphic de-squeeze (7× factors, LCD/EVF/HDMI) | [v0.1.0](https://github.com/Himpq/Pilot/releases/tag/desqueeze-v0.1.0) |
| [pilot_canvas](modules/pilot_canvas/) | Native live-view canvas & real-time waveform | [v0.2.0](https://github.com/Himpq/Pilot/releases/tag/pilot-canvas-v0.2.0) |
| [video_modes](modules/video_modes/) | Switcher: 2K / 4K / 5.76K OpenGate, 6K 420, 1080p oversampled | [v0.1.3-test.1](https://github.com/Himpq/Pilot/releases/tag/video-modes-v0.1.3-test.1) |
| [pplut_still](modules/pplut_still/) | Picture Profile LUTs (PPLUT1–4) in still mode | [v0.1.0-test.1](https://github.com/Himpq/Pilot/releases/tag/pplut-still-v0.1.0-test.1) |
| [shutter_angle](modules/shutter_angle/) | True shutter angle display & dial control (Movie / S&Q) | [v0.1.0-test.1](https://github.com/Himpq/Pilot/releases/tag/shutter-angle-v0.1.0-test.1) |

## Features

- **Module loading**: SD-card manifest (`/pilot/modules.json`) with dependency ordering.
- **Memory ops**: AP/CP read/write via `PilotApi`, async UIPC v4 batching, CP alloc helpers.
- **Hook SDK**: `sdk/pilot_general_hook.h` & `sdk/pilot_mod_util.h` for zero-boilerplate patching.
- **Logging**: SD-card I/O plus isolated framework (`log`) and per-module (`mlog`) logs.

## Discussion
Feel free to open an issue to report bugs, suggest new ideas, or share your success stories. See [docs/CONTRIBUTING.md](docs/CONTRIBUTING.md) for PRs and adding your plugin to [community.json](community.json).

## Why Pilot

- **SD-card loaded & crash-safe**: Only a minimal boot hook lives on the AP. Modules and `/pilot/modules.json` stay on the SD card—if a module misbehaves, pull the card or disable it in `modules.json` to recover without touching internal flash.
- **RAM-only patching**: Modules patch AP/CP memory at runtime instead of baking feature changes into persistent firmware binaries, keeping installs clean and reversible.
- **Wireless debugging (`sdb`)**: Run shell commands, push/pull SD card files, inspect logs, and access CP memory over Wi-Fi via `pilot_sdb` without repeated card swaps and cold reboots.

## Docs & Downloads

- [Installation & usage (Pilot Manager / CLI)](docs/USAGE.md)
- [Module development & builds](docs/DEVELOPMENT.md) (中文)
- [Porting to a new camera / firmware](docs/PORTING.md) (中文)
- [General patch tools](tools/README.md) (中文)
- [Download modules, Pilot Manager & framework](https://github.com/Himpq/Pilot/releases)

## Sponsors

Thank you to our supporters — see [SPONSORS.md](SPONSORS.md).
