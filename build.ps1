param(
    [string]$Config = "Release",
    [switch]$RunTests
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$BuildDir = Join-Path $Root "build"

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vsPath = & $vswhere -products * -latest -property installationPath
if (-not $vsPath) { throw "Visual Studio / Build Tools not found." }
$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"

$cmd = "`"$vcvars`" && cmake -S `"$Root`" -B `"$BuildDir`" -G `"NMake Makefiles`" -DCMAKE_BUILD_TYPE=$Config && cmake --build `"$BuildDir`""
if ($RunTests) {
    $cmd += " && `"$BuildDir\hoverdict_tests.exe`""
}

cmd /c $cmd
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$exe = Join-Path $BuildDir "HoverDict.exe"
if (Test-Path $exe) {
    $relDir = Join-Path $Root "release"
    if (Test-Path $relDir) {
        Copy-Item $exe (Join-Path $relDir "HoverDict.exe") -Force
    }
    $sizeKB = [math]::Round((Get-Item $exe).Length / 1024, 1)
    Write-Host "`nBuilt $exe ($sizeKB KB)" -ForegroundColor Green
}
