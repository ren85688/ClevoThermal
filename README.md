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
`config.toml` 只保留后端、温度来源、调试日志、GPU 空闲检测和每个风扇的 `max_speed` 硬上限。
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

### 安全与并发修复（v2.17.1）

- `FanCurve` 插值缓存在曲线加载和热更新时由单线程预构建；运行期 `speed_at` 只读缓存，不再从采样线程或
  两个风扇线程修改 `mutable` 向量。编辑器在 UI 线程重建本地副本；若缓存过期，只使用线程局部临时结果。
- CPU 温度连续 **3 次**读取失败才视为持续故障：短暂失败在宽限窗口内沿用最后一次有效温度，恢复后计数清零；
  第三次失败会锁存故障、让风扇线程停止写入，等两个线程都退出确认后再把双风扇交还 EC auto，避免在途写入
  覆盖最终状态。主界面进入持续错误状态，必须手动重载。
- `curve.toml` 保存改为同目录 `.tmp` 写入，检查 `flush`/关闭成功后再用 `MoveFileExW` 原子替换；失败保留旧文件
  并清理临时文件。联动、策略和迁移保存都使用同一条原子保存路径。
- CPU 功耗显示只在“本次能耗读取成功且与上次基准成对”时计算；失败时保留上一次能耗与时间基准，下次成功
  按完整时间差计算，不再把跨周期能量算成一个周期导致功耗偏高，也不会把缺少基准的首个读数写成 0 W。
- GPU 空闲暂停现在要求本轮 `gpu_meter` 成功、`util_pct` 是新鲜值；超时/失败时沿用上次温度显示但绝不发起
  空闲进程查询或进入暂停。
- 功耗环形历史容量由 120 降到 5，与当前唯一的五样本平均窗口一致，每个风扇历史减少约 920 字节。
- 新增回归：缓存只读并发与纯回退、备份失败保留旧文件、临时文件创建失败保留原子保存目标、CPU 功耗读失败
  后不虚高、温度短暂失败保持/持续失败停机、超时 GPU 不进入空闲暂停。

### 异步更新与传感器故障加固（v2.17.2）

- 后台曲线更新完成后在释放互斥锁后调用条件变量 `notify_all()`；修改曲线后立即暂停、重载、退出，或故障与
  更新同时发生时，UI 不再永久阻塞在 `finish_curve_updates()` 上。
- CPU/GPU 传感器持续故障交还 EC auto 时，每个风扇独立检查返回值，失败最多重试 3 次（间隔 100ms）；
  `Engine::stop()` 也会按风扇检查并重试，并记录最终是否成功。
- 故障停机不再在等待 2.5 秒后抢跑最终 auto：采样线程会等待两个风扇线程退出确认；若在途 EC 写入超过
  2.5 秒，每 2.5 秒记录一次明确告警并继续等待，线程退出后才执行最终 auto 恢复。
- GPU 有独立的连续失败计数：短暂失败保持最后温度；连续 3 次 `gpu_meter` 超时/失败（GPU 存在且不是在
  正常空闲暂停中）触发 GPU 温度故障，停止软件调速并把双风扇交还 EC auto；正常空闲暂停不调用 meter，
  不增加失败次数。仅进程查询超时不算 GPU 温度读取失败。
- 若最终 EC auto 恢复失败，快照记录 `auto_restore_failed`，主界面明确显示「交还 EC 自动控制失败，请立即
  检查风扇状态」，不会再声称已恢复；暂停时恢复失败也进入错误状态。
- 新增回归：CPU 故障时 fan1 前两次 auto 失败后第三次成功、fan2 第一次失败后重试成功；GPU 持续超时触发故障、fan2
三次 auto 都失败时快照标记恢复失败且 fan1 已 auto；正常 GPU 空闲暂停跨采样不增加失败计数。

### EC 调用超时与硬件状态不确定（v2.17.3）

- 真实风扇 EC 后端（WMI 与 PawnIO/Hybrid）统一包在 `TimedEc` 中：所有 `init/set_speed/set_auto/read_rpms`
  由一个专用 I/O 线程执行，调用方最多等待 **3500 ms**。超时返回 `kEcTimeout (-2)`，后端永久标记
  `unresponsive`，之后的调用立即失败，不再让另一个线程排队等同样的超时。
