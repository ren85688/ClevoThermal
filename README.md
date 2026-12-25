# ClevoThermal

Clevo / 蓝天模具笔记本的 Windows 风扇控制与温度工具：双风扇曲线、WMI 免驱动后端、
PCH / 硬盘温度监控，以及用于降低南桥和 SSD 温度的「南桥（PCH）降温」模式。
内置风扇联动辅助（Fan Assist）与强制冷却（Force Cooling），可在双风扇之间借力排热，
也能在游戏后或关机前手动快速降温。

![主界面](docs/screenshot-main.png)

## 特点

- **用 BIOS 的 WMI 接口控制风扇**：EC 写入由 Windows 的 ACPI 驱动执行，与系统自身的 EC 访问串行，不需要任何第三方驱动；高负载下事件查看器不再报错「EC 未响应」。
- **南桥（PCH）降温**：把当前活动电源计划的「PCIe 链接状态电源管理」设为「最大电源节省量」（ASPM L1），让空闲的 PCIe 链路进入低功耗状态，降低 PCH 与 M.2 SSD 的功耗和发热；实测本机待机 PCH 温度从 80 多度降到 60 多度（见下节）。
- **风扇联动辅助与强制冷却**：一侧热源接近满转时给较凉一侧的风扇补 PWM；需要快速降温时手动请求双风扇 100%，低于目标温度后自动结束（见下文）。

## 功能

- **双风扇曲线**（CPU / GPU）：单调三次插值，界面拖拽编辑，支持暂停/恢复
- **风扇联动辅助（Fan Assist）**：CPU/GPU 双向、三档递进补偿，只加不减，带延迟与回差
- **强制冷却（Force Cooling）**：手动请求双风扇 100%，低于目标温度自动结束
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

- 只修改**当前活动**的电源计划；修改前先把该计划的 GUID 与 AC/DC 原值记录到数据目录的
  `power_aspm_backup.toml`，因此重启程序后再关闭也能恢复原值。备份写入失败时不会改动电源计划；
- 开关状态写入 `config.toml` 的 `pcie_saving`；
- 开机启动后**延迟 30 秒**再自动应用，避开登录阶段其它电源管理软件的写入；
- 启动后**第 60 秒再检测一次**，如果被别的软件改回关闭会自动重新开启；
- 手动点击开关立即生效；再次点击会逐个恢复备份里记录的所有电源计划原值（已被删除的计划会跳过），
  全部恢复成功才删除备份；写入或重新应用失败时自动把 AC/DC 回滚到修改前的值。

### 实测

在本机（HASEE NH5xJNX / i9-12900KS / RTX 3070 Laptop）上：

- 开启后 `powercfg` 查询 AC/DC 均为 `2`（最大电源节省），关闭后回到 `0`；
- 切换过程中活动电源计划 GUID 保持不变；
- 延迟与复查逻辑实测：10 s 时仍为关闭，32 s 时已开启，手动改回后 62 s 被重新开启；
- 开启后本机待机 PCH 温度从 80 多度降到 60 多度。

### 注意

- 个别平台/驱动组合下 ASPM 可能带来卡顿或掉盘，如果出现异常请关闭此模式；
- 关闭时恢复的是备份文件里记录的原值；如果备份文件不存在（例如升级前的旧版本开启过、当时没有
  持久化备份），关闭会把当前活动计划直接设为「关闭」。

## 风扇联动辅助与强制冷却

两个功能都默认关闭，升级不会改变原来的风扇行为。主界面的「开机自启 / PCH 硬盘降温 /
风扇联动辅助 / 强制冷却」四个开关在同一行。鼠标移到开关上会显示对应的功能提示（与
「PCH 硬盘降温」的悬停说明一致），点击开关会写回 `curve.toml` 并重载引擎。

曲线编辑器右上角分为两页，点击即可切换，不再把所有策略参数堆在同一页：

- **曲线与冷却**：CPU/GPU 曲线、显示选项，以及手动强制冷却的开关和唯一的「目标温度」设置。
- **联动辅助**：联动辅助独立成页，显示总开关、`CPU→GPU 方向` / `GPU→CPU 方向` 及全部 17 个
  联动参数；每个参数都带中文说明，分成「触发条件」「分档补偿与目标阈值」「延迟与回差」三组。

