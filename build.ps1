param(
    [string]$Config = "Release",
    [switch]$RunTests,
    [string]$TestFilter = "",
    [switch]$RunQa,
    [switch]$RunQaSmoke,
    [string]$QaFilter = "",
    [switch]$Clean,
    [switch]$CoreOnly,
    [switch]$Ltcg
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

function Reset-CMakeBuildMetadata([string]$Dir) {
    foreach ($item in @("CMakeCache.txt", "CMakeFiles", "Makefile", "cmake_install.cmake", "build.ninja", ".ninja_deps", ".ninja_log", "CTestTestfile.cmake")) {
        $p = Join-Path $Dir $item
        if (Test-Path -LiteralPath $p) {
            Remove-Item -LiteralPath $p -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

Stop-RunningHoverDict

if ($Clean -and (Test-Path -LiteralPath $BuildDir)) {
    Reset-CMakeBuildMetadata $BuildDir
}
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

# Cache vcvars64.bat environment in build/.vcvars_cache.txt (auto-invalidated if vcvars64.bat mtime changes)
# to avoid paying ~2.3s of batch-script & vswhere overhead on every incremental Ninja build.
$vcvarsCachePath = Join-Path $BuildDir ".vcvars_cache.txt"
$loadedVcCache = $false
$ninjaExe = $null

if (Test-Path -LiteralPath $vcvarsCachePath) {
    $lines = [System.IO.File]::ReadAllLines($vcvarsCachePath)
    if ($lines.Count -gt 5 -and $lines[0].StartsWith("#STAMP|")) {
        $parts = $lines[0].Split('|')
        if ($parts.Count -ge 4) {
            $cVcvars = $parts[1]
            $cTicks = [long]$parts[2]
            $cNinja = $parts[3]
            if ((Test-Path -LiteralPath $cVcvars) -and
                ((Get-Item -LiteralPath $cVcvars).LastWriteTimeUtc.Ticks -eq $cTicks) -and
                (($cNinja -eq "") -or (Test-Path -LiteralPath $cNinja))) {
                for ($i = 1; $i -lt $lines.Count; $i++) {
                    $eq = $lines[$i].IndexOf('=')
                    if ($eq -gt 0) {
                        [System.Environment]::SetEnvironmentVariable($lines[$i].Substring(0, $eq), $lines[$i].Substring($eq + 1), "Process")
                    }
                }
                if ($cNinja -ne "") { $ninjaExe = $cNinja }
                $loadedVcCache = $true
            }
        }
    }
}

if (-not $loadedVcCache) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vsPath = & $vswhere -products * -latest -property installationPath
    if (-not $vsPath) { throw "Visual Studio / Build Tools not found." }
    $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
    if (-not (Test-Path -LiteralPath $vcvars)) { throw "vcvars64.bat not found at $vcvars" }

    $vsNinja = Join-Path $vsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
    $cmdNinja = Get-Command ninja -ErrorAction SilentlyContinue
    if ($cmdNinja) { $ninjaExe = $cmdNinja.Source }
    elseif (Test-Path -LiteralPath $vsNinja) { $ninjaExe = $vsNinja }

    $envDump = cmd /c "`"$vcvars`" >nul && set"
    if ($LASTEXITCODE -ne 0) { throw "Failed to initialize vcvars64.bat" }

    $ticks = (Get-Item -LiteralPath $vcvars).LastWriteTimeUtc.Ticks
    $ninjaStamp = if ($ninjaExe) { $ninjaExe } else { "" }
    $outLines = New-Object System.Collections.Generic.List[string]
    $outLines.Add("#STAMP|$vcvars|$ticks|$ninjaStamp")
    foreach ($line in $envDump) {
        $eq = $line.IndexOf('=')
        if ($eq -gt 0) {
            $k = $line.Substring(0, $eq)
            $v = $line.Substring($eq + 1)
            [System.Environment]::SetEnvironmentVariable($k, $v, "Process")
            $outLines.Add($line)
        }
    }
    [System.IO.File]::WriteAllLines($vcvarsCachePath, $outLines)
}

if (-not $ninjaExe) {
    $cmdNinja = Get-Command ninja -ErrorAction SilentlyContinue
    if ($cmdNinja) { $ninjaExe = $cmdNinja.Source }
}
$generator = if ($ninjaExe) { "Ninja" } else { "NMake Makefiles" }

$appFlag = if ($CoreOnly) { "OFF" } else { "ON" }
$ltcgFlag = if ($Ltcg) { "ON" } else { "OFF" }
$wantQa = $RunQa -or $RunQaSmoke -or ($QaFilter -ne "")
$onlyFilteredTests = ($TestFilter -ne "") -and (-not $RunTests) -and (-not $wantQa)
$wantTests = $RunTests -or ($TestFilter -ne "") -or $CoreOnly

$cachePath = Join-Path $BuildDir "CMakeCache.txt"
$needConfigure = $true
if (Test-Path -LiteralPath $cachePath) {
    $cacheText = [System.IO.File]::ReadAllText($cachePath)
    $genMatch = [regex]::Match($cacheText, '(?m)^CMAKE_GENERATOR:INTERNAL=(.+)$')
    $cachedGen = if ($genMatch.Success) { $genMatch.Groups[1].Value.Trim() } else { "" }
    if ($cachedGen -and ($cachedGen -ne $generator)) {
        Write-Host "Switching CMake generator ($cachedGen -> $generator)..." -ForegroundColor Cyan
        Reset-CMakeBuildMetadata $BuildDir
    } else {
        $buildManifest = if ($generator -eq "Ninja") { Join-Path $BuildDir "build.ninja" } else { Join-Path $BuildDir "Makefile" }
        $cfgOk = $cacheText -match "(?m)^CMAKE_BUILD_TYPE:STRING=$([regex]::Escape($Config))\r?$"
        $appOk = $cacheText -match "(?m)^HOVERDICT_BUILD_APP:BOOL=$appFlag\r?$"
        $ltcgOk = $cacheText -match "(?m)^HOVERDICT_ENABLE_LTCG:BOOL=$ltcgFlag\r?$"
        if ((Test-Path -LiteralPath $buildManifest) -and $cfgOk -and $appOk -and $ltcgOk) {
            $needConfigure = $false
        }
    }
}

# Only NMake generates sidecar .obj.d files that can go missing after an interrupted compile;
# Ninja tracks header dependencies in .ninja_deps via /showIncludes.
if ($generator -eq "NMake Makefiles") {
    $cmakeFilesDir = Join-Path $BuildDir "CMakeFiles"
    if (Test-Path -LiteralPath $cmakeFilesDir) {
        Get-ChildItem -Path $cmakeFilesDir -Directory -Filter "*.dir" -ErrorAction SilentlyContinue | ForEach-Object {
            Get-ChildItem -Path $_.FullName -Recurse -Filter "*.obj" -ErrorAction SilentlyContinue | ForEach-Object {
                if (-not (Test-Path ($_.FullName + ".d"))) {
                    Remove-Item $_.FullName -Force -ErrorAction SilentlyContinue
                }
            }
        }
    }
}

[string[]]$targetList = if ($CoreOnly -or $onlyFilteredTests) {
    @("hoverdict_tests")
} elseif ($wantTests) {
    @("HoverDict", "hoverdict_tests")
} else {
    @("HoverDict")
}

if ($needConfigure) {
    $cmakeArgs = @("-S", $Root, "-B", $BuildDir, "-G", $generator,
                   "-DCMAKE_BUILD_TYPE=$Config",
                   "-DHOVERDICT_BUILD_APP=$appFlag",
                   "-DHOVERDICT_ENABLE_LTCG=$ltcgFlag")
    if ($ninjaExe) { $cmakeArgs += "-DCMAKE_MAKE_PROGRAM=$ninjaExe" }
    & cmake @cmakeArgs
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

if ($generator -eq "Ninja" -and $ninjaExe) {
    if ($Clean) {
        & $ninjaExe -C $BuildDir -t clean
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }
    & $ninjaExe -C $BuildDir @targetList
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} else {
    $buildArgs = @("--build", $BuildDir, "--target") + $targetList
    if ($Clean) { $buildArgs += "--clean-first" }
    & cmake @buildArgs
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

if ($TestFilter -ne "") {
    $testExe = Join-Path $BuildDir "hoverdict_tests.exe"
    & $testExe "--filter=$TestFilter"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} elseif ($RunTests) {
    $testExe = Join-Path $BuildDir "hoverdict_tests.exe"
    if (Test-Path -LiteralPath $testExe) {
        & $testExe
    } else {
        & ctest --test-dir $BuildDir --output-on-failure -V
    }
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

$exe = Join-Path $BuildDir "HoverDict.exe"
if (-not $CoreOnly -and (-not $onlyFilteredTests) -and (Test-Path -LiteralPath $exe)) {
    $relDir = Join-Path $Root "release"
    $exeItem = Get-Item -LiteralPath $exe
    if (Test-Path -LiteralPath $relDir) {
        $relExePath = Join-Path $relDir "HoverDict.exe"
        $needCopy = (-not (Test-Path -LiteralPath $relExePath))
        if (-not $needCopy) {
            $relItem = Get-Item -LiteralPath $relExePath
            $needCopy = ($relItem.Length -ne $exeItem.Length) -or ($exeItem.LastWriteTimeUtc -gt $relItem.LastWriteTimeUtc)
        }
        if ($needCopy) {
            Stop-RunningHoverDict
            Copy-Item -LiteralPath $exe -Destination $relExePath -Force
        }
    }
    $sizeKB = [math]::Round($exeItem.Length / 1024, 1)
    Write-Host "`nBuilt $exe ($sizeKB KB)" -ForegroundColor Green

    if ($wantQa) {
        $qaDir = Join-Path $BuildDir "qa_out"
        New-Item -ItemType Directory -Force -Path $qaDir | Out-Null
        $relExe = Join-Path $relDir "HoverDict.exe"
        $qaArgs = @("--qa-test", "`"$qaDir`"")
        if ($RunQaSmoke) { $qaArgs += "--qa-smoke" }
        if ($QaFilter -ne "") { $qaArgs += "--qa-filter=$QaFilter" }
        $modeLabel = if ($RunQaSmoke) { "fast smoke QA" } elseif ($QaFilter -ne "") { "filtered QA ($QaFilter)" } else { "live QA & anti-freeze suite" }
        Write-Host "`nRunning $modeLabel..." -ForegroundColor Cyan
        $p = Start-Process -FilePath $relExe -ArgumentList ($qaArgs -join " ") -WorkingDirectory $relDir -PassThru -Wait
        $rep = Join-Path $qaDir "qa_report.txt"
        if (Test-Path -LiteralPath $rep) { Get-Content -LiteralPath $rep }
        if ($p.ExitCode -ne 0) { exit $p.ExitCode }
    }
}
