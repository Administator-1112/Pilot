# PPLUTs Still

为 Sony α6700（ILCE-6700，固件 2.00）的照片模式开放 `PPLUT1`–`PPLUT4`。在相机原厂菜单里导入并分配 `.cube` LUT 后，可在拍照时选用同一套 LUT。照片和实时取景的 LUT 可分别控制。

![照片模式下选择 PPLUT4](./PPLUTs_Sample.png)

## 兼容性与依赖

- **机型**：Sony ILCE-6700，固件 2.00。
- **依赖**：支持 CP 内存接口的 Pilot（模块 ABI 2）；[MenuUI](../menu_ui/) 用于显示设置项，需先加载。
- **状态**：测试版；切换过程中实时取景可能出现几帧花屏。

## 构建与安装

从 Release 下载 `pilot_pplut_still.so`，或者在仓库根目录运行下列命令自行构建。构建需要 AArch64 交叉编译器和 α6700 sysroot。

```sh
PILOT_A6700_SYSROOT=/path/to/a6700-sysroot bash modules/pplut_still/build.sh
```

1. 将生成的 `build/pilot_pplut_still.so` 复制到 SD 卡的 `/pilot/`。
2. 在现有 `/pilot/modules.json` 的 `modules` 数组中加入 `pilot_pplut_still.so`，排在 `pilot_menu_ui.so` 后面，保留其他条目。参见 [Pilot 使用说明](../../docs/USAGE.md#4-install-extension-modules)。
3. 装卡并完整断电重启相机。

## 使用

1. 用相机原厂 LUT 管理功能导入 `.cube` 文件，并将它分配到 `PPLUT1`–`PPLUT4` 中的一档。
2. 切到照片模式，在原厂 **图片配置文件（Picture Profile）** 菜单里选中对应的 PPLUT 档位。
3. 在 **Pilot → `pilot_pplut_still.so`** 里可独立控制成片和取景。只想在成片中使用 LUT 时，保持 `拍照3D LUT` 开启，将 `取景3D LUT` 设为 `0:关闭(直通)`。

| 菜单项 | 作用 |
| --- | --- |
| `拍照 PPLUT1-4` | 模块总开关，默认开启。 |
| `拍照3D LUT` | 将所选 LUT 应用到机内处理的照片，默认开启。 |
| `取景3D LUT` | `0:关闭(直通)`、`1:开启(单帧)`（默认）、`2:开启(流)`。 |

`CP S-Log3`、`LUT调试模式` 和 `诊断快照` 用于调试，日常使用可保留默认设置。

## 停用

关闭 `拍照 PPLUT1-4`，或从 `/pilot/modules.json` 移除 `pilot_pplut_still.so` 后完整断电重启。
