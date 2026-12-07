# 阶段 0 · 信号覆盖率实测

> 生成时间：2026-12-07T15:03:44.2295721+08:00　|　ETW 记录：`D:\code\WindowsAppStartEventMonitor\out\cmp-etw.jsonl`　|　WinEvent 记录：`D:\code\WindowsAppStartEventMonitor\out\cmp-win.jsonl`

## 1. 覆盖结论

| 指标 | 值 | 说明 |
|---|---|---|
| 用户动作（T0 去重后） | 14 | Foreground + Shell 激活，同 hwnd 300ms 去重 |
| A 级命中（ETW+WinEvent 同 PID） | 5 | 强证据，可直接判「用户发起」 |
| B 级命中（窗口有、PID 不同） | 5 | 宿主归并 / 子进程归因 |
| C 级（仅窗口，无进程事件） | 4 | 复用/热启动，或 ETW 漏报 |
| 进程创建总数 | 27 | 含系统进程 |
| 应用级进程创建 | 13 | 已剔除基础设施进程 |
| 未见窗口的进程创建 | 5 | 系统拉起 / 后台任务 / 窗口事件未捕获 |
| **A 级覆盖率** | **35.7%** | A / 用户动作 |
| **多报动作数（时间窗内 >1 个应用进程）** | **9 / 14** | 一次动作被记成多次打开的规模 |
| 单次动作最大进程扇出 | 5 | 多进程归并要处理的量级 |

## 2. ETW 侧计数器
| 计数器 | 值 |
|---|---|
| `tool` | etw-proc |
| `sessionMode` | manifest |
| `sessionName` | AppObsProbe |
| `durationMs` | 58383.8 |
| `eventsTotal` | 39 |
| `processStart` | 27 |
| `processStop` | 12 |
| `processDCStart` | 0 |
| `imageLoad` | 0 |
| `otherEvents` | 0 |
| `byProvider.Microsoft-Windows-Kernel-Process` | 39 |
| `byEventName.ProcessStart/开始#1v4` | 27 |
| `byEventName.ProcessStop/停止#2v2` | 12 |
| `etwEventsLost` | 1 |
| `buffersWritten` | 0 |
| `freeBuffers` | 138412288 |
| `realTimeBuffersLost` | 1024 |
| `countersQueryRc` | 0 |
| `handleProbeOk` | 26 |
| `handleProbeDenied` | 1 |
| `parseNsP50` | 967400 |
| `parseNsP99` | 71843300 |
| `deliveryLagMsP50` | 1973.2 |
| `deliveryLagMsP99` | 2848.8 |
| `parseFailures` | 0 |
| `recordsWritten` | 27 |
| `recordsDropped` | 0 |
| `clockFrequency` | 10000000 |

## 3. 窗口侧计数器

| 计数器 | 值 |
|---|---|
| `durationMs` | 55000 |
| `recordsWritten` | 748 |
| `dropped` | 0 |
| `objectEvents` | 608 |
| `distinctWindows` | 183 |
| `hooks.foreground` | True |
| `hooks.objects` | True |
| `hooks.shellHook` | True |
| Foreground | 13 |
| ShellWindowActivated | 7 |
| ObjCreate | 165 |
| ShellMonitorChanged | 21 |
| Event0x800B | 225 |
| ShellRedraw | 84 |
| Event0x800C | 19 |
| ObjShow | 12 |
| ShellWindowCreated | 10 |
| ObjCloaked | 5 |
| ObjDestroy | 45 |
| ShellWindowDestroyed | 5 |
| ObjUncloaked | 8 |
| Event0x800A | 1 |
| Event0x800F | 5 |
| Event0x8004 | 123 |

## 4. 时间线（前 60 个动作）

