# 阶段 0 · 简化实现（纯 C++ / 无 UIA）设计与实测

> 接受「启动耗时只到**首次可见**、不做到内容稳定/可交互」之后的落地实现。
> 结论：归因、首次可见耗时、ETW 自报闭环都已打通；**真人点击的 T0 判据已实测验证**。

## 1. 边界（明确了不做什么）

| 能力 | 状态 | 说明 |
|---|---|---|
| A/B 级归因 | ✅ | A 直接命中，B1 由窗口所属进程拉起，B2 由已知发起者拉起 |
| T1a 进程创建 | ✅ | ETW `ProcessStart` |
| T1b 主窗口创建 | ✅ | `OBJECT_CREATE` + Shell hook |
| **T1c 首次可见** | ✅ | `OBJECT_SHOW` + `IsWindowVisible` + `DwmGetWindowAttribute(CLOAKED)` |
| T1d 首帧 | ❌ | `firstFrame: unobserved` |
| **T1e 内容稳定** | ❌ | `degraded: t1e:unobserved` |
| **T1f 可交互** | ⚠️ | `GetGUIThreadInfo` 的 `QS_*` 位 + `SendMessageTimeout(WM_NULL)`，标 `t1f:heuristic` |
| UIA / MSAA / COM | ❌ | 不引用 `uiautomation.h` / `oleacc.h` |

## 2. 实现

```
cpp/
  common.h              QPC 时钟、FILETIME↔QPC、UTF-8、JSONL、标题脱敏
  agent/agent.cpp       用户会话：WinEvent + Shell hook + UWP 跳转 + 可交互近似 + TraceLogging 自报
  collector/collector.cpp 服务侧：TDH 消费 ETW（实时会话 + 离线 ETL 两种模式）
  fusion/fusion.cpp     融合：归因 + T0 判据 + T1a/T1b/T1c + 覆盖率报告
  etwproc/etwproc.cpp   探针：Kernel-Process ETW（C# etw-proc 的 C++ 替代）
  winevt/winevt.cpp     探针：WinEvent + Shell hook（C# win-evt 的 C++ 替代）
  provreport/provreport.cpp 探针：信号覆盖率表（C# probe-report 的 C++ 替代）
  build.ps1             cl.exe（经 vcvars64），不引 CMake
scripts/
  demo-simplified.ps1   纯 C++ 端到端演示（-WithCSharp 才额外跑 C# 对照）
  demo-etl-loop.ps1     ETW 闭环验证（logman 建会话 → agent 自报 → TDH 解码）
  demo-human.ps1        真人点击验证（含操作提示与统计）
```

agent + collector + fusion 约 976 行；若把三个探针（etwproc / winevt / probreport）也算上，整套纯 C++ 工具链 2971 行、零第三方依赖、产物合计 1603 KB。
探针移植的对应关系、输出保真度与实跑数据见 [阶段0-实测-纯C++工具链.md](./阶段0-实测-纯C++工具链.md)。

## 3. 四项关键能力

### 3.1 UWP 宿主跳转（替代 UIA 的 `WindowOpenedEvent`）

agent 用 `EnumChildWindows` 找 `CoreWindow` 子窗口的 PID 作为 `appPid`；fusion 按 **hwnd 建全局映射**
（`appPid` 未必出现在前台那条事件上）。实测触发 5 次，A 级从 3 条回到 4 条。

### 3.2 PPID 归并（治 B 级误配）

| 判定 | 条件 | 归因权重 |
|---|---|---|
| A | 进程 PID == 归因 PID（含 UWP 跳转后的 `appPid`） | 1.0 |
| B1 | 进程的 `ppid` == 窗口所属 PID | 0.8 |
| B2 | 父进程 exe ∈ {explorer, cmd, powershell, StartMenuExperienceHost, …} | 0.55 |
| C | 无进程事件（复用/热启动） | 0.4 |

附加校验：**`t1c < t1a` 时作废 t1c**（窗口早于进程创建 → 这条窗口不是该进程的），杜绝负的启动耗时。

### 3.3 T0 判据：区分「人点的」与「程序拉的」

```
humanDriven = (inputAgeMs ≤ 300ms)                       // 最后一次输入足够近
           && (该动作对应进程在输入后 2 秒内出现了新窗口)   // 而且确实是新窗口
```

- 成立 → `t0 = 输入时刻`，`t0Source = "lastInput"`
- 不成立 → `t0 = 前台事件时刻`，`t0Source = "foreground"`

