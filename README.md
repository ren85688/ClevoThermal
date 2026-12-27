# ClevoThermal

Clevo / 蓝天模具笔记本的 Windows 风扇控制与温度工具：双风扇曲线、WMI 免驱动风扇控制、
PCH / 硬盘温度监控，以及用于降低南桥和 SSD 温度的「PCH 硬盘降温」模式；
内置风扇联动辅助（Fan Assist）与强制冷却（Force Cooling），可在双风扇之间借力排热，
也能在游戏后或关机前手动快速降温。

![主界面](docs/screenshot-main.png)

## 功能

- **双风扇曲线**（CPU / GPU）：界面拖拽编辑，保存后即时生效，支持暂停 / 恢复
- **两种 EC 后端**：
  - **WMI（默认）**：调用 BIOS 的 ACPI WMI 方法（`\_SB.WMI.WMBB`）读写风扇，不需要任何第三方驱动
  - **PawnIO**：通过签名的 PawnIO 驱动 + `LpcACPIEC` 模块直接访问 EC；`auto` 模式下 WMI 不可用会自动回退
- **温度与状态**：CPU（MSR / EC）、GPU（NVML，失败回退 nvidia-smi）、PCH 南桥、
  所有物理硬盘（NVMe SMART）；PCH 与硬盘可分别开关并设置刷新间隔
- **GPU 保护**：GPU 风扇卡显示当前状态（独显模式 / 仅 CPU 模式 / 无独显 / GPU 状态未知 / GPU 保护中）；
  GPU 状态未知，或已确认存在但暂时没有可读温度时，GPU 风扇按 100% 保守保护
- **PCH 硬盘降温**：把当前电源计划的 PCIe 链接状态电源管理设为「最大电源节省量」（见下文）
- **风扇联动辅助 / 强制冷却**：均默认关闭，见下文
- **其他**：托盘常驻、开机自启、写风扇后读回校验、`/probe` 只读自检、`/sim` 模拟模式

## 南桥（PCH）降温

界面开关叫「PCH 硬盘降温」。它**不改风扇转速**，而是把**当前活动电源计划**的
「PCIe 链接状态电源管理」（ASPM）AC / DC 两项都设为「最大电源节省量」（空闲链路进入 L1），
并立即重新应用该计划；不会切换电源计划，也不会改 CPU / GPU 的功耗策略。
主要收益是待机 / 轻载时 PCH 与 SSD 更凉（本机待机 PCH 温度从 80 多度降到 60 多度），
代价是 SSD 空闲后首次访问多几微秒到几十微秒的延迟。个别平台若出现卡顿或掉盘，请关闭此模式。

- 修改前会把该计划的 GUID 与原值备份到数据目录的 `power_aspm_backup.toml`，关闭开关时按备份逐个恢复原值；
  备份写入失败不会改动电源计划，写入或重新应用失败会自动回滚；没有备份文件时保持当前设置不变并提示。
- 开关状态写入 `config.toml` 的 `pcie_saving`。开机后延迟 30 秒自动应用，第 60 秒复查一次，被其它软件改回会重新开启。

## 风扇联动辅助与强制冷却

两个功能默认关闭，主界面各有开关，参数保存在 `curve.toml`，可在曲线编辑器第二页「联动辅助」中编辑
（带中文说明与范围校验），也可以直接改 `curve.toml` 的 `[fan_assist]` / `[force_cooling]`。

![联动辅助设置页](docs/screenshot-assist.png)

**风扇联动辅助（Fan Assist）**：一侧热源温度高、其风扇基础目标接近满转，而另一侧仍然较凉时，
给较凉一侧的风扇额外补 PWM 百分点，只增加自己的曲线目标，不会降低原有曲线要求。

- `cpu_to_gpu` / `gpu_to_cpu` 两个方向可分别关闭，三档补偿各自配置；默认触发目标 ≥90% / ≥95% / ≥100%，
  每档默认补 5 / 10 / 15 百分点，上限 100%。
- 默认 CPU 触发 85°C、GPU 触发 78°C，辅助侧温度上限 70°C；条件持续 2 秒触发，解除并持续 5 秒后退出，
  带 5 的回差；辅助侧温度失效时不会当作低温触发。其余默认参数见 `curve.toml`。

**强制冷却（Force Cooling）**：手动申请的快速降温，默认目标温度 60°C；温度升高不会自动开启。

- 手动打开后先检查温度：CPU 或 GPU 任一有效温度 ≥ 目标温度，才让双风扇 100% 并绕过普通升速限制；
  若两者都已低于目标，立即自动取消，不会先拉满。
- 运行中 CPU 与 GPU 都严格低于目标后自动结束并关闭开关；之后温度回升不会重新开启，需再次手动打开。
- 传感器失效时保守处理（激活期间失效继续维持，未激活时等待有效读数）；启用期间不进入 GPU 空闲暂停。
- 强制 100% 优先于 `max_speed` 与普通升降速；激活时主界面状态与托盘提示会显示「强制冷却」/「联动辅助」。

## 风扇曲线

![风扇曲线](docs/screenshot-curve.png)

曲线编辑器分为「曲线与冷却」和「联动辅助」两页：前者调整 CPU / GPU 曲线、安全温度、更新间隔、
过渡温度、升温确认、升 / 降速限制、显示选项（转速、功耗、PCH 温度、硬盘温度及各自刷新间隔）与手动强制冷却；
后者调整联动辅助。保存并应用时会先校验参数范围再写入 `curve.toml` 并重载引擎。

- 默认曲线最低 **8%**（30°C 及以下），CPU 与 GPU 都在 100°C 达到 100%；GPU 默认曲线在 87°C 即达 100%，
  默认安全温度 GPU 为 **87°C**、CPU 为 **95°C**（达到安全温度立即请求 100% 并绕过升速限制）。
