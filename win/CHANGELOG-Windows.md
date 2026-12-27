# ClevoFanControl Windows 更新记录

当前版本：**v2.9.9**。

## v2.9.9（2026-12-27）

安全与可靠性修复，重点解决只读自检仍可能写 EC、WMI 回读验证被持续写入饿死、双风扇写入未在外层合并，以及 CI 在 GitHub runner 上的 CPUID 依赖问题：

- **只读自检不再写 EC**：`HybridEc::init()` 只加载驱动并读取 DCHU 原始风扇模式，不再切换到 Custom 模式；
  首次 `set_speed()` 时才 `enter_custom()` 并读回确认。`/probe` 调用 `init()` 后结束不会发送恢复写；
  启动流程在拿到首批温度快照后才进行首次占空比写入。DCHU 写入异常会在首次接管时暴露，连续写失败后交还 EC auto。
- **WMI 回读验证设上限**：首次未确认写入时记录 2 秒验证截止时间 `verify_by_`；持续写入到达截止时间后
  新写入等待 watchdog 完成回读校验，避免 450 ms 防抖被不断推迟。校验失败仍按原逻辑重试/修复并锁存
  `VerifyMismatch`，不再无限延后。
- **双风扇写入外层合并**：`TimedEc::set_speed()` 增加 5 ms 合并窗口，同一批内的两个风扇请求合并为一次
  `set_speed_pair()`（仅 WMI 等支持成对写入的后端），减少串行外层的重复 EC 通信；单请求路径不改变。
- **无 NVIDIA 驱动不再直接判无独显**：NVML 与 nvidia-smi 都不可用时，结合 SetupAPI PCI 设备枚举：
  完整枚举且仅有一个 Intel 显示控制器才判定 Absent；物理独显存在但驱动缺失时保持 Unknown（保守保护）。
- **GPU 空闲暂停限时**：`[gpu_detect]` 暂停倒计时的实际上限为 5 秒，控制采样周期上限为 2 秒，空闲后
  最多约 7~8 秒恢复 GPU 温度轮询；不实现即时硬件活动唤醒检测。旧配置的大数值仍可读取，界面说明同步更新。
- **温度失效保护收紧**：控制采样周期限制在最多 2 秒；热更新不再重置传感器成功时间戳与连续失败计数；
  重载/热更新后的风扇线程等待新快照发布再接管；暂停/恢复或热更新等种子接管遇到强制冷却、曲线安全温度
  或 GPU 保守全速时，不再先写回旧占空比，而是直接写当前应急目标。
- **PCIe 电源计划回滚更可靠**：应用/回滚前重新读取当前活动电源计划，若已被其他软件切走则不再抢回激活；
  写入与回滚均用回读值校验，回滚失败时保留备份并追加错误提示，确认恢复且删除旧备份后才算完成。
- **测试与 CI 修复**：进程捕获测试改用程序自身的 `--cfc-test-sleep` 子进程替代 `ping.exe`，消除慢机器上
  的时限断言抖动；为模拟拓扑测试补齐 DTS/PTS 能力钩子，修复 GitHub runner（AMD/虚拟化 CPUID）上
  核心温度扫描测试 22 项失败的问题。`cfc_tests` + `control_tests` 共 818 项断言通过（跳过需交互桌面
  的实际抓屏测试组），主程序与测试构建无警告。

实机验证（HASEE NH5xJNX，WMI 风扇后端，2026-12-27）：v2.9.9 冷启动 GPU 预读 39°C 后直接进入
GPU+CPU 接管并写入曲线目标（55°C → 26%、39°C → 11%），运行期间按曲线降速无 WMI 回读失配；
`/probe` 在 `ec_backend=auto`（WMI）和强制 PawnIO 下均只读通过，PawnIO 日志只捕获原始 DCHU 模式
（`0,0,0,0`），未出现 Custom 切换或占空比写入。WMI 退出交还仍因 WMBB 无 Auto/Manual 状态字段而
记录为 INFERRED（与 v2.9.8 相同）。

## v2.9.8（2026-12-27）

冷启动改为“温度数据就绪后再接管风扇”，消除启动瞬间 GPU 风扇 100% 转速：

- **就绪前不接管**：启动时如 GPU 存在或状态未知且使用异步温度后端，先做一次有上限的
  GPU 温度预读（nvidia-smi 超时 + 500ms）；预读完成前不创建风扇线程、不向 EC 写占空比。
  GPU 明确无独显时跳过预读，由同步首拍直接进入正常接管。
- **首帧直达目标**：冷启动首帧直接写入首个完整快照算出的曲线目标，不再先写 20% 占位；
  首个完整快照同时包含 CPU 温度与预读到的 GPU 温度，正常启动不再触发保守 100% 保护。
- **失败兜底不变**：预读失败或超时仍按原逻辑进入 `conservative_full`（GPU 风扇 100%），
  持续失败仍交还 EC auto；暂停恢复、Reload、热更新继续沿用已写入的 duty seed 和升降速
  逻辑；EC 初始化与既有控制律未改动。
- **测试与版本**：新增异步 GPU 预读期间零 EC 写入、就绪后首帧直达目标、异步失败回退
  保守保护及同步冷启动直写断言；`cfc_tests` 261 + `control_tests` 559 共 **820 项断言
  全部通过（0 失败）**（控制测试重复运行 2 遍均通过），MinGW-w64 GCC 16.2 主程序与测试
  构建无警告。本轮为模拟测试，未做实机听感/硬件验证。

## v2.9.7（2026-12-27）

风扇曲线新增“升温确认”，抑制短时温升造成的风扇突然起转又降速：

- **短时温升不追**：曲线目标上调前，温度需持续高于上次确认温度至少 `transition`（过渡温度）
  达到 `up_confirm_sec`（默认 6 秒）；等待期间保持原目标，不启动升速斜坡。打开窗口、
  短暂前台任务等只持续一两拍的温度尖峰不会触发风扇起转再降速。
- **安全与降温不延迟**：降温（低于上次确认温度至少过渡温度）仍立即重算目标；达到
  `safety_temp` 仍立即请求 100% 并绕过确认与升降速限制；初始启动、曲线切换、热更新仍
  立即应用并清空待确认状态；其他既有控制逻辑不变。
- **可配置**：`curve.toml` 新增 `up_confirm_sec`（0-60 秒，默认 6，0 = 关闭）；曲线编辑器
  “曲线与冷却”页新增“升温确认”输入框；旧 `curve.toml` 缺少该键时按默认 6 秒处理，
  `settings_version` 升至 5。
- **测试与版本**：新增短尖峰忽略、持续升温确认、降温立即生效、旧配置默认值、范围校验与
  读写 round-trip 测试；`cfc_tests` 261 + `control_tests` 546 共 **807 项断言全部通过
  （0 失败）**，MinGW-w64 GCC 16.2 主程序与测试构建无警告。本轮为模拟测试，未做实机
  听感/硬件验证。

## v2.9.6（2026-12-27）

全面复审问题 1（P1）修复——WMI RPM 轮询与控制通道隔离：

- **WMI 后端禁用 RPM 采样**：`WmiEc` 的 RPM 读取（方法 0x0C）此前与 `read_fan_info`
  （0x63/0x64）、`set_duty`（0x68）、`set_auto`（0x69）共用全局 WMI supervisor 和
  `caller_mu`，0x0C 阻塞会延迟控制写入最多 3 s，超时还会置全局 `g_unresponsive`，导致
  `Control` 误判 EC 故障并停止软件控制。新增 `IEc::supports_rpm()` 能力查询（默认 `true`），
  `WmiEc` 返回 `false`，`read_rpms()` 直接返回 `-1/-1, false` 且不再调用 0x0C；`TimedEc`
  透传能力并在同步/异步 RPM 入口短路为不可用，不向 io worker 排队。
- **Control / UI 处理“不支持 RPM”**：`want_rpm = show_rpm && ec_.supports_rpm()`；WMI 下
  RPM 显示保持 `-1`（界面显示 `--`），不启动轮询、不进入失败/超时分支、不调用
  `latch_ec_unresponsive()`、不 halt；每个 `Control` 实例仅记录一条提示日志，避免刷屏；
  `/probe` 对不支持的后端提示“不提供可安全读取的转速通道”，不再误报读取失败。
- **保守性保持不变**：真实控制写（0x68）或回读（0x63/0x64）超时仍按原逻辑置 WMI 超时、
  保守交还并停止控制；`kNativeTimeout = 3000 ms` 与 WMI 控制/自动恢复逻辑未改；非 WMI
  独立 RPM 通道（如 DCHU/测试后端）同步、异步读取行为不变。
- **测试与版本**：新增 WMI 生产路径（`FakeWmiNative` 模拟 `WmiExecuteMethodW`）的
  0x0C 阻塞/同步读取/控制写延迟/Control 集成/`0x68/0x69` 与真实控制超时保守性测试，
  并补齐非 WMI RPM 回归；`cfc_tests` 255 + `control_tests` 541 共 **796 项断言全部通过
  （0 失败）**，MinGW-w64 GCC 16.2 主程序与测试构建无警告。统一版本号为 **v2.9.6**
  （修正 `ui.cpp` 版本字符串此前仍为 2.9.4 的遗漏）。本轮为模拟测试，未进行实机硬件验证。

## v2.9.5（2026-12-26）

二次代码审查与修复：辅助传感器不再阻塞 CPU 温度采样和风扇控制，并补齐 DCHU / WMI 恢复状态与 CPU 核心温度缓存策略：

- **辅助传感器异步化（P1）**：`Control` 采样每轮先同步读取 CPU 温度并判定 CPU 故障，
  随后以 start/poll 非阻塞方式轮询 CPU 能耗、RPM、GPU 温度与 GPU 进程查询；辅助读取
  超时或阻塞时允许短时使用带完成时间戳的缓存（GPU 缓存上限 8s、RPM 上限 10s，过期
  不再冒充新鲜值），恢复后自动继续更新且旧任务结果不会覆盖新请求。`TimedExecutor`
  增加单任务异步接口，超时任务由共享状态保活，销毁不阻塞；`TimedEc` 为 RPM 增加独立
  worker（总线程仅 +1）；`HybridEc` 的 RPM 与占空比写使用独立互斥量。
- **DCHU FanMode 恢复重试（P1）**：`DchuFanMode` 区分“已尝试恢复”与“读回确认成功”，
  释放路径最多重试 3 次（10ms 间隔），只有读回验证通过才标记恢复成功；耗尽重试后保留
  明确错误并提示设备可能仍停留在 Custom 模式，重复调用保持幂等且不再写入。
- **CPU 核心温度动态缓存（P2）**：默认冷态扫描 TTL 由 5s 缩短到 2s；≥75℃ 时 TTL 缩短
  至 1s，≥80℃（Package 或缓存核心）时每次采样全核重扫；Package 相邻升高 ≥2℃ 或相对
  上次核心扫描升高 ≥3℃ 时立即触发全扫；CPU 拓扑变化时缓存立即失效；核心读取失败只
  回退 Package，不保留旧核心值。
