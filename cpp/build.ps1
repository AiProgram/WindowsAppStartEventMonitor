# 用 MSVC 直接编译 C++ 部分（不引入 CMake，避免额外依赖）
# 找不到工具链时会退化为搜索 vswhere。
param(
    [string]$Config = "Release",
    [switch]$Clean
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root "build"
if ($Clean -and (Test-Path $build)) { Remove-Item -Recurse -Force $build }
if (-not (Test-Path $build)) { New-Item -ItemType Directory -Path $build | Out-Null }

function Find-VcVars {
    $candidates = @(
        "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat",
        "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
        "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat",
        "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat"
    )
    foreach ($c in $candidates) { if (Test-Path $c) { return $c } }

    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $p = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find "VC\Auxiliary\Build\vcvars64.bat" 2>$null
        if ($p) { return ($p | Select-Object -First 1) }
    }
    return $null
}

$vcvars = Find-VcVars
if (-not $vcvars) { throw "找不到 vcvars64.bat，无法编译 C++ 部分" }
Write-Host "工具链: $vcvars"

$commonArgs = "/nologo /std:c++20 /EHsc /W4 /O2 /utf-8 /DUNICODE /D_UNICODE /I`"$root\cpp`""
$targets = @(
    @{ name = "agent";  src = "cpp\agent\agent.cpp";  libs = "user32.lib dwmapi.lib advapi32.lib shell32.lib" },
    @{ name = "fusion"; src = "cpp\fusion\fusion.cpp"; libs = "user32.lib" }
    @{ name = "collector"; src = "cpp\collector\collector.cpp"; libs = "advapi32.lib tdh.lib" }
    # 与 C# 三个探针一一对应的纯 C++ 版
    @{ name = "etwproc";    src = "cpp\etwproc\etwproc.cpp";       libs = "advapi32.lib tdh.lib" }
    @{ name = "winevt";     src = "cpp\winevt\winevt.cpp";         libs = "user32.lib" }
    @{ name = "probreport"; src = "cpp\provreport\provreport.cpp"; libs = "user32.lib version.lib" }
)

$cmdLines = @("call `"$vcvars`" >nul")
foreach ($t in $targets) {
    $obj = Join-Path $build ($t.name + ".obj")
    $exe = Join-Path $build ($t.name + ".exe")
    $cmdLines += "cl $commonArgs `"$root\$($t.src)`" /Fo:`"$obj`" /Fe:`"$exe`" /link $($t.libs)"
}

$bat = Join-Path $build "build.bat"
Set-Content -Path $bat -Value ($cmdLines -join "`r`n") -Encoding OEM
& cmd.exe /c "`"$bat`" 2>&1"
if ($LASTEXITCODE -ne 0) { throw "编译失败，退出码 $LASTEXITCODE" }

Write-Host ""
Get-ChildItem $build -Filter "*.exe" | ForEach-Object {
    "{0,-12} {1,8:N1} KB" -f $_.Name, ($_.Length / 1KB)
}