保存并应用时先校验参数范围和档位顺序，再写入 `curve.toml` 并重载引擎。也可以继续直接编辑
`curve.toml` 的 `[fan_assist]` / `[force_cooling]`。

### 风扇联动辅助（Fan Assist）

当一侧热源温度高、对应风扇的基础目标已经接近满转，而另一侧热源仍然较凉时，给较凉一侧的
风扇额外增加 PWM 百分点，帮助整机排热。它只增加自己的曲线目标，不会降低原本的曲线要求。

- `cpu_to_gpu`、`gpu_to_cpu` 可分别关闭两个方向，两个方向的补偿幅度也各自配置。
- 触发要求：主热源温度与主风扇“未叠加联动的目标转速”达到阈值、辅助热源温度有效且不高于上限，
  条件持续 `trigger_delay_ms`。辅助温度失效时不会把它当作低温来触发。
- 开启后使用 `release_hysteresis` 保持；条件解除并持续 `release_delay_ms` 才关闭。
- 默认在目标 ≥90% 加一级、≥95% 加二级、≥100% 加三级；最终 PWM 不超过 `max_speed` 和 100%。

默认参数（`curve.toml`）：

```toml
[fan_assist]
enabled = false
cpu_to_gpu = true
gpu_to_cpu = true
cpu_temp_trigger = 85      # CPU 热源温度 °C
gpu_temp_trigger = 78      # GPU 热源温度 °C
cpu_duty_trigger = 90      # CPU 风扇未辅助目标 %
gpu_duty_trigger = 90      # GPU 风扇未辅助目标 %
gpu_assist_max_temp = 70   # CPU→GPU 辅助时 GPU 温度上限 °C
cpu_assist_max_temp = 70   # GPU→CPU 辅助时 CPU 温度上限 °C
level2_duty = 95
level3_duty = 100
cpu_to_gpu_level1 = 5      # 百分点，下同
cpu_to_gpu_level2 = 10
cpu_to_gpu_level3 = 15
gpu_to_cpu_level1 = 5
gpu_to_cpu_level2 = 10
gpu_to_cpu_level3 = 15
trigger_delay_ms = 2000
release_delay_ms = 5000
release_hysteresis = 5     # 主风扇占空比与主热源温度的解除回差
```

### 强制冷却（Force Cooling）

这是一个**手动申请的快速降温模式**，默认目标温度 **60°C**，用于游戏后、关机前主动降温。温度升高
**不会自动开启**它；手动打开后也必须先通过温度检查，不会直接拉满：

- 手动打开主界面「强制冷却」开关（或在曲线页勾选并保存）后，控制线程先读取温度：当 CPU 或 GPU **任一
  有效温度 ≥ 60°C** 时，才让两个风扇请求 100% PWM，并绕过普通升速限制。
- 开启时若 CPU 与 GPU 的**有效温度都已低于 60°C**，则立即自动取消这次手动请求，首页开关恢复关闭，
  风扇不会先拉满再退出。
- 强制冷却运行期间，当 CPU 与 GPU 的有效温度都严格低于目标后，自动结束满速覆盖并把开关恢复关闭。
  等于目标不算低于；任一热源仍在目标或以上就继续保持。
- 自动取消或结束之后，不会因温度再次升高而重新开启；必须再次手动打开。再次点击关闭会立即取消覆盖。
- 传感器失效时不会把它当成低温：刚手动开启时读数失效会保持待检查，不会启动也不会取消；已经激活时
  失效的 CPU/GPU 读数会保守保持强制冷却。没有独显时不要求 GPU 读数；有独显但处于空闲暂停的缓存温度
  **不再视为可解除的低温**，而会等待一次新的有效 GPU 读数。强制冷却启用期间不会进入空闲暂停，已经
  暂停的会在下一次采样恢复 nvidia-smi 查询。
