# 真人点击验证：区分「人点的」和「程序拉的」
#
# 运行后会提示你在限定时间内用鼠标真实点击若干次（开始菜单 / 任务栏图标 / 桌面快捷方式）。
# 结束后统计：
#   - 有多少次前台切换伴随 300ms 内的真实输入（= 人点的）
#   - 这些动作的 T0 是否被采纳为 lastInput，以及 t1c−t0 的分布
#
# 只弹一次 UAC（etw-proc 需要提权）。

param(
    [int]$DurationSeconds = 40,
    [string]$OutDir = "out",
    [string]$Tag = "r1"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$etw = Join-Path $root "src\etw-proc\bin\Release\net11.0-windows\etw-proc.exe"
$agent = Join-Path $root "build\agent.exe"
$fusion = Join-Path $root "build\fusion.exe"
foreach ($p in @($etw, $agent, $fusion)) { if (-not (Test-Path $p)) { throw "缺少 $p" } }

if (-not (Test-Path $OutDir)) { New-Item -ItemType Directory -Path $OutDir | Out-Null }
$out = (Resolve-Path $OutDir).Path

$etwOut = Join-Path $out "human-$Tag-etw.jsonl"
$etwCounters = Join-Path $out "human-$Tag-etw.counters.json"
$agentOut = Join-Path $out "human-$Tag-agent.jsonl"
$bat = Join-Path $out "human-$Tag-etw.bat"

$body = @(
  "`"$etw`" -d $DurationSeconds -o `"$etwOut`" --counters `"$etwCounters`" > `"$out\human-$Tag-etw.log`" 2>&1",
  "exit"
) -join "`r`n"
Set-Content -Path $bat -Value $body -Encoding OEM

Write-Host "=== 1/3 启动提权采集（UAC） ==="
$elev = Start-Process -FilePath cmd.exe -ArgumentList "/c", "`"$bat`"" -Verb RunAs -PassThru
Start-Sleep -Seconds 2

Write-Host "=== 2/3 启动 agent ==="
$agentProc = Start-Process -FilePath $agent -ArgumentList @("-d", "$DurationSeconds", "-o", $agentOut, "--tl") -PassThru -NoNewWindow
Start-Sleep -Seconds 2

Write-Host ""
Write-Host "############################################################"
Write-Host "#  请在接下来 $DurationSeconds 秒内，用鼠标真人点击 5-8 次："
Write-Host "#    1) 点开始菜单，打开「设置」或「计算器」"
Write-Host "#    2) 点任务栏上已有的窗口图标切换"
Write-Host "#    3) 双击桌面快捷方式（没有就用 Win+R 后回车）"
Write-Host "#    4) 再点开始菜单，打开「记事本」"
Write-Host "#  要点：每次点击前停 2 秒，让 lastInput 年龄能落到 300ms 内。"
Write-Host "############################################################"
Write-Host ""

$agentProc.WaitForExit(($DurationSeconds + 20) * 1000) | Out-Null
$elev.WaitForExit(($DurationSeconds + 25) * 1000) | Out-Null

Write-Host "=== 3/3 统计 ==="
& $fusion --etw $etwOut --agent $agentOut -o (Join-Path $out "launches-human-$Tag.jsonl") --md (Join-Path $out "coverage-human-$Tag.md") --title "真人点击验证（$Tag）"

$fg = Get-Content $agentOut -Encoding UTF8 | Where-Object { $_ -match '"kind":"Foreground"' } | ForEach-Object { $_ | ConvertFrom-Json }
$withInput = @($fg | Where-Object { $_.inputAgeMs -ne $null -and $_.inputAgeMs -le 300 })

Write-Host ""
Write-Host "前台事件总数        : $($fg.Count)"
Write-Host "300ms 内有真实输入   : $($withInput.Count)"
if ($withInput.Count -gt 0) {
    $ages = $withInput | ForEach-Object { [int]$_.inputAgeMs } | Sort-Object
    Write-Host ("lastInput 年龄(ms)  : " + ($ages -join ', '))
}
$launches = Get-Content (Join-Path $out "launches-human-$Tag.jsonl") -Encoding UTF8 | ForEach-Object { $_ | ConvertFrom-Json }
$byInput = @($launches | Where-Object { $_.t0Source -eq 'lastInput' })
Write-Host "T0 采用 lastInput    : $($byInput.Count) / $($launches.Count)"