- **WMI Auto 状态显式区分（P2）**：新增 `AutoHandBackState`（未发送/已发送/接口接受/
  直接确认/仅 duty 推断/未确认）。生产 WMBB 接口没有直接 Auto/Manual 字段，因此不再
  把 duty 变化当作 Auto 恢复成功：返回新增的 `kEcAutoInferred`，保留 hand-back 写保护、
  不再无意义重试，并明确记录“仅 duty 间接推断、固件 Auto 可能未生效”；测试注入的
  直接状态字段读到 Auto 时才返回直接确认。

## v2.9.4（2026-12-26）

修复“总是显示 EC 底层操作超时，实际并没有超时，且故障后不会自动恢复”的问题：

- **WMI 回读校验误判（根因）**：`WmiEc` 的 watchdog 原来取 450 ms 之前的最新写入样本作为
  `want`，而曲线限速爬坡时每个 `tick_ms`（默认 200 ms）都会写一次（10 %/s ≈ 25.5 raw/s），
  检查时的最新回读已领先旧样本 10–15 raw，超过 `kDutyTolerance=8`，连续两次即 `latch_failed`
  ——日志里全是 `WMI duty readback mismatch`，从未出现任何真实的超时记录。现在改为：
  写入静止 `apply_delay`（450 ms）后才把回读与**最新写入的 duty** 比较，任何新的 `set_speed`
  都会顺延校验时间；首次不符 500 ms 后重试，第二次仍不符则原样重发一次 `set_duty` 再验证，
  仍不符才锁存。
- **故障原因拆分**：新增 `EcFault`（`Timeout`/`VerifyMismatch`/`ReadbackFailed`/`WriteFailed`）
  与 `IEc::fault_kind()`；`WmiEc::unresponsive()` 仍保持兼容，原因通过 `fault_kind()` 暴露，
  `TimedEc` 透传内层原因（只有自身预算到期才是 `Timeout`），`Control::Snapshot` 新增
  `ec_fault_reason`。`latch_ec_unresponsive()` 按原因写日志与快照，UI 只在真正的超时显示
  “EC 底层操作超时”，其余情况分别提示回读不一致 / 回读连续失败 / 写占空比被拒绝。
- **自动重试接管**：EC 故障停机且 `Engine::stop()` 确认已交还 EC 自动控制时，UI 不再直接进入
  红色终态，而是按 3/6/12/30/30 秒退避自动重新 `Start`（最多 5 次，状态胶囊显示“重试中…”）；
  人工“重新加载”、暂停、成功运行 60 秒都会结束当前重试轮次；5 次都失败才显示红色错误。
  重新 `Start` 会重建后端，因此回读校验锁存立刻解除，真超时的 WMI 会话锁存在卡住的底层调用
  返回后由 `try_recover_session()` 顺带恢复。交还自动控制失败或未确认时不自动重试。
- **测试缝与回归测试**：新增 `win/src/ec_wmi.hpp`（`WmiEcIo`/`WmiEcTiming`/
  `make_wmi_ec_with_io`），生产路径默认仍走真实 `wmi::*`；`control_tests` 新增 5 组共 29 项
  断言：51 次 20 ms 间隔爬坡不误锁存、忽略写入时以 `VerifyMismatch` 锁存并先重发一次且交还
  全部风扇、延迟生效与单次错误回读不锁存、回读失败/写失败分别以 `ReadbackFailed`/`WriteFailed`
  锁存、`TimedEc` 与 `Control` 快照正确携带内层原因且真超时仍为 `Timeout`。
  `cfc_tests` 255 + `control_tests` 303 共 558 项断言全部通过（0 失败），MinGW-w64 GCC 16.2
  主程序构建通过。本轮未进行真机 EC 调速验证。

## v2.9.3（2026-12-25）

按第三轮复核报告修复完整重载温度基准、NVML 加载失败分类与子进程捕获/回收问题：

- **完整重载温度基准**：`Control::seed_snapshot()` 仍把旧 Snapshot 作为新实例的初始 UI 显示与
  占空比继承来源，但不再把它当作控制用温度：不再用旧 CPU 温度覆盖 `probe()` 已读取的当前值
  与采样时间；清空 `have_gpu_`、`last_gpu_good_`、`last_gpu_temp_`、`last_gpu_power_`，
  新实例首次 GPU 读取失败时直接进入 100% 保守保护，不再凭旧缓存绕过。
- **NVML 加载与导出表**：`LoadLibraryEx` 返回 `ERROR_MOD_NOT_FOUND` 不再直接判为 `NoLibrary`；
  新增 System32 下 `nvml.dll` 文件探测，只有确认目标文件本身不存在才归为 `NoLibrary`，
  文件存在（如依赖缺失）或文件状态无法判断均归为 `Failed`/`Unknown`；`nvmlShutdown` 加入
  必需导出，缺失时拒绝初始化并卸载 DLL。
- **子进程捕获与回收**：`run_process_capture()` 区分“暂无数据”、正常 EOF（仅
  `ERROR_BROKEN_PIPE`）与真实管道错误，其他 `PeekNamedPipe`/`ReadFile` 失败及 0 字节读取
  都会标记捕获失败并记录 Win32 错误码；子进程改用 `STARTUPINFOEXW` +
  `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` 仅继承 `NUL` 与 stdout/stderr 管道写端；子进程挂入
  `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` Job Object 后再恢复，`ReapFailed` 路径关闭 Job 时会
  终止遗留子进程。
- **测试**：新增重载 GPU/CPU 温度基准、NVML 加载失败分类与必需导出、管道 EOF/错误/0 字节读取、
  句柄继承范围及长运行 `ReapFailed` 子进程清理用例；`cfc_tests` 255 + `control_tests` 274
  共 529 项断言全部通过（0 失败），MinGW-w64 GCC 16.2 主程序构建通过。本轮未进行真机 EC/独显
  调速验证。

## v2.9.2（2026-12-25）

按《ClevoThermal 最新版本复核报告与 DeepSeek 修复指令》修复第二轮复核问题（NVML 错误码、
Present/Unknown GPU 无可用读数时的保守保护、`run_process_capture()` 子进程回收确认），并在作者
本机（HASEE NH5xJNX）完成真机验证：

- **NVML 错误码（问题 1）**：`gpu_detect.hpp` 集中定义 NVML 返回码常量（`ALREADY_INITIALIZED=5`、
  `NOT_FOUND=6`，注明来源 `nvml.h`），新增纯函数 `nvml_init_succeeded()` /
  `classify_nvml_handle_result()`；`GpuSensors::try_nvml()` 改为只有 6 判定 `NoDevice`，5 与
  其他错误码归 `Failed` 并记录原始 rc；初始化、设备名与温度/功耗/利用率读取统一用 `nvml_rc::kSuccess`
  判断，正常 NVML 流程不变。
- **GPU 保守保护（问题 2）**：`gpu_conservative_full` 改为
  `!used_real_gpu && gpu_read_state != TempReadState::IdleKnown`（在 `pausing` 分支之后统一计算）：
  Present 或 Unknown 只要没有可用的 GPU 温度（含首次读取失败）风扇 2 即进入 100% 保守保护，仅明确
  Absent 或原有意的空闲暂停走 CPU-only；GPU 温度恢复可读后回到 GPU 曲线。界面徽标在 Present
  保护期间显示“GPU 保护中”（Unknown 仍为“GPU 状态未知”），README 同步。
- **子进程回收（问题 3）**：`run_process_capture()` 检查 `TerminateProcess()` 返回值并记录
  `GetLastError()`；轮询与收尾都区分 `WaitForSingleObject()` 的 `WAIT_OBJECT_0` / `WAIT_TIMEOUT` /
  `WAIT_FAILED`；只有确认退出后才读取退出码，`GetExitCodeProcess` 失败同样报错；无法确认退出时
  返回新增的 `ProcessStatus::ReapFailed`（`sensors_win.cpp` 的 nvidia-smi 查询记为失败，不会伪装成
  Timeout/Ok），所有失败路径关闭管道/线程/进程句柄。新增仅测试使用的 `ProcessCaptureHooks` 故障注入。
- **测试**：新增 NVML 原始返回码映射测试、5 个 GPU 状态矩阵测试（Absent、Unknown/Present 首次
  读取失败、Present 可读、缓存后失败与 EC 交还、保护后恢复），以及
  `test_process_capture_reap_confirmation_and_fault_injection`（正常超时、输出超限、终止失败、等待
  失败、等待失败后终止确认成功、取退出码失败，均以真实子进程已从系统进程表退出为准）；
  `cfc_tests` 255 + `control_tests` 247 共 502 项断言全部通过（0 失败）。
- **真机验证（HASEE NH5xJNX，RTX 3070 Laptop GPU，WMI 后端）**：`/probe` 全部通过（NVML 识别
  GPU、PCH/硬盘/CPU/GPU 温度与风扇转速正常）；使用用户曲线连续控速约 80 秒无报错，退出恢复 EC
  auto；默认曲线下曾出现一次 WMI 读回不一致后交还 EC auto，复跑 4 次及旧版对照未再现（既有
  watchdog 判定，本次未改动）。Present + 首次读取失败与子进程故障分支仍由自动化测试覆盖，未在
  真机构造。

## v2.9.1（2026-12-25）

按《ClevoThermal 代码审查汇总与 DeepSeek 修复指令》修复生命周期、线程安全与逻辑问题：

- **P1 生命周期与线程安全**：`TimedSensors` 后端改为 `shared_ptr<ISensors>` 按值捕获，移除任务对
  `this` 的裸捕获，超时后底层传感器对象保持存活直到阻塞调用返回；`GpuSensors` 用读写锁与互斥量
  保护生命周期、NVML 状态及 `nvidia-smi` 缓存，失败路径清空函数指针，`nvmlInit_v2` 失败不再误调
  `nvmlShutdown`；`CpuSensors` 为 RAPL 能耗状态加锁并缓存处理器组拓扑；删除只写不读的成员。
- **P2 功能逻辑**：GPU 状态改为 `Present / Absent / Unknown` 三态；`Unknown` 且无 GPU 读数时风扇 2
  采用 100% 保守保护并在连续失败后交还 EC auto，界面显示“GPU 状态未知”与 `--`，`/probe` 给出警告；
  截图 `GetDIBits` 使用有效 screen DC，补全 GDI/剪贴板失败路径清理、尺寸溢出保护与返回值检查；
  曲线编辑器统一 32 点容量核算，保存前为 45–90 °C 固定表格温度预留节点，并区分超限与文件写入失败提示。
- **P3 接口与性能**：`Engine::config()` 改为返回 `std::optional<Config>` 副本；抽取统一
  `run_process_capture()` 替换 `run_capture()` / `run_hidden()`，边运行边排空管道、超时前预留收尾宽限、
  1 MiB 输出上限；日志轮转计入已有文件大小，并处理轮转失败退避、外部删除/替换及重新打开重试。
- **版本与测试**：`cfc.rc`、`ui.cpp`、README、CHANGELOG 统一为 **v2.9.1**；新增生命周期阻塞、GPU
  三态与保守策略、截图成功/失败注入、曲线点数边界、子进程大量输出/超时/异常退出、`Engine::config()`
  并发重载、日志轮转恢复等回归测试；MinGW-w64 GCC 16.2 主程序构建通过，`cfc_tests` 与
  `control_tests` 合计 459 条断言全部通过。真实 Clevo 硬件与真实 NVIDIA 驱动并发路径仍需真机验证。

