param(
    [string]$Config = "Release",
    [string]$OutDir = "",
    [string]$BuildDir = "",
    [string]$GithubRepo = "zhangcx93/HoverDict",
    [switch]$SkipBuild,
    [switch]$SkipTests
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
if (-not $OutDir) { $OutDir = Join-Path $Root "dist" }
if (-not $BuildDir) { $BuildDir = Join-Path $Root "build" }

$verLines = Get-Content -Path (Join-Path $Root "VERSION") -TotalCount 1
$Ver = ($verLines | Out-String).Trim()
if (-not $Ver) { throw "VERSION file is empty." }

function Stop-RunningHoverDict {
    $procs = Get-Process -Name "HoverDict" -ErrorAction SilentlyContinue
    if ($procs) {
        Write-Host "Stopping running HoverDict instance(s)..." -ForegroundColor Yellow
        $procs | Stop-Process -Force -ErrorAction SilentlyContinue
        $procs | Wait-Process -Timeout 5 -ErrorAction SilentlyContinue
    }
}

Stop-RunningHoverDict

if (-not $SkipBuild) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vsPath = & $vswhere -products * -latest -property installationPath
    if (-not $vsPath) { throw "Visual Studio / Build Tools not found." }
    $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"

    $vsNinja = Join-Path $vsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
    $hasNinja = [bool](Get-Command ninja -ErrorAction SilentlyContinue) -or (Test-Path -LiteralPath $vsNinja)
    $generator = if ($hasNinja) { "Ninja" } else { "NMake Makefiles" }
    $cachePath = Join-Path $BuildDir "CMakeCache.txt"
    if (Test-Path -LiteralPath $cachePath) {
        $cacheText = [System.IO.File]::ReadAllText($cachePath)
        $genMatch = [regex]::Match($cacheText, '(?m)^CMAKE_GENERATOR:INTERNAL=(.+)$')
        if ($genMatch.Success -and ($genMatch.Groups[1].Value.Trim() -ne $generator)) {
            foreach ($item in @("CMakeCache.txt", "CMakeFiles", "Makefile", "cmake_install.cmake", "build.ninja", ".ninja_deps", ".ninja_log", "CTestTestfile.cmake")) {
                $p = Join-Path $BuildDir $item
                if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Recurse -Force -ErrorAction SilentlyContinue }
            }
        }
    }

    Write-Host "=== 1. Building HoverDict v$Ver (Windows x64, $Config, $generator, LTCG=ON) ===" -ForegroundColor Cyan
    $cmd = "`"$vcvars`" >nul && cmake -S `"$Root`" -B `"$BuildDir`" -G `"$generator`" -DCMAKE_BUILD_TYPE=$Config -DHOVERDICT_BUILD_APP=ON -DHOVERDICT_ENABLE_LTCG=ON -DHOVERDICT_GITHUB_REPO=$GithubRepo && cmake --build `"$BuildDir`""
    if (-not $SkipTests) {
        $cmd += " && ctest --test-dir `"$BuildDir`" --output-on-failure -V"
    }
    cmd /c $cmd
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

$exePath = Join-Path $BuildDir "HoverDict.exe"
if (-not (Test-Path $exePath)) {
    throw "Built executable not found at $exePath"
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

# 1) Minimal self-update package (HoverDict.exe only — preserves user config, dicts, models, runtime)
Write-Host "=== 2. Packaging Minimal Update Archive ===" -ForegroundColor Cyan
$updStage = Join-Path $OutDir ".win_upd_stage"
if (Test-Path $updStage) { Remove-Item -LiteralPath $updStage -Recurse -Force }
New-Item -ItemType Directory -Force -Path $updStage | Out-Null
Copy-Item -LiteralPath $exePath -Destination (Join-Path $updStage "HoverDict.exe") -Force

$updArchive = Join-Path $OutDir "HoverDict-v$Ver-win-x64-update.tar.gz"
if (Test-Path $updArchive) { Remove-Item -LiteralPath $updArchive -Force }
& tar.exe -czf $updArchive -C $updStage "HoverDict.exe"
if ($LASTEXITCODE -ne 0) { throw "tar.exe failed while creating minimal update archive." }
Remove-Item -LiteralPath $updStage -Recurse -Force

# 2) Full portable ZIP package (clean out-of-the-box folder; dicts & llama.cpp download on demand)
Write-Host "=== 3. Packaging Full Portable ZIP ===" -ForegroundColor Cyan
$fullStage = Join-Path $OutDir ".win_full_stage"
$fullInner = Join-Path $fullStage "HoverDict"
if (Test-Path $fullStage) { Remove-Item -LiteralPath $fullStage -Recurse -Force }
New-Item -ItemType Directory -Force -Path $fullInner | Out-Null
Copy-Item -LiteralPath $exePath -Destination (Join-Path $fullInner "HoverDict.exe") -Force
foreach ($doc in @("README.md", "LICENSE", "THIRD_PARTY_NOTICES.md")) {
    $docSrc = Join-Path $Root $doc
    if (Test-Path -LiteralPath $docSrc) {
        Copy-Item -LiteralPath $docSrc -Destination (Join-Path $fullInner $doc) -Force
    }
}

$fullZip = Join-Path $OutDir "HoverDict-v$Ver-win-x64.zip"
if (Test-Path $fullZip) { Remove-Item -LiteralPath $fullZip -Force }
Compress-Archive -Path $fullInner -DestinationPath $fullZip -CompressionLevel Optimal
Remove-Item -LiteralPath $fullStage -Recurse -Force

$updKB = [math]::Round((Get-Item $updArchive).Length / 1024, 1)
$fullKB = [math]::Round((Get-Item $fullZip).Length / 1024, 1)
Write-Host ""
Write-Host "Windows packaging complete!" -ForegroundColor Green
Write-Host "  Full ZIP:       $fullZip ($fullKB KB)"
Write-Host "  Minimal Update: $updArchive ($updKB KB)"
