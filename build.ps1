param(
    [string]$Config = "Release",
    [switch]$RunTests,
    [switch]$RunQa,
    [switch]$Clean
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$BuildDir = Join-Path $Root "build"

function Stop-RunningHoverDict {
    $procs = Get-Process -Name "HoverDict" -ErrorAction SilentlyContinue
    if ($procs) {
        Write-Host "Stopping running HoverDict instance(s)..." -ForegroundColor Yellow
        $procs | Stop-Process -Force -ErrorAction SilentlyContinue
        $procs | Wait-Process -Timeout 5 -ErrorAction SilentlyContinue
    }
}

Stop-RunningHoverDict

# Guard against CMake/NMake keeping a stale .obj after a failed compile removes its .obj.d,
# which otherwise silently breaks header dependency tracking and causes ODR layout mismatches.
$cmakeFilesDir = Join-Path $BuildDir "CMakeFiles"
if (Test-Path $cmakeFilesDir) {
    Get-ChildItem -Path $cmakeFilesDir -Directory -Filter "*.dir" -ErrorAction SilentlyContinue | ForEach-Object {
        Get-ChildItem -Path $_.FullName -Recurse -Filter "*.obj" -ErrorAction SilentlyContinue | ForEach-Object {
            if (-not (Test-Path ($_.FullName + ".d"))) {
                Remove-Item $_.FullName -Force -ErrorAction SilentlyContinue
            }
        }
    }
}

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vsPath = & $vswhere -products * -latest -property installationPath
if (-not $vsPath) { throw "Visual Studio / Build Tools not found." }
$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"

$buildFlags = if ($Clean) { " --clean-first" } else { "" }
$cmd = "`"$vcvars`" && cmake -S `"$Root`" -B `"$BuildDir`" -G `"NMake Makefiles`" -DCMAKE_BUILD_TYPE=$Config && cmake --build `"$BuildDir`"$buildFlags"
if ($RunTests) {
    $cmd += " && `"$BuildDir\hoverdict_tests.exe`""
}

cmd /c $cmd
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$exe = Join-Path $BuildDir "HoverDict.exe"
if (Test-Path $exe) {
    $relDir = Join-Path $Root "release"
    if (Test-Path $relDir) {
        Stop-RunningHoverDict
        Copy-Item $exe (Join-Path $relDir "HoverDict.exe") -Force
    }
    $sizeKB = [math]::Round((Get-Item $exe).Length / 1024, 1)
    Write-Host "`nBuilt $exe ($sizeKB KB)" -ForegroundColor Green

    if ($RunQa) {
        $qaDir = Join-Path $BuildDir "qa_out"
        New-Item -ItemType Directory -Force -Path $qaDir | Out-Null
        $relExe = Join-Path $relDir "HoverDict.exe"
        Write-Host "`nRunning live QA & anti-freeze suite..." -ForegroundColor Cyan
        $p = Start-Process -FilePath $relExe -ArgumentList "--qa-test `"$qaDir`"" -WorkingDirectory $relDir -PassThru -Wait
        $rep = Join-Path $qaDir "qa_report.txt"
        if (Test-Path $rep) { Get-Content $rep }
        if ($p.ExitCode -ne 0) { exit $p.ExitCode }
    }
}