- **升温确认**默认 **6 秒**：温度需持续高于上次目标对应的温度至少「过渡温度」这么久，曲线目标才允许上调；
  打开窗口、短暂前台任务等只持续一两拍的小尖峰不会让风扇起转再降速。降温不受确认延迟，达到安全温度仍立即满速。
- 已有 `curve.toml` 不会被升级覆盖；要采用默认值，在曲线编辑器点「恢复默认」后保存，或删除旧文件让程序重新生成。
- 曲线文件缺失时会自动生成默认曲线；文件损坏或无效时拒绝软件接管，风扇留在 EC 自动控制并在界面报错。
- v2.17 起已移除「启用曲线调速」开关：软件接管期间始终按 `curve.toml` 调速；暂停、退出或启动失败都会交还 EC auto。

## 安装与使用

**系统要求**：Windows 10 / 11 x64（管理员权限）、Intel CPU；可选 NVIDIA 显卡 + NVML
（没有独显时 GPU 风扇沿用 CPU 曲线，`[gpu_cpu_only]` 只提供转速上限）。

1. 安装 [PawnIO](https://pawnio.eu)：读取 PCH 温度与 MSR 温度需要。发布包只带 `LpcACPIEC.bin` /
   `IntelMSR.bin` / `IntelPCHThermal.bin` 模块，驱动本体和 `PawnIOLib.dll` 不随包分发，请从官网单独安装；
   不装也能用 WMI 后端控制风扇、读取硬盘温度（CPU 温度改用 EC），只是没有 PCH 温度。
2. 解压发布包到可写目录（不要放 `Program Files`）。
3. 管理员运行 `cfc.exe /probe` 做只读自检，确认 EC 与传感器可读；它不切换风扇模式、不发送风扇写入命令，也不能证明实际接管已成功。
4. 双击 `cfc.exe` 正常使用；托盘右键可切换后端 / 温度来源、暂停、退出。`cfc.exe /sim` 只查看界面。

## 配置

`config.toml` 的 `[general]`：

```toml
ec_backend="auto"    # auto（WMI 优先，失败回退 PawnIO）/ wmi / pawnio
temp_source="auto"   # auto（MSR 优先，失败用 EC）/ pawnio / wmi
log_level="normal"   # normal / debug
pcie_saving=false    # PCH 硬盘降温开关状态，启动时自动恢复
```

`[gpu_detect]` 是独显空闲检测（默认关闭）：确认独显冷且无客户端后短暂暂停 nvidia-smi 轮询（暂停倒计时上限为 5 秒，并在最多 2 秒的采样周期内恢复检查；旧配置仍可读取），
让独显进入低功耗，期间第二风扇改用 CPU 曲线。`[cpu]` / `[gpu]` / `[gpu_cpu_only]` 的 `max_speed`
只是普通曲线目标的上限，不影响 `safety_temp` 强制散热与强制冷却（始终可到 100%）。

控制采样间隔限制在最多 2 秒，以缩短传感器失效与温度突升的检测延迟；原有 1–10 秒配置仍可读取。曲线、显示选项、联动辅助和强制冷却的参数都保存在 `curve.toml`。功耗只用于首页显示，不参与风扇决策。
旧版已废弃的配置键（如 `target_temp_offset`、`ctrl_step`、`power_sample_count` 等）加载时会被忽略。

## 更新记录

当前版本 **v2.9.9**：修复只读自检会写 EC、WMI 回读验证可被持续写入饿死、双风扇写入未在外层合并、
无独显驱动被误判为无独显、GPU 空闲暂停过长及温度失效保护可能被延后等问题；同时修复了 CI
在 GitHub runner 上因宿主机 CPUID 缺少 DTS 位导致的核心温度扫描测试失败。完整改动历史见
[win/CHANGELOG-Windows.md](win/CHANGELOG-Windows.md)。

## 从源码构建

需要 MinGW-w64（GCC，x86_64，UCRT，POSIX 线程），放到 `toolchain/mingw64` 或用 `-Mingw <dir>` 指定：

```powershell
powershell -ExecutionPolicy Bypass -File win\build.ps1
```

产物：`win\build\cfc.exe`（`win\res\cfc.rc` 为 UTF-8，构建脚本已为 windres 加 `--codepage=65001`）。
测试：`win\build-tests.ps1`。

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
本程序会向 EC 写入风扇占空比，仅在确认机型兼容并自检通过后使用；作者不对任何后果负责。

## AI 声明

本项目的部分代码、文档、界面文案与截图整理在 AI 编程助手协助下完成。需求的提出、硬件真机测试、
结果验证与最终审阅由作者完成。涉及 EC 写入与电源计划修改的功能，请自行评估风险后再使用。

## 作者

**浮生如梦三千** — Windows 移植与维护（WMI 后端、界面、PCH / 硬盘温度功能）。当前版本 **v2.9.9**。

## 致谢与许可证

本项目是 [ClevoFanControl](https://github.com/elight2/ClevoFanControl)（作者 **elight2**，GPL-3.0）
的 Windows 移植衍生版本：风扇控制律、`config.toml` / `curve.toml` 的配置格式与 EC 端口协议均沿用上游。
WMI 部分（`\_SB.WMI` / `WMBB`）的调用方式参考了
[wmdhs12138/MyFanControl](https://github.com/wmdhs12138/MyFanControl) 公开的
[`docs/ec-protocol.md`](https://github.com/wmdhs12138/MyFanControl/blob/main/docs/ec-protocol.md)
协议记录（仅参考协议事实，未复制代码）。

本项目以 GPL-3.0 发布，见 [LICENSE](LICENSE)；第三方组件许可见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。