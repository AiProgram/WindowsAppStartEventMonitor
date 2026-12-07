# ETL 闭环演示：logman 建会话 → agent 自报 → collector 用 TDH 解码 ETL → fusion 出报告
# 只弹一次 UAC（logman 需要管理员）。

param(
    [int]$DurationSeconds = 30,
    [string]$OutDir = "out"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$agent = Join-Path $root "build\agent.exe"
$collector = Join-Path $root "build\collector.exe"
$fusion = Join-Path $root "build\fusion.exe"
foreach ($p in @($agent, $collector, $fusion)) { if (-not (Test-Path $p)) { throw "缺少 $p" } }

if (-not (Test-Path $OutDir)) { New-Item -ItemType Directory -Path $OutDir | Out-Null }
$out = (Resolve-Path $OutDir).Path

$etl = Join-Path $out "loop.etl"
$agentOut = Join-Path $out "loop-agent.jsonl"
$colOut = Join-Path $out "loop-collector.jsonl"
$log = Join-Path $out "loop.log"
Remove-Item $etl, $agentOut, $colOut -ErrorAction SilentlyContinue

$bat = Join-Path $out "loop-capture.bat"
$body = @(
  "logman create trace AppObsT1 -p `"{7F3A2B1C-8D4E-4C9A-9B21-5E7A112F3344}`" -o `"$etl`" -ets > `"$log`" 2>&1",
  "`"$agent`" -d $DurationSeconds -o `"$agentOut`" --tl >> `"$log`" 2>&1",
  "logman stop AppObsT1 -ets >> `"$log`" 2>&1",
  "exit"
) -join "`r`n"
Set-Content -Path $bat -Value $body -Encoding OEM

Write-Host "=== 1/3 提权启动 logman 会话 + agent（一次 UAC） ==="
$elevated = Start-Process -FilePath cmd.exe -ArgumentList "/c", "`"$bat`"" -Verb RunAs -PassThru
Start-Sleep -Seconds 4

Write-Host "=== 2/3 打开应用 ==="
foreach ($cmd in @("notepad.exe", "calc.exe", "ms-settings:", "charmap.exe")) {
    Write-Host "  -> $cmd"
    try { Start-Process $cmd } catch { Write-Host ("     失败: " + $_.Exception.Message) }
    Start-Sleep -Seconds 4
}
$elevated.WaitForExit(($DurationSeconds + 30) * 1000) | Out-Null
Get-Process notepad, charmap -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue

Write-Host "=== 3/3 TDH 解码 ETL 并出报告 ==="
& $collector --etl $etl -o $colOut
& $fusion --etw (Join-Path $out "cmp2-etw.jsonl") --agent $colOut -o (Join-Path $out "launches-etwloop.jsonl") --md (Join-Path $out "coverage-etwloop.md") --title "C++ 简化实现（ETW 自报闭环 / ETL 回放）"
Write-Host ""
"agent 直写记录 : " + ((Get-Content $agentOut -Encoding UTF8 -ErrorAction SilentlyContinue | Measure-Object).Count)
"collector 解码 : " + ((Get-Content $colOut -Encoding UTF8 -ErrorAction SilentlyContinue | Measure-Object).Count)