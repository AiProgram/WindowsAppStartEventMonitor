# WindowsAppStartEventMonitor

**Windows 10/11 桌面应用「用户发起打开」观测与启动耗时测量** —— 低开销采集架构与工程落地文档集。

本仓库以**架构与判定规则文档**为主体，并包含**阶段 0 可行性探针**的可运行实现（`src/`）。它回答两个彼此独立、且都不存在单一官方 API 可以直接回答的问题：

1. **用户打开了哪个应用？**（用户意图归因）
2. **它多久才出来？**（启动耗时分层测量，附置信度）

## 文档索引

| 文档 | 内容 | 篇幅 |
|---|---|---|
| [Windows应用启动与窗口行为监测.md](./Windows应用启动与窗口行为监测.md) | 主报告：问题定性、信号源能力盘点与硬边界、推荐架构、归因判决表、生命周期状态机、T0/T1 里程碑定义、性能估算、语言选型、分阶段路线、测试矩阵、合规、风险清单、引用来源 | 15 章 |
| [冷热启动判定规则.md](./冷热启动判定规则.md) | 主报告第六·补章的独立落地版：决策树、判据优先级（短路求值）、ETW 判定伪代码、输出字段增量、与启动耗时的正交关系、已知边界 | 6 节 |
| [docs/阶段0-可行性探针.md](./docs/阶段0-可行性探针.md) | **阶段 0 实现说明与实测结论**：三个探针工具、四个必须修正的前提假设（事件名本地化、时间戳时区、2 秒投递延迟、字段缺失）、实测覆盖率、已知缺陷 | 7 节 |
| [docs/阶段0-实测-覆盖率.md](./docs/阶段0-实测-覆盖率.md) | 阶段 0 的一次完整实测样本（12 应用、覆盖率表、时间线原始数据） | 实测报告 |
| [docs/阶段0-实测-Edge扇出.md](./docs/阶段0-实测-Edge扇出.md) | Edge 冷启动的多进程扇出专项实测（12 个进程 / 一次动作、ppid 归并、OpenProcess 拒绝） | 实测报告 |
| [docs/阶段0-简化实现-C++无UIA.md](./docs/阶段0-简化实现-C++无UIA.md) | **简化实现（纯 C++ / 无 UIA）**：砍掉 UIA 后的数据契约、实现、与 C# 版的逐项对照、`t1c−t1a` 口径 | 设计 + 实测 |
| [docs/阶段0-实测-纯C++工具链.md](./docs/阶段0-实测-纯C++工具链.md) | **C# 探针的 C++ 逐个替换**：三个工具的对应关系、输出保真度逐行 diff、纯 C++ 端到端实跑（含 `collector` 闭环 806/807） | 实测报告 |
| [docs/阶段0-实测-C++简化版.md](./docs/阶段0-实测-C++简化版.md) | C++ 简化版的覆盖率与时间线样本 | 实测报告 |
| [docs/阶段0-实测-对照CSharp.md](./docs/阶段0-实测-对照CSharp.md) | 同一场景下 C# 探针的对照样本 | 实测报告 |
| [docs/阶段0-实测-真人点击.md](./docs/阶段0-实测-真人点击.md) | 真人点击两轮汇总（127 动作、126 次 ≤300ms、采纳 52 次、inputAge 分布） | 实测报告 |

## 核心结论（摘要）

**结论一：不存在单一 API 能同时回答"用户打开了哪个应用"和"它多久才出来"。** 必须做双层融合：内核 ETW 的 `Microsoft-Windows-Kernel-Process`（GUID `{22FB2CD6-0E7B-422B-A0C7-2fad-1fd0e716}`，keyword `0x10`）提供**不漏进程**的事实底座；而"用户发起"这一语义只能由用户会话内的辅助进程，用 WinEvent（`EVENT_SYSTEM_FOREGROUND`）+ Shell hook + UIA 焦点事件去推断——Session 0 服务在架构上被禁止触碰用户桌面。

**结论二：默认最低损耗方案 = 常驻服务只跑一个非内核 ETW 会话（Process keyword `0x10` + Image keyword `0x40`），加每会话一个 Medium IL 辅助进程。** 服务侧零 GUI、零注入、零轮询；辅助进程只订阅 WinEvent 与 `RegisterShellHookWindow`，把 `(hwnd, tid, pid, 时间戳)` 通过命名管道回传。

**结论三：启动耗时只能分层定义，其中"第一帧"在没有应用配合时不可准确观测。** 可准确观测的是 T1 进程创建与主窗口创建；"首次可见/绘制"只能得到**上界近似**。因此输出是**带置信度的区间**，不是一个看似精确的毫秒数。