- 卡死的原生调用无法安全取消，因此超时后挂起的 I/O 工作线程与其状态会被刻意分离（detached），不会被
  `Control/Engine/UI` 线程 join；正常空闲或正常完成的 I/O 线程仍会退出并释放真实后端。
- ACPI WMI 层另有 **3000 ms** 硬期限和统一监督线程，覆盖风扇 EC、WMI CPU 温度、WMI watchdog/RPM 与进程内
  所有 WMI 调用者；原生 `WmiExecuteMethodW`/打开过程超过期限后，其余 WMI 调用直接失败，不再抢 `g_mu`
  或无限阻塞采样线程。`WmiEc::unresponsive()` 会把该状态传给外层 `TimedEc`。
- 任一次 `init/set_speed/set_auto/read_rpms` 超时都会触发明确错误；采样线程看到后端 unresponsive 后
  锁存 `Snapshot::ec_unresponsive`，风扇线程由 `halt_requested()` 退出。UI 显示「EC 底层操作超时，
  硬件状态不确定」；此时自动控制恢复调用会快速失败并如实显示交还 EC auto 失败，而不是宣称已经恢复。
- UI 对故障引擎的停止、销毁缓存都变为有界等待；`Control::stop()` 与 `Engine::stop()` 不再被永不返回的
  EC 原生调用卡死。若挂起调用日后自行返回，分离的 I/O 线程会清理并释放其资源。
- 回归测试使用 `BlockingEc` 模拟永不返回的驱动调用：验证 80 ms 超时测试中调用在期限返回 `kEcTimeout`、
  后续 `set_auto` 在 200 ms 内快速失败且不触碰卡死后端、销毁 wrapper 不超过 500 ms、放行阻塞调用后
detached worker 释放资源；`Control::stop()` 在底层调用仍卡住时小于 1200 ms 返回并正确锁存状态。

### 后台显示、传感器与管道修复（v2.17.4）

- 新增通用 `TimedExecutor`（detached 单 I/O 线程 + 有界等待）。**PCH 温度读取/关闭**和**磁盘温度读取**
  各自最多等待 **3500 ms**；超时后后端标记 unresponsive，后续调用立即失败，不再阻塞
  `DisplaySensors::stop()`/退出。磁盘超时不覆盖 UI 上最后一次有效温度列表。
- 真实 MSR/PawnIO/NVML 传感器由 `TimedSensors` 包装：`open`、CPU 温度/能耗、GPU meter、GPU 客户端查询
  最多等待 **6000 ms**（长于 nvidia-smi 的 5000 ms，让正常子进程超时先返回）。超时后
  `ISensors::unresponsive()` 为真，采样器发布 `Snapshot::sensor_unresponsive` 并停止软件调速；UI 单独提示
  传感器底层调用超时。挂起的原生调用线程同样被隔离，不会阻止 `Control::stop()`/退出。
- `run_capture` 不再先等 nvidia-smi 退出再读管道：用 `PeekNamedPipe`/`ReadFile` 在等待期间持续排空
  stdout/stderr，避免输出超过 64 KiB 管道容量时子进程与父进程互相等待；输出上限 1 MiB，超时/超限会
  终止并回收进程。nvidia-smi 的 5000 ms 期限保持不变。
- WMI 风扇后端记录每风扇自动/手动状态：单风扇 `set_auto` 成功后禁止混用 `0x68` 写入，`set_speed` 仅在
  两个有效 duty 都存在且都非自动时才更新状态；写入失败不再提前污染 `duty_`。watchdog 连续两次回读失败
  也会恢复 EC auto 并把 WMI 后端锁存为 unresponsive，而不是无限重试且不报错。
- UI 定时器只有在 `Control` 快照序列或显示传感器代次变化/重新显示时才重绘，不再每秒无条件
  `InvalidateRect`；`DisplaySensors::configure` 仅在显示开关或刷新间隔实际变化时重排 PCH/磁盘/PCIe 查询，
  修改联动/强制冷却参数不会顺带强制硬件轮询。风扇降速中间帧的显示频率随采样周期更新。

验证：新增 `BlockingSensors`/`TimedExecutor` 回归覆盖传感器超时快速失败、detached 资源释放、控制层
`sensor_unresponsive` 锁存与有界 stop；显示 worker 测试确认无关策略修改不触发额外 PCH/磁盘/PCIe 读取。