## v2.90（2026-12-25）

按《ClevoThermal 深度代码审查报告》修复 32 项问题，并补齐回归测试：

- **控制律与安全覆盖**：`max_speed` 只约束普通曲线与 Fan Assist，`safety_temp` 与强制冷却可直达
  100% 且绕过斜率限制；温度失败增加 8 s 冻结墙钟上限，避免长采样周期下旧读数无限期驱动风扇；
  Fan Assist 的温度释放阈值钳制到 0 °C；曲线指针切换时清空滞回/斜率瞬态。
- **引擎与配置**：`Engine::update_curves` 在 `Control` 故障锁存后返回明确错误，不再重启已退出的
  线程并假报成功；`load_curves` 迁移未提交警告经 `Engine::curve_warning()` 交给界面托盘提示；
  `update_general_entries` 支持带注释的 `[general]` 段头并保留行尾 `#` 注释；`Engine` 增加
  `set_backend_factories` 注入接口供故障回归测试使用。
- **EC / 超时**：`TimedEc` 为请求/回复加序号避免过期回复，后端异常转为失败回复；`set_auto` 安全交还
  独立预算（≥25 s）且不被无响应锁存拦截；`WmiEc` 用带期限的 `timed_mutex`、写失败连续 2 次才锁存、
  固定 1.5 s 写后验证节奏、读回失败 2 次锁存、`set_auto` 读回未确认返回 `kEcAutoUnconfirmed`；
  WMI 会话支持空闲时恢复；DCHU 未确认进入 Custom 模式时 `init` 直接失败并释放资源；DCHU 驱动导出表
  读取加 `ret` 检查；PawnIO 读取失败不再影响写健康状态。
- **传感器与磁盘**：`TimedSensors` 拆分 core/energy/GPU/clients 四个独立有界执行器，辅助通道超时
  只降级不毒化进程；`TimedExecutor` 区分任务异常/超时/停止，PCH 读取异常给出明确文案；`run_capture`
  期限从函数入口计起、终止后等待收尾；CPU 能量计数器回绕仅在真实回绕时累加；MSR 读取覆盖所有
  processor group，修正 affinity 恢复标志；nvidia-smi/NVML 短时缓存；GPU 检测与 open 解耦。
  磁盘温度改用 SDK 的 `STORAGE_*` 结构与属性枚举，去掉偏移/开尔文启发式。
- **数据安全与健壮性**：PawnIO `.bin` 读取检查大小上限与完整读入，优先加载 PawnIO 安装目录；
  `LoadLibraryExW(nvml.dll, LOAD_LIBRARY_SEARCH_SYSTEM32)` 防止同目录 DLL 劫持，进程入口设置
  `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)`；`GetProcAddress` 转换统一到
  `win_dll.hpp` 模板，编译零警告；`speed_at_f` 拒绝 NaN/Inf；`win_path_utf8` 仅按完整路径段识别
  `.`/`..`，`.cache`、`foo..bar` 仍获得长路径前缀；曲线迁移备份改用 `CopyFileW(TRUE)`、序号上限后
  时间戳命名、只读/失败给出可操作提示且不堆积；电源备份解析支持行尾注释；关闭 PCH/硬盘降温时
  无备份不再写入 0 覆盖用户设置。
