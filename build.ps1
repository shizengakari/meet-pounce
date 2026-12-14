param(
    [switch]$Test,
    [switch]$StaticRuntime
)

$ErrorActionPreference = "Stop"

# Visual Studio インストールパスを自動検出
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) {
    throw "vswhere.exe が見つかりません。Visual Studio Build Tools をインストールしてください。"
}

$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) {
    throw "MSVC ツールセットが見つかりません。"
}

$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
$root = $PSScriptRoot
$buildDir = Join-Path $root "build"
New-Item -ItemType Directory -Force -Path $buildDir | Out-Null

$crtFlag = if ($StaticRuntime) { "/MT" } else { "/MD" }
$buildDirSlash = ($buildDir -replace '\\', '/') + "/"
$commonFlags = "/nologo /std:c++20 /utf-8 /MP /EHsc /GR- /W4 /O1 /Os /GL /Gw /Gy $crtFlag /DNDEBUG /DUNICODE /D_UNICODE /I`"$root\src`" /Fo`"$buildDirSlash`""
$linkFlags = "/link /OPT:REF /OPT:ICF /LTCG"
$libs = "user32.lib shell32.lib advapi32.lib ole32.lib winhttp.lib winmm.lib ws2_32.lib windowsapp.lib"

$coreSources = @(
    "src\common.cpp",
    "src\json.cpp",
    "src\config.cpp",
    "src\http.cpp",
    "src\calendar.cpp",
    "src\notification.cpp"
) | ForEach-Object { "`"$root\$_`"" }

$appSources = @(
    "src\tray.cpp",
    "src\settings_server.cpp",
    "src\main.cpp"
) | ForEach-Object { "`"$root\$_`"" }

$resFile = "`"$buildDir\app.res`""
$outExe = "`"$buildDir\meet-pounce.exe`""

$cmd = @(
    "call `"$vcvars`" >nul",
    "rc /nologo /fo $resFile `"$root\app.rc`"",
    "cl $commonFlags $($coreSources -join ' ') $($appSources -join ' ') $resFile /Fe:$outExe $linkFlags /SUBSYSTEM:WINDOWS $libs"
) -join " && "

if ($Test) {
    $testExe = "`"$buildDir\meet-pounce-tests.exe`""
    $cmd += " && cl $commonFlags $($coreSources -join ' ') `"$root\tests\test_main.cpp`" /Fe:$testExe $linkFlags /SUBSYSTEM:CONSOLE $libs && $testExe"
}

& cmd.exe /c $cmd
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}

$exeItem = Get-Item (Join-Path $buildDir "meet-pounce.exe")
Write-Host ("Built: {0} ({1:N0} bytes / {2:N1} KB)" -f $exeItem.FullName, $exeItem.Length, ($exeItem.Length / 1KB))
