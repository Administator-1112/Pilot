# 模块开发与构建

模块导出 `pilot_module_init`，接口定义在 `patch/pilot.h`：

```c
#include "pilot.h"

PilotStatus pilot_module_init(const PilotApi *api)
{
    if (!api || api->abi_version != PILOT_ABI_VERSION)
        return PILOT_STATUS_UNSUPPORTED;

    api->file->write(api->file, "settings.cfg", "enabled=1\n");
    api->log->print("pilot module loaded");
    api->mlog->print(api->mlog, "module initialized");
    return PILOT_STATUS_OK;
}
```

`sdk/pilot_mod_util.h` 提供编码、等待、日志、内存和补丁辅助函数。使用 CP 异步接口前，请检查 `PilotCpMemApi.struct_size`，并确保回调使用的数据在回调执行前保持有效。

## 构建与测试

```sh
PILOT_SYSROOT=/path/to/target/sysroot bash patch/build_pilot_dso.sh
PILOT_SYSROOT=/path/to/target/sysroot bash patch/tests/run_pilot_runtime_smoke.sh
```

通过 `PILOT_SYSROOT` 和 `PILOT_CC` 指定目标 sysroot 与交叉编译器。

### 版本号

相机菜单显示的是 `PilotApi.version_string`，也就是 `pilot.so` 里的字符串常量，与 SD 卡上的模块无关。`build_pilot_dso.sh` 按以下优先级决定这个值：

1. 环境变量 `PILOT_VERSION`（自助构建、测试用）；
2. 仓库里最近的核心 tag（形如 `v0.2.2`）→ 生成 `Pilot v0.2.2`；
3. 否则用 `patch/pilot.h` 里的字面量。模块 tag（如 `menu-ui-v0.4.0`）不算核心版本，会退回第 3 条。

因此发版时 tag 与二进制里的版本号不会再各说各话：`v0.2.2` 曾经发出一个仍显示 `Pilot v0.2.0` 的 `pilot.so`，因为字面量是手改的。`patch/tests/test_version_stamp.py` 覆盖了这几条分支。

### AP 刷写器

构建 `patch/pilot_ap_flash.c`（固定 4096 页对齐，检查 AArch64、`INIT`、无 `NEEDED`/`TEXTREL` 且不超过 64 KiB）：

```sh
PILOT_CC=aarch64-linux-gnu-gcc PILOT_FLASH_OUT=./pilot_ap_flash.so bash patch/build_pilot_ap_flash.sh
```

运行宿主机故障注入与离线测试：

```sh
bash patch/tests/run_pilot_ap_flash_fault_tests.sh
python -m unittest discover -s patch/tests -p 'test_*.py'
python -m unittest discover -s tools/tests -p 'test_*.py'
```

## 目录

| 路径 | 内容 |
|---|---|
| `patch/` | 框架核心、API 和 AP 相机刷写入口 |
| `targets/a6700/` | A6700 机型补丁映射与 CP UIPC v4 处理器源码 |
| `patch/tests/` | 刷写入口离线测试与 AP 刷写器故障注入测试 |
| `sdk/` | 模块开发辅助函数 |
| `modules/` | 扩展模块源码及构建脚本 |
| `tools/` | 补丁、模块部署和日志工具 |
| `docs/` | 安装、使用和开发文档 |

## 启动日志

`/pilot/log.txt` 用空行分隔每次启动。模块加载记录包含文件名、加载顺序和初始化状态，失败时记录具体模块及错误。

## CP 补丁

> [!WARNING]
> 请尽量维持原厂 CP 状态。刷写 CP 补丁前，请先确认相机**从未刷过与 Pilot 冲突的其他项目**，或**未验证 CP 补丁区是否冲突的第三方项目**（例如占用同一代码洞或修改过 `cpapp-b.bin` 的其他补丁）。

`targets/a6700/patch.json` 中的 `cp.patch` 保存 CP 补丁描述。相机刷写统一使用 `patch/on_camera.py`：

```sh
python -m pip install -r requirements-camera.txt
python tools/pilot.py flash cp-check --map targets/a6700/patch.json
python tools/pilot.py flash cp-writer-check --map targets/a6700/patch.json
python tools/pilot.py flash cp-install --map targets/a6700/patch.json --yes
python tools/pilot.py flash cp-restore --map targets/a6700/patch.json --yes
```

加固刷写器先确认 CP 文件系统和 WBI2 状态，安装时先持久化处理函数，再写入口跳转，恢复时顺序反过来。每一阶段都执行 `fsync` 和回读。主机校验完整镜像哈希，写前持久化备份，写后核对完整目标镜像。确认仅补丁窗口异常后，可以尝试在同一服务会话恢复原厂。

在 Linux 或 WSL 下运行 `bash patch/build_pilot_cp_flash.sh` 可重建刷写器；它默认覆盖 `patch/pilot_cp_flash.so`，用 `PILOT_CP_FLASH_OUT` 可输出到别处。主机端固定校验随仓库提供的刷写器 SHA-256，换工具链构建时需核对生成物并同步更新钉值。

离线检查：

```sh
python -m unittest discover -s patch/tests -p 'test_*.py'
python -m unittest discover -s tools/tests -p 'test_*.py'
```

C 写手的故障注入测试需要 Linux 或 WSL。`TMPDIR` 要指向 Linux 本地路径，指向 `/mnt/` 下的 Windows 盘会让 `mkdtemp` 失败：

```sh
mkdir -p build
cc -std=c11 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -fno-omit-frame-pointer -o build/test_cp_flash_host patch/tests/test_cp_flash_host.c
TMPDIR=/tmp build/test_cp_flash_host
```

[返回首页](../README.md)
