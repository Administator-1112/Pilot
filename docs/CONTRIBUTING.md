# Contributing to Pilot

Welcome! You are free to fork this repository, open pull requests, or submit issues.

## Add Your Module or Port to `community.json`

Third-party modules and camera ports are listed in [community.json](../community.json) (`pilot.community.v1`). You can add your project in either way:

1. **Open a Pull Request**: Fork the repo, add your entry under `ports` or `modules` in [community.json](../community.json), and open a PR.
2. **Open an Issue**: If you prefer not to edit JSON directly, open an issue with:
   - Project / module name and repository URL
   - Release tag and direct `.zip` download URL
   - File `size_bytes` and `sha256`
   - Supported camera model(s), firmware version(s), ABI (`abi`), and `requires` (e.g. `menu_ui`, `cp:uipc_v4`)
   - Short description

## Pull Requests & Code Contributions

- Fork anytime and submit PRs for framework fixes, SDK helpers, new modules, GUI updates, or documentation.
- Please note what was changed and whether it was tested on hardware or offline.

## License

Pilot is licensed under [GPLv3](../LICENSE). Forks, ports, and derivative works must comply with GPLv3 and keep proper attribution.

---

# 参与贡献

欢迎随时 Fork 本仓库、提交 PR 或发起 Issue。

## 收录插件或机型移植到 `community.json`

第三方模块与社区机型移植统一登记在 [community.json](../community.json) 中，可以通过以下两种方式申请收录：

1. **直接提 PR**：Fork 本仓库，在 `community.json` 的 `ports` 或 `modules` 中按现有格式添加条目后提交 PR。
2. **开 Issue 申请**：如果不方便改 JSON，可以直接开 Issue 附上以下信息：
   - 模块 / 移植名称与开源仓库地址
   - Release 标签及 `.zip` 直链下载地址
   - 文件大小（`size_bytes`）与 `sha256`
   - 适配机型、固件版本、ABI 版本（`abi`）及依赖项（如 `menu_ui`、`cp:uipc_v4`）
   - 一句话功能说明

## Fork 与代码 PR

- 随时欢迎 Fork 并针对框架核心、SDK 辅助、模块、GUI 或文档提交 PR。
- 提交时请简述改动内容与实机/离线测试情况。

## 开源协议

本项目采用 [GPLv3](../LICENSE) 协议，衍生作品与移植请遵守 GPLv3 并保留出处与署名。
