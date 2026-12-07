# 汇总多轮真人点击采集，输出一张统计表。
# 依赖：out\human-<tag>-agent.jsonl 与 out\launches-human-<tag>.jsonl

param([string]$OutDir = "out")

$root = Split-Path -Parent $PSScriptRoot
Set-Location $root
$out = (Resolve-Path $OutDir).Path

$agentFiles = Get-ChildItem $out -Filter "human-*-agent.jsonl" | Sort-Object Name
if (-not $agentFiles) { throw "没有找到 human-*-agent.jsonl" }

$rows = @()
$allAges = @()
$totalFg = 0
$totalHuman = 0
$totalAdopted = 0
$totalLaunches = 0
$verdictTotals = @{ A = 0; B1 = 0; B2 = 0; C = 0 }

foreach ($f in $agentFiles) {
    $tag = $f.Name -replace '^human-', '' -replace '-agent\.jsonl$', ''
    $events = Get-Content $f.FullName -Encoding UTF8 | ForEach-Object { $_ | ConvertFrom-Json }
    $fg = @($events | Where-Object { $_.kind -eq 'Foreground' })
    $withInput = @($fg | Where-Object { $null -ne $_.inputAgeMs -and $_.inputAgeMs -le 300 })
    $ages = @($withInput | ForEach-Object { [int]$_.inputAgeMs })

    $launchFile = Join-Path $out "launches-human-$tag.jsonl"
    $launches = if (Test-Path $launchFile) {
        Get-Content $launchFile -Encoding UTF8 | ForEach-Object { $_ | ConvertFrom-Json }
    } else { @() }
    $adopted = @($launches | Where-Object { $_.t0Source -eq 'lastInput' })

    $verdicts = @{}
    foreach ($l in $launches) { $verdicts[$l.verdict] = 1 + ($verdicts[$l.verdict] -as [int]) }
    foreach ($k in @('A','B1','B2','C')) { $verdictTotals[$k] += ($verdicts[$k] -as [int]) }

    $allAges += $ages
    $totalFg += $fg.Count
    $totalHuman += $withInput.Count
    $totalAdopted += $adopted.Count
    $totalLaunches += @($launches).Count

    $rows += [pscustomobject]@{
        Round          = $tag
        Foreground     = $fg.Count
        WithInput300ms = $withInput.Count
        Adopted        = $adopted.Count
        A              = $verdicts['A'] -as [int]
        B1             = $verdicts['B1'] -as [int]
        B2             = $verdicts['B2'] -as [int]
        C              = $verdicts['C'] -as [int]
    }
}

Write-Host "=== 分轮统计 ==="
$rows | Format-Table -AutoSize

$sorted = $allAges | Sort-Object
function Pct($arr, $p) {
    if ($arr.Count -eq 0) { return 0 }
    $i = [math]::Round(($p / 100.0) * ($arr.Count - 1))
    return $arr[[math]::Min([math]::Max($i,0), $arr.Count - 1)]
}

Write-Host "=== 合计 ==="
"轮次              : $($rows.Count)"
"前台事件          : $totalFg"
"300ms 内有真实输入: $totalHuman"
"采纳为 lastInput  : $totalAdopted / $totalLaunches"
"inputAge 分布     : min=$(Pct $sorted 0) p50=$(Pct $sorted 50) p95=$(Pct $sorted 95) max=$(Pct $sorted 99)"
"归因合计          : A=$($verdictTotals['A']) B1=$($verdictTotals['B1']) B2=$($verdictTotals['B2']) C=$($verdictTotals['C'])"