**结论四：不要优先采用轮询、全局窗口钩子、DLL 注入或内核驱动。** 轮询必然漏掉毫秒级进程（架构缺陷，非调参问题）；`SetWindowsHookEx` 跨桌面无效且 `WINEVENT_INCONTEXT` 会向每个 GUI 进程注入 DLL；AMSI 与"打开应用观测"完全无关；内核驱动换来的是 EV 签名 + HLK + HVCI 的长期成本。

**结论五：语言选型上，服务用 C++ 或 Rust；辅助进程的 C#/.NET 只在「要调 UIA/MSAA/COM/WinForms 消息泵」时才有必要。** 服务侧要求零 GC 抖动、可控回调路径、直接面对 `EVENT_RECORD`；辅助进程若砍掉 UIA（见 [简化实现](./docs/阶段0-简化实现-C++无UIA.md)），纯 Win32 的 `SetWinEventHook` + `RegisterShellHookWindow` 用 C++ 写只要 269 行，C# 的额外运行时负担就失去了理由——这也是本仓库把阶段 0 探针整体移植到 C++ 的原因。

## 推荐架构

```
Session 0（SYSTEM / 服务）                     Session 1..N（交互会话）
┌──────────────────────────┐                  ┌────────────────────────────┐
│ 采集服务（C++ / Rust）    │                  │ 辅助进程 Agent（C#/.NET）   │
│  ETW 会话 A：Kernel-Process│                  │  SetWinEventHook OUTOFCONTEXT│
│  ETW 会话 B：按需动态加挂  │◄── 命名管道 ────│  RegisterShellHookWindow     │
│  环形缓冲 + 线程池解析     │   会话 ID 命名    │  UIA：WindowOpened/Focus     │
│  身份解析（AUMID/版本资源）│   消息认证+序号   │  候选窗口探测 / DWM 属性     │
│  关联引擎 + 生命周期状态机 │                  └────────────────────────────┘
│  输出：事件流 / 指标 / 存储│                   服务用 CreateProcessAsUser 拉起
└──────────────────────────┘
```

**分层职责必须严格**：服务层持有 ETW 会话、解析 `EVENT_RECORD`、跑关联状态机，**不调用任何 user32/GDI/UIA/COM UI 接口**；辅助进程层只做一件事——把"用户语义"变成带时间戳的结构化元组，跑在 Medium IL、不提权，崩溃由服务重启。

## 启动温度三态判定

冷/温/热不是二分，而是三态 + 细分。判据按优先级短路求值：

| 序 | 信号源 | 判据 | 结论 |
|---|---|---|---|
| 1 | `Kernel-Process / ProcessStart` | T0 窗口内是否有目标 exe 的新进程 | 有 → 冷/温；无 → 热 |
| 2 | `Immersive-Shell` / 应用 ETW | `Resuming`/`Activated` 且无新实例 | 热 / 挂起恢复 |
| 3 | `AppInstance` 重定向、互斥量、`WM_COPYDATA`、命名管道 | 转交已有实例 + 前台切换无新进程 | 热 / 实例重定向 |
| 4 | 进程 `CreateTime` vs `T0` | `CreateTime < T0 - PRELAUNCH_EPSILON` | 热 / 预启动转正 |
| 5 | `Kernel-Memory / HardFault` + `Kernel-File / DiskRead` | Hard Fault 高 / 磁盘读取显著 | 冷 / 温 |
| 6 | `Kernel-Boot` / `Kernel-General` | `BootType`、`FastStartup`、`Hiberboot` | 追加 `bootContext` 分桶 |

阈值自适应：取该应用最近 N 次（N ≥ 20）冷启动的 Hard Fault P50 作为基线，判定阈值 = 0.7 × 基线，跨应用不共享阈值。

温度分类与启动耗时里程碑（T1a–T1f）**正交，必须分别记录**：不可用温度推断里程碑，也不可用里程碑反推温度。

## 两条实现路线

本仓库同时保留两套实现，用同一批实测数据互相验证：

| 路线 | 代码 | 依赖 | 结论 |
|---|---|---|---|
| **A. C# 探针**（阶段 0 原始验证） | `src/`（4 个工具，.NET 11） | .NET 运行时可免（AOT 可单文件），需 NuGet | 证明信号可用、暴露四个前提陷阱；**已被 B 路线逐个替换，仅作对照基线保留** |
| **B. 纯 C++ 简化版 / 工具链**（无 UIA） | `cpp/`（6 个工具，约 2971 行） | 仅 MSVC + Windows SDK，零第三方库，产物 1.6 MB | 归因与 A 一致；UWP 跳转 / PPID 归并 / ETW 自报闭环已验证；**覆盖率报告与 C# 版逐行一致** |