## 风扇联动辅助与强制冷却（v2.9 起）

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

### 设置热更新与温度缓存（v2.15）

- 点击首页「风扇联动辅助」「强制冷却」、托盘紧凑模式，或在曲线编辑器保存后，通过
  `Engine::update_curves` 原地更新规则：不关闭 EC 后端、不把风扇交还 auto，也不重建控制历史。
- 重绘前的 CPU/GPU 温度、GPU 模式、平均功耗和已应用的风扇占空比保留在快照中；只重置曲线回差，以及
  配置确实改变或已禁用的联动/强制冷却状态，然后立即采样一次，让新规则尽快生效。
- 新规则评估前，风扇线程以缓存的上次实际占空比初始化，不再回到启动时的 20%，因此切换设置不会出现
  先掉速再猛冲的“乱转”。
- 完整重载或暂停后恢复也会用上次快照预填新 `Control` 的温度与占空比，窗口不会先闪成 0°C 再刷新；
  后端或温度源切换仍按完整重载执行。

### 稳定性与日志修复（v2.16）

依据代码审查逐项修复了热更新和异常路径上的状态问题：

- 普通曲线点修改不再调用 `FanPolicy::reset()` 清空全部策略；联动配置只在自身改变/禁用时清理，强制冷却
  保持启用时保留运行中的锁存。手动重新开启会显式清除上一次的完成锁存，避免“结束后再次点开无效”。
- nvidia-smi 超时只复用显示值，不再把缓存功耗重复加入 GPU 功耗历史；平均功耗不会因连续超时被旧值拉高。
- 强制冷却的解除必须有新鲜的 CPU 与 GPU 读数（无独显时忽略 GPU）；空闲暂停的缓存 GPU 温度不能解除。
- 风扇线程首次 EC 写入失败也采用 1 秒退避重试而不是退出；主界面状态与托盘显示「控制异常」及
  「风扇写入失败，重试中」，恢复后自动清除错误。
- 强制冷却自动结束写回 `curve.toml` 失败时，首页开关保持原状并每 5 秒重试，不再把 UI 标记为关闭却留下
  磁盘上的 `enabled=true`。手动关闭/成功写入会清除待写状态。
- 设置热更新移出 UI 线程：只排队最新请求，停止/重启控制线程和等待阻塞查询在后台执行，完成后通过窗口
  消息通知；显式暂停、完整重载、退出才会等待队列结束。更新失败会回滚显示与配置文件。
- 日志等级改为原子变量，关闭 Debug 时 `debug/debugf` 不获取日志互斥锁；普通/调试日志走 stdio 缓冲，
  只有 ERR 立即 `fflush`，正常退出调用 `shutdown_log()` 统一刷新并关闭。

## 健壮性与后台采集（v2.9）

- 配置中的整数先按原始 `int64_t` 检查范围，再转成 `int`；浮点时间先检查上下限再换算毫秒。
- 磁盘枚举时间与温度采样时间分开：没有可读温度的磁盘时每 30 秒才重新枚举一次，不再随每次刷新重扫。
- PCH、硬盘温度和 PCIe 省电状态由独立后台显示线程采集，UI 只绘制快照；窗口隐藏时该线程不轮询。

## 性能与资源优化（v2.8）

- 双风扇 RPM 合并为一次读取；`show_rpm=false` 时不再访问转速。
- 曲线插值系数按控制点缓存，编辑器重绘不再反复分配插值参数；温度点上限 32。
- 达到目标转速后，风扇线程只等新的温度快照；采样线程的等待可被停止请求立即唤醒。
- GPU 进程列表最多每 5 秒查询一次；隐藏到托盘后停止 PCH、硬盘和 PCIe 状态检查。
- 缓存磁盘枚举与型号，改用固定栈缓冲区；功耗历史与主界面绘制减少动态分配。
- PawnIO、AcpiBridge、DCHU、MSR/PCH 和曲线编辑器字体等资源补齐失败/退出清理。

完整改动、明确未做的事项与验证方式见 [更新记录](win/CHANGELOG-Windows.md)。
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

**浮生如梦三千** — Windows 移植与维护（WMI 后端、界面、PCH / 硬盘温度功能）。当前版本 **v2.17.4**。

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
