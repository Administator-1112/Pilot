# 新机型 / 固件移植指南

本文档面向希望将 **Pilot 框架本身** 移植到新 Sony BIONZ XR 机型或新固件版本的开发者。若只需在已支持机型上开发功能模块，请直接阅读 [DEVELOPMENT.md](DEVELOPMENT.md)。

当前官方目标目录结构可参考 `targets/a6700/` 与 `sdk/` 下的目标头文件。

## 移植总览

将 Pilot 移植到一台新机型（或同一机型的新固件）需要完成以下 4 个部分：

1. **AP 补丁描述**：`targets/<model>/patch.json`
2. **CP UIPC v4 补丁**（如需 CP 内存读写）：`targets/<model>/cp/uipc_v4/`
3. **SDK 目标头文件**：`sdk/pilot_target_<model>_<fw>.h`、`sdk/cp_target_<model>_<fw>.h` 与 `sdk/pilot_target_select.h`
4. **实机预检与验证**

## 1. AP 侧适配：`targets/<model>/patch.json`

参考 `targets/a6700/patch.json`，为目标固件准备对应的补丁描述文件：

- **`target` 元信息**：填写 `model`、`firmware`、`binary_size`、`binary_sha256`、`coordinate_rule` 等，确保 `tools/pilot.py flash prepare-ap` 能精确匹配目标 AP 二进制。
- **`segment` 与 `preconditions`**：核对 `PT_LOAD` 段映射关系与写入前校验条件，避免偏移错位。
- **`patches`**：定位新固件上的 AP 引导 Hook 点（`pilot.so` 加载入口）及相关权限/初始化补丁位点。

> **注意**：仓库不分发任何索尼原厂固件；所有哈希、偏移校验和回滚备份均在 `prepare-ap` 阶段直接从目标相机通过 USB 读取。

## 2. CP 侧适配：`targets/<model>/cp/uipc_v4/`

如果目标机型需要支持 `PilotCpMemApi`（CP 内存读写、Patch 与 `CPMEM` 远程调试），需适配 `targets/<model>/cp/uipc_v4/`：

- `hook.S`：CP 侧拦截入口汇编。
- `link.ld`：目标 CP 固件空余代码/数据段链接地址。
- `patch_handler.c`：UIPC v4 路由（`0x90030001`）与 DACR 权限处理逻辑，以及状态标志位地址。

如果暂不适配 CP 侧，AP 侧模块仍可正常加载，但调用 `PilotCpMemApi` 会返回 `PILOT_STATUS_UNSUPPORTED`。

## 3. SDK 目标头文件：`sdk/`

为了让现有模块（如 `menu_ui`、`desqueeze`、`pilot_canvas` 等）能在新机型上按宏切换编译：

1. 新增 `sdk/pilot_target_<model>_<fw>.h`（参考 `sdk/pilot_target_a6700_fw200.h`），定义 AP 侧相关地址与兼容常量。
2. 如有 CP 目标地址依赖，新增 `sdk/cp_target_<model>_<fw>.h`（参考 `sdk/cp_target_a6700_fw200.h`）。
3. 更新 `sdk/pilot_target_select.h`，增加 `-DPILOT_TARGET_<ID>=1` 的条件分支（保持与现有生成结构一致）。

## 4. 实机验证清单

完成上述文件后，建议按以下顺序验证：

1. **只读预检（不写机身）**：
   ```sh
   python tools/pilot.py flash prepare-ap --map targets/<model>/patch.json --pilot ./pilot.so --output-dir ./ap-plan
   ```
   检查生成的 `preflight-report.json`，确认所有位点期望字节与相机实际固件一致。
2. **只读 Flasher 自检**：
   ```sh
   python tools/pilot.py flash writer-check ...
   ```
3. **刷入并检查启动日志**：
   刷入后开机，检查 SD 卡 `/pilot/log.txt` 中框架是否正常加载模块。
4. **CP 路由验证**（如已适配 UIPC v4）：
   运行 `cp-check` / `cp-install` 后，通过 `pilot_sdb` 或测试模块确认 `PilotCpMemApi` 读写正常。
5. **回滚验证**：
   确认 `flash restore` 能完整恢复原始字节。

## 提交社区移植

移植验证通过后，欢迎提交 PR（详见 [CONTRIBUTING.md](CONTRIBUTING.md)），并在 PR 中附上：
- 实机型号与固件版本号
- `prepare-ap` 预检通过情况及实机启动日志摘要
- 如适配了社区模块，可同步补充到根目录 `community.json`
