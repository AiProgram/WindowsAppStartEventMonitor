# 阶段 0 · 简化实现（纯 C++ / 无 UIA）设计与实测

> 接受「启动耗时只到**首次可见**、不做到内容稳定/可交互」之后的落地实现。
> 结论：**纯 C++ 能做完归因与首次可见耗时**；UWP 跳转、PPID 归并、ETW 自报闭环三项已验证。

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
  common.h            QPC 时钟、FILETIME↔QPC、UTF-8、JSONL、标题脱敏
  agent/agent.cpp     用户会话：WinEvent + Shell hook + UWP 跳转 + 可交互近似 + TraceLogging 自报
  collector/collector.cpp  服务侧：TDH 消费 agent 的 ETW 自报（实时会话 / 离线 ETL 两种模式）
  fusion/fusion.cpp   融合：归因 + T0/T1a/T1b/T1c + 覆盖率报告
  build.ps1           直接用 cl.exe（经 vcvars64），不引 CMake
scripts/
  demo-simplified.ps1   C#/C++ 同场景对照（一次 UAC 启动 etw-proc + collector）
  demo-etl-loop.ps1     ETW 闭环验证：logman 建会话 → agent 自报 → collector 解码 ETL
```

**代码规模**：`common.h` 190 行 + `agent.cpp` 240 行 + `collector.cpp` 230 行 + `fusion.cpp` 490 行 ≈ **1150 行**，零第三方依赖，产物合计 < 800KB。

## 3. 本轮三项增补

### 3.1 UWP 宿主跳转（替代 UIA 的 `WindowOpenedEvent`）

UWP 应用的窗口属于 `ApplicationFrameHost.exe`，真实进程在它的子窗口里。agent 用
`EnumChildWindows` + `GetWindowThreadProcessId` 找到子窗口 PID，优先取类名含 `CoreWindow` 的那个，
作为 `appPid` 一并上报。fusion 侧再按 `hwnd → appPid` 建**全局映射**（因为 `appPid` 未必出现在前台那条事件上）。

实测：agent 侧触发 5 次跳转；fusion 用全量映射后，`计算器/设置` 这类动作从"归因不到"变成可归因，
A 级从 3 条恢复到 4 条（11 个动作口径）。

### 3.2 PPID 归并（治 B 级误配）

旧逻辑是"时间窗里抓第一个应用级进程"，会把相邻动作的进程甚至后台更新器配进来。新逻辑按证据强度分层：

| 判定 | 条件 | 归因权重 |
|---|---|---|
| A | 进程 PID == 归因 PID（含 UWP 跳转后的 `appPid`） | 1.0 |
| B1 | 进程的 `ppid` == 窗口所属 PID（是它拉起的） | 0.8 |
| B2 | 进程的父进程 exe ∈ {explorer, cmd, powershell, StartMenuExperienceHost, …} | 0.55 |
| C | 无进程事件（复用/热启动） | 0.4 |

同时加了一条有效性校验：**若 `t1c < t1a`（窗口在进程创建前就可见），说明这条窗口不是该进程的，直接作废 t1c**，避免出现负的"启动耗时"。

### 3.3 T0 折中：`GetLastInputInfo`（不装输入钩子）

前台事件来临时调用 `GetLastInputInfo()` 取"最后一次用户输入"的 tick，换算成 QPC 作为 T0；
若距上次输入超过 2 秒则退回前台事件时刻。全程不读按键内容，不触碰键盘钩子。

**实测发现（重要）**：自动化脚本拉起应用时，**只有 1/11 个动作能用上 `lastInput`**，其余都退回了 `foreground`。
原因很直接——脚本调 `Start-Process` 时没有真实用户输入，`GetLastInputInfo` 返回的是几分钟前的值。

**结论**：`GetLastInputInfo` 只在**真实用户点击**的场景有效；用它做 T0 的前提是能区分"人点的"和"程序拉的"。
对自动化回归/压测场景，T0 必须回退，否则会把"几分钟前的一次鼠标移动"当成 T0，产生荒谬的耗时。

### 3.4 消费端：ETW 自报闭环（已验证，走 ETL）

agent 用 `TraceLoggingWrite` 把每条窗口事件写进 `AiProgram.AppObs.Agent` provider；
`collector` 用 TDH 解码。两条路径的一致性实测：

| 指标 | 值 |
|---|---|
| agent 直写 JSONL | 408 条 |
| collector 解码 ETW（ETL 回放） | 408 条窗口事件（另有 2 条会话头被跳过） |
| 按 `(kind, pid, hwnd)` 逐条比对 | **408 / 408 全部匹配** |

这说明**"agent 打 ETW、服务侧 TDH 消费"这条路是通的**，不需要命名管道。

## 4. 实测结果（最新一轮，11 个动作）

| 指标 | 值 |
|---|---|
| 用户动作（T0 去重） | 11 |
| A 级 | 4 |
| B1 级 | 1 |
| B2 级 | 0 |
| C 级（复用/热启动） | 6 |
| T0 取自 `lastInput` | 1 / 11 |
| t1c−t0 P50 / P95 | 8.5 ms / 846.8 ms |
| **t1c−t1a P50 / P95** | **123.0 ms / 392.8 ms** |
| 平均 confidence | 0.60（A 级行 0.80） |

C 级偏高的原因：这轮用脚本拉起 `设置/资源管理器` 触发了复用分支，本来就该判 C。完整样本见
[`阶段0-实测-C++简化版.md`](./阶段0-实测-C++简化版.md)。

## 5. 同时修掉的一个真实缺陷：C# 计数器错位

对照 SDK 头文件后确认，`EVENT_TRACE_PROPERTIES` 比我们原先手写的版本多 5 个字段
（`MaximumFileSize / LogFileMode / FlushTimer / EnableFlags / AgeLimit`）。少写它们导致
`FreeBuffers / EventsLost` 全部读错位（曾出现 `freeBuffers = 138412288` 这种值）。

修正后同一台机器实测：`buffersWritten = 20`、`freeBuffers = 1024`、`eventsLost = 0`——数字回到合理区间。
这条修正对 C# 探针（`etw-proc`）直接生效。

## 6. 未完成 / 未验证

| 项 | 状态 |
|---|---|
| **实时**消费（`OpenTrace` + `PROCESS_TRACE_MODE_REAL_TIME`） | 会话建立成功、`EnableTraceEx2` 返回 0，但**收不到事件**；ETL 回放路径已验证可用。实时路径仍需排查（怀疑会话句柄生命周期或实时缓冲刷送） |
| 用 ETL 闭环数据出完整覆盖率报告 | 未做：ETL 那轮没有同时抓 `Kernel-Process`，两侧时间窗对不上，强行配对无意义 |
| 真实用户点击场景下的 `lastInput` 命中率 | 未测：本轮全是脚本拉起，只有 1/11 命中 |
| 多会话 / RDP / 锁屏 | 未测 |

## 7. 结论

1. **纯 C++ 够用**：约 1150 行、零依赖，归因与首次可见耗时都能做出来。
2. **UWP 跳转和 PPID 归并确实提升归因**，且都不需要 UIA。
3. **ETW 自报闭环成立**（408/408 逐条一致），命名管道可以不做。
4. **`GetLastInputInfo` 有明确适用边界**：只对真实点击有效，自动化场景必须回退。
5. **实时消费仍未打通**，目前可用的是 ETL 回放；这是下一步要修的最后一个洞。