| # | T0 (本地) | 窗口类 | 窗口 pid | 应用 | 结论 | T1a−T0 (ms) |
|---|---|---|---|---|---|---|
| 1 | 15:02:47.855 | Chrome_WidgetWin_1 | 14784 | 记事本 | B：窗口命中/进程 PID 不同 | - |
| 2 | 15:02:48.279 | Notepad | 6116 | 记事本 | A：ETW+WinEvent 同 PID | -82 |
| 3 | 15:02:49.081 | Chrome_WidgetWin_1 | 14784 | 记事本 | B：窗口命中/进程 PID 不同 | - |
| 4 | 15:02:52.486 | ApplicationFrameWindow | 2012 | Calculator | B：窗口命中/进程 PID 不同 | - |
| 5 | 15:02:56.352 | ApplicationFrameWindow | 2012 | - | C：仅 WinEvent，无进程事件 | - |
| 6 | 15:03:00.822 | ShellTabWindowClass | 7928 | - | C：仅 WinEvent，无进程事件 | - |
| 7 | 15:03:00.823 | CabinetWClass | 7928 | - | C：仅 WinEvent，无进程事件 | - |
| 8 | 15:03:04.755 | ApplicationFrameWindow | 2012 | - | C：仅 WinEvent，无进程事件 | - |
| 9 | 15:03:08.945 | Chrome_WidgetWin_1 | 18796 | Microsoft Edge | B：窗口命中/进程 PID 不同 | - |
| 10 | 15:03:12.922 | Notepad | 21452 | 记事本 | A：ETW+WinEvent 同 PID | -68 |
| 11 | 15:03:17.349 | CabinetWClass | 15792 | Windows 资源管理器 | A：ETW+WinEvent 同 PID | -283 |
| 12 | 15:03:21.606 | #32770 | 25368 | 字符映射表 | A：ETW+WinEvent 同 PID | -617 |
| 13 | 15:03:25.423 | CASCADIA_HOSTING_WINDOW_CLASS | 25428 | Windows Terminal Host | A：ETW+WinEvent 同 PID | -198 |
| 14 | 15:03:29.265 | CASCADIA_HOSTING_WINDOW_CLASS | 25428 | Windows PowerShell 5.1 | B：窗口命中/进程 PID 不同 | - |

## 5. 未见窗口的进程创建（前 40，按时间）

| 时间 | pid | ppid | 应用 |
|---|---|---|---|
| 15:02:46.156 | 17840 | 24204 | agent.exe |
| 15:03:09.982 | 560 | 1316 | smartscreen.exe |
| 15:03:25.052 | 18140 | 24204 | cmd.exe |
| 15:03:25.130 | 24684 | 1316 | OpenConsole.exe |
| 15:03:29.199 | 18872 | 1316 | OpenConsole.exe |

## 6. 进程创建的按应用分布（多进程归并的输入）

| 应用 | 进程数 | exe |
|---|---|---|
| 记事本 | 2 | notepad.exe |
| Console Window and PTY Host (Open Source) | 2 | OpenConsole.exe |
| agent | 1 | agent.exe |
| Calculator | 1 | CalculatorApp.exe |
| Microsoft Edge | 1 | msedge.exe |
| Microsoft Defender SmartScreen | 1 | smartscreen.exe |
| Windows 资源管理器 | 1 | explorer.exe |
| 字符映射表 | 1 | charmap.exe |
| Windows 命令处理程序 | 1 | cmd.exe |
| Windows Terminal Host | 1 | WindowsTerminal.exe |
| Windows PowerShell 5.1 | 1 | powershell.exe |

## 7. 父进程归并（同一 ppid 的进程组 = 一次动作）

| ppid | 子进程数 | 子进程 exe |
|---|---|---|
| 24204 | 6 | agent.exe, notepad.exe, charmap.exe, cmd.exe, powershell.exe |
| 1316 | 5 | smartscreen.exe, explorer.exe, OpenConsole.exe, WindowsTerminal.exe |
| 8224 | 1 | CalculatorApp.exe |
| 18796 | 1 | msedge.exe |
