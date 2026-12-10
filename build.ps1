param(
    [string]$Config = "Release",
    [switch]$RunTests,
    [switch]$RunQa,
    [switch]$Clean,
    [switch]$CoreOnly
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

$appFlag = if ($CoreOnly) { "OFF" } else { "ON" }
$buildFlags = if ($Clean) { " --clean-first" } else { "" }
$cmd = "`"$vcvars`" && cmake -S `"$Root`" -B `"$BuildDir`" -G `"NMake Makefiles`" -DCMAKE_BUILD_TYPE=$Config -DHOVERDICT_BUILD_APP=$appFlag && cmake --build `"$BuildDir`"$buildFlags"
if ($RunTests) {
    $cmd += " && ctest --test-dir `"$BuildDir`" --output-on-failure -V"
}

cmd /c $cmd
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$exe = Join-Path $BuildDir "HoverDict.exe"
if (-not $CoreOnly -and (Test-Path $exe)) {
    $relDir = Join-Path $Root "release"
    if (Test-Path $relDir) {
        Stop-RunningHoverDict
        $relExePath = Join-Path $relDir "HoverDict.exe"
        Copy-Item $exe $relExePath -Force
        # Notify Windows Shell / Task Manager to refresh any cached icon for release\HoverDict.exe
        try {
            Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class ShellIconNotify {
    [DllImport("shell32.dll", CharSet = CharSet.Unicode)]
    public static extern void SHChangeNotify(int wEventId, uint uFlags, string dwItem1, IntPtr dwItem2);
    [DllImport("shell32.dll")]
    public static extern void SHChangeNotify(int wEventId, uint uFlags, IntPtr dwItem1, IntPtr dwItem2);
}
"@ -ErrorAction SilentlyContinue
            [ShellIconNotify]::SHChangeNotify(0x00002000, 0x0005, $relExePath, [IntPtr]::Zero) # SHCNE_UPDATEITEM | SHCNF_PATHW
            [ShellIconNotify]::SHChangeNotify(0x08000000, 0x0000, [IntPtr]::Zero, [IntPtr]::Zero) # SHCNE_ASSOCCHANGED | SHCNF_IDLIST
        } catch {}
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
