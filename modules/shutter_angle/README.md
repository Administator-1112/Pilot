# Shutter Angle (`pilot_shutter_angle_ap.so`)

Sony ILCE-6700 (FW 2.00) 电影级快门角度（Shutter Angle）显示与拨盘控制模块。

<table>
  <tr>
    <td><img src="assets/shutterAngle_menu.png" alt="Shutter Angle 菜单" width="100%"></td>
    <td><img src="assets/shutterAngle_lv.png" alt="Live View 快门角度显示" width="100%"></td>
  </tr>
</table>

## 功能特性

- **原生底部栏原位显示**：在视频 / S&Q 实时取景下，将底部快门速度栏替换为快门角度（如 `180°`、`172.8°`、`90°`），沿用原厂字体与排版。
- **手动快门角度控制（Movie / S&Q Motion）**：
  - 接管快门拨盘直接按角度步进（5.6° ~ 360°）。
  - 支持三种步进模式：
    - `Cinema`：经典电影档位（5.6° / 11.25° / 22.5° / 30° / 45° / 72° / 86.4° / 90° / 120° / 144° / 150° / 172.8° / 180° / 216° / 240° / 270° / 300° / 360°）
    - `5 deg`：5° 步进
    - `15 deg`：15° 步进
  - **跨帧率自动保持角度**：切换视频帧率（24p / 25p / 30p / 50p / 60p / 100p / 120p）或 S&Q 升格/降格帧率时，自动按新帧率重算并写入对应快门 Tv，保持快门角度恒定。
  - 启用角度模式时自动关闭原生 `Var. Shutter`，切回 `Speed` 时自动恢复。
- **非手动快门模式实时跟随**：在 P / A / iAuto / 灵活曝光（自动快门）/ S&Q 延时等模式下不锁定快门，释放 CP 控制并实时显示当前 AE 对应的快门角度；切回 M / S 手动快门后自动恢复设定角度。
- **设置持久化**：自动保存显示开关、步进模式与目标角度至 `SD:/pilot/modules/pilot_shutter_angle_ap/config.txt`。

## 菜单项

在 Pilot 菜单（需先加载 `pilot_menu_ui.so`）中提供：

- **Shutter Display**：`Speed` / `Angle`
- **Angle Step**：`Cinema` / `5 deg` / `15 deg`
- **Input Trace**：`Ready` / `Dial 20 sec` / `AF 20 sec` / `MF 20 sec`（诊断采集用）

## 构建

```bash
bash modules/shutter_angle/build.sh
```

输出 `build/pilot_shutter_angle_ap.so`。

## 安装

将 `pilot_shutter_angle_ap.so` 复制到 SD 卡 `/pilot/` 目录，并在 `/pilot/modules.json` 中确保 `pilot_menu_ui.so` 位于其之前（参考 `modules.example.json`）。
