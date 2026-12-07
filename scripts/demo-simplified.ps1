# 增强版对照演示：
#   - etw-proc（C#，提权）：进程事实
#   - collector（C++，提权）：订阅 agent 的 TraceLogging，验证「agent→ETW→服务」闭环
#   - agent（C++，用户会话）：WinEvent + Shell hook + UWP 跳转 + GetLastInputInfo
#   - win-evt（C#）：对照基线
# 结束后分别用 fusion（直接读 agent 落盘）与 fusion（读 collector 的 ETW 回放）各出一份报告。

param(
    [int]$DurationSeconds = 55,
    [string]$OutDir = "out"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$etw = Join-Path $root "src\etw-proc\bin\Release\net11.0-windows\etw-proc.exe"
$win = Join-Path $root "src\win-evt\bin\Release\net11.0-windows\win-evt.exe"
$rep = Join-Path $root "src\probe-report\bin\Release\net11.0-windows\probe-report.exe"
$agent = Join-Path $root "build\agent.exe"
$collector = Join-Path $root "build\collector.exe"
$fusion = Join-Path $root "build\fusion.exe"

foreach ($p in @($etw, $win, $rep, $agent, $collector, $fusion)) {
    if (-not (Test-Path $p)) { throw "缺少构建产物: $p" }
}

if (-not (Test-Path $OutDir)) { New-Item -ItemType Directory -Path $OutDir | Out-Null }
$out = (Resolve-Path $OutDir).Path

$etwOut = Join-Path $out "cmp2-etw.jsonl"
$etwCounters = Join-Path $out "cmp2-etw.counters.json"
$collectorOut = Join-Path $out "cmp2-collector.jsonl"
$agentOut = Join-Path $out "cmp2-agent.jsonl"
$winOut = Join-Path $out "cmp2-win.jsonl"
$winCounters = Join-Path $out "cmp2-win.counters.json"

# 两个需要提权的工具放进同一个 elevate 批处理，只弹一次 UAC
$elevatedBat = Join-Path $out "elevated-capture.bat"
$etwLog = Join-Path $out "cmp2-etw.log"
$collectorLog = Join-Path $out "cmp2-collector.log"
$batBody = @(
    "`"$etw`" -d $DurationSeconds -o `"$etwOut`" --counters `"$etwCounters`" > `"$etwLog`" 2>&1",
    "`"$collector`" -d $DurationSeconds -o `"$collectorOut`" > `"$collectorLog`" 2>&1",
    "exit"
) -join "`r`n"
Set-Content -Path $elevatedBat -Value $batBody -Encoding OEM

Write-Host "=== 1/5 启动提权采集（etw-proc + collector，一次 UAC） ==="
$elevated = Start-Process -FilePath "cmd.exe" -ArgumentList "/c", "`"$elevatedBat`"" -Verb RunAs -PassThru
Start-Sleep -Seconds 3

Write-Host "=== 2/5 启动两个 agent（C# 与 C++，C++ 带 --tl） ==="
$winProc = Start-Process -FilePath $win -ArgumentList @("-d", "$DurationSeconds", "-o", $winOut, "--counters", $winCounters) -PassThru -NoNewWindow
$agentProc = Start-Process -FilePath $agent -ArgumentList @("-d", "$DurationSeconds", "-o", $agentOut, "--tl") -PassThru -NoNewWindow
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
$elevated.WaitForExit(($DurationSeconds + 30) * 1000) | Out-Null
Start-Sleep -Milliseconds 800
Get-Process notepad, charmap -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue

Write-Host "=== 5/5 生成报告 ==="
Write-Host "-- 直接读 agent 落盘 --"
& $fusion --etw $etwOut --agent $agentOut -o (Join-Path $out "launches-cpp.jsonl") --md (Join-Path $out "coverage-cpp.md") --title "C++ 简化实现（直连落盘）"
Write-Host "-- 读 collector 的 ETW 回放（闭环验证） --"
& $fusion --etw $etwOut --agent $collectorOut -o (Join-Path $out "launches-etwloop.jsonl") --md (Join-Path $out "coverage-etwloop.md") --title "C++ 简化实现（ETW 自报闭环）"
& $rep --etw $etwOut --win $winOut --etw-counters $etwCounters --win-counters $winCounters -o (Join-Path $out "coverage-csharp.md") | Out-Null

Write-Host ""
Write-Host "=== 对照 ==="
"agent 直写记录   : " + ((Get-Content $agentOut -Encoding UTF8 -ErrorAction SilentlyContinue | Measure-Object).Count)
"collector 回放   : " + ((Get-Content $collectorOut -Encoding UTF8 -ErrorAction SilentlyContinue | Measure-Object).Count)
"C# win-evt 记录  : " + ((Get-Content $winOut -Encoding UTF8 -ErrorAction SilentlyContinue | Measure-Object).Count)
