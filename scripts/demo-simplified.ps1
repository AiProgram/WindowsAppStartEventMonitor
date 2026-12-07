# 对照演示：同一个场景下，同时跑
#   - etw-proc（C#，提权，进程事实，两个版本共用）
#   - win-evt  （C# agent，窗口/前台事实）
#   - agent    （C++ agent，无 UIA 的简化实现）
# 然后分别用 probe-report（C#）与 fusion（C++）生成报告，直接对比两套实现。

param(
    [int]$DurationSeconds = 60,
    [string]$OutDir = "out"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$etw = Join-Path $root "src\etw-proc\bin\Release\net11.0-windows\etw-proc.exe"
$win = Join-Path $root "src\win-evt\bin\Release\net11.0-windows\win-evt.exe"
$rep = Join-Path $root "src\probe-report\bin\Release\net11.0-windows\probe-report.exe"
$agent = Join-Path $root "build\agent.exe"
$fusion = Join-Path $root "build\fusion.exe"

foreach ($p in @($etw, $win, $rep, $agent, $fusion)) {
    if (-not (Test-Path $p)) { throw "缺少构建产物: $p（先 dotnet build 与 cpp\build.ps1）" }
}

if (-not (Test-Path $OutDir)) { New-Item -ItemType Directory -Path $OutDir | Out-Null }
$out = (Resolve-Path $OutDir).Path

$etwOut = Join-Path $out "cmp-etw.jsonl"
$etwCounters = Join-Path $out "cmp-etw.counters.json"
$winOut = Join-Path $out "cmp-win.jsonl"
$winCounters = Join-Path $out "cmp-win.counters.json"
$agentOut = Join-Path $out "cmp-agent.jsonl"

Write-Host "=== 1/5 启动 etw-proc（UAC 提权） ==="
$etwProc = Start-Process -FilePath $etw `
    -ArgumentList @("-d", "$DurationSeconds", "-o", $etwOut, "--counters", $etwCounters) `
    -Verb RunAs -PassThru
Start-Sleep -Seconds 2

Write-Host "=== 2/5 启动两个 agent（C# 与 C++ 并行，互不影响） ==="
$winProc = Start-Process -FilePath $win `
    -ArgumentList @("-d", "$DurationSeconds", "-o", $winOut, "--counters", $winCounters) `
    -PassThru -NoNewWindow
$agentProc = Start-Process -FilePath $agent `
    -ArgumentList @("-d", "$DurationSeconds", "-o", $agentOut) `
    -PassThru -NoNewWindow
Start-Sleep -Seconds 2

Write-Host "=== 3/5 逐个打开应用（同一场景，两套 agent 同时观测） ==="
$launches = @(
    @{ name = "记事本（Win32 新实例）";           cmd = { Start-Process notepad.exe } },
    @{ name = "计算器（UWP）";                    cmd = { Start-Process "calc.exe" } },
    @{ name = "设置（UWP）";                      cmd = { Start-Process "ms-settings:" } },
    @{ name = "资源管理器（单实例复用）";         cmd = { Start-Process explorer.exe } },
    @{ name = "再次打开设置（应判复用）";         cmd = { Start-Process "ms-settings:" } },
    @{ name = "Edge（多进程扇出）";               cmd = { Start-Process "msedge.exe" } },
    @{ name = "再次打开记事本";                   cmd = { Start-Process notepad.exe } },
    @{ name = "控制面板";                         cmd = { Start-Process control.exe } },
    @{ name = "字符映射表";                       cmd = { Start-Process charmap.exe } },
    @{ name = "命令提示符";                       cmd = { Start-Process cmd.exe } },
    @{ name = "Windows PowerShell";               cmd = { Start-Process powershell.exe } }
)

foreach ($l in $launches) {
    Write-Host ("  -> 打开 " + $l.name)
    try { & $l.cmd } catch { Write-Host ("     启动失败: " + $_.Exception.Message) }
    Start-Sleep -Seconds 4
}

Write-Host "=== 4/5 等待采集结束 ==="
$winProc.WaitForExit(($DurationSeconds + 25) * 1000) | Out-Null
$agentProc.WaitForExit(($DurationSeconds + 25) * 1000) | Out-Null
try { $etwProc.WaitForExit(($DurationSeconds + 25) * 1000) | Out-Null } catch { }
foreach ($p in @($winProc, $agentProc, $etwProc)) {
    try { if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue } } catch { }
}
Start-Sleep -Milliseconds 500

Get-Process notepad, charmap -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue

Write-Host "=== 5/5 生成两份报告 ==="
& $rep --etw $etwOut --win $winOut --etw-counters $etwCounters --win-counters $winCounters -o (Join-Path $out "coverage-csharp.md") | Out-Null
& $fusion --etw $etwOut --agent $agentOut -o (Join-Path $out "launches-cpp.jsonl") --md (Join-Path $out "coverage-cpp.md")

Write-Host ""
Write-Host "=== 对照结论 ==="
Write-Host ("C#  agent 记录数 : " + ((Get-Content $winOut -Encoding UTF8 | Measure-Object).Count))
Write-Host ("C++ agent 记录数 : " + ((Get-Content $agentOut -Encoding UTF8 | Measure-Object).Count))
Write-Host ("C++ launch 记录  : " + ((Get-Content (Join-Path $out 'launches-cpp.jsonl') -Encoding UTF8 | Measure-Object).Count))
