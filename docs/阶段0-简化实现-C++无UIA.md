# 阶段 0 · 简化实现（纯 C++ / 无 UIA）设计与实测

> 本文是「接受**启动耗时只到首次可见**、不做到内容稳定/可交互」之后的落地 demo。
> 目标不是替换主报告，而是回答一个问题：**砍掉 UIA 之后，能不能用一套纯 C++ 工具链把归因和首次可见耗时做出来？**
> 结论：**能，且与现有 C# 探针的观测结果逐项一致。**

## 1. 明确的边界（先说放弃了什么）

| 能力 | 本实现 | 说明 |
|---|---|---|
| 用户意图归因（A/B/C 三级） | ✅ | 与 C# 探针同口径 |
| T1a 进程创建 | ✅ | 来自 ETW |
| T1b 主窗口创建 | ✅ | WinEvent `OBJECT_CREATE` + Shell hook |
| **T1c 首次可见** | ✅ | `OBJECT_SHOW` + `IsWindowVisible` + `DwmGetWindowAttribute(CLOAKED)` |
| T1d 首帧 | ❌ | 输出 `firstFrame: unobserved`（与主报告默认档一致） |
| **T1e 内容稳定** | ❌ | `degraded: t1e:unobserved` |
| **T1f 可交互** | ⚠️ 启发式 | `GetGUIThreadInfo` 的 `QS_*` 位 + `SendMessageTimeout(WM_NULL)`，标 `t1f:heuristic` |
| UIA/MSAA/COM | ❌ | 完全不引用 `uiautomation.h` / `oleacc.h` |

**因此 `confidence` 公式里「稳定判据可靠」那 0.2 分固定拿不到**，实测平均 confidence 0.64，A 级行 0.80。

## 2. 实现

```
cpp/
  common.h           QPC 时钟、UTF-8、JSONL 写出、标题脱敏
  agent/agent.cpp    用户会话侧：WinEvent + Shell hook + 可交互近似 + TraceLogging 自报
  fusion/fusion.cpp  融合：ETW 进程事实 + agent 窗口事实 → launch 记录与报告
  build.ps1          直接用 cl.exe（经 vcvars64），不引入 CMake
scripts/
  demo-simplified.ps1  C# 与 C++ 两套 agent 并行跑同一场景的对照实验
```

### 2.1 agent 的职责（205 行）

1. `SetWinEventHook(WINEVENT_OUTOFCONTEXT)`：`EVENT_SYSTEM_FOREGROUND` + `OBJECT_CREATE/SHOW/DESTROY/CLOAKED/UNCLOAKED`
2. `RegisterShellHookWindow`：隐藏顶层窗口 + 自建消息泵（`GetMessage/DispatchMessage`，约 30 行）
3. 每条事件补齐：`GetWindowThreadProcessId` / `GetClassNameW` / `GetWindowTextW`（脱敏）/ `IsWindowVisible` / `GetAncestor(GA_ROOT)` / `DwmGetWindowAttribute(DWMWA_CLOAKED)`
4. 前台事件额外做「可交互」近似：
   - `GetGUIThreadInfo` 取前台线程 `flags`，有 `QS_KEY|QS_MOUSEBUTTON|QS_MOUSEMOVE|QS_PAINT|QS_SENDMESSAGE` 就标 `queueBusy: true`
   - `SendMessageTimeout(hwnd, WM_NULL, SMTO_ABORTIFHUNG, 200ms)` 量 `respondMs`
5. 上行两条路：
   - **JSONL 落盘**（对账用）
   - **TraceLogging ETW 自报**（`--tl`，生产形态：服务在自己的会话里直接收，不需要命名管道）

### 2.2 fusion 的职责（430 行）

- 极简扁平 JSON 解析（不引第三方库；嵌套字段整段跳过）
- T0 = `Foreground` / `ShellWindowActivated`，同 hwnd 300ms 去重
- 配对：`[t0−1500ms, t0+5000ms]` 内找同 PID 的 `ProcessStart`（A 级）、否则找任意应用级进程（B 级）、否则复用（C 级）
- T1b/T1c：按 PID 归并窗口事件，`visible && !cloaked && topLevel` 才算首次可见
- 输出 `launches-cpp.jsonl`（每条带 `missing` / `degraded`）与覆盖率报告

