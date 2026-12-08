# 纯 C++ 端到端演示 —— 不依赖 .NET / 任何 C# 探针。
#
# 六个工具全部是 build\ 下的原生 exe：
#   etwproc    （提权）  Kernel-Process ETW 进程事实
#   collector  （提权）  订阅 agent 的 TraceLogging，验证「agent → ETW → 服务」闭环
#   agent      （会话）  WinEvent + Shell hook + UWP 跳转 + GetLastInputInfo
#   winevt     （会话）  窗口/前台事件（覆盖率对照的另一半）
#   fusion     （离线）  进程事实 × 窗口事实 → launch 记录 + 耗时报告
#   probreport （离线）  进程事实 × 窗口事件 → 阶段 0 信号覆盖率表
#
# 全部只在一次 UAC 里启动：etwproc + collector 放进同一个提升批处理。
# 想顺带跑一遍 C# 版做对照：-WithCSharp（需要先 dotnet build，缺产物会自动跳过）。

param(
    [int]$DurationSeconds = 55,
    [string]$OutDir = "out",
    [switch]$WithCSharp
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$etw = Join-Path $root "build\etwproc.exe"
$win = Join-Path $root "build\winevt.exe"
$rep = Join-Path $root "build\probreport.exe"
$agent = Join-Path $root "build\agent.exe"
$collector = Join-Path $root "build\collector.exe"
$fusion = Join-Path $root "build\fusion.exe"

foreach ($p in @($etw, $win, $rep, $agent, $collector, $fusion)) {
    if (-not (Test-Path $p)) { throw "缺少构建产物: $p（先跑 cpp\build.ps1）" }
}

$csEtw = Join-Path $root "src\etw-proc\bin\Release\net11.0-windows\etw-proc.exe"
$csWin = Join-Path $root "src\win-evt\bin\Release\net11.0-windows\win-evt.exe"
$csRep = Join-Path $root "src\probe-report\bin\Release\net11.0-windows\probe-report.exe"
$runCSharp = $WithCSharp -and (Test-Path $csEtw) -and (Test-Path $csWin) -and (Test-Path $csRep)
if ($WithCSharp -and -not $runCSharp) {
    Write-Host "  注意: 指定了 -WithCSharp，但 C# 探针未构建，跳过对照"
}

if (-not (Test-Path $OutDir)) { New-Item -ItemType Directory -Path $OutDir | Out-Null }
$out = (Resolve-Path $OutDir).Path

$etwOut = Join-Path $out "cmp2-etw.jsonl"
$etwCounters = Join-Path $out "cmp2-etw.counters.json"
$collectorOut = Join-Path $out "cmp2-collector.jsonl"
$agentOut = Join-Path $out "cmp2-agent.jsonl"
$winOut = Join-Path $out "cmp2-win.jsonl"
$winCounters = Join-Path $out "cmp2-win.counters.json"
$csEtwOut = Join-Path $out "cmp2-cs-etw.jsonl"
$csEtwCounters = Join-Path $out "cmp2-cs-etw.counters.json"
$csWinOut = Join-Path $out "cmp2-cs-win.jsonl"
$csWinCounters = Join-Path $out "cmp2-cs-win.counters.json"

# 需要提权的工具放进同一个 elevate 批处理，只弹一次 UAC
$elevatedBat = Join-Path $out "elevated-capture.bat"
$etwLog = Join-Path $out "cmp2-etw.log"
$collectorLog = Join-Path $out "cmp2-collector.log"
$csEtwLog = Join-Path $out "cmp2-cs-etw.log"

$batLines = @(
    # collector 与 etwproc 必须同时跑：collector 订阅的是 agent 的 TraceLogging，
    # 顺序执行会让它错过 agent 的整个采集窗口（上一版 cmp2-collector.jsonl 为 0 字节就是这个原因）。
    "start `"`" /b cmd /c `"`"$collector`" -d $DurationSeconds -o `"$collectorOut`" > `"$collectorLog`" 2>&1`"",
    "`"$etw`" -d $DurationSeconds -o `"$etwOut`" --counters `"$etwCounters`" > `"$etwLog`" 2>&1"
)
if ($runCSharp) {
    $batLines += "`"$csEtw`" -d $DurationSeconds -o `"$csEtwOut`" --counters `"$csEtwCounters`" > `"$csEtwLog`" 2>&1"
}
# 给后台 collector 留出收尾/刷盘时间
$batLines += "ping -n 8 127.0.0.1 >nul"
$batLines += "exit"
Set-Content -Path $elevatedBat -Value ($batLines -join "`r`n") -Encoding OEM

Write-Host "=== 1/5 启动提权采集（etwproc + collector$(if ($runCSharp) { ' + C# etw-proc' })，一次 UAC） ==="
$elevated = Start-Process -FilePath "cmd.exe" -ArgumentList "/c", "`"$elevatedBat`"" -Verb RunAs -PassThru
Start-Sleep -Seconds 3

Write-Host "=== 2/5 启动会话侧采集（winevt + agent，agent 带 --tl） ==="
$winProc = Start-Process -FilePath $win -ArgumentList @("-d", "$DurationSeconds", "-o", $winOut, "--counters", $winCounters) -PassThru -NoNewWindow
$agentProc = Start-Process -FilePath $agent -ArgumentList @("-d", "$DurationSeconds", "-o", $agentOut, "--tl") -PassThru -NoNewWindow
$csWinProc = $null
if ($runCSharp) {
    $csWinProc = Start-Process -FilePath $csWin -ArgumentList @("-d", "$DurationSeconds", "-o", $csWinOut, "--counters", $csWinCounters) -PassThru -NoNewWindow
}
Start-Sleep -Seconds 2

Write-Host "=== 3/5 逐个打开应用（含 UWP 与复用场景） ==="
$launches = @(
    @{ name = "记事本";                     cmd = { Start-Process notepad.exe } },
    @{ name = "计算器（UWP）";              cmd = { Start-Process "calc.exe" } },
    @{ name = "设置（UWP）";                cmd = { Start-Process "ms-settings:" } },
    @{ name = "资源管理器（复用）";         cmd = { Start-Process explorer.exe } },
    @{ name = "再次打开设置（复用）";       cmd = { Start-Process "ms-settings:" } },
    @{ name = "Edge（多进程）";             cmd = { Start-Process "msedge.exe" } },
    @{ name = "再次打开记事本";             cmd = { Start-Process notepad.exe } },
    @{ name = "字符映射表";                 cmd = { Start-Process charmap.exe } },
    @{ name = "命令提示符";                 cmd = { Start-Process cmd.exe } },
    @{ name = "Windows PowerShell";         cmd = { Start-Process powershell.exe } }
)
foreach ($l in $launches) {
    Write-Host ("  -> " + $l.name)
    try { & $l.cmd } catch { Write-Host ("     失败: " + $_.Exception.Message) }
    Start-Sleep -Seconds 4
}

Write-Host "=== 4/5 等待采集结束 ==="
$winProc.WaitForExit(($DurationSeconds + 25) * 1000) | Out-Null
$agentProc.WaitForExit(($DurationSeconds + 25) * 1000) | Out-Null
if ($csWinProc) { $csWinProc.WaitForExit(($DurationSeconds + 25) * 1000) | Out-Null }
$elevated.WaitForExit(($DurationSeconds + 35) * 1000) | Out-Null
Start-Sleep -Milliseconds 800
Get-Process notepad, charmap -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue

Write-Host "=== 5/5 生成报告 ==="
Write-Host "-- fusion：直接读 agent 落盘 --"
& $fusion --etw $etwOut --agent $agentOut -o (Join-Path $out "launches-cpp.jsonl") --md (Join-Path $out "coverage-cpp.md") --title "C++ 简化实现（直连落盘）"
Write-Host "-- fusion：读 collector 的 ETW 回放（闭环验证） --"
& $fusion --etw $etwOut --agent $collectorOut -o (Join-Path $out "launches-etwloop.jsonl") --md (Join-Path $out "coverage-etwloop.md") --title "C++ 简化实现（ETW 自报闭环）"
Write-Host "-- probreport：信号覆盖率表（etwproc × winevt，纯 C++） --"
& $rep --etw $etwOut --win $winOut --etw-counters $etwCounters --win-counters $winCounters -o (Join-Path $out "coverage-report.md") | Out-Null

if ($runCSharp) {
    Write-Host "-- probreport（C# 版）：同一批输入的对照 --"
    & $csRep --etw $csEtwOut --win $csWinOut --etw-counters $csEtwCounters --win-counters $csWinCounters -o (Join-Path $out "coverage-csharp.md") | Out-Null
}

Write-Host ""
Write-Host "=== 采集量对照 ==="
"agent 直写记录      : " + ((Get-Content $agentOut -Encoding UTF8 -ErrorAction SilentlyContinue | Measure-Object).Count)
"collector 回放      : " + ((Get-Content $collectorOut -Encoding UTF8 -ErrorAction SilentlyContinue | Measure-Object).Count)
"winevt（C++）记录   : " + ((Get-Content $winOut -Encoding UTF8 -ErrorAction SilentlyContinue | Measure-Object).Count)
"etwproc（C++）记录  : " + ((Get-Content $etwOut -Encoding UTF8 -ErrorAction SilentlyContinue | Measure-Object).Count)
if ($runCSharp) {
    "win-evt（C#）记录   : " + ((Get-Content $csWinOut -Encoding UTF8 -ErrorAction SilentlyContinue | Measure-Object).Count)
    "etw-proc（C#）记录  : " + ((Get-Content $csEtwOut -Encoding UTF8 -ErrorAction SilentlyContinue | Measure-Object).Count)
}
Write-Host ""
Write-Host "报告: coverage-cpp.md / coverage-etwloop.md / coverage-report.md$(if ($runCSharp) { ' / coverage-csharp.md' })"
