# Pilot

中文 · [English](README.md)

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/Platform-AArch64%20%2F%20BIONZ%20XR-blue)](docs/USAGE.zh-CN.md)

Pilot 是索尼相机的模块化扩展框架，支持运行时访问 AP / CP 内存、写入代码区，并从 SD 卡加载功能模块。

<table>
  <tr>
    <td width="50%"><img width="100%" alt="Pilot Manager GUI" src="gui/assets/market.png" /></td>
    <td width="50%"><img width="100%" alt="De-Squeeze 实时取景" src="modules/desqueeze/assets/desqueeze_view.png" /></td>
  </tr>
  <tr>
    <td width="50%"><img width="100%" alt="Video Mode 菜单" src="docs/assets/screenshots/videoMode_menu.png" /></td>
    <td width="50%"><img width="100%" alt="Live View 实时波形图" src="docs/assets/screenshots/canvas_waveform_v2.png" /></td>
  </tr>
</table>

## Modules

ABI 2 · A6700 FW 2.00 — 加载顺序与构建说明见 [modules/README.md](modules/README.md)，社区移植与第三方模块见 [community.json](community.json)。

| 模块 | 说明 | Release |
|---|---|---|
| [menu_ui](modules/menu_ui/) | 相机菜单入口、模块列表与状态管理 | [v0.3.0](https://github.com/Himpq/Pilot/releases/tag/menu-ui-v0.3.0) |
| [desqueeze](modules/desqueeze/) | 硬件 VDF 反挤压（7 种倍率，LCD/EVF/HDMI 独立开关） | [v0.1.0](https://github.com/Himpq/Pilot/releases/tag/desqueeze-v0.1.0) |
| [pilot_canvas](modules/pilot_canvas/) | 实时取景原生画布与波形图控件 | [v0.2.0](https://github.com/Himpq/Pilot/releases/tag/pilot-canvas-v0.2.0) |
| [video_modes](modules/video_modes/) | 2K / 4K / 5.76K OpenGate、6K 420、1080p 超采模式切换 | [v0.1.3-test.1](https://github.com/Himpq/Pilot/releases/tag/video-modes-v0.1.3-test.1) |
| [pplut_still](modules/pplut_still/) | 静态照片模式开启 PP LUT（PPLUT1–4） | [v0.1.0-test.1](https://github.com/Himpq/Pilot/releases/tag/pplut-still-v0.1.0-test.1) |
| [shutter_angle](modules/shutter_angle/) | 电影与 S&Q 真快门角度显示与拨盘控制 | [v0.1.0-test.1](https://github.com/Himpq/Pilot/releases/tag/shutter-angle-v0.1.0-test.1) |

## Features

- **模块加载**：通过 SD 卡清单（`/pilot/modules.json`）组合模块并自动处理依赖顺序。
- **内存操作**：`PilotApi` 统一读写 AP/CP 内存，支持异步 UIPC v4 批量写入与 CP 内存分配。
- **Hook SDK**：提供 `sdk/pilot_general_hook.h` 与 `sdk/pilot_mod_util.h`，开箱即用完成补丁与 Hook。
- **日志系统**：SD 卡文件 I/O，框架（`log`）与各模块（`mlog`）日志独立隔离。

## Discussion
欢迎开 Issue 反馈问题、交流想法或分享实机成果。Fork 提 PR 或申请将插件收录至 [community.json](community.json) 请见 [docs/CONTRIBUTING.md](docs/CONTRIBUTING.md)。

## 为什么选择 Pilot

- **卡载与防变砖**：机身 AP 只挂极简引导钩子，所有功能模块与 `/pilot/modules.json` 均放在 SD 卡上；模块异常时拔卡或在配置中禁用即可恢复，不伤及机身固件。
- **纯内存热补丁（RAM-only）**：各功能由模块在运行时向 AP / CP 内存打补丁，不改写固化固件里的业务二进制，开关与卸载干净可逆。
- **SDB 无线调试**：通过 `pilot_sdb` 在 Wi-Fi 下直接执行命令、推拉 SD 卡文件、查看日志与访问 CP 内存，无需反复插拔卡和冷启动。

## 文档与下载

- [安装与使用（Pilot Manager / 命令行）](docs/USAGE.zh-CN.md)
- [模块开发与构建](docs/DEVELOPMENT.md)
- [新机型 / 固件移植指南](docs/PORTING.md)
- [通用补丁工具](tools/README.md)
- [下载模块、Pilot Manager 与框架](https://github.com/Himpq/Pilot/releases)

## 赞助与致谢

感谢每一位支持本项目的朋友，详见 [SPONSORS.md](SPONSORS.md)。
