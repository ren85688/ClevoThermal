# ClevoFanControl for Windows（WMI / PawnIO 双后端）

Clevo / 蓝天模具笔记本的风扇控制工具，Windows x64 移植版。支持双风扇曲线、托盘常驻，
并提供两条 EC 访问路径：

- **WMI 后端**（默认）：通过 BIOS 的 ACPI WMI 方法（`\_SB.WMI.WMBB`）读写风扇，
  **不需要任何第三方驱动**，与系统自身的 EC 访问由 BIOS 串行化。
- **PawnIO 后端**：通过签名的 [PawnIO](https://pawnio.eu) 驱动 + `LpcACPIEC` 模块直接操作 EC 端口。

CPU 温度来源可以单独选择：MSR（`0x1B1`/`0x19C`，需要 PawnIO）或 EC（WMI，`0x63`/`0x64`）。

![主界面](docs/screenshot-main.png)

> 本项目是 [ClevoFanControl](https://github.com/elight2/ClevoFanControl)（elight2，GPL-3.0）的
> Windows 移植衍生版本。EC 协议与配置文件格式沿用上游；WMI 方法号参考了
> [wmdhs12138/MyFanControl](https://github.com/wmdhs12138/MyFanControl) 的协议记录。

## 功能

- CPU / GPU 双风扇曲线（单调三次插值，GUI 拖拽编辑），也可用上游的温度 + 功耗控制律
- 首页状态栏显示当前后端与温度来源（如 `EC 驱动: WMI / MSR`）
- 托盘程序：显示主界面 / 暂停调速 / 开机自启 / 重载配置 / 截屏 / 退出；
  菜单里可直接切换风扇后端（WMI / PawnIO）与温度来源（EC / MSR）
- `/probe` 只读自检：EC 通信、CPU/GPU 传感器、双风扇转速
- `/sim` 模拟模式：不碰硬件，只看界面
- 首页温度卡：PCH 与所有硬盘温度（硬盘0/硬盘1…）并排，大号数字显示
- 首页自绘开关：开机自启、PCH 硬盘降温（悬停有原理提示）
- 风扇曲线窗口里可分别开关 PCH / 硬盘温度显示，并设置各自的刷新间隔（1–60 秒）
- 「PCH 硬盘降温」模式：一键把当前电源计划的 PCIe 链接状态电源管理设为最大电源节省
- 后端与温度来源可配置，WMI 不可用时自动回退 PawnIO
- 写风扇后做读回校验，异常时自动交还 EC 自动控制

> **PawnIO 需要单独安装。** 发布包只带 `LpcACPIEC.bin` / `IntelMSR.bin` 两个模块，
> 驱动本体和 `PawnIOLib.dll` **不随包分发**。要用 PawnIO 后端（或 MSR 温度），请先从
> [pawnio.eu](https://pawnio.eu) 安装 PawnIO（管理员运行安装器，默认装到
> `C:\Program Files\PawnIO`，程序按这个路径加载）。不装也能用：默认 `ec_backend="auto"`
> 会走 WMI，`temp_source="auto"` 在 PawnIO 缺失时自动改用 EC 温度。
> 硬盘温度通过 NVMe SMART 日志页读取（只读）；PCH（南桥）温度依赖 PawnIO 与 `IntelPCHThermal.bin`（发布包内附带），
> 没装 PawnIO 时首页不显示 PCH 温度，其余功能不受影响。

## 系统要求

- Windows 10 / 11 x64，管理员权限（WMI 路径也需要管理员打开 ACPI WMI 块）
- Intel CPU（MSR 温度/功耗路径）
- 可选：NVIDIA 显卡 + NVML（没有时风扇 2 使用 `[gpu_cpu_only]` 曲线）
- 可选：PawnIO（仅 `ec_backend=pawnio`、`temp_source=pawnio`，或自动回退时使用）

## 使用

1. 解压发布包到可写目录（不要放 `Program Files`）。
2. 管理员运行 `cfc.exe /probe` 做自检，确认 EC 有响应。
3. 双击 `cfc.exe` 正常使用；托盘右键可切换后端 / 温度来源、暂停、退出。
   切换会写回 `config.toml` 并原地重启引擎，退出前会把风扇交还 EC 自动控制。
   主界面/托盘菜单的「PCH 硬盘降温」只改当前活动电源计划：把 PCIe ASPM 设为最大电源节省后
   重新应用该计划生效，不会切换到其它计划；开关状态记在 `config.toml` 的 `pcie_saving`，
   开机启动时**延迟 30 秒**再自动应用，**第 60 秒**再检查一次，若被其它软件改掉会重新开启。
   再点一次恢复原值。
4. 只想看界面：`cfc.exe /sim`。

配置在 `config.toml`：

```toml
[general]
ec_backend="auto"    # auto（WMI 优先，失败回退 PawnIO）/ wmi / pawnio
temp_source="auto"   # auto（MSR 优先，失败用 EC）/ pawnio / wmi
```

风扇曲线在 `curve.toml`，也可以在界面的“风扇曲线”里编辑。

## 从源码构建

需要 MinGW-w64（GCC，x86_64，UCRT，POSIX 线程）。把工具链放到 `toolchain/mingw64`
（或用 `-Mingw <dir>` 指定），然后：

```powershell
# 主程序（需要 third_party/tomlplusplus/toml.hpp，已在仓库中）
powershell -ExecutionPolicy Bypass -File win\build.ps1

# PawnIO 代理 DLL（旧版二进制兼容层，可选）
powershell -ExecutionPolicy Bypass -File winring0_shim\build.ps1
```

产物：`win\build\cfc.exe`、`winring0_shim\PawnIO64.dll`。

PawnIO 模块 `LpcACPIEC.bin` / `IntelMSR.bin` 来自
[PawnIO.Modules](https://github.com/namazso/PawnIO.Modules) 发布包，构建产物需要它们才能走 PawnIO 路径。

## 目录结构

```
win/                 主程序源码（C++23，Win32 API）
  src/               platform / log / ec_win / ec_wmi / wmi_acpi / sensors_win / control / ui ...
  res/               清单、图标、版本资源
  tests/             控制律 / 配置解析单元测试
  config.toml        默认配置（构建时嵌入 exe）
winring0_shim/       PawnIO 代理 DLL（导出 WinRing0 用户态 API，供旧版二进制使用）
tools/               wmifan.cpp：直接调用 WMI 方法读写风扇的最小示例
third_party/         tomlplusplus（MIT）
docs/                截图等
```

## 兼容性

开发和验证环境：HASEE NH5xJNX（Clevo NH5xJNX / Insyde BIOS，EC 07.05HE1）、
Intel i9-12900KS、RTX 3070 Laptop、Windows 11 x64。

WMI 方法号与返回格式依 BIOS 版本而变，其他机型请先跑 `/probe`；`auto` 模式下 WMI 不可用会回退 PawnIO。

## 风险声明

本程序会向 EC 写入风扇占空比，可能造成硬件异常。仅在确认机型兼容并使用自检通过后使用；
作者不对任何后果负责。

## 作者

**浮生如梦三千** — Windows 移植与维护（WMI 后端、界面、PCH / 硬盘温度功能）。当前版本 **v2.7.0**。

## 致谢与协议来源

本项目是 [ClevoFanControl](https://github.com/elight2/ClevoFanControl)（作者 **elight2**，GPL-3.0）
的 Windows 移植衍生版本：风扇控制律、`config.toml` / `curve.toml` 的配置格式，以及 EC 端口协议
（`0x62` / `0x66` 端口，命令 `0x99` / `0x9E` / `0x80` / `0x93` 等）均沿用上游项目。

WMI 部分（`\_SB.WMI` / `WMBB`）的调用方式参考了
[wmdhs12138/MyFanControl](https://github.com/wmdhs12138/MyFanControl) 的公开协议记录
[`docs/ec-protocol.md`](https://github.com/wmdhs12138/MyFanControl/blob/main/docs/ec-protocol.md)：
GUID `ABBC0F6D-8EA1-11D1-00A0-C90629100000`、方法号 `0x63` / `0x64` / `0x0C` / `0x68` / `0x69`，
以及通过 `WmiOpenBlock` / `WmiExecuteMethodW` 调用 `ACPI\PNP0C14\0_0` 的方式。该仓库未声明开源
许可证，本项目仅参考其中描述的协议事实，未复制其代码。

其他第三方组件：

- [PawnIO](https://pawnio.eu) — namazso，签名驱动与 EC / MSR / PCH 模块
  （`LpcACPIEC` / `IntelMSR` / `IntelPCHThermal`）
- [toml++](https://github.com/marzer/tomlplusplus) — MIT，用于解析 `config.toml` / `curve.toml`

## 许可证

GPL-3.0，见 [LICENSE](LICENSE)。本仓库包含构建发布二进制所需的全部源码；
第三方组件许可见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
