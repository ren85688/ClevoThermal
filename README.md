# ClevoThermal

Clevo / 蓝天模具笔记本的 Windows 风扇控制与温度工具：双风扇曲线、WMI 免驱动后端、
PCH / 硬盘温度监控，以及用于降低南桥和 SSD 温度的「南桥（PCH）降温」模式。

![主界面](docs/screenshot-main.png)

## 特点

- **用 BIOS 的 WMI 接口控制风扇**：EC 写入由 Windows 的 ACPI 驱动执行，与系统自身的 EC 访问串行，不需要任何第三方驱动；高负载下事件查看器不再报错「EC 未响应」。
- **南桥（PCH）降温**：把当前活动电源计划的「PCIe 链接状态电源管理」设为「最大电源节省量」（ASPM L1），让空闲的 PCIe 链路进入低功耗状态，降低 PCH 与 M.2 SSD 的功耗和发热；实测本机待机 PCH 温度从 80 多度降到 60 多度（见下节）。

## 功能

- **双风扇曲线**（CPU / GPU）：单调三次插值，界面拖拽编辑，支持暂停/恢复
- **两种 EC 后端**：
  - **WMI（默认）**：通过 BIOS 的 ACPI WMI 方法（`\_SB.WMI.WMBB`）读写风扇，**不需要任何第三方驱动**
  - **PawnIO**：通过签名的 PawnIO 驱动 + `LpcACPIEC` 模块直接操作 EC 端口，自动回退
- **温度来源可选**：CPU 用 MSR（PawnIO）或 EC（WMI）
- **温度卡**：PCH（南桥）+ 所有物理硬盘（NVMe SMART），PCH / 硬盘可分别开关、各自设置刷新间隔
- **南桥（PCH）降温**：一键把当前电源计划的 PCIe 链接状态电源管理设为「最大电源节省量」
- **`/probe` 只读自检**、`/sim` 模拟模式、托盘常驻、开机自启、写风扇后读回校验

## 南桥（PCH）降温

这个功能**不改风扇转速**，而是通过降低 PCIe 链路的空闲功耗来减少 PCH（南桥）和 M.2 SSD 的发热。界面上的开关叫「PCH 硬盘降温」。

### 原理

Windows 电源选项里的「PCI Express → 链接状态电源管理」对应的就是 PCIe ASPM：

| 值 | 行为 |
|---|---|
| 关闭 | 不由系统策略控制链路省电 |
| 中等 | 链路**空闲时**尝试 L0s |
| 最大电源节省 | 链路**空闲时**尝试 L1 |

「南桥（PCH）降温」会把**当前活动电源计划**的 AC / DC 两项都设为「最大电源节省」，
然后重新应用这个计划让设置立即生效。它不会切换电源计划，也不会改 CPU / GPU 的功耗策略。

链路只在空闲时进入 L1，所以对持续满载的游戏帧率影响很小；主要收益是待机/轻载时
PCH 与 SSD 的温度和功耗。代价是 SSD 空闲后第一次访问可能多几微秒到几十微秒的延迟。

### 行为

- 只修改**当前活动**的电源计划，不碰其它计划；
- 开关状态写入 `config.toml` 的 `pcie_saving`；
- 开机启动后**延迟 30 秒**再自动应用，避开登录阶段其它电源管理软件的写入；
- 启动后**第 60 秒再检测一次**，如果被别的软件改回关闭会自动重新开启；
- 手动点击开关立即生效；再次点击恢复本次运行中记录的原值。

### 实测

在本机（HASEE NH5xJNX / i9-12900KS / RTX 3070 Laptop）上：

- 开启后 `powercfg` 查询 AC/DC 均为 `2`（最大电源节省），关闭后回到 `0`；
- 切换过程中活动电源计划 GUID 保持不变；
- 延迟与复查逻辑实测：10 s 时仍为关闭，32 s 时已开启，手动改回后 62 s 被重新开启；
- 开启后本机待机 PCH 温度从 80 多度降到 60 多度。

### 注意

- 个别平台/驱动组合下 ASPM 可能带来卡顿或掉盘，如果出现异常请关闭此模式；
- 关闭时恢复的是「本次运行中记录的原值」；如果程序重启后再关闭，会直接设为「关闭」。

## 风扇曲线

![风扇曲线](docs/screenshot-curve.png)

曲线窗口里除了温度-转速点，还可以设置：

- 安全温度（达到即 100%）、更新间隔、过渡温度、升降速限制
- 首页显示转速 / 功耗
- **显示 PCH 温度 / 显示硬盘温度**（分开开关，关闭后完全不读取）
- PCH / 硬盘各自的刷新间隔（1–60 秒）

## 系统要求

- Windows 10 / 11 x64，管理员权限（WMI 后端也需要管理员打开 ACPI WMI 块）
- Intel CPU（MSR 温度 / 功耗路径）
- 可选：NVIDIA 显卡 + NVML（没有时 GPU 风扇使用 `[gpu_cpu_only]` 曲线）
- PawnIO（读取 PCH 温度时需要，见安装步骤；只走 WMI 风扇控制时可不装）

