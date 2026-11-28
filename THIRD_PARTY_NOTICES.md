# 第三方组件与许可

本项目以 GPL-3.0 发布（见 `LICENSE`）。它包含或依赖以下第三方组件：

## ClevoFanControl（上游）

- 作者：elight2
- 项目：https://github.com/elight2/ClevoFanControl
- 许可：GPL-3.0
- 用途：Windows 移植版的控制逻辑、配置格式与 EC 协议来自该项目。

## MyFanControl（协议参考）

- 作者：wmdhs12138（上游 xl-Synapse）
- 项目：https://github.com/wmdhs12138/MyFanControl
- 文档：https://github.com/wmdhs12138/MyFanControl/blob/main/docs/ec-protocol.md
- 许可：仓库未声明许可证；本项目仅参考其公开文档中记录的 ACPI WMI 方法号与调用方式，
  未复制其代码。

## PawnIO / PawnIO.Modules

- 作者：namazso
- 项目：https://pawnio.eu ，模块：https://github.com/namazso/PawnIO.Modules
- 许可：LGPL-2.1（模块 `LpcACPIEC.bin`、`IntelMSR.bin` 随发布包分发，许可文本见
  `pawnio/COPYING`，源代码见上面的模块仓库）
- 用途：PawnIO 后端通过签名驱动读写 EC 端口与 MSR。

## toml++

- 作者：Mark Gillard
- 项目：https://github.com/marzer/tomlplusplus
- 许可：MIT
- 用途：`config.toml` / `curve.toml` 解析（`third_party/tomlplusplus/toml.hpp`）。

## NVIDIA NVML

- 通过系统 `nvml.dll` 读取 GPU 温度/功耗，不随本项目分发。