- **界面与并发**：`/probe` 在单实例锁之后运行并使用独立 `cfc-probe.log`、`/sim` 独立锁；互斥量加
  `Global\` 前缀（无权限回退会话内）；第二实例短暂重试等待主窗口出现；自启与电源计划操作移到
  后台辅助工人线程并异步回报，失败时区分“任务不存在/查询失败”，`schtasks` 使用系统目录绝对路径
  并带收尾等待；自启 XML 写入完整 exe 路径与工作目录；曲线编辑器按工作区等比缩放避免小屏/高 DPI
  下保存按钮出屏；跨标签保留安全温度草稿，编辑器绘图范围与校验统一为 0–120 °C（安全温度 30–120 °C）；
  强制冷却自动完成时立即翻转内存开关、编辑器打开期间延迟落盘并在关闭后合并，重试上限 5 次并一次性
  提示；电源计划切换写配置失败给出警告；暂停时 `Unconfirmed` 以黄色非阻断提示保留暂停态。
- **日志**：日志路径全程宽字符，1 MiB 启动/运行期轮转 `.1`，错误刷盘限流，启动窗口期日志不再丢。
- **版本与测试**：`cfc.rc`、`ui.cpp`、README、CHANGELOG 统一为 **v2.90**。`build-tests.ps1` 把
  `engine.cpp` 及真实后端工厂纳入控制测试（通过注入假后端运行）；新增引擎故障锁存热更新拒绝、
  `set_auto` 绕过无响应锁存、EC 异常回复、安全温度绕过 `max_speed`、Fan Assist 释放钳制、配置注释
  保留、电源备份注释解析、`foo..bar`/`.cache` 路径等回归用例。
- **验证范围**：MinGW-w64 GCC 16.2 主程序零警告编译通过；控制测试全部通过，单元测试仅剩本机沙箱
  拦截子进程造成的已知环境性失败（atomic save 清理临时文件）。真实硬件上的 DCHU/WMI/PawnIO 行为
  未验证。

## v2.17.7（2026-12-25）

处理 v2.17.6 遗留的全部审查条目，并补齐对应测试与 CI：

- **DCHU FanMode 捕获与恢复**（PawnIO 后端）：`HybridEc::init` 在接管前用 `GetDCHU_Data_Buffer(121)`
  读取固件原风扇模式；进入 Custom 后读回校验，未确认即报错。`set_auto` 在两个风扇都释放后写回
  原模式并读回比对，失败返回 -1 交给 Engine 重试；未捕获原值时不猜测、只记一次日志。`set_speed`
  在已交还自动后需要重新接管时先重进 Custom，重进未确认则返回失败以便控制循环重试；`release_resources`
  在未完成交还就销毁时尽力恢复原模式；`LpcACPIEC.bin` 读取检查大小上限与完整读入。
- **WMI `set_auto` 读回验证**：`0x69` 写方法返回固定方法号不能证明生效；若该风扇此前被手动写过，
  `set_auto` 之后最多 5 次、间隔 250 ms 回读 duty，只有读回值偏离最后手写值超过容差（8）才确认
  交还成功。读回一直等于手写值返回新错误码 `kEcAutoUnconfirmed (-3)`，读回失败且后端已标记无响应
  返回 -1。Engine 重试 3 次后区分“交还失败”与“未确认”，UI 与 `/probe` 分别给出不同提示。
- **NVML 失败退避恢复**：NVML 查询失败不再永久放弃，改为 2 s → 4 s → … 最长 30 s 指数退避重试，
  期间回退 nvidia-smi；到期重试成功后恢复 NVML 并记日志。
- **电源计划原值持久化与失败回滚**：开启 PCH/硬盘降温时先把当前计划与 AC/DC 原始值原子写入
  `power_aspm_backup.toml`（落盘失败则不改电源计划），支持多个计划；写入或重新应用失败时把
  AC/DC 回滚到修改前的值。关闭时逐个恢复备份中的所有计划，全部成功才删除备份文件，部分失败
  保留未恢复条目并返回失败；恢复非当前活动的计划只写注册表值，不调用 `PowerSetActiveScheme`
  （避免把用户的活跃电源计划切走），备份中已被删除的计划会被跳过并移出备份。
- **低斜率 slew 精度**：新增 `SlewState` 在 tick 之间保留小数百分比余量，1 %/s 在 200 ms tick 下
  每 5 次才走 1%，不再被整数取整放大成 5 %/s；写失败或处于写退避时 `refund()` 退回未应用的步长，
  写成功 `commit()`，方向反转丢弃反向余量；Force Cooling / 安全温度 / 关闭限速时重置。
- **`Engine` 线程安全与 UI 异步启停**：`start` / `stop` / `update_curves` 由内部互斥串行化，
  `snapshot`、`snapshot_sequence`、`config`、`curves`、`backend`、`temp_source` 等访问器加锁并返回
  拷贝。UI 的启动、暂停、重新加载、故障停机改由后台 worker 队列执行并通过 `WM_ENGINE_DONE` 回主线程，
  期间按钮禁用并显示“启动中…”/“正在暂停…”，不再阻塞消息循环。worker 在启停前等待曲线热更新完成，
  过渡期间产生的曲线结果被安全丢弃，期间的设置修改在启停完成后自动重新应用，期间请求的
  “重新加载配置”不会丢失而是排队到启停结束后执行。
  `Engine::update_curves` 现在也调用 `validate_curves`，非法曲线不会改变正在运行的设置。
- **非 ASCII / 长路径**：`platform` 新增基于宽字符 API 的 UTF-8 文件操作（`\\?\` 长路径前缀、UNC），
  config / curve / log 全部改用；`Engine::start` 用 `path_sibling_utf8` 推导 `curve.toml` 路径，
  不再经过 `std::filesystem::path::string()` 的窄字符代码页转换，中文目录不再损坏路径。
- **磁盘枚举与睡眠恢复**：`EnumerationPolicy::reset()` 与 `disk::invalidate_cache()`；磁盘枚举范围扩到
  PhysicalDrive0..31，SMART 缓冲从 16 个扩展区起步并在 `ERROR_MORE_DATA` 时扩容重试；新增
  `DisplaySensors::refresh_now()`；窗口处理 `WM_POWERBROADCAST`，睡眠唤醒后清空磁盘缓存并立即刷新
  PCH/硬盘/PCIe 显示。
- **`TimedEc` 数据竞争**：`inner` 指针的读取、重置与 `unresponsive()` 检查全部在 `mu_` 锁内，
  修复超时 worker 退出清理与调用线程并发访问 `inner` 的数据竞争。
- **可测试性拆分**：新增 header-only 的 `gpu_text.hpp`（nvidia-smi / 计算进程输出严格解析）与
  `power_backup.hpp`（备份文件序列化/解析），由单元测试直接覆盖。
- **版本与工程维护**：窗口内版本字符串此前未随 2.17.6 更新（仍显示 2.17.5），现已同步并由
  `cfc.rc`、README、CHANGELOG 统一为 **v2.17.7**。`build-tests.ps1` 在缺少 `default_config.inc`
  时自动生成、控制测试补上 `platform.cpp`；新增 `.github/workflows/ci.yml`（windows-latest +
  MSYS2 UCRT64 GCC 编译并运行两套测试）。
- **测试**：新增 slew 低斜率/退避退款/方向反转、GPU 输出解析、电源计划备份解析、`validate_curves`、
  UTF-8 路径读写、`EnumerationPolicy::reset` 等用例；Force Cooling 自动释放后的下降时序断言按
  精确低斜率语义调整（1 %/s 首步约 1 s 后出现，而不是每个 tick 掉 1%）。
- **验证范围**：MinGW-w64 GCC 16.2 编译通过；单元与控制断言全部通过（本机沙箱拦截子进程删除，
  “atomic save removes the temporary file”一条为环境性失败）。DCHU 原模式恢复、WMI 读回确认、
  NVML 退避、电源计划备份回滚均未在真实硬件上验证。

## v2.17.6（2026-12-25）

修复 v2.17.5 回归，并处理复核确认的缺口与通读源码发现的隐藏问题：

- 修复 v2.17.5 阻断级回归：`TimedSensors::gpu_meter` / `gpu_clients` 的提前返回少了花括号，导致
  真实后端每次都返回 `Timeout`，带独显的机器启动几秒后就会报 GPU 温度故障并停掉软件调速。
  补上花括号并新增成功/失败/未知利用率转发断言；`build.ps1` 与 `build-tests.ps1` 加入
  `-Werror=misleading-indentation`，同类错误不再只是一条警告。
- 传感器进程级熔断补测试钩子（`reset_sensor_timeout_latch_for_testing`）与用例；`Control` 未知
  利用率不入空闲分支的用例。
- WMI 外层期限 12000 → 15000 ms：watchdog 持 `mu_` 最坏 9000 ms 后再加调用方自己的 3000 ms
  正好等于 12000 ms，没有余量；现在留 3000 ms 余量，注释同步修正。
- `Engine::start()` 探测失败的交还改走与 `stop()` 相同的“每风扇 3 次重试”助手
  `hand_back_auto()`；交还失败时把提示追加进返回的 `err`，UI 能看到而不再只进日志。
- `/probe`：GPU 查询区分“未检测到”与“超时/失败”；`restore_probe_auto()` 失败时退出码为 1；
  报告文案改为“不写入风扇占空比”。
- `Control::seed_snapshot` 另外清掉上一生命周期的 `write_error`、`curve`、`curve_target`。
- `update_config_keys` 按关键名匹配（支持手写的 `key = "value"` 空格形式），并把重复键折叠成
  一条，避免追加出非法 TOML。
- `HybridEc` 的 AcpiBridge 打开路径：`SetupDiGetDeviceInterfaceDetailW` 尺寸查询失败（`needed==0`）
  时不再对空缓冲区写 `cbSize`。
- 截图：`GetDIBits` 前先把位图从内存 DC 选出（`hdc=nullptr`），符合 API 要求。
- 关闭自启动时先查询任务是否存在，再检查 `schtasks /Delete` 的真实结果。
- 删除 `WM_CTLCOLORBTN` 里的死代码（未使用变量警告）。

## v2.17.5（2026-12-23）

按 v2.17.4 代码审查先处理高优先级安全性问题（其余条目保留待后续逐项验证）：

- `Control::seed_snapshot` 现在完整清除 CPU/GPU 故障、EC/传感器 unresponsive 和 auto 恢复失败等上一
  Engine 生命周期状态，只继承温度/转速读数。
- 真实 EC 外层期限由 3500 提高到 12000 ms，覆盖 WMI 初始化 open+两次读或 watchdog 持有 `mu_` 时的
  完整复合操作；底层单次 WMI 仍为 3000 ms。超时后仍立即熔断，不再把多个各自有界的正常调用
  累计耗时误判为卡死。
- TimedSensors 增加进程级熔断：默认真实后端一旦超时，本进程后续 Reload 不再创建新 worker 或再次
  进入可能卡死的 MSR/PawnIO `g_mu`，而是返回明确的 `UnavailableSensors`（需重启进程）。测试用
  `process_lifetime_latch=false` 隔离。
- `/probe` 在 EC 初始化后所有后续退出路径（传感器失败及正常完成）都会分别调用两个风扇 `set_auto`，
  失败在报告中明确提示；不再留下 EC 手动态的占空比覆盖（DCHU FanMode 是否随之恢复仍需真机验证）。
- `Engine::start()` 在 `Control::probe` 失败后检查两个 `set_auto` 返回值，记录失败并设置
  `auto_restore_failed_`。
- nvidia-smi meter 改用严格整数/浮点解析：拒绝 N/A、Not Supported、带尾随垃圾、越界/非有限值；
  温度未知即判查询失败。`GpuMeter::util_valid` 区分真实 0% 与未知，NVML 利用率查询失败不再被
  当作空闲，控制策略选择非空闲分支。
- `win/package.ps1` 修正 PawnIO 模块与 LICENSE 的实际路径，并补入 IntelPCHThermal.bin。

仍待处理（本轮未声称修复）：WMI auto 读回验证/“未确认”状态、NVML 失败后的退避恢复、硬盘枚举/
睡眠、电源计划原值持久化与失败回滚、低斜率 slew、Engine 异步启动、非 ASCII/长路径、截图
GetDIBits 顺序、autostart 删除结果等审查条目。

## v2.17.4（2026-12-23）

修复第五轮审查确认的后台硬件调用边界、nvidia-smi 管道、WMI 单风扇状态，并做两项低风险性能优化。

### 后台显示与传感器超时

- 新增 `timed_executor.hpp/cpp`：通用 `TimedExecutor` 在 detached 单 I/O 线程执行硬件/系统调用，调用方
  有界等待，超时后永久标记 unresponsive 并拒绝后续调用；正常未超时的析构只短暂等待 worker 退出。
- PCH：`pch::read`、`pch::shutdown` 的 PawnIO 初始化/读取/释放全部经 3500 ms executor；静态 PawnIO
  句柄只由该执行线程访问，超时后不再把危险的原生调用 detach 到会访问已卸载库的普通线程。
- 磁盘：`disk::read_all` 的整次枚举/SMART/DeviceIoControl 查询经 3500 ms executor；超时/后端 unresponsive
  时 `DisplaySensors` 保留最后有效磁盘快照，不再用空列表覆盖。
- 真实传感器工厂返回 `TimedSensors`：`open`、CPU 温度、CPU 能耗、GPU meter、GPU clients 全部走
  6000 ms 有界执行（比 nvidia-smi 5000 ms 长），并缓存 open 后的 GPU present/temp source/debug 元数据。
  `ISensors::unresponsive()`、`Snapshot::sensor_unresponsive` 独立于 EC unresponsive；采样线程发现后锁存并
  退出，UI 单独提示传感器底层调用超时，风扇线程经 `halt_requested()` 停止写入。
- `TimedSensors` 持有 inner 的 `shared_ptr`，任务捕获该引用；超时销毁 wrapper 时挂起调用仍拥有其
  传感器对象，不会出现 this/inner 悬空。

### nvidia-smi 与 WMI

- nvidia-smi `run_capture` 在等待子进程期间使用 `PeekNamedPipe` + `ReadFile` 持续排空 stdout/stderr，
  修复输出填满 64 KiB 管道后父子互等直到5秒超时的问题；输出上限1 MiB，超限/超时终止进程，之后有界
  等待回收并关闭 handle。进程正常退出后再 drain 剩余可读数据，不阻塞等待 EOF。
- `WmiEc` 增加每风扇 `auto_mode_[]`：`set_auto` 仅在成功后把该风扇标 auto/duty=-1，`set_speed` 在任一
  风扇 auto 时拒绝混用 0x68，写入前验证两个 duty 均有效，写入成功后才更新 `duty_`。这修复单风扇 auto
  后状态不一致、失败写入污染状态的问题。
- `WmiEc` watchdog：回读查询连续失败2次时记录错误、请求全风扇 EC auto，并永久锁存后端失败；只有成功
  读回后才继续做数值校验。`note_failure`/看门狗失败通过 `failed_latched_` 暴露为 unresponsive，控制层
  会进入硬件状态不确定故障路径，而不是对注定失败的 WMI 后端无限重试。

### 性能

- UI 定时器条件重绘：仅在 `Engine::snapshot_sequence()` 或 `DisplaySensors::revision()` 变化、窗口重新
  可见时 `InvalidateRect`；仍每5秒更新托盘提示。风扇正在斜坡调整时的中间速度显示随采样快照更新。
- `DisplaySensors::configure` 仅在 `show_pch/show_disk/pch_refresh_ms/disk_refresh_ms` 实际变化时更新；
  单纯切换联动/强制冷却策略不再重置调度或立即触发 PCH/磁盘/PCIe 读取。每次发布增加 display generation。

### 验证

MinGW-w64 GCC 16.2 `-O2 -DNDEBUG` 编译通过；单元与控制测试合计 **141 + 91 项断言全部通过**，
控制测试额外重复运行一次仍为 91 项全通过。

## v2.17.3（2026-12-23）

依据第四次审查，处理底层 EC/驱动调用不返回时 UI 可能无限等待的问题。

### EC/WMI 超时与独立故障状态

- 新增 `ec_timeout.hpp/cpp`：`make_timed_ec` 把真实风扇后端包在 `TimedEc` 中，所有 `init/set_speed/set_auto/
  read_rpms` 都交由一个专用 I/O 线程执行；调用者最多等待 3500 ms，超时返回 `kEcTimeout (-2)` 并把
  后端永久标记 `unresponsive()`。后续调用检查该原子标记后立即失败，不再重新排队等超时。
- 超时的原生调用无法安全取消。实现将挂起的 I/O 线程持有独立 `shared_ptr<State>` 并 detached，其生命周期
  不依赖已销毁的 wrapper/Engine；只有该调用将来返回后才清理真实后端。未超时的正常关闭会短暂等待
  worker 退出以释放原后端（等待严格有界）。
- `make_real_ec` 的所有 WMI/PawnIO/Hybrid 返回路径都经过 timed wrapper；`IEc` 新增虚方法
  `unresponsive()` 与返回码 `kEcTimeout`，`TimedEc::unresponsive()` 同时反映内层（WMI）状态。
- `wmi_acpi.cpp` 改为统一监督线程：原生 WMI 调用（`open/read_fan_info/read_device/set_duty/set_auto` 等）
  最多等待 3000 ms。超时后全局 `wmi::unresponsive()` 置位，所有后续 WMI 调用（包括 WMI CPU 温度读取、
  WmiEc watchdog 与进程查询）立即失败，不再因前一个原生调用持有 `g_mu` 而卡住采样/UI 线程。
  `WmiEc::unresponsive()` 返回该状态，外层 TimedEc 也会把 auto/读写快速判失败。
- 控制线程在 `set_speed` 返回超时、`read_rpms` 超时或采样循环发现 `ec_.unresponsive()` 时调用
  `Control::latch_ec_unresponsive()`：原子 `ec_fault_` 点亮，快照 `ec_unresponsive=true`、policy 清零并唤醒
  风扇线程退出。`halt_requested()` 同时覆盖 CPU/GPU 故障和 EC unresponsive；期间不会被普通快照覆盖。
- UI 识别 `ec_unresponsive` 后停止引擎并显示「EC 底层操作超时，硬件状态不确定」；Engine 的交还 auto
  会因 unresponsive 立即失败并设置 `auto_restore_failed`，界面明确显示交还失败与需要立即检查风扇状态，
  不伪装已自动恢复。Engine/Control 的 stop、wrapper 销毁不再等待永不返回的原生调用。
- 新增 `BlockingEc` 回归：80ms 超时 wrapper 在期限返回 `kEcTimeout`、后续 `set_auto` 在 200ms 内失败且
  未触碰内层后端、销毁 wrapper 小于 500ms、放行阻塞调用后 detached worker 释放资源；Control 集成确认
  双风扇线程锁存超时、`Control::stop()` 小于 1200ms 返回、unresponsive 后端 auto 快速失败。

验证：MinGW-w64 GCC 16.2 `-O2 -DNDEBUG` 编译通过；单元与控制/后台线程合计 **141 + 82 项断言全部通过**，
控制测试额外重复运行一次仍为 82 项全通过。

## v2.17.2（2026-12-22）

依据第三次静态审查修复后台更新唤醒、EC auto 恢复确认、在途写入竞态和 GPU 温度持续失效保护。

### 修复内容

- **后台更新条件变量唤醒**：`curve_update_worker` 在锁内写完 `busy=false`、完成代次、结果和
  `result_ready=true` 后，释放锁并调用 `g_curve_update_cv.notify_all()`，再投递窗口消息。修改曲线后
  立即暂停/重载/退出，或 CPU/GPU 故障与后台更新重叠时，`finish_curve_updates` 不再永久等待。
- **EC auto 恢复检查与重试**：`Control::halt_for_sensor_fault` 对两个风扇分别最多尝试 3 次
  `set_auto`（失败间隔 100ms），任一失败则设置 `Snapshot::auto_restore_failed`。`Engine::stop`
  同样逐风扇检查、重试并记录结果，通过 `auto_restore_failed()` 提供给 UI。
- **故障恢复以真实结果为准**：UI 主界面区分「已交还 EC 自动控制」与「交还失败，请立即检查风扇状态」；
  暂停时交还失败也进入错误状态而不是显示已暂停。包含 CPU 温度故障和 GPU 温度故障的对应提示。
- **等待在途 EC 写入结束后再最终 auto**：移除 2.5 秒超时后直接恢复的做法。故障处理器会等待
  `fan_exits_ == 2`；若超过 2.5 秒仍未退出，每 2.5 秒记录线程退出数量与耗时告警并继续等待，
  两个风扇线程确认退出后才执行最终重试与 auto 恢复，避免被在途 `set_speed` 覆盖。
- **GPU 温度持续失败保护**：新增独立 `consecutive_gpu_temp_failures_` 与 `gpu_temp_fault`。
  仅在实际调用 `gpu_meter` 且未处于正常空闲暂停时，Timeout/失败才递增；Ok 或 GPU 不存在时清零。
  连续 3 次失败触发与 CPU 相同的安全停机/EC auto 流程并单独在 UI 报 GPU 温度读取失败。
  正常空闲暂停不调用 meter、不增加计数；`gpu_clients` 进程查询超时也不算温度读取失败。
- 新增回归：CPU 故障时 fail2→第 3 次成功、另一风扇 fail1→第 2 次成功的重试计数；GPU 持续超时
  触发故障、fan2 三次 auto 均失败时 `auto_restore_failed=true` 且 fan1 已 auto；正常 GPU 空闲暂停
  跨一个采样周期仍无故障、无额外 meter 调用。

验证：MinGW-w64 GCC 16.2 `-O2 -DNDEBUG` 编译通过；单元与控制测试合计 **141 + 74 项断言全部通过**，
控制/后台线程测试额外重复运行一次仍为 74 项全通过。

## v2.17.1（2026-12-22）

依据第二次代码审查修复曲线缓存并发、CPU 温度持续失效、配置持久化与功耗/GPU 采样边界问题。

### 高优先级

- **FanCurve 插值缓存不再在查询时修改**：删除 `speed_at_f` 内的 lazy `ensure_cache_()`。新增显式
  `rebuild_cache()`；`default_curves()`、`load_curves()`、`Engine::update_curves` 在共享前预构建，
  曲线编辑器只在 UI 线程、修改后或重绘前重建自己的本地副本。若缓存过期，`speed_at_f` 只生成函数内
  临时段表，不写共享 `FanCurve`；缓存就绪的多线程查询为纯只读。
- **CPU 温度持续失败安全停机**：`probe` 缓存首次有效温度；采样器连续 3 次失败触发 `cpu_fault_`。
  前两次宽限保留最后有效值，成功读取清零计数；达到阈值后发布 `Snapshot::cpu_temp_fault`、让两个风扇
  线程退出，先请求一次 EC auto，等待两个线程退出确认后再设置一次 auto，避免在途写入覆盖最终状态。
  UI 定时器检测故障后等待后台更新、停止引擎、
  显示持续错误并交还 auto；不会自动重启，需手动重载。
- **迁移必须备份成功**：旧 `enabled=false` 曲线仅在逐字节备份成功后才会原子改写；备份失败时原文件
  保持不动，提示错误，仅在内存中使用迁移后的曲线设置。

### 持久化与采样

- **curve.toml 原子保存**：先写同目录 `.tmp`，检查 flush/close，再用 `MoveFileExW`
  (`REPLACE_EXISTING | WRITE_THROUGH`) 替换正式文件；任一步失败保留旧文件并尽量删除临时文件。
- **CPU 功耗时间基准**：不再在每次采样后无条件更新 `last_tp`。只有能耗读取成功时才把新能耗和对应
  时间作为一对基准推进；跨失败周期的下一次读数按真实时间差计算，首个没有基准的读数不写入 0 W。
  同时删除首次采样为建立功耗基准而跳过的逻辑，因为功耗已是显示项，曲线控制不应被它延迟。
- **GPU 空闲暂停仅用新鲜读数**：进入 GPU 进程查询/空闲暂停的条件增加 `fresh_reading`；查询超时或失败时
  只保留最后的显示温度和功耗，`util_pct` 不再以初始 0 参与判断，也不会发空闲进程查询。
- **功耗历史容量**：`kMaxPowerSamples` 从 120 改为 5，与唯一使用的五样本显示窗口相同，减少两个环形
  缓冲区的无用存储（每个约 920 字节）；功能不变。

验证：MinGW-w64 GCC 16.2 `-O2 -DNDEBUG` 编译通过；更新后的单元与控制测试合计 141 + 70 项断言全部通过。新增回归覆盖只读
并发插值/过期回退、备份失败不覆盖、原子保存失败保留旧内容、CPU 功耗读失败后不虚高、短暂 CPU 失败宽限
与三次失败交还 auto、GPU 超时不进入空闲暂停。

## v2.17.0（2026-12-22）

只保留曲线控制：删除原始温度步进/功耗最低转速控制律，以及相关配置、界面开关和测试。
强制冷却、风扇联动辅助、安全温度、升降速限制和 EC auto 安全退出都保留。

### 删除的内容

- 删除 `Control::fan_loop` 的原始温度区间步进、`min_speed_list` 功耗最低转速和
  `ctrl_step` 周期分支；控制目标始终来自 `curve.toml` 的 CPU/GPU 曲线。
- 删除 `Curves::enabled` 和曲线编辑器的「启用曲线调速」开关；显示转速/功耗选项左移填补空位。
- 删除 `FanPolicyInput::curve_mode` 及联动辅助的模式判断；软件接管时联动辅助始终可用。
- 删除 `Control::validate_mode`、能量计数器启动校验及相关热更新验证/回滚分支；
  没有 CPU 功耗计数器时曲线控制照常工作（只是功耗显示不可用）。
- 删除 `FanParams` 旧温控字段和 `lookup_min_speed`；仅保留每个风扇的 `max_speed` 硬上限。
- `config.toml` 不再读取 `hw_detect_interval`、`target_temp`、`target_temp_offset`、`ctrl_step`、
  `ctrl_interval`、`min_speed_list`、`power_sample_count`。含这些旧键的文件仍可加载，键会被忽略；
  随包默认配置只保留 `[general]`、`[gpu_detect]` 和 `[cpu]/[gpu]/[gpu_cpu_only]` 的 `max_speed`。
- 删除 `Control::gpu_present()` 这个无调用者的接口。
- 功耗读数保留为可选显示项：`show_power=true` 时才读 CPU 能耗/GPU 功耗，平均窗口固定为最近 5 个有效
  采样；`show_power=false` 时清空并停止读取 CPU 能量计数器。功耗不再参与调速。

### 迁移与安全行为

- 加载到含 `enabled = false` 的旧 `curve.toml` 时，先把原文件逐字节复制为
  `curve.toml.pre-v2.17.bak`（重名则加 `.1`、`.2`…），保留所有曲线、联动和强制冷却参数，
  然后把文件改写为不含 `enabled` 的新格式并启用纯曲线控制。`curve.toml` 版本升到 `settings_version=4`。
- 已有 `curve.toml` 损坏或无效时不再退回原始算法：`Engine::start` 直接失败，风扇保持/交还 EC auto，
  界面显示错误，日志记录原因。缺失文件仍由 `load_curves` 生成默认曲线。
- 旧版 `settings_version < 3` 的强制冷却目标迁移到 60°C 仍保留；自定义强制冷却逻辑不变。
- 测试配置也停止设置旧字段；新增测试验证旧 `enabled=false` 曲线备份与迁移、设置完整保留、
  旧 `config.toml` 温控/功耗键被忽略、缺少 CPU 能量计数器时曲线控制仍能启动和采样。

验证：MinGW-w64 GCC 16.2 `-O2 -DNDEBUG` 编译通过；更新后的单元与控制/后台线程合计 133 + 59 项断言全部通过。

## v2.16.0（2026-12-22）

依据代码审查修复热更新、采样一致性和异常恢复问题；强制冷却默认 60°C 与界面规则不变。

### 高优先级修复

- **热更新不再清空仍在执行的强制冷却**：`FanPolicy` 新增独立的 `reset_assist()` /
  `reset_force_cooling()`。`prepare_for_curves_update(previous_assist, rearm)` 保留仍启用的强制冷却锁存，
  只清理配置确实改变的联动状态与曲线回差；手动关闭才会清零。另修复自动结束后的再次手动开启：
  UI 显式传入 `rearm=true`，不会被运行副本里残留的完成锁存挡住。
- **GPU 超时功耗**：只有 `QueryStatus::Ok` 才标记 `fresh_reading`；Timeout 只复用显示用的缓存温度和功耗，
  不再向 `gpu_hist_` 重复加入旧功耗，平均功耗不会被超时拉向旧值。
- **模式切换验证**：`Control::probe` 缓存 CPU 能量计数器可用性；`Engine::update_curves` 在停止线程前
  调用 `Control::validate_mode`，从曲线模式切到原始功耗控制律而缺少计数器时拒绝更新。UI 后台结果处理会
  恢复刚写入的 `curve.toml`、回滚界面开关并提示，继续用原模式运行。
- **强制冷却的 GPU 有效性**：`IdleKnown` 缓存温度不能再解除或取消强制冷却，只接受本轮 `Fresh` 的 GPU
  读数（无独显时忽略 GPU）。强制冷却启用期间跳过 GPU 空闲暂停，已有暂停在下次采样恢复 nvidia-smi 查询。

### 异常与控制状态

- **首次 EC 写入失败**：不再直接让风扇线程退出；与运行期一样每 1 秒退避重试，成功前在快照中标记
  `write_error`。主界面状态/托盘显示「控制异常」，底部提示「风扇写入失败，重试中」，恢复后自动清除。
- **强制冷却结束持久化**：写回 `enabled=false` 失败时不再先把 UI 开关关掉；保留待写状态，每 5 秒重试，
  成功后才同步关闭界面开关与待写标记。手动关闭或成功写入其他曲线设置会正确清除待写状态。
- **热更新异步化**：UI 的 `apply_curve_settings` 只把最新请求交给后台工作线程；停止/重启控制线程、等待
  nvidia-smi 查询都在后台执行，完成后通过 `WM_CURVE_UPDATED` 回主线程。显式暂停、完整重载、退出才等待
  队列结束。被拒绝的更新会回滚配置文件与界面显示。
- **额外发现并修复**：异步热更新下，自动结束后残留的运行副本 `enabled=true` 可能让下一次手动开启命中旧的
  完成锁存；新增 `rearm_force_cooling` 参数显式开始新一轮温度检查。`curve_mode_` 改为原子读取，避免后台
  应用设置时 UI 绘制数据竞争；模式验证复用探测时缓存的计数器可用性，避免与采样线程并发访问传感器。

### 性能与日志

- 日志等级改为 `std::atomic<Level>`；`debug/debugf` 在关闭 Debug 时只做原子读取，不再获取日志互斥锁。
- 普通/调试日志使用 stdio 缓冲，只有 ERR 立即 `fflush`；正常退出和 `/probe` 结束调用 `shutdown_log()`
  统一刷新并关闭。日志轮转检查前 `init_log` 会关闭旧文件以刷新缓冲。
- 仍保留的较大优化项（未在本版重构）：GPU 采样与 CPU 采样完全独立线程、功耗平均增量维护、非曲线模式
  唤醒进一步降频。这些不是本次审查确认的正确性缺陷，留待独立改动和实测。

验证：MinGW-w64 GCC 16.2 `-O2 -DNDEBUG` 编译通过；单元与控制/后台线程合计 149 + 62 项断言全部通过。新增回归覆盖
热更新保留活动强制冷却、关闭时清锁存、自动结束后 rearm、超时不计入功耗历史、缺少能耗计数器拒绝模式切换、
首次写 EC 重试与恢复、强制冷却期间持续获取新鲜 GPU 读数。

## v2.15.0（2026-12-22）

### 强制冷却：60°C 先检查，再满速或取消

- 默认目标温度从 87°C 改为 **60°C**。`settings_version < 3` 的旧 `curve.toml` 在加载时一次性迁移
  `target_temp=60` 并保留 `enabled`；新保存的文件写入 `settings_version=3`，以后自定义的温度会保留。
- 手动开启强制冷却时不再直接发布满速覆盖，也不抢在采样前启动：先读取温度。
  - CPU 或 GPU 任一有效温度 **≥ 60°C**：两个风扇才请求 100% 并绕过普通升速。
  - CPU 与 GPU 的有效温度都已 **< 60°C**：立即取消这次手动请求，界面自动把开关写回关闭，风扇不会
    先拉满再退出。
  - 读数失效时保持待检查，不把失效当作低温；没有独显时忽略 GPU，空闲暂停的 GPU 可用最后一次低温读数。
- 运行期间 CPU 与 GPU 的有效温度都严格低于目标后自动结束；等于目标仍保持。取消或结束后必须再次
  手动开启，高温不会自动重启。
- 移除了 v2.14 的“手动开启即无条件满速”和“低温启动后一直满速直到手动关闭”的特殊分支。
- 首页提示与曲线页说明改成“开启先检查、达到目标才满速、都低于目标自动取消”。

### 设置热更新、温度与风扇占空比缓存

- 新增 `Engine::update_curves`：切换风扇联动辅助、强制冷却、托盘紧凑模式及曲线编辑器保存都原地更新
  规则，不再停止 EC 后端、也不再先把风扇交还 EC auto。
- 热更新只停止并重启控制线程：保留 CPU/GPU 温度、GPU 模式、平均功耗、功率历史与实际已写入的占空比；
  重置曲线回差及策略瞬态锁存后立即采样一次，新设置立即生效。
- 风扇线程重启用缓存的上次实际占空比初始化，不回到 20% 初始值，避免改设置时先掉速再猛冲。
- 完整重载和暂停/恢复时，新 `Control` 通过 `seed_snapshot` 预填上次可见温度、速度和风扇模式，主界面
  不再先显示 0°C 再刷新；完整重载只在后端/温度源变更等必要场景使用。
- 新增 `Control::seed_snapshot`、`prepare_for_curves_update`、带立即采样选项的 `start`；新增控制集成
  测试验证热更新保留 55°C 缓存、60%/45% 占空比不被重置，以及新 Control 重载前的缓存预填。

验证：MinGW-w64 GCC 16.2 `-O2 -DNDEBUG` 编译通过；单元与控制/后台线程合计 148 + 40 项断言全部通过。测试覆盖 60°C
边界、开启时低于阈值取消、运行中低于阈值结束、失效读数待检查/保守保持、完成后不自动重启、旧配置迁移、
曲线热更新不闪温度和占空比、立即采样应用新曲线。

## v2.14.0（2026-12-22）

强制冷却改为**纯手动开启的快速降温模式**，用于游戏后、关机前主动拉满风扇，不再因温度升高自动启动。

- 打开主界面「强制冷却」或在曲线页开启并保存后，`Control::start()` 立即发布满速覆盖，不用等待首个
  采样周期；两个风扇请求 100%，不受普通升速和 `max_speed` 限制。
- 目标温度（默认仍为 87°C）只用于结束一次已经手动开启、且运行中曾达到过目标的降温：
  只要本轮曾出现 CPU 或 GPU ≥ 目标，之后 CPU 与 GPU 的有效温度都严格低于目标时，自动结束满速覆盖，
  并把 `curve.toml` 的 `enabled` 写回 `false`、首页开关恢复关闭。
- 若手动开启时两侧都已低于目标，且本轮从未到达目标，会保持满速直到用户再次点击关闭。
- 自动结束或手动关闭后，只有重新手动开启才会进入下一次强制冷却；温度再次升高不会自动触发。
- 读数失效仍不会当作低温；已发生过高温的强制冷却遇到失效 CPU/GPU 读数会保守保持。
- 首页「强制冷却」悬停提示与曲线页「曲线与冷却」旁的说明更新为手动开启、自动结束的规则；
  曲线页勾选框文字改为「手动开启强制冷却（双风扇满速）」。
- `[force_cooling]` 配置格式不变（`enabled`、`target_temp`）；`enabled=true` 表示手动开启的请求，
  自动结束后由界面负责清除，策略内部用完成锁存防止重新采样时再次启动。

验证：MinGW-w64 GCC 16.2 `-O2 -DNDEBUG` 编译通过；新增测试覆盖关闭状态下高温不触发、低温时手动开启
仍立即满速、手动降温期间先热后冷自动结束、结束后不因高温重启、再次手动开启才重新生效、失效读数保守保持。

## v2.13.0（2026-12-22）

这一版简化强制冷却，并把风扇联动辅助拆成独立设置页；风扇控制曲线和联动辅助算法本身不变。

### 强制冷却：改为单一目标温度

- 删除 CPU/GPU 两个阈值、回差、触发延迟、解除延迟五个参数，只保留 `target_temp`（默认 **87°C**）。
- CPU 或 GPU 任一有效读数达到或超过目标，立即双风扇请求 100% 并绕过普通升降速。
- CPU 与 GPU 的有效读数都**严格低于**目标后立即自动退出，回到普通曲线控制，无需等待额外计时器。
- 失效读数仍不当成低温：CPU 失效或已存在的 GPU 失效会保守保持强制冷却；无独显时忽略 GPU，
  空闲暂停的 GPU 可用最后一次低温读数判断退出。
- `curve.toml` 的 `[force_cooling]` 现在只写 `enabled` 与 `target_temp`。旧版的 `cpu_temp`、`gpu_temp`、
  `hysteresis`、`trigger_delay_ms`、`release_delay_ms` 会被忽略，保存后自动改写为新格式。
- 曲线编辑器的「曲线与冷却」页只显示一个「目标温度」输入框，并在旁边说明自动关闭规则。

### 风扇联动辅助独立分页

- 曲线编辑器右上角新增「曲线与冷却」「联动辅助」两个分页按钮。
- 「联动辅助」页只包含联动设置：启用开关、CPU→GPU / GPU→CPU 方向开关和全部 17 个数值参数；
  不再与强制冷却或曲线画布混在一起，也不再需要折叠箭头。
- 17 个参数按「触发条件」「分档补偿与目标阈值」「延迟与回差」三组排列，每行右侧都有中文说明，
  解释触发、辅助温度上限、三档补偿、二档/三档目标、延迟和回差的作用。
- 隐藏页面的输入值仍保留并照常校验、写入 `curve.toml`；「恢复默认」会同时重置两页。

验证：MinGW-w64 GCC 16.2 `-O2 -DNDEBUG` 编译通过；单元/控制/后台线程测试全部通过。已在 `/sim` 窗口
实际检查「曲线与冷却」页的单一目标温度与自动关闭说明，以及「联动辅助」页的三组表单和逐项中文说明。

## v2.12.0（2026-12-21）

这一版整理首页和曲线编辑器的策略设置，不改变任何控制算法、默认阈值或配置格式。

### 首页提示

- 移除首页常驻的「功能说明」卡片，恢复紧凑窗口高度。
- 「开机自启」「PCH 硬盘降温」「风扇联动辅助」「强制冷却」四个开关都注册了原生悬停提示；
  鼠标移到联动辅助或强制冷却上即可预览触发条件、作用和参数设置入口，交互方式与原有 PCH 提示一致。
- 四个开关仍在同一行，点击开关写回 `curve.toml`、重载引擎和状态显示不变。

### 曲线编辑器联动参数折叠

- 联动辅助参数默认收起，只显示「风扇联动辅助」开关、强制冷却开关与五个强制冷却参数，窗口更紧凑。
- 新增带箭头文字按钮「▶ 展开联动参数」；点击后变为「▼ 收起联动参数」，显示两个方向开关、
  两个热源温度、两个未辅助目标触发值、两个辅助温度上限、两方向三档补偿、二档/三档目标、
  触发/解除延迟和联动回差。
- 展开时窗口向下增高 44 DIP，收起时恢复紧凑高度；强制冷却五个参数在两种状态下始终可见，
  收起时自动上移到原来联动参数所在位置，避免留下空白。
- 隐藏只是视觉收纳，输入值仍保留并照常校验、保存；「恢复默认」会重置全部参数。

验证：MinGW-w64 GCC 16.2 `-O2 -DNDEBUG` 编译通过，138 项单元断言与 29 项控制/后台线程断言继续全部通过。
已在 `/sim` 模拟窗口目视确认：首页说明卡已移除、四个开关同排；曲线窗口默认收起、只显示强制冷却一行；
点击箭头后展开且控件位置完整正确、窗口高度增加，再次点击可收回。联动辅助悬停提示文本已通过窗口的
可访问性树确认出现，样式沿用原有 PCH 工具提示。

## v2.11.1（2026-12-21）

- GPU 默认安全温度从 95°C 改为 **87°C**：GPU 温度达到 87°C 后，风扇线程按安全温度路径立即请求 100%，
  不受普通升速限制；CPU 默认安全温度仍为 95°C。
- 仅修改默认值，不覆盖已有 `curve.toml`。需要在曲线编辑器点「恢复默认」并保存，或备份后删除旧
  `curve.toml` 重新生成，才会采用新的 GPU 安全温度。
- 增加单元断言：CPU 默认安全温度 95°C、GPU 默认安全温度 87°C。

## v2.11（2026-12-21）

- 默认风扇曲线调整：
  - CPU、GPU 默认曲线的最低点都从 0% 提高到 **8%**；30°C 及以下保持 8%。
  - GPU 默认曲线改为 **87°C 起达到 100%**，87°C 以上保持 100%；原来的 90°C 100% 点由 87°C 的 100% 点取代。
  - CPU 默认曲线其余温控点不变，仍到 100°C 才达到 100%。
- 新默认值只用于新建 `curve.toml` 和曲线编辑器「恢复默认」。已有配置文件不会被静默覆盖；
  如需采用，请点「恢复默认」并保存，或备份后删除旧 `curve.toml` 重新生成。
- 更新默认曲线单元测试，明确断言两条曲线 30°C 为 8%、GPU 在 87°C 为 100%、90°C 仍为 100%、
  86°C 低于 100%。不改变控制算法或策略功能。

## v2.10（2026-12-21）

这一版只调整界面与参数入口，不改变 v2.9 的策略算法、阈值含义和默认关闭行为。

### 主界面

- 「开机自启」「PCH 硬盘降温」「风扇联动辅助」「强制冷却」四个开关排在同一行。
- 新增「功能说明」卡片，简要解释联动辅助（主风扇接近满转时给较凉侧增加 PWM）和强制冷却
  （CPU/GPU 达到设定温度后双风扇满速、满足退出条件后恢复）。
- 联动辅助和强制冷却开关直接显示在首页；点击后写回 `curve.toml`、重载引擎，并与曲线编辑器、
  托盘提示和状态胶囊共享同一状态。
- 主窗口随明细行/说明卡自动调整高度，保留底部状态栏和版本署名。

### 曲线编辑器

- 增加完整参数控件：联动辅助的两个热源温度、两个未辅助目标触发值、两个辅助温度上限、
  `CPU→GPU` / `GPU→CPU` 三档补偿、二档/三档目标、触发/解除延迟、联动回差；以及强制冷却的
  CPU/GPU 温度、回差、触发/解除延迟。
- 保留两个方向独立开关和两个总开关；保存时先校验范围、补偿递增、档位阈值顺序，再写回
  `curve.toml` 并重载引擎。
- 22 个参数编辑框采用三行紧凑布局，避免在高 DPI 下窗口过高；曲线窗口创建时按所在显示器的
  工作区居中并限制在可见范围内，防止保存按钮落到屏幕外。
- 「恢复默认」会同时恢复上述策略参数与开关为默认关闭状态。

### 模拟预览

- `/sim` 使用独立的窗口类和单实例名，可以直接与一个正常硬件实例同时运行，便于不控制风扇地预览
  新界面；正常实例仍保持单实例保护。

验证：MinGW-w64 GCC 16.2 `-O2 -DNDEBUG` 编译通过，单元测试与控制线程/后台线程测试继续全部通过。
主界面四开关同排、说明卡和曲线页参数输入框已在 `/sim` 模拟窗口中目视检查及通过可访问性树核对；
随后为避免 1080p/125% 下窗口过高，把参数区压缩为三行并加上工作区居中。最终这版布局已通过编译，
但本轮没有再次完成可视化复核；这两项调整不改变策略计算或配置格式。

## v2.9（2026-12-21）

这一版修复配置解析和磁盘缓存的边界问题，将显示传感器移出 UI 线程，并增加两个默认关闭的统一风扇策略。

### 配置与缓存健壮性

- `config.cpp` / `curve.cpp` 的整数配置先检查原始 `int64_t` 范围，再用 `checked_int()` 转成 `int`：
  曲线温度/转速/安全温度/滑率/tick、风扇最低转速表的功率与转速、控制步长、温度死区、GPU 休眠参数等。
- `ctrl_interval` 与 `hw_detect_interval` 先检查 `1–3600 s` 范围再换算毫秒；`gpu_sleep_delay` 限制为 1–86400 秒。
  超限配置被拒绝，不会发生窄化回绕或毫秒乘法溢出。
- 曲线策略配置同样在加载时校验。温度死区上限 50°C、控制步长上限 100%、最低转速表功率上限 100 kW / 256 项。
- 磁盘枚举改用独立 `EnumerationPolicy`：**空结果也会记录枚举时间**，空列表每 30 秒重试一次；已发现设备的
  拓扑/型号每 5 分钟刷新，全部已知设备读取失败时只提前触发一次重枚举。温度读取与设备枚举计时完全分开。

### 后台显示采集

- 新增 `DisplaySensors` 后台线程，按各自间隔读取 PCH、硬盘温度和 PCIe 省电状态，并发布只读快照。
- UI 线程只取快照绘制，不再调用 PCH/PawnIO、磁盘 `DeviceIoControl` 或电源计划查询。
- 主窗口隐藏时后台线程停在条件变量上不轮询；重新显示或重载配置时所有启用项立即到期刷新。
- 退出时先停止显示线程，再释放 PCH 的 PawnIO 句柄，避免工作线程与资源清理竞争。

### 风扇联动辅助（Fan Assist，默认关闭）

- 统一纯策略类 `FanPolicy`，按每个采样快照计算；不直接写 EC，也不以辅助后的转速作为输入反馈。
- 支持 `cpu_to_gpu` / `gpu_to_cpu` 独立开关、独立的三档 PWM 百分点补偿、主热源温度与未辅助目标阈值、
  辅助热源温度上限、触发/解除延迟和回差。
- 默认参数：CPU 热源 85°C、GPU 热源 78°C、主目标 90%、辅助上限 70°C、
  +5/+10/+15 个百分点（阈值 90/95/100%）、触发 2 秒、解除 5 秒、回差 5。
- 只在曲线模式生效。辅助传感器必须新鲜有效才能触发；失效不当成低温。主目标、占空比与辅助温度都有回差，
  解除延迟期间保持辅助。最终仍由风扇线程按 `max_speed`、升降速规则写入后端。

### 强制冷却（Force Cooling，默认关闭）

- CPU 或 GPU 任一有效温度到达阈值并持续触发延迟后，两个风扇目标直接设为 100%，**绕过普通升降速与 `max_speed`**；
  写入仍是后端的合法 0–100% 请求。默认 CPU 90°C、GPU 85°C、延迟 1 秒。
- 解除需所有实际存在的热源持续 `release_delay_ms`（默认 5 秒）不高于“阈值 − `hysteresis`”（默认 5°C）。
- CPU 读数失效不会解除已激活的强制冷却；存在但读取失效的 GPU 同样保守处理。无独显时不要求 GPU 读数；
  因空闲检测主动暂停 nvidia-smi 时可用最后一次低温读数辅助解除判断。
- 关闭或重载禁用后立即撤销覆盖。主界面状态胶囊、底部状态栏和托盘提示会显示「强制冷却」或「联动辅助」。
- 曲线编辑器新增「风扇联动辅助」「强制冷却（双风扇满速）」两个独立开关，按保存并应用写入 `curve.toml`；
  细分参数在 `[fan_assist]` / `[force_cooling]` 中编辑，缺省时默认关闭并采用上述安全初始值。

### 验证与未做事项

- 新增纯策略测试覆盖两方向补偿、三档阈值、触发/解除延迟、回差、传感器失效、无独显与主动空闲暂停；
  控制线程测试覆盖强制冷却绕过斜率、两风扇 100%、解除回到限速，以及联动只提高辅助风扇目标。
- 单元测试覆盖大整数配置、浮点超大时间、故障磁盘缓存策略和新策略配置读写。
- 仍是 MinGW-w64 GCC 16.2 `-O2 -DNDEBUG` 编译、无驱动测试和模拟后端验证；**没有笔记本真机上的新策略温控
  有效性、噪声、P95/P99 硬件延迟测试**。尤其是 Fan Assist 阈值和 Force Cooling 温度应逐机型确认后再启用。
- 这版**没有**拆分 GPU 采样线程、没有扩展超过 64 逻辑处理器的多处理器组支持、没有对 WMI/PawnIO 同步调用
  做取消、没有改日志刷新策略，也没有新增 WDDM 图形进程检测。GPU 缓慢仍可能拉长该采样周期，这些项目需
  独立的硬件验证和更完整的运行时统计后再做。

## v2.8（2026-12-21）

这一版集中减少重复的硬件访问、无效唤醒和临时分配，不改变默认的风扇曲线与温控策略。

- **双风扇 RPM 合并读取**：`IEc::read_rpms()` 一次事务读取两个转速；WMI 只调用一次设备读取，
  PawnIO-DCHU 只执行一次 `_DSM`，模拟后端也走同一接口。`/probe` 同步更新。
- **RPM 显示开关完整生效**：无论是否启用曲线模式，隐藏 RPM 时都不再访问转速；显示时每个采样周期
  只做一次批量读取。功耗开关与原始控制律所需的数据保持不变。
- **曲线插值缓存**：`FanCurve` 在控制点变化时重建 Fritsch-Carlson 切线，连续查询只复用缓存；
  温度点排序、拖动、表格编辑和恢复默认都会自动失效缓存。补上 32 个点的上限校验。
  单元测试用全局分配计数验证连续 1000 次查询不分配堆内存。
- **线程调度**：
  - 采样线程改用带 `stop_token` 的条件变量定时等待，暂停、退出和重载不再等完整个采样周期。
  - 曲线模式下，达到目标转速且不需要写 EC 时，风扇线程只等下一次温度快照；升/降速期间仍按
    `tick_ms` 继续，不牺牲调节速度。首次新目标仍按原斜率限制，不会把空闲等待时间折成一次大跳变。
  - WMI 写后校验由常驻 500 ms 轮询改为条件变量定时唤醒，只有待校验的写入才唤醒。
- **GPU 空闲检测限频**：NVML 温度/功耗仍按原采样周期读取；可能创建 `nvidia-smi.exe` 的进程列表
  查询最多每 5 秒一次，低温零利用率持续时不会每个样本都启动子进程。
- **后台与显示**：主窗口隐藏到托盘时不再读取 PCH、硬盘或检查 PCIe 省电状态；重新显示时立即安排
  刷新。PCH/硬盘仍只用于显示，不影响温控线程。
- **资源生命周期**：PawnIO 设备、AcpiBridge 文件句柄、PawnIOLib 与 InsydeDCHU 模块改为 RAII，
  初始化失败也会释放已取得的资源；补齐 MSR/PCH 失败路径清理及退出时的 PCH 清理；
  曲线编辑器析构时删除三个字体对象。移除两处作者本机绝对模块路径。
- **磁盘与历史数据**：缓存已发现的物理盘编号、路径与型号，后续只重新读取温度；磁盘枚举低频刷新、
  全部失败时提前重枚举。温度/型号查询改用固定栈缓冲区。功耗历史改为固定 120 样本的环形缓冲，
  配置在窄化转换前校验 `power_sample_count` 上限为 120。
- **CPU 温度**：在传感器打开时缓存逻辑处理器数量，避免每次温度刷新都调用 `GetSystemInfo()`。
  默认 `auto` 仍比较 Package 与最热核心，未以降频或跳过核心扫描换取数字。
- **主界面绘制**：风扇明细行和温度卡使用固定数组，去掉每次绘制的两个临时 `vector`。

**未改动**：双风扇 WMI 写入没有强行合并（两个风扇各自升降速时，合并写入可能用旧通道值覆盖新值，
需要额外的协调器）；默认 CPU 温度仍逐逻辑处理器读取；PCH/硬盘读取仍在 UI 线程，但只在窗口可见时进行。

验证：MinGW-w64 GCC 16.2 `-O2 -DNDEBUG` 全量编译通过；无驱动的单元测试、控制线程测试全部通过。
这些是构建与模拟/伪后端验证，不是笔记本实机功耗或延迟基准，不对具体 CPU 占用降幅作承诺。

## v2.7（2026-11-28）

- 开机恢复「PCH 硬盘降温」的延迟从 10 秒改为 30 秒；启动后第 60 秒再检测一次，
  若被其它软件改回关闭则重新开启。
- 「PCIe 省电」更名为「PCH 硬盘降温」（主界面开关、托盘菜单、悬停提示同步）。
- 主界面右下角显示作者署名「浮生如梦三千 · v2.7.0」。
- README 增加作者信息，并补充 WMI 协议引用与上游作者致谢的说明。
- 版本号更新为 2.7（FileVersion 2.7.0.0）。


## v2.6（2026-11-27）

- 开机启动时恢复 PCIe 省电改为延迟 10 秒：程序启动 10 秒后才对当前活动计划应用，
  避免登录阶段被 BIOS / Control Center / 其他电源管理软件写入的计划覆盖。
- 手动点击「PCIe 省电」仍然立即生效，不受这个延迟影响。
- 版本号更新为 2.6（FileVersion 2.6.0.0）。


## v2.5（2026-11-27）

- 「PCIe 省电」只修改当前活动的电源计划：去掉了先切到其它计划再切回来的做法，
  改为直接重新应用当前计划，全程不会激活别的电源计划。
- 开关状态写入 `config.toml` 的 `pcie_saving`；开机启动时如果上次是开启的，
  会自动对当前活动计划重新开启 PCIe 省电（换过电源计划也会应用到新计划）。
- 版本号更新为 2.5（FileVersion 2.5.0.0）。


## v2.4（2026-11-26）

- 温度卡去掉“温度”标题，整卡更矮（窗口高度再降一档）。
- PCH / 硬盘温度改用更小的字号，标签只保留型号（不再显示“硬盘0/硬盘1”前缀）。
- 底部五个按钮改为等宽排列（暂停调速 / 风扇曲线 / 重新加载 / 配置目录 / 退出）。
- 版本号更新为 2.4（FileVersion 2.4.0.0）。


## v2.3（2026-11-26）

- 主界面精简：去掉带灰色底纹的原生复选框行，改为自绘的“开机自启 / PCIe 省电”开关，
  去掉多行说明文字和单独的状态行，窗口更紧凑。
- 主界面温度卡改为一行多列：PCH 与所有硬盘（硬盘0、硬盘1……）并排显示。
- 硬盘温度改为枚举所有物理硬盘，不再只读系统盘。
- 温度显示设置移到“风扇曲线”窗口：显示 PCH 温度 / 显示硬盘温度 两个开关分开，
  并各自带刷新间隔（1–60 秒）；关闭后完全不读取对应传感器。
- PCIe 省电的说明只保留悬停提示（不再占用界面文字）。
- `/probe` 会列出每一块硬盘的温度。
- 版本号更新为 2.3（FileVersion 2.3.0.0）。


## v2.2（2026-11-26）

- 主界面新增“南桥 / 硬盘温度”卡片：PCH 与硬盘温度用和 CPU/GPU 一样的大号数字显示，
  颜色同样按温度分档（绿 / 橙 / 红）。两者都只读，不参与风扇控制。
- 主界面新增两个开关：
  - 「南桥/硬盘降温（PCIe 省电）」：把当前电源计划的 PCIe 链接状态电源管理设为
    “最大电源节省量”，并自动切换一次电源计划生效；再点恢复原值。
  - 「读取 PCH / 硬盘温度」：关闭后不再读取这两个温度，卡片显示 `--` 和“读取已关闭”。
- PCIe 省电的工作原理写在开关下方（悬停开关还有同样的提示框）。
- 硬盘温度走 NVMe SMART / Health 日志页（协议专用查询），拿不到时回退到
  Windows 的温度属性；都不支持时显示 `--`。
- `/probe` 增加硬盘温度一行。
- 版本号更新为 2.2（FileVersion 2.2.0.0）。


## v2.1（2026-11-26）

- 首页状态栏显示 PCH（南桥）温度，例如 `EC 驱动: WMI / MSR · 曲线调速 · PCH 78°C · 日志 cfc.log`。
  只读取，不参与任何风扇控制；数据来自 PawnIO 的 `IntelPCHThermal` 模块（只读）。
- 托盘右键菜单新增「南桥/硬盘降温（PCIe 省电）」：把当前电源计划的
  “PCI Express → 链接状态电源管理”设为“最大电源节省量”（AC/DC 都设），
  然后自动切换一次电源计划使其生效；再点一次恢复原来的值。
- `/probe` 增加 PCH 温度一行（读取失败时给出原因）。
- 版本号更新为 2.1（FileVersion 2.1.0.0）。


## v2.0（2026-11-06）

- 首页状态栏显示当前后端与温度来源：`EC 驱动: WMI / MSR`（斜杠后为 MSR 或 EC）。
- 托盘右键菜单新增四项：风扇后端 WMI / PawnIO、温度来源 WMI(EC) / PawnIO(MSR)，带勾选；
  选择后写回 `config.toml` 并原地重启引擎（不重启进程，退出前正常交还 EC auto）。
- 版本号更新为 2.0（FileVersion 2.0.0.0）。
- 控制逻辑、界面其余部分与 v1.9 相同。


## v1.9

- 新增 BIOS ACPI WMI 风扇后端（`\_SB.WMI.WMBB`，方法 `0x63`/`0x64`/`0x68`/`0x69`/`0x0C`）：
  默认用它读写风扇，不需要 PawnIO / WinRing0；写入后读回校验，连续不符自动交还 EC auto。
- 新增 `[general] ec_backend = "auto" | "wmi" | "pawnio"`：auto = WMI 优先、失败回退 PawnIO。
- 新增 `[general] temp_source = "auto" | "pawnio" | "wmi"`：CPU 温度可选 MSR（PawnIO）或 EC（WMI）。
  `ec_backend="wmi"` + `temp_source="wmi"` 完全不加载第三方驱动。
- 曲线模式下不再强制要求 CPU 功耗计数（EC 温度模式没有 MSR）。
- PawnIO 后端保留，行为与 v1.8 相同。

## v1.8

- 启动时调用 `SetDCHU_Data(121, {6,0,0,1})` 把 EC 切到 Custom fan mode。
  之前没有切模式，重启后 0x99 duty 被 EC Auto 忽略，高温也保持 0 RPM。
- 保持 v1.7：严格按曲线、不抬升、不回 auto。

## v1.7

- 取消 33% 最低占空比抬升：严格按曲线写 duty，低温柔该停就停。
- 运行期间仍然全程软件接管，不交回 EC auto。

## v1.6

- 运行期间不再交回 EC auto：所有非零目标都由 PawnIO 手动写 duty。
- 低于启动阈值的非零目标统一抬到 33%；0 仍然表示停转。
- RPM 恢复为 `_DSM` 原始 16 位值（与厂商 `GetCpuFanRpm` 一致，不做除法换算）。

## v1.5

- 修正 RPM 换算：`_DSM` 返回的是 EC tach 计数，按 `2156250 / raw` 转成 RPM，不再直接显示原始计数。
- 低温柔仍按 v1.4：目标 ≤ 33% 交回 EC auto。

## v1.4

- 低温柔策略改为“目标 ≤ 33% 时交回 EC auto”，避免 25% 停转、33% 突然 1600 RPM。
- 只有目标 > 33% 才使用 PawnIO 手动占空比；手动/auto 状态按风扇记忆，不重复写 EC。

## v1.3

- 修正 EC auto 释放顺序：本机固件认 `0x99, fan, 0xFF`；`0x99, 0xFF, fan` 会把风扇拉到 100%。
- 曲线目标低于 33% 时按 33% 输出，避免 25% 这种低于启动阈值的占空比导致风扇 0 RPM。

## v1.2

- 完全移除 WinRing0：删除 `portio.cpp/.hpp`、`WinRing0x64.dll/.sys` 以及旧 `RealEc` 后端。
- 发布包只保留 `cfc.exe`、`LpcACPIEC.bin`、`IntelMSR.bin`、配置和文档。
- PawnIO 缺失时直接报错，不再静默回退到端口 I/O。
- EC 读取仍为官方 `_DSM` RPM，写入为 PawnIO `0x99`。

## v1.1

- EC 读写改为混合架构：风扇 RPM 走蓝天官方 `_DSM(CLV0001)`，占空比走 PawnIO + `LpcACPIEC.bin`。
- CPU 温度/功耗改走 PawnIO + `IntelMSR.bin`，不再依赖 WinRing0 MSR。
- GPU 温度/功耗继续走 NVML；温度链路完全绕开 EC。
- 随包附带 `LpcACPIEC.bin`、`IntelMSR.bin`；PawnIO 不可用时回退 WinRing0。
- `_DSM` 读取只取 RPM，不再用官方温度字段，避免高负载 90°C 以上显示 0。
- 写入只在目标 duty 变化时发生，继续使用 `Global\Access_EC` 串行化。

## v1.0

- 风扇曲线改为**单调三次插值**，曲线平滑且不会过冲；编辑器按同一插值绘制。
- 默认曲线改成参考表：CPU 45°C 15% → 90°C 95%，GPU 45°C 15% → 90°C 100%；
  安全温度 95°C，过渡温度 3°C，升/降速 10%/秒。
- 曲线模式 200 ms 节拍，占空比按 %/秒 小步变化，不再一秒一跳。
- 修复过渡温度命中后目标被冻结（只看得到一次 10% 跳变，之后几乎不动）。
- 新增“限制升降速”开关：关闭后曲线目标在下一个控制节拍直接生效。
- 降低与 ACPI EC 驱动的冲突：EC 事务超时 120 ms，写入失败后退避 1 秒。
- 转速/功耗默认隐藏，主界面更小，也默认不读这两项。
- 悬停预览不再被右侧表格遮挡，尺寸缩小。
- PrintScreen 在程序前台时把整屏截图复制到剪贴板（提权窗口无法用系统截图）。

## 之前

- 修复 DTS 温度换算（`TjMax - 余量`，之前偏低）、退出后风扇拉满（EC 释放命令字节序）。
- 修复 EC 事务偶发超时导致转速变 -1、单次失败永久停控。
- GPU 改用 NVML，默认 2 秒采样，隐藏时停止读数和重绘。
- 新增曲线编辑器、转速表、安全温度、过渡温度、热重载。
- 首次移植：WinRing0 驱动、MSR 传感器、托盘程序、计划任务自启、`/probe` 自检。

## 文件

`cfc.exe`、`LpcACPIEC.bin`、`IntelMSR.bin`、`config.toml`、`curve.toml`、`cfc.log`、`LICENSE`、`README-Windows.md`。
