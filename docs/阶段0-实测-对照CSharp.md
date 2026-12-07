# 阶段 0 · 信号覆盖率实测

> 生成时间：2026-12-07T15:37:12.3426989+08:00　|　ETW 记录：`D:\code\WindowsAppStartEventMonitor\out\cmp2-etw.jsonl`　|　WinEvent 记录：`D:\code\WindowsAppStartEventMonitor\out\cmp2-win.jsonl`

## 1. 覆盖结论

| 指标 | 值 | 说明 |
|---|---|---|
| 用户动作（T0 去重后） | 11 | Foreground + Shell 激活，同 hwnd 300ms 去重 |
| A 级命中（ETW+WinEvent 同 PID） | 3 | 强证据，可直接判「用户发起」 |
| B 级命中（窗口有、PID 不同） | 4 | 宿主归并 / 子进程归因 |
| C 级（仅窗口，无进程事件） | 4 | 复用/热启动，或 ETW 漏报 |
| 进程创建总数 | 17 | 含系统进程 |
| 应用级进程创建 | 10 | 已剔除基础设施进程 |
| 未见窗口的进程创建 | 3 | 系统拉起 / 后台任务 / 窗口事件未捕获 |
| **A 级覆盖率** | **27.3%** | A / 用户动作 |
| **多报动作数（时间窗内 >1 个应用进程）** | **6 / 11** | 一次动作被记成多次打开的规模 |
| 单次动作最大进程扇出 | 4 | 多进程归并要处理的量级 |

## 2. ETW 侧计数器
| 计数器 | 值 |
|---|---|
| `tool` | etw-proc |
| `sessionMode` | manifest |
| `sessionName` | AppObsProbe |
| `durationMs` | 49972.4 |
| `eventsTotal` | 23 |
| `processStart` | 17 |
| `processStop` | 6 |
| `processDCStart` | 0 |
| `imageLoad` | 0 |
| `otherEvents` | 0 |
| `byProvider.Microsoft-Windows-Kernel-Process` | 23 |
| `byEventName.ProcessStart/开始#1v4` | 17 |
| `byEventName.ProcessStop/停止#2v2` | 6 |
| `etwEventsLost` | 0 |
| `buffersWritten` | 20 |
| `freeBuffers` | 1024 |
| `realTimeBuffersLost` | 0 |
| `countersQueryRc` | 0 |
| `handleProbeOk` | 17 |
| `handleProbeDenied` | 0 |
| `parseNsP50` | 1041100 |
| `parseNsP99` | 61061400 |
| `deliveryLagMsP50` | 2012.2 |
| `deliveryLagMsP99` | 2070 |
| `parseFailures` | 0 |
| `recordsWritten` | 17 |
| `recordsDropped` | 0 |
| `clockFrequency` | 10000000 |

## 3. 窗口侧计数器

| 计数器 | 值 |
|---|---|
| `durationMs` | 45000 |
| `recordsWritten` | 623 |
| `dropped` | 0 |
| `objectEvents` | 522 |
| `distinctWindows` | 116 |
| `hooks.foreground` | True |
| `hooks.objects` | True |
| `hooks.shellHook` | True |
| ObjCreate | 107 |
| Event0x800B | 220 |
| Event0x800C | 15 |
| ObjShow | 11 |
| Foreground | 11 |
| ShellMonitorChanged | 13 |
| ShellRedraw | 62 |
| ShellWindowCreated | 9 |
| ShellWindowActivated | 5 |
| ObjCloaked | 5 |
| ObjDestroy | 33 |
| ShellWindowDestroyed | 1 |
| ObjUncloaked | 4 |
| Event0x800A | 1 |
| Event0x800F | 3 |
| Event0x8004 | 123 |

## 4. 时间线（前 60 个动作）

| # | T0 (本地) | 窗口类 | 窗口 pid | 应用 | 结论 | T1a−T0 (ms) |
|---|---|---|---|---|---|---|
| 1 | 15:35:41.049 | Notepad | 18148 | 记事本 | A：ETW+WinEvent 同 PID | -198 |
| 2 | 15:35:45.069 | ApplicationFrameWindow | 2012 | Calculator | B：窗口命中/进程 PID 不同 | - |
| 3 | 15:35:48.954 | ApplicationFrameWindow | 2012 | - | C：仅 WinEvent，无进程事件 | - |
| 4 | 15:35:53.129 | ShellTabWindowClass | 7928 | - | C：仅 WinEvent，无进程事件 | - |
| 5 | 15:35:53.131 | CabinetWClass | 7928 | - | C：仅 WinEvent，无进程事件 | - |
| 6 | 15:35:57.048 | ApplicationFrameWindow | 2012 | - | C：仅 WinEvent，无进程事件 | - |
| 7 | 15:36:01.273 | Chrome_WidgetWin_1 | 18796 | Microsoft Edge | B：窗口命中/进程 PID 不同 | - |
| 8 | 15:36:05.207 | Notepad | 20920 | 记事本 | A：ETW+WinEvent 同 PID | -74 |
| 9 | 15:36:09.545 | #32770 | 6320 | 字符映射表 | A：ETW+WinEvent 同 PID | -381 |
| 10 | 15:36:13.333 | CASCADIA_HOSTING_WINDOW_CLASS | 25428 | Windows 命令处理程序 | B：窗口命中/进程 PID 不同 | - |
| 11 | 15:36:17.373 | CASCADIA_HOSTING_WINDOW_CLASS | 25428 | Windows PowerShell 5.1 | B：窗口命中/进程 PID 不同 | - |

## 5. 未见窗口的进程创建（前 40，按时间）

| 时间 | pid | ppid | 应用 |
|---|---|---|---|
| 15:35:38.819 | 9072 | 23152 | agent.exe |
| 15:36:13.261 | 14548 | 1316 | OpenConsole.exe |
| 15:36:17.311 | 21432 | 1316 | OpenConsole.exe |

## 6. 进程创建的按应用分布（多进程归并的输入）

| 应用 | 进程数 | exe |
|---|---|---|
| 记事本 | 2 | notepad.exe |
| Console Window and PTY Host (Open Source) | 2 | OpenConsole.exe |
| agent | 1 | agent.exe |
| Calculator | 1 | CalculatorApp.exe |
| Microsoft Edge | 1 | msedge.exe |
| 字符映射表 | 1 | charmap.exe |
| Windows 命令处理程序 | 1 | cmd.exe |
| Windows PowerShell 5.1 | 1 | powershell.exe |

## 7. 父进程归并（同一 ppid 的进程组 = 一次动作）

| ppid | 子进程数 | 子进程 exe |
|---|---|---|
| 23152 | 6 | agent.exe, notepad.exe, charmap.exe, cmd.exe, powershell.exe |
| 1316 | 2 | OpenConsole.exe |
| 8224 | 1 | CalculatorApp.exe |
| 18796 | 1 | msedge.exe |