> **PawnIO 需要单独安装。** 发布包只带 `LpcACPIEC.bin` / `IntelMSR.bin` / `IntelPCHThermal.bin`
> 模块，驱动本体和 `PawnIOLib.dll` **不随包分发**。请按安装步骤从
> [pawnio.eu](https://pawnio.eu) 安装 PawnIO。不装也能用 WMI 后端控制风扇，
> 但首页不会显示 PCH 温度；硬盘温度不需要 PawnIO。

## 安装与使用

1. **安装 PawnIO**（[下载页](https://pawnio.eu)）：用于读取 PCH（南桥）温度。
   管理员运行安装器，默认装到 `C:\Program Files\PawnIO` 即可，不需要重启。
2. 解压发布包到可写目录（不要放 `Program Files`）。
3. 管理员运行 `cfc.exe /probe` 做自检，确认 EC 与传感器都正常。
4. 双击 `cfc.exe` 正常使用；托盘右键可切换后端 / 温度来源、暂停、退出。
5. 只看界面：`cfc.exe /sim`。

## 配置

`config.toml` 的 `[general]`：

```toml
ec_backend="auto"    # auto（WMI 优先，失败回退 PawnIO）/ wmi / pawnio
temp_source="auto"   # auto（MSR 优先，失败用 EC）/ pawnio / wmi
pcie_saving=false    # 南桥（PCH）降温开关状态，启动时自动恢复
```

风扇曲线与温度显示设置保存在 `curve.toml`。

各风扇配置里的 `power_sample_count` 是功耗平均窗口，范围 1–120（默认 5）；
历史数据用固定容量的环形缓冲保存，超出上限的配置会在启动时被拒绝。

## 性能与资源优化（v2.8）

- 双风扇 RPM 合并为一次读取；`show_rpm=false` 时两种控制模式都不再访问转速。
- 曲线插值系数按控制点缓存，编辑器重绘不再反复分配插值参数；温度点上限 32。
- 曲线模式达到目标转速后，风扇线程只等新的温度快照；采样线程的等待可被停止请求立即唤醒。
- GPU 进程列表最多每 5 秒查询一次；隐藏到托盘后停止 PCH、硬盘和 PCIe 状态检查。
- 缓存磁盘枚举与型号，改用固定栈缓冲区；功耗历史与主界面绘制减少动态分配。
- PawnIO、AcpiBridge、DCHU、MSR/PCH 和曲线编辑器字体等资源补齐失败/退出清理。

完整改动、明确未做的事项与验证方式见 [v2.8 更新记录](win/CHANGELOG-Windows.md)。
这些改动没有改动默认温控策略；CPU `auto` 仍会同时读取 Package 和最热核心温度。

## 从源码构建

需要 MinGW-w64（GCC，x86_64，UCRT，POSIX 线程），放到 `toolchain/mingw64`
或用 `-Mingw <dir>` 指定：

```powershell
powershell -ExecutionPolicy Bypass -File win\build.ps1
```

产物：`win\build\cfc.exe`。

> `win/res/cfc.rc` 是 UTF-8（含中文版本信息），构建脚本已为 windres 加上
> `--codepage=65001`；手动编译时也需要这个参数。

## 目录结构

```
win/            主程序源码（C++23，Win32 API）
  src/          platform / ec_win / ec_wmi / wmi_acpi / sensors_win / control / ui …
  res/          清单、图标、版本资源
  tests/        单元测试
  config.toml   默认配置（构建时嵌入 exe）
tools/          wmifan.cpp：直接调用 WMI 方法读写风扇的最小示例
third_party/    tomlplusplus（MIT）
docs/           截图
```

## 兼容性

开发和验证环境：HASEE NH5xJNX（Clevo NH5xJNX / Insyde BIOS，EC 07.05HE1）、
Intel i9-12900KS、RTX 3070 Laptop、Windows 11 x64、两块 NVMe。

WMI 方法号与返回格式依 BIOS 版本而变，其他机型请先跑 `/probe`；`auto` 模式下 WMI 不可用会回退 PawnIO。

## 风险声明

本程序会向 EC 写入风扇占空比，可能造成硬件异常。仅在确认机型兼容并使用自检通过后使用；
作者不对任何后果负责。

## AI 声明

本项目的部分代码、文档、界面文案与截图整理在 AI 编程助手（[DeepSeek Harness](https://github.com/deepseek-ai)
环境中的 AI agent）协助下完成。需求的提出、硬件真机测试、结果验证与最终审阅由作者完成；
所有功能均在作者本机（HASEE NH5xJNX）上实测过。涉及 EC 写入与电源计划修改的功能，
请自行评估风险后再使用。

## 作者

**浮生如梦三千** — Windows 移植与维护（WMI 后端、界面、PCH / 硬盘温度功能）。当前版本 **v2.8.0**。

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

## 许可证

GPL-3.0，见 [LICENSE](LICENSE)。本仓库包含构建发布二进制所需的全部源码；
第三方组件许可见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
