# ClevoFanControl Windows 版 v2.9.9

> 当前发布版本为 **v2.9.9**。最新功能、安装和配置以
> [项目 README](https://github.com/ren85688/ClevoThermal/blob/main/README.md)
> 与 [CHANGELOG-Windows.md](./CHANGELOG-Windows.md) 为准；
> 本文件保留早期 Windows 移植的架构与协议说明，其中“v1.9”等小标题是当时的历史记录。

> **上游项目**：[ClevoFanControl 3.0.0](https://github.com/elight2/ClevoFanControl)，作者 **elight2**。
> 源码地址：https://github.com/elight2/ClevoFanControl
> 本 Windows 版（v1.0）是该项目的移植衍生版本，复用了它的控制逻辑、配置格式与 EC 协议实现；
> 许可证：GPL-3.0，正式文本见随包的 `LICENSE`。

> **此软件会向 EC 芯片发送命令，有可能造成电脑损坏，上游作者与本移植版均不对后果负责。**
> 只在你确认机型兼容、且能接受风险时使用。首次使用请先跑 `/probe` 自检。

这是 ClevoFanControl 3.0.0（原版仅支持 Linux）的 Windows 移植衍生版。沿用其 EC 协议与部分硬件访问
思路，Windows 侧提供托盘界面、风扇曲线编辑器与后端/传感器实现。v2.17 起已删除上游原有的
温度步进/功耗最低转速控制律，软件接管时只使用 `curve.toml` 的 CPU/GPU 曲线。

v1.9 起默认使用 BIOS 的 ACPI WMI 方法控制风扇（不需要第三方驱动），PawnIO 退为可选后端；
CPU 温度可以从 MSR（PawnIO）或 EC（WMI）读取，见下面的“EC 访问架构”。

## 已适配的硬件

开发与验证环境：

- 机型：HASEE NH5xJNX（Clevo NH5xJNX 模具，Insyde BIOS）
- CPU：Intel Core i9-12900KS（Alder Lake）
- GPU：NVIDIA GeForce RTX 3070 Laptop
- 系统：Windows 11 x64

EC 协议沿用原版在 Clevo n960kp 上验证的 IT5570 方案（端口 0x62/0x66，风扇命令 0x99），
其他 Clevo 机型**不保证可用**。请先用自检确认 EC 有响应。

## 系统要求

- Windows 10 / 11 x64
- **管理员权限**（WMI 控制路径也需要管理员才能打开 ACPI WMI 块）
- 可选：**PawnIO**（签名内核驱动，`C:\Program Files\PawnIO`）。只在 `temp_source=pawnio`、
  `temp_source=auto` 且 MSR 可用、或 `ec_backend=pawnio` 时需要；`temp_source=wmi` + WMI 控制时完全不需要
- Intel CPU（MSR 温度走 `IA32_PACKAGE_THERM_STATUS` / `IA32_THERM_STATUS`，功耗走 RAPL；
  只在这些 MSR 可用时才需要 PawnIO）
- 可选：NVIDIA 显卡 + NVML（没有时风扇 2 使用 CPU 曲线；`[gpu_cpu_only]` 只提供转速上限）

## EC 访问架构（v1.9）

风扇控制默认走 BIOS 的 ACPI WMI 方法（`\_SB.WMI.WMBB`，GUID `ABBC0F6D-8EA1-11D1-00A0-C90629100000`），
由 Windows 的 ACPI 驱动执行，BIOS 内部用 `EC.PATM` 互斥体与系统自身的 EC 访问串行——**不需要任何第三方驱动**。

| 数据 | 路径 |
| --- | --- |
| 风扇 duty / 恢复自动 | 默认：WMI 方法 `0x68` / `0x69`；`ec_backend=pawnio` 时走 PawnIO `LpcACPIEC`（`0x99`） |
| 风扇 RPM | 默认：WMI 方法 `0x0C` 的转速计数换算；PawnIO 后端用官方 `_DSM` |
| CPU 温度 | 由 `temp_source` 决定：`pawnio` = MSR（`0x1B1`/`0x19C`，需要 PawnIO）；`wmi` = EC（`0x63`/`0x64` 的 local/remote，无驱动）；`auto` = 先 MSR，失败再用 EC |
| CPU 功耗 | 只有 MSR 路径能读（RAPL `0x606`/`0x611`）；EC 温度模式下显示“不可用” |
| GPU 温度 / 功耗 | NVML（`nvml.dll`，不经过 EC） |

配置里两个开关都在 `config.toml` 的 `[general]`：

```toml
ec_backend="auto"    # auto（WMI 优先，失败回退 PawnIO）/ wmi（只用 WMI）/ pawnio
temp_source="auto"   # auto（MSR 优先，失败用 EC）/ pawnio（只用 MSR）/ wmi（只用 EC）
```

- `ec_backend="auto"` + `temp_source="wmi"`：**完全无驱动**（不加载 PawnIO，功耗显示不可用）。
- `ec_backend="auto"` + `temp_source="auto"`：控制走 WMI，温度优先 MSR（需要 PawnIO）。
- `ec_backend="pawnio"`：v1.8 的行为（PawnIO 写 duty，`_DSM` 读 RPM）。

WMI 写操作会做读回校验：写入后约 1.5 s 读回 duty，连续两次不符就自动用 `0x69` 交还 EC 自动控制并停止接管，
不会把风扇留在错误的占空比上。

随包附带（只有 PawnIO 路径需要）：

```
LpcACPIEC.bin     PawnIO EC 模块
IntelMSR.bin      PawnIO MSR 模块
```

## 快速开始

1. 解压整个文件夹到**可写目录**（例如 `D:\ClevoFanControl`，不要放在 `Program Files`）。
2. 先做硬件自检（只读，不写风扇）：
   右键开始菜单 → “终端(管理员)” / “PowerShell(管理员)”，执行
   ```powershell
   cd D:\ClevoFanControl
   .\cfc.exe /probe
   ```
   弹窗会列出：驱动是否加载、EC 是否响应、CPU 温度与功耗、GPU、双风扇转速。
   任何一项 `[失败]` 都说明这台机器暂不支持，请先不要继续。
3. 正常使用：双击 `cfc.exe`，Windows 会弹一次 UAC，确认后程序进入托盘（关闭窗口只是隐藏，调速继续）。
4. 只想看看界面：`.\cfc.exe /sim`（模拟数据，不需要管理员，不碰硬件）。
5. 托盘图标右键：显示主界面 / 暂停调速 / 开机自启 / 重新加载配置 / 退出。

## 界面

- **CPU 风扇 / GPU 风扇** 两张卡片：默认显示当前温度、曲线目标、占空比；
  转速和功耗默认隐藏（在曲线编辑器里单独开启）。
- GPU 卡片右上角显示 `独显模式`（跟随显卡温度/功耗）、`仅 CPU 模式`（独显空闲或确认无独显）、
  `GPU 保护中` / `GPU 状态未知`（独显存在或状态未知但暂无可信温度读数，风扇 2 临时强制 100%）。
- 状态：`运行中`（已接管双风扇）/ `已暂停`（EC 自动控制）/ `错误`（见底部红字与 `cfc.log`）。

按钮：

| 按钮 | 作用 |
| --- | --- |
| 暂停调速 / 开始调速 | 暂停时立即把两个风扇交还 EC 自动控制 |
| 风扇曲线 | 打开曲线编辑器，拖动即可改温度→转速映射 |
| 重新加载 | 重新读取 `config.toml` 与 `curve.toml` |
| 配置目录 | 打开配置文件所在目录 |
| 退出 | 交还 EC 自动控制并退出 |

勾选 **开机自启** 会创建计划任务 `ClevoFanControl`（登录时以最高权限运行，不弹 UAC）。
再次取消勾选即可删除。

## 风扇曲线（推荐）

点主界面的 **风扇曲线** 打开编辑器（窗口约 980×650，125% 缩放下更大）：

- 左侧：CPU / GPU 两个标签页，横轴温度（30-100 °C），纵轴转速（0-100%）；
- **拖动圆点**调整；**空白处双击**添加点；**右键**删除点（至少保留 2 个）；
- **鼠标悬停**在圆点上会显示「温度 °C → 转速 %」预览；拖动时预览跟随鼠标，不会再和右上角文字重叠；
- 红色虚线是安全温度，说明文字画在**底部温度轴**上；温度达到它时强制 100%；
- 右侧 **自定义转速表**：90/85/…/45 °C 十行，可直接改 CPU、GPU 百分比，改完曲线同步更新；
- **更新间隔**：兼容原 1-10 秒配置；实际控制采样周期最多 2 秒，默认 2 秒；
- **过渡温度**：温度变化小于该值时保持当前转速，避免温度小幅抖动导致风扇反复加减速（0 = 关闭，默认 3 °C）；
- **升温确认**：温度上升需保持超过过渡温度这么久，曲线目标才上调（0-60 秒，默认 6 秒；0 = 关闭）。
  用于过滤打开窗口、短暂前台任务等只持续一两拍的温度尖峰，避免风扇突然起转又降速；降温立即生效，
  达到安全温度仍立即请求 100%；
- **升速 / 降速**：占空比变化速度（%/秒，默认 10 和 10）；
- **限制升降速**：取消勾选后不再限速，曲线算出的目标在下一个控制节拍直接生效
  （安全温度本来就不受限速影响）；
- 占空比按 **200 ms 节拍**（`tick_ms`）小步调整，而不是每秒跳一次；EC 写入失败会退避 1 秒，
  避免在 ACPI 复位 EC 时反复重试；
- **显示转速 (RPM)** / **显示功耗 (W)**：两个独立开关，**默认都关闭**。打开哪个，主界面就多一行，
  后台也不再读对应数据（转速是 EC 端口事务，功耗是 RAPL MSR），窗口高度会随行数自动缩小；
- **保存并应用** 写入 `curve.toml` 并在后台原地热更新，无需重启、不重置风扇占空比；
- v2.17 起只有曲线控制，原始算法和「启用曲线调速」开关已删除。

默认曲线取自参考表（CPU：45 °C 15% → 50 20% → 55 26% → 60 35% → 65 45% → 70 58% →
75 69% → 80 82% → 85 88% → 90 95%，100 °C 100%；GPU 在 50/55/60/75/85/90 °C 略高），
安全温度 95 °C，过渡温度 3 °C，升温确认 6 秒，升降速 10 %/秒。曲线用**单调三次插值**，点与点之间是平滑的，
不会过冲，也不会出现折线拐角。

> 之前版本 CPU 温度读的是 DTS 的“距 TjMax 余量”却没有换算，显示值会偏低（例如真实 79 °C 显示 21 °C）。
> 本版已改为 `TjMax - 余量`，曲线/安全温度请按修正后的真实温度重新检查一遍。

`curve.toml` 与 `config.toml` 放在同一目录，也可用文本编辑器直接改：

```toml
interval = 2       # 曲线模式采样周期（秒）
transition = 3     # 过渡温度（°C）
up_confirm_sec = 6 # 升温确认时间（秒）；短于此时长的温升尖峰不提高目标，0 = 关闭
up_rate = 10       # 升速 %/秒
down_rate = 10     # 降速 %/秒
rate_limit = true  # false = 不限速，目标直接生效
tick_ms = 200      # 曲线模式控制节拍（毫秒），越小越平滑、EC 写入越多
show_rpm = false   # 主界面显示转速（默认关闭）
show_power = false # 主界面显示功耗（默认关闭）

[cpu]
safety_temp = 95
points = [[30, 0], [45, 15], [50, 20], [55, 26], [60, 35], [65, 45],
          [70, 58], [75, 69], [80, 82], [85, 88], [90, 95], [100, 100]]

[gpu]
safety_temp = 95
points = [[30, 0], [45, 15], [50, 23], [55, 30], [60, 38], [65, 45],
          [70, 58], [75, 70], [80, 82], [85, 95], [90, 100], [100, 100]]
```

温度必须严格升序。曲线控制同样受 `[cpu]/[gpu]` 里的 `max_speed` 上限约束；
转速变化按 `up_rate`/`down_rate`（%/秒）限速，避免风扇突跳。温度上升需持续超过 `transition` 至少
`up_confirm_sec` 秒才提高目标；降温仍立即生效。温度达到 `safety_temp` 时**不受确认与速率限制**，直接跳到 100%。点与点之间按单调三次插值计算，所以表格里看到的
45/50/…/90 行与实际控制值一致。

## 性能 / 后台占用

这版针对后台 CPU 占用做了几处改动：

- GPU 数据改用 **NVML**（`nvml.dll`，驱动自带）直接读取，不再每次采样都启动一个
  `nvidia-smi` 进程；只有独显休眠检测需要进程列表时才调用 `nvidia-smi`；
- 默认采样周期从 1 秒改为 **2 秒**；
- 转速和功耗显示**默认关闭**，因此默认就不读 EC 转速和 RAPL 功耗；需要时在曲线编辑器里打开；
- 窗口隐藏时不再重绘，托盘提示 5 秒更新一次；
- 转速变化按 `up_rate`/`down_rate`（%/秒）限速，不会因为温度抖动而频繁写 EC。

如果还嫌占用高：优先关掉转速和功耗显示，并把曲线点调平缓。为保护温度新鲜度，不会因长采样配置延迟控制采样。

## 配置

`config.toml` 只保留后端、温度来源、日志、GPU 空闲检测以及各风扇的 `max_speed` 上限，文件内已有中文注释。
v2.17 已删除原始温度步进/功耗最低转速控制律：`target_temp`、`target_temp_offset`、`ctrl_step`、
`ctrl_interval`、`min_speed_list`、`power_sample_count`、`hw_detect_interval` 均不再使用，旧文件中的
这些键会被忽略。`curve.toml` 中的旧 `enabled=false` 会在备份原文件后自动迁移为纯曲线控制。

### 温度来源与风扇后端

`[general]` 里两个开关决定硬件访问方式：

```toml
ec_backend="auto"    # auto / wmi / pawnio  —— 风扇 duty 走哪条后端
temp_source="auto"   # auto / pawnio / wmi  —— CPU 温度走哪条后端
```

- `pawnio`：MSR 温度（需要 PawnIO；精度最好，还能显示 CPU 功耗）。
- `wmi`：EC 温度（`0x63`/`0x64` 的 local/remote，无驱动；功耗不可用）。
- `auto`：MSR 优先，失败自动退回 EC；`ec_backend` 同理，WMI 优先、失败退回 PawnIO。

`ec_backend="wmi"` + `temp_source="wmi"` 的组合**完全不加载任何第三方驱动**；
本机实测控制正常、温度与 MSR 相差 1-3 °C。

### CPU 温度来源（MSR 模式）

`temp_source=pawnio` 或 `auto` 走到 MSR 时，读的是 Intel 的 DTS（数字温度传感器）MSR：

- `MSR 0x1B1`（IA32_PACKAGE_THERM_STATUS）：封装温度，bits[22:16]；
- `MSR 0x19C`（IA32_THERM_STATUS）：每个核心的温度，bits[22:16]；
- `MSR 0x1A2`：TjMax，bits[23:16]（本机为 100 °C）。

**关键点：这些 bits 不是绝对温度，而是“距 TjMax 的余量”**（0 = 已在 TjMax，
20 = 比 TjMax 低 20 °C）。所以真实温度 = `TjMax - 余量`，例如余量 21、TjMax 100 → 79 °C。
旧版漏了这一步，才会出现“100 - 显示值 = 真实值”的现象，本版已修正。

默认 `cpu_temp_source="auto"` 会**同时**读封装温度和所有逻辑核心的温度（逐个核心切亲和性读
`0x19C`），换算后取较大值，避免封装读数偏低或某个核心空闲时低估。也可以在 `config.toml`
的 `[general]` 里显式选择：

```toml
cpu_temp_source="auto"     # auto = max(package, 全核最大)
# cpu_temp_source="package"  # 只用 0x1B1 封装温度
# cpu_temp_source="core"     # 只用 0x19C 全核最大
```

注意 Clevo Control Center / 主板 EC 上的 CPU 温度是**热敏电阻**值，和 DTS 不是同一个传感器，
两者差 5-10 °C 是正常的；和 HWiNFO / Core Temp 的 “CPU Package / Core Max” 才应该对得上。
`cfc.exe /probe` 的弹窗里会多一行“温度诊断”，直接列出两个 MSR 的余量、换算后的温度、有效位、
全核最大值和 TjMax，方便对照。

> 默认曲线是参考值，**请按自己机器的散热情况调整** `curve.toml`。

## 与 Linux 版的差异

| 项目 | Linux v3 | Windows 版 |
| --- | --- | --- |
| EC 访问 | `ioperm` + `inb/outb` | 默认 BIOS WMI（`0x68`/`0x69`，无驱动）；`ec_backend=pawnio` 时 PawnIO + `LpcACPIEC.bin` |
| CPU 温度 | `/sys/class/hwmon` coretemp | `temp_source=pawnio/auto`：PawnIO + `IntelMSR.bin`（MSR `0x1B1` / `0x19C`）；`wmi`：EC `0x63`/`0x64` |
| CPU 功耗 | powercap RAPL | MSR `0x606`/`0x611`（32 位计数器回绕已处理） |
| GPU | sysfs + `nvidia-smi` | 优先 NVML（`nvml.dll`）直读，`nvidia-smi` 仅作回退与进程列表 |
| 调速方式 | 目标温度 + 功耗最低转速 | 仅温度→转速曲线（`curve.toml`，可 GUI 拖拽/表格编辑）；v2.17 已删除原算法 |
| 独显休眠检测 | `power/runtime_status` + 暂停轮询 | 仅“无计算进程时暂停 nvidia-smi”，默认关闭：Windows 没有等价的免费状态读取，且语义不同 |
| 运行方式 | systemd 服务 | 托盘程序 + 计划任务开机自启 |
| 权限 | root | 管理员（启动时自动请求提升，无自定义弹窗） |
| 日志 | journald / stderr | 程序目录 `cfc.log`（超过 1 MB 轮转） |

## 常见问题

**PawnIO 未安装 / 模块缺失**
- 只有 `ec_backend=pawnio`、`temp_source=pawnio`，或 `auto` 且 WMI 不可用时才会用到 PawnIO；
  默认的 WMI 控制路径不需要它。
- 如果日志里出现“WMI backend unavailable … falling back to PawnIO”，说明 BIOS 没有 WMBB 方法
  或方法号不匹配；这时才需要 PawnIO：确认 `C:\Program Files\PawnIO\PawnIOLib.dll` 存在、
  `LpcACPIEC.bin`/`IntelMSR.bin` 与 `cfc.exe` 同目录，并以管理员运行。

**WMI 后端报错（WmiOpenBlock failed / 写回校验不符）**
- `WmiOpenBlock failed (5)` 是权限问题：确认以管理员运行；
- 写回校验只在**写入静止后**（最后一次 `set_duty` 之后约 450 ms）把回读与最新写入值比较：
  限速爬坡时每个 tick 都在写，不会拿新回读去对比旧样本；单次回读不符会重试，并在判定失败前
  原样重发一次占空比。因此正常调速曲线不会触发校验失败。
- 只有重发后回读仍连续不符，程序才会自己 `0x69` 交还 EC 自动控制并报
  “风扇占空比回读与写入目标不一致”。这通常说明该方法号在别的机型上含义不同，
  把 `ec_backend` 改成 `pawnio` 即可。
- 报错文案现在区分原因：**只有真正的底层调用超时**才会显示“EC 底层操作超时”；
  回读不符、回读连续失败、写占空比被连续拒绝分别有自己的提示。
- EC 故障停机且确认已交还 EC 自动控制时，程序会自动重试接管（按 3/6/12/30/30 秒退避，最多
  5 次；成功运行 60 秒后清零计数）；界面状态显示“重试中…”。5 次都失败才停在红色错误状态，
  此时点“重新加载配置”可手动再试。交还 EC 自动控制失败或未确认时不会自动重试。

**Windows Defender 报毒**
PawnIO 是签名驱动，模块来自官方 `PawnIO.Modules` 发布包；若被拦截，请核对文件哈希并添加排除项。
WMI 路径不使用任何第三方驱动。

**风扇转速异常 / 想立刻恢复**
点“暂停调速”或“退出”，程序会把两个风扇交回 EC 自动控制。若程序崩溃或被杀，风扇会停在最后的固定占空比，
断电重启（EC 复位）即可恢复。

**退出后风扇突然拉满**
旧版把“交还 EC 自动控制”的字节顺序发错了。本机固件认 `0x99, fan, 0xFF` 为 auto；
`0x99, 0xFF, fan` 会被当成最大占空比。v1.3 已改成 `0x99, fan, 0xFF`，退出/暂停都会正常交还。
如果仍出现，说明 EC 没接受释放命令（例如被其他风扇软件占用），请把 `cfc.log` 里的
“fans restored to EC auto” 附近内容发出来。

**转速显示“读取失败”**
EC 偶尔会因为自身事务忙而错过一次读取。程序对每次事务重试 2 次，单次失败只在日志里记一条，
下一次采样会继续，不会停掉调速。若持续显示“读取失败”，检查是否被其他风扇软件（Clevo Control Center、
HWiNFO 等）同时占用 EC。

**事件查看器里的 ACPI Event 13 / 15**
这是 `acpiec.sys` 在说“EC 没按预期响应 / 我收到了没请求的数据”。默认的 WMI 路径由 BIOS 在
ACPI 里持 `EC.PATM` 互斥体执行，和系统自身的 EC 访问串行，基本不会再产生这类事件；
`ec_backend=pawnio` 仍可能出现（PawnIO 只共享 `Global\Access_EC`，不和 ACPI 驱动同步），
出现时把 `ec_backend` 改回 `auto` 即可。

**温度/功耗显示不可用**
`temp_source=wmi` 时没有 MSR，所以 CPU 功耗显示“不可用”，温度来自 EC——这是正常现象；
曲线模式只用温度，不影响调速。如果是 `temp_source=pawnio` 却读不到 MSR，说明 PawnIO 没装好
或 CPU 不是 Intel。

**多显卡 / 多显示器**
GPU 数据固定取 `nvidia-smi` 的 GPU 0，与原版一致。

**PrintScreen 没反应 / 截图工具不弹**
本程序以管理员权限运行，系统截图（Snipping Tool）的快捷键无法作用在提权窗口上，
这是 Windows 的 UIPI 限制，不是程序抢了键盘。现在程序在前台时会自己接管 PrintScreen：
把整屏截图复制到剪贴板，并弹出托盘提示，直接 Ctrl+V 即可。托盘菜单也有
“截屏到剪贴板 (PrintScreen)”。需要框选截图时，先让焦点离开本程序再按 PrintScreen。

## 更新记录与许可证

- 每个版本的改动汇总见 [CHANGELOG-Windows.md](./CHANGELOG-Windows.md)；
- `LICENSE` 是上游项目的 GPL-3.0 正式文本，英文原文具有法律效力，必须随程序分发。

## 构建

需要 MinGW-w64（GCC 16，UCRT，POSIX 线程）与仓库内的 `third_party/tomlplusplus/toml.hpp`：

```powershell
# 在仓库根目录
powershell -ExecutionPolicy Bypass -File win\build.ps1
# 产物: win\build\cfc.exe
powershell -ExecutionPolicy Bypass -File win\build-tests.ps1   # 控制律/配置解析单元测试
```

目录结构：

```
win/
  src/       platform / log / portio(WinRing0) / ec_win / sensors_win / config / curve / control / engine / ui / curve_ui / screenshot
  res/       cfc.rc、app.manifest、图标
  tests/     不依赖驱动的单元测试
  config.toml
  build.ps1, build-tests.ps1, package.ps1
```

## 卸载

1. 托盘右键 → 退出（确保风扇已交还 EC）；
2. 删除整个程序目录；
3. 如开过机自启：`schtasks /Delete /TN ClevoFanControl /F`（管理员）。