- 强制 100% 是保护性覆盖，优先于 `max_speed` 和普通升降速；后端仍只会收到合法的 0–100% 请求。
- 激活时主界面状态会显示「强制冷却」，底部状态栏与托盘提示也会标注；Fan Assist 激活时显示「联动辅助」。

```toml
[force_cooling]
enabled = false
target_temp = 60
```

旧版的 `cpu_temp` / `gpu_temp` / `hysteresis` / `trigger_delay_ms` / `release_delay_ms` 字段已不再使用；
保存后会改写为单一的 `target_temp`。v2.15 会把旧文件（`settings_version < 3`）的目标从 87°C 迁移
为 60°C 并保留启用状态；之后保存的新版本会保留你自定义的目标温度。这里的 `enabled` 只是强制冷却的
手动请求开关，曲线控制已不再有模式开关。强制冷却与联动辅助由同一个纯
策略层计算，但界面和配置彼此独立，不会各自直接写 EC。实际温控效果仍应在对应机型上验证。

## 风扇曲线

![风扇曲线](docs/screenshot-curve.png)

曲线窗口里除了温度-转速点，还可以设置：

- 安全温度（达到即 100%）、更新间隔、过渡温度、升降速限制
- 首页显示转速 / 功耗
- **显示 PCH 温度 / 显示硬盘温度**（分开开关，关闭后完全不读取）
- PCH / 硬盘各自的刷新间隔（1–60 秒）

### 默认曲线（v2.11.1）

- CPU、GPU 两条默认曲线的最低点都是 **8%**（30°C 及以下保持 8%），不再从 0% 起步。
- GPU 默认曲线在 **87°C 及以上为 100%**；CPU 默认曲线仍到 100°C 才达到 100%。
- GPU 默认安全温度为 **87°C**：达到后立即请求 100% 并绕过普通升速限制；CPU 默认安全温度保持 95°C。
- 修改只作用于新建的默认曲线和曲线编辑器的「恢复默认」。已有 `curve.toml` 不会被升级覆盖；
  需要采用新默认值时，请在曲线编辑器点「恢复默认」后保存，或备份并删除旧 `curve.toml` 让程序重新生成。

## 系统要求