## 3. 代码规模

| 文件 | 行数 |
|---|---|
| `cpp/common.h` | 181 |
| `cpp/agent/agent.cpp` | 205 |
| `cpp/fusion/fusion.cpp` | 430 |
| **合计** | **816 行 C++**（无第三方依赖，产物 `agent.exe` 216KB / `fusion.exe` 362KB） |

对照：C# 版的 `win-evt` 约 348 行 + `probe-report` 约 340 行 + 共享库 360 行，另需 .NET 11 运行时、NuGet 还原、MSBuild。

## 4. 实测对照（同一场景、同一份 ETW 数据）

两个 agent 同时在同一台机器上跑同一批 11 个应用的启动动作：

| 指标 | C# 探针（`win-evt`） | C++ 简化版（`agent`） |
|---|---|---|
| 用户动作（T0 去重） | 14 | 14 |
| A 级（ETW+agent 同 PID） | 5 | 5 |
| B 级（窗口 pid 不同） | 5 | 5 |
| C 级（复用/热启动） | 4 | 4 |
| 进程创建总数 | 27 | 27 |
| 窗口侧记录数 | 748 | 749 |
| 首次可见耗时 P50 | —（未输出该指标） | **212 ms**（t1c−t1a） |
| 首次可见耗时 P95 | — | **622 ms** |

**两套实现在归因结果上逐项一致**，说明「砍 UIA 不影响 A/B/C 判定」这一判断成立。
完整样本见 [`阶段0-实测-C++简化版.md`](./阶段0-实测-C++简化版.md)。

## 5. 两个必须注意的口径问题

### 5.1 `t1c − t0` 可能为负，不能当启动耗时

本实现的 T0 取的是**前台切换事件**，而窗口往往在前台切换之前就已经显示。实测里出现 `t1c−t0 = −1226ms` 这种值，物理上不是"启动耗时"，而是"T0 定义与窗口出现顺序不一致"。

**真正的启动耗时应该看 `t1c − t1a`（进程创建 → 首次可见）**：实测 P50 212ms / P95 622ms，与 T0 定义无关，可跨样本比较。

如果要测"从用户点击到界面出现"，必须把 T0 换成真正的输入时刻（`WH_MOUSE_LL` / Raw Input），这是本 demo **尚未包含**的一项，且在文档里被标为"近似可观测"。

### 5.2 B 级仍然会误配

时间窗归因的固有缺陷，在简化版里依然存在：实测把 `msedge.exe`、`notepad.exe` 配到了并非它们创建的窗口上（因为恰好落在 5 秒窗口内）。**B 级必须靠 PPID 链或窗口归属证据收敛，不能只看时间窗**——这条结论与 C# 版的实测一致（见 `阶段0-可行性探针.md` §5.1 的误配例子）。

## 6. degraded 契约

每条 launch 记录都显式带：

```json
"missing": ["t1e", "t1f"],
"degraded": ["uia:disabled", "t1e:unobserved", "t1f:heuristic"]
```

`fusion` 在报告里也把这三个标记写在摘要行，避免下游把"首次可见"误读成"界面可用"。

## 7. 未验证项

| 项 | 状态 |
|---|---|
| TraceLogging 自报的**消费端** | 已实现 `--tl`，但未写消费者；`logman query providers` 未在非提权上下文列出该 provider。生产上应由服务侧 ETW 会话直接订阅 |
| UWP 宿主跳转（`EnumChildWindows` + `GetWindowThreadProcessId`） | 方案已定，未实现 |
| 扩展回 T1e/T1f | 接口位置已留（agent 只发原始元组，判定在 fusion），但需重新引入 UIA 或应用埋点 |
| 多会话 / RDP / 锁屏 | 未测（与 C# 版一致） |

## 8. 结论

- **纯 C++ 可以做**，agent + fusion 合计 816 行，零第三方依赖，产物不到 600KB。
- **砍 UIA 不影响归因**：A/B/C 三级与 C# 版逐项一致（14 动作 = 5A/5B/4C）。
- **代价集中在终点口径**：只能给 `t1c`（首次可见），`t1e/t1f` 必须标 `degraded`；`confidence` 上限 0.8。
- **最有价值的指标是 `t1c − t1a`**，不是 `t1c − t0`。