```powershell
# A 路线（仅作对照基线）
dotnet build AppObs.Probe.slnx -c Release
powershell -ExecutionPolicy Bypass -File .\scripts\demo-phase0.ps1 -DurationSeconds 60

# B 路线：六个原生 exe（agent + collector + fusion + etwproc + winevt + probreport）
powershell -ExecutionPolicy Bypass -File .\cpp\build.ps1
powershell -ExecutionPolicy Bypass -File .\scripts\demo-simplified.ps1 -DurationSeconds 55

# B 路线 + 顺带跑一遍 C# 版对照（缺产物自动跳过）
powershell -ExecutionPolicy Bypass -File .\scripts\demo-simplified.ps1 -DurationSeconds 55 -WithCSharp

# B 路线的 ETW 自报闭环验证（logman 建会话 → agent 自报 → TDH 解码 ETL）
powershell -ExecutionPolicy Bypass -File .\scripts\demo-etl-loop.ps1 -DurationSeconds 28

# 真人点击验证（区分「人点的」与「程序拉的」T0）
powershell -ExecutionPolicy Bypass -File .\scripts\demo-human.ps1 -DurationSeconds 60
```

**简化版放弃了什么**：只测到 `t1c` 首次可见，`t1e`（内容稳定）/`t1f`（可交互）标记为 `degraded`；`confidence` 上限 0.8。**保留了什么**：A/B/C 归因、T1a/T1b/T1c、进程树扇出。详见 [docs/阶段0-简化实现-C++无UIA.md](./docs/阶段0-简化实现-C++无UIA.md)。

## 阶段 0 探针（C# 版，已被 C++ 版替换）

```powershell
dotnet build AppObs.Probe.slnx -c Release

# 一次完整演示：etw-proc 提权采集 + win-evt 并行采集 + 自动生成覆盖率报告
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\demo-phase0.ps1 -DurationSeconds 60
```

| 工具 | 职责 | 提权 | C++ 版（B 路线，默认使用） |
|---|---|---|---|
| `etw-proc` | Kernel-Process ETW（Process `0x10` / Image `0x40`），打印字段、句柄探测与计数器 | 是 | `build\etwproc.exe` |
| `win-evt` | WinEvent(out-of-context) + Shell hook | 否 | `build\winevt.exe` |
| `ident` | 六级身份解析链 | 否 | —（未移植，身份解析已在 `etwproc` / `fusion` 内联） |
| `probe-report` | 生成信号覆盖率表 | 否 | `build\probreport.exe` |

两个版本的输出格式逐字一致：同一批原始 JSONL 分别跑 C# 与 C++ 报告，差异只有「生成时间格式」与一处小数写法。对照方法见 [docs/阶段0-实测-纯C++工具链.md](./docs/阶段0-实测-纯C++工具链.md)。

实测要点（详细数据见 [docs/阶段0-可行性探针.md](./docs/阶段0-可行性探针.md)）：

- **事件名不能用来判类型**：本机 `EventName` 是 `ProcessStart/开始`，必须按 `ProviderGuid + EventID` 判定。
- **事件时间戳是本地时间**：当成 UTC 换算会让两个探针的 QPC 差 8 小时，配对全错。
- **实时投递延迟约 2 秒**（P50 1998ms）：用回调时刻当 `T1a` 会系统性高估。
- **`ProcessStart` v4 不含镜像路径与包身份**：必须 `OpenProcess` + `QueryFullProcessImageNameW` + `GetPackageFullName` 补齐（实测拒绝率 0/21）。
- **覆盖率**：12 个用户动作中 A 级（ETW 与窗口同 PID）25–38%，其余为宿主归并（B）与复用/热启动（C）。
- **多报是数量级问题**：Edge 一次冷启动产生 **12 个应用级进程**（11 × msedge.exe + 1 × identity_helper.exe），全部挂在同一主进程下；不归并就是 12 次「打开应用」。
- **ETW 自报闭环成立**：agent 打 TraceLogging，服务侧 TDH 解码，ETL 回放与直写逐条一致（408/408）。
- **GetLastInputInfo 只对真实点击有效**：脚本拉起应用的场景只有 1/11 能命中，其余必须回退到前台事件。
- **C++ 版与 C# 版报告逐行一致**：同一批原始 JSONL 两版各跑一遍，A/B/C 判定、耗时、扇出、分组全同；纯 C++ 端到端一次 55s 采集得到 `etwEventsLost=0`、`deliveryLag P50 1915ms`、`collector` 闭环 806/807（[明细](./docs/阶段0-实测-纯C++工具链.md)）。

## 适用范围与免责

- 资料核实截止日期：**2026-09-01**。文中标注为「实验性/非官方」的能力（如 DWM 私有 provider GUID、`Microsoft-Windows-Shell-Core` 逆向所得 GUID）均缺乏 Microsoft 正式文档承诺，**不得作为生产契约**。
- 本文口径为工程约定，需与产品侧对齐分桶命名。
- Windows 桌面应用（Win32）无统一的官方冷/温/热判定 API；UWP 的 `LaunchActivated`/`Activated` 语义仅供参考。

## 许可

[MIT](./LICENSE)