- Windows 10 / 11 x64，管理员权限（WMI 后端也需要管理员打开 ACPI WMI 块）
- Intel CPU（MSR 温度 / 功耗路径）
- 可选：NVIDIA 显卡 + NVML（没有时 GPU 风扇使用 CPU 曲线，`[gpu_cpu_only]` 只提供转速上限）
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
log_level="normal"   # normal / debug
pcie_saving=false    # 南桥（PCH）降温开关状态，启动时自动恢复
```

风扇目标转速、曲线调校、温度显示和两个风扇策略的开关都保存在 `curve.toml`。
`config.toml` 只保留后端、温度来源、调试日志、GPU 空闲检测和每个风扇的 `max_speed` 普通目标上限（`safety_temp` 强制散热与强制冷却不受该上限约束，始终可到 100%）。
旧版的 `target_temp`、`target_temp_offset`、`ctrl_step`、`ctrl_interval`、`min_speed_list`、
`power_sample_count`、`hw_detect_interval` 已不再使用；包含这些键的旧配置仍可加载，它们会被忽略。

功耗现在只用于首页显示，取最近 5 个有效采样的平均；不再参与任何风扇决策。没有 CPU 功耗计数器时
曲线控制仍可正常运行，只是在开启「显示功耗」时没有 CPU 功耗数值。

### 仅曲线控制（v2.17）

- v2.17 删除了原始温度步进/功耗最低转速控制律和曲线编辑器的「启用曲线调速」开关；
  软件接管期间始终按 `curve.toml` 的 CPU/GPU 曲线调速。
- 旧 `curve.toml` 若含 `enabled = false`，首次加载会把原文件逐字节备份为
  `curve.toml.pre-v2.17.bak`（已有同名备份则加序号），保留全部曲线/联动/冷却设置并改写为纯曲线配置；
  只有备份成功才改写，备份失败会保留原文件并报错。
- 曲线文件缺失时仍会生成默认曲线；已有文件损坏或无效时不再退回旧算法，而是**拒绝软件接管风扇**，
  风扇留在 EC 自动控制，并在界面显示错误、日志写明原因。
- 暂停、退出、启动失败仍交还 EC auto；强制冷却、风扇联动辅助、GPU 空闲时的 CPU-only 风扇策略均保留。

## 更新记录

完整改动、审查修复、未完成事项与验证范围见 [win/CHANGELOG-Windows.md](win/CHANGELOG-Windows.md)。近期版本摘要：

- **v2.9.2**：修复第二轮复核问题：NVML 错误码判断（5=ALREADY_INITIALIZED、6=NOT_FOUND）、GPU
  已确认存在但首次温度读取失败时风扇 2 进入 100% 保守保护（界面显示“GPU 保护中”）、
  `run_process_capture()` 终止与等待后确认子进程退出（新增 `ProcessStatus::ReapFailed`）；
  补齐 GPU 状态矩阵、NVML 原始返回码与子进程回收故障注入测试，并在本机真机验证。
- **v2.9.1**：修复 `TimedSensors` 超时后对象悬空与 `GpuSensors`/NVML 生命周期并发问题；GPU 状态改为
  三态并在未知且无读数时对风扇 2 采取 100% 保守保护；修复截图 `GetDIBits` 空 HDC 与 GDI 清理；
  统一曲线 32 点容量与表格补点校验；`Engine::config()` 返回副本；统一 `run_hidden`/`run_capture`
  子进程工具并修复管道死锁与超时；日志轮转计入已有文件大小并处理失败/删除/替换恢复。
- **v2.90**：按深度代码审查报告修复 32 项问题：安全温度/强制冷却绕过 `max_speed` 且立即 100%、
  温度冻结墙钟上限、EC `set_auto` 安全交还不被无响应锁存拒绝、WMI watchdog/读回确认与写失败重试、
  DCHU 未确认即拒绝启动、传感器辅助通道超时不毒化进程、`TimedExecutor` 异常隔离、日志轮转与
  路径/DCHU 导出符号安全加载、`Engine` 故障锁存后拒绝假成功热更新、配置注释保留、曲线迁移备份
  不覆盖/只读提示、`/probe` 纳入单实例锁、后台化自启/电源计划操作、曲线编辑器适配小屏与跨标签
  安全温度草稿、强制冷却完成持久化并发修复、SDK 磁盘温度结构、PawnIO 返回值与文件大小校验等。
- **v2.17.7**：补齐审查遗留项：DCHU FanMode 原值捕获与恢复、WMI `set_auto` 读回确认、NVML 失败指数退避、
  电源计划原值持久化与失败回滚、低斜率 slew 精度、`Engine` 启停移出 UI 线程、UTF-8/长路径支持、
  睡眠唤醒后刷新磁盘与显示传感器；新增 CI 与对应测试。
- **v2.17.6**：修复 `TimedSensors` 提前返回缺花括号导致 GPU 恒超时的回归；EC 外层期限提高到 15000 ms；
  `/probe` 区分 GPU 未检测到/超时；修正配置写回、截图位图、自启动删除结果等隐藏问题。
- **v2.17.1–v2.17.5**：曲线保存原子替换与迁移备份、CPU/GPU 持续失败安全交还 EC auto、后台更新唤醒修复、
  EC/PCH/磁盘/传感器有界超时与硬件状态不确定提示、WMI watchdog 与 nvidia-smi 管道加固、
  GPU 输出严格解析与未知利用率保护。
- **v2.17**：删除旧的温度步进/功耗最低转速控制律，软件接管时只保留曲线控制。
- **v2.15–v2.16**：设置热更新不重启 EC 并保留温度缓存；强制冷却自动结束写回失败重试；风扇写入首次失败
  退避重试；日志与显示刷新减负。
- **v2.8–v2.14**：配置范围检查、PCH/硬盘/PCIe 后台采集分离、性能与资源优化、风扇联动辅助与强制冷却、
  曲线编辑器分页与默认曲线调整。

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

**浮生如梦三千** — Windows 移植与维护（WMI 后端、界面、PCH / 硬盘温度功能）。当前版本 **v2.9.2**。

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