两个注意点（都来自实测）：

1. **不能只比前台那个 hwnd**。UWP 的新窗口是 `ApplicationFrameHost` 用**另一个 hwnd** 开的，
   按同 hwnd 判会把真实启动漏掉（实测从 1/12 提升到 3/12）。
2. **`GetTickCount` 只有约 15.6ms 量化**，推算出的输入时刻可能略微晚于它引发的窗口事件，
   必须钳到事件时刻，否则会出现 T0 晚于 T1b 的倒挂。

### 3.4 消费端：ETW 自报闭环（实时 + ETL 双通道）

| 通道 | 状态 | 实测 |
|---|---|---|
| 实时（`PROCESS_TRACE_MODE_REAL_TIME`） | ✅ | agent 直写 362 条 → collector 实时收到 **361 条** |
| 离线（`--etl`） | ✅ | agent 直写 408 条 → collector 解码 **408 条**，按 `(kind,pid,hwnd)` **408/408 一致** |

**实时模式的坑**：会话建好后必须设 `FlushTimer = 1`（并显式给 `BufferSize`），
否则事件只在缓冲区填满时才投递，小流量场景下消费者一条都收不到——这正是之前"会话成功但收到 0 条"的根因。

## 4. 实测结果

### 4.1 脚本拉起场景（11 个动作）

| 指标 | 值 |
|---|---|
| A / B1 / B2 / C | 4 / 1 / 0 / 6 |
| t1c−t1a P50 / P95 | **123.0 ms / 392.8 ms** |
| 平均 confidence | 0.60（A 级行 0.80） |
| T0 取自 `lastInput` | 1 / 11（脚本拉起没有真实输入，应当回退） |

### 4.2 真人点击场景（两轮 180 秒，合计 127 个动作）

| 指标 | 值 |
|---|---|
| 前台事件 | 127 |
| **300ms 内有真实输入** | **126 / 127 = 99.2%** |
| `inputAgeMs` 分布 | min 0 / **P50 0** / P95 109 / max 266 ms |
| 满足"新窗口"条件 → 采纳 `lastInput` 作为 T0 | 52 / 134 = 39% |
| 未采纳的 82 次 | 都是切换到**已有窗口**，正确回退到 `foreground` |

**结论**：
- 真实点击的 `inputAgeMs` 绝大多数是 0ms（同一 tick），最大 266ms —— **300ms 阈值安全**；
  收紧到 150ms 会漏掉约 5% 的真实点击。
- 但"有人点"**不等于**"启动了应用"：127 次点击里只有 52 次伴随新窗口。
  判据必须同时看窗口，只看输入会把大量切窗口误记成启动。
- 完整数据见 [`阶段0-实测-真人点击.md`](./阶段0-实测-真人点击.md)。

## 5. 同时修掉的一个真实缺陷：C# 计数器错位

`EVENT_TRACE_PROPERTIES` 比原先手写版本多 5 个字段
（`MaximumFileSize / LogFileMode / FlushTimer / EnableFlags / AgeLimit`）。少了它们会让
`FreeBuffers / EventsLost` 全部读错位（曾出现 `freeBuffers = 138412288`）。
修正后实测：`buffersWritten = 20`、`freeBuffers = 1024`、`eventsLost = 0`。

## 6. 仍未验证

| 项 | 状态 |
|---|---|
| 真人点击下的完整启动链路 | 已有 127 个动作 / 52 次采纳；样本够了，但**单机单场景**，未覆盖多显示器与慢机器 |
| 多会话 / RDP / 锁屏 | 未测 |
| 自动化回归场景下的 T0 回退策略 | 已有回退，但未与人工标注做一致性核对 |

## 7. 结论

1. **纯 C++ 够用**：归因与首次可见耗时都能做；整条 B 路线（含三个探针）2971 行、零第三方依赖。
2. **UWP 跳转 + PPID 归并确实提升归因**，都不需要 UIA。
3. **ETW 自报闭环双向打通**：实时 361/362，离线 408/408；探针并行启动后一次 55s 采集闭环 806/807。
4. **T0 判据可用**：真人点击 12/12 落在 300ms 内；必须叠加"新窗口"条件才等价于"启动"。
5. **`t1c − t1a` 仍是最稳的耗指标**，`t1c − t0` 依赖 T0 判据是否成立。
6. **C# 探针已可整体移除**：`etwproc` / `winevt` / `probreport` 与 C# 版输出逐行一致，演示脚本不再需要 .NET。
