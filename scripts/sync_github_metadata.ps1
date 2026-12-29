<#
.SYNOPSIS
    Validates, prints, or applies declarative GitHub repository About metadata
    from .github/repo-metadata.json (Windows PowerShell 5.1+, zero dependencies).

.EXAMPLE
    .\scripts\sync_github_metadata.ps1 -Check
    .\scripts\sync_github_metadata.ps1 -Print
    .\scripts\sync_github_metadata.ps1 -Apply
#>
param(
    [switch]$Check,
    [switch]$Print,
    [switch]$Apply,
    [string]$Repo = ""
)

$ErrorActionPreference = "Stop"

try {
    [Console]::OutputEncoding = [System.Text.Encoding]::UTF8
} catch {
    # Non-interactive host without a console handle; safe to ignore.
}

$Root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$MetadataPath = Join-Path (Join-Path $Root ".github") "repo-metadata.json"

if (-not $Check -and -not $Print -and -not $Apply) {
    $Print = $true
}

function Fail-Validation {
    param([string[]]$Errors)
    foreach ($err in $Errors) {
        [Console]::Error.WriteLine("[ERROR] $err")
    }
    exit 1
}

function Read-AndValidateMetadata {
    param(
        [string]$Path,
        [string]$RepoOverride
    )

    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        Fail-Validation @("Missing metadata file: $Path")
    }

    $rawJson = ""
    try {
        $rawJson = [System.IO.File]::ReadAllText($Path, [System.Text.Encoding]::UTF8)
    } catch {
        Fail-Validation @("Failed to read ${Path}: $($_.Exception.Message)")
    }

    $meta = $null
    try {
        $meta = $rawJson | ConvertFrom-Json
    } catch {
        Fail-Validation @("Invalid JSON in ${Path}: $($_.Exception.Message)")
    }

    if ($null -eq $meta -or ($meta -isnot [System.Management.Automation.PSCustomObject])) {
        Fail-Validation @("Root JSON value in $Path must be an object.")
    }

    $errors = New-Object System.Collections.Generic.List[string]
    $props = @($meta.PSObject.Properties.Name)

    # 1. repo
    if ($props -notcontains "repo" -or $meta.repo -isnot [string] -or [string]::IsNullOrWhiteSpace($meta.repo)) {
        $errors.Add("'repo' must be a non-empty string in 'owner/name' format.")
    } elseif ($meta.repo -cnotmatch '^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$') {
        $errors.Add("'repo' value '$($meta.repo)' is invalid (expected 'owner/name').")
    }

    if (-not [string]::IsNullOrEmpty($RepoOverride)) {
        if ($RepoOverride -cnotmatch '^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$') {
            $errors.Add("-Repo override '$RepoOverride' is invalid (expected 'owner/name').")
        }
    }

    # 2. description
    if ($props -notcontains "description" -or $meta.description -isnot [string]) {
        $errors.Add("'description' must be a string.")
    } else {
        $desc = [string]$meta.description
        if ([string]::IsNullOrWhiteSpace($desc)) {
            $errors.Add("'description' must not be empty.")
        }
        if ($desc.Length -gt 350) {
            $errors.Add("'description' length ($($desc.Length)) exceeds GitHub limit of 350 characters.")
        }
        foreach ($ch in $desc.ToCharArray()) {
            if ([char]::IsControl($ch)) {
                $code = [int]$ch
                $errors.Add(("'description' contains disallowed control character U+{0:X4}." -f $code))
                break
            }
        }
    }

    # 3. homepage
    if ($props -notcontains "homepage" -or $null -eq $meta.homepage -or $meta.homepage -isnot [string]) {
        $errors.Add("'homepage' must be a string (use empty string if unset).")
    } else {
        $hp = [string]$meta.homepage
        if ($hp.Length -gt 0) {
            if ($hp.Length -gt 255) {
                $errors.Add("'homepage' length ($($hp.Length)) exceeds 255 characters.")
            }
            if ($hp -cnotmatch '^https?://\S+$') {
                $errors.Add("'homepage' value '$hp' must be a valid http(s) URL without whitespace.")
            }
            foreach ($ch in $hp.ToCharArray()) {
                if ([char]::IsControl($ch)) {
                    $code = [int]$ch
                    $errors.Add(("'homepage' contains disallowed control character U+{0:X4}." -f $code))
                    break
                }
            }
        }
    }

    # 4. topics
    if ($props -notcontains "topics" -or $null -eq $meta.topics -or ($meta.topics -is [string]) -or ($meta.topics -isnot [System.Collections.IEnumerable])) {
        $errors.Add("'topics' must be a JSON array of 1..20 topic strings.")
    } else {
        $rawTopics = @($meta.topics)
        if ($rawTopics.Count -lt 1 -or $rawTopics.Count -gt 20) {
            $errors.Add("'topics' count ($($rawTopics.Count)) must be between 1 and 20 (GitHub maximum is 20).")
        }
        $seen = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::Ordinal)
        for ($i = 0; $i -lt $rawTopics.Count; $i++) {
            $t = $rawTopics[$i]
            if ($null -eq $t -or $t -isnot [string]) {
                $errors.Add("topics[$i] must be a string.")
                continue
            }
            if ($t -cnotmatch '^[a-z0-9][a-z0-9-]{0,49}$') {
                $errors.Add("topics[$i] '$t' is invalid (must match ^[a-z0-9][a-z0-9-]{0,49}$).")
            }
            if (-not $seen.Add($t)) {
                $errors.Add("Duplicate topic '$t' at topics[$i].")
            }
        }
    }

    if ($errors.Count -gt 0) {
        Fail-Validation $errors.ToArray()
    }

    $effectiveRepo = if (-not [string]::IsNullOrEmpty($RepoOverride)) { $RepoOverride } else { [string]$meta.repo }
    $cleanTopics = [string[]]@($meta.topics | ForEach-Object { [string]$_ })

    return [PSCustomObject]@{
        Repo        = $effectiveRepo
        Description = [string]$meta.description
        Homepage    = [string]$meta.homepage
        Topics      = $cleanTopics
    }
}

function Find-GhExecutable {
    if ($env:USERPROFILE) {
        $agyGh = Join-Path $env:USERPROFILE ".gemini\config\plugins\github\skills\github\scripts\gh.cmd"
        if (Test-Path -LiteralPath $agyGh -PathType Leaf) {
            return $agyGh
        }
    }
    $cmd = Get-Command "gh" -ErrorAction SilentlyContinue
    if ($cmd -and $cmd.Source -and (Test-Path -LiteralPath $cmd.Source)) {
        return $cmd.Source
    }
    $candidates = @()
    if ($env:ProgramFiles) {
        $candidates += (Join-Path $env:ProgramFiles "GitHub CLI\gh.exe")
    }
    if (${env:ProgramFiles(x86)}) {
        $candidates += (Join-Path ${env:ProgramFiles(x86)} "GitHub CLI\gh.exe")
    }
    if ($env:LOCALAPPDATA) {
        $candidates += (Join-Path $env:LOCALAPPDATA "Programs\GitHub CLI\gh.exe")
    }
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) {
            return $candidate
        }
    }
    return $null
}

function Test-GhAuthenticated {
    param([string]$GhExe, [string]$Token)
    if (-not [string]::IsNullOrWhiteSpace($Token)) {
        return $true
    }
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $null = & $GhExe auth status 2>&1
        return ($LASTEXITCODE -eq 0)
    } catch {
        return $false
    } finally {
        $ErrorActionPreference = $prevEap
    }
}

function Write-Utf8NoBomFile {
    param([string]$Path, [string]$Content)
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($Path, $Content, $utf8NoBom)
}

function ConvertTo-AsciiSafeJson {
    param([string]$Json)
    $sb = New-Object System.Text.StringBuilder ($Json.Length + 16)
    foreach ($ch in $Json.ToCharArray()) {
        $code = [int]$ch
        if ($code -gt 127) {
            [void]$sb.AppendFormat('\u{0:x4}', $code)
        } else {
            [void]$sb.Append($ch)
        }
    }
    return $sb.ToString()
}

$data = Read-AndValidateMetadata -Path $MetadataPath -RepoOverride $Repo

if ($Check) {
    Write-Host "[OK] .github/repo-metadata.json is valid ($($data.Repo), description: $($data.Description.Length)/350 chars, topics: $($data.Topics.Count)/20)." -ForegroundColor Green
}

if ($Print) {
    $patchPayload = ConvertTo-AsciiSafeJson ([ordered]@{
        description = $data.Description
        homepage    = $data.Homepage
    } | ConvertTo-Json -Compress)

    $topicsPayload = [ordered]@{
        names = @($data.Topics)
    } | ConvertTo-Json -Compress

    Write-Host "=== GitHub Repository Metadata (.github/repo-metadata.json) ===" -ForegroundColor Cyan
    Write-Host "Repository : $($data.Repo)"
    Write-Host "Description: $($data.Description) ($($data.Description.Length)/350 chars)"
    Write-Host "Homepage   : $($data.Homepage)"
    Write-Host "Topics ($($data.Topics.Count)/20): $($data.Topics -join ', ')"
    Write-Host ""
    Write-Host "=== Ready-to-Run gh CLI Commands ===" -ForegroundColor Cyan
    $escapedPatch = $patchPayload.Replace("'", "''")
    $escapedTopics = $topicsPayload.Replace("'", "''")
    Write-Host "PowerShell (direct sync helper):"
    Write-Host "  .\scripts\sync_github_metadata.ps1 -Apply"
    Write-Host ""
    Write-Host "GitHub CLI (gh api):"
    Write-Host "  '$escapedPatch' | gh api --method PATCH repos/$($data.Repo) -H 'Accept: application/vnd.github+json' --input -"
    Write-Host "  '$escapedTopics' | gh api --method PUT repos/$($data.Repo)/topics -H 'Accept: application/vnd.github+json' --input -"
}

if ($Apply) {
    $patchPayload = [ordered]@{
        description = $data.Description
        homepage    = $data.Homepage
    } | ConvertTo-Json -Compress

    $topicsPayload = [ordered]@{
        names = @($data.Topics)
    } | ConvertTo-Json -Compress

    $token = ""
    if (-not [string]::IsNullOrWhiteSpace($env:GH_TOKEN)) {
        $token = $env:GH_TOKEN.Trim()
    } elseif (-not [string]::IsNullOrWhiteSpace($env:GITHUB_TOKEN)) {
        $token = $env:GITHUB_TOKEN.Trim()
    }

    $ghExe = Find-GhExecutable
    if ($ghExe -and (Test-GhAuthenticated -GhExe $ghExe -Token $token)) {
        Write-Host "Applying metadata to $($data.Repo) via GitHub CLI ($ghExe)..." -ForegroundColor Cyan
        $tmpPatch = [System.IO.Path]::GetTempFileName()
        $tmpTopics = [System.IO.Path]::GetTempFileName()
        try {
            Write-Utf8NoBomFile -Path $tmpPatch -Content $patchPayload
            Write-Utf8NoBomFile -Path $tmpTopics -Content $topicsPayload

            & $ghExe api --method PATCH "repos/$($data.Repo)" `
                -H "Accept: application/vnd.github+json" `
                -H "X-GitHub-Api-Version: 2022-11-28" `
                --input $tmpPatch | Out-Null
            if ($LASTEXITCODE -ne 0) {
                [Console]::Error.WriteLine("[ERROR] gh api PATCH repos/$($data.Repo) failed with exit code $LASTEXITCODE.")
                exit 1
            }

            & $ghExe api --method PUT "repos/$($data.Repo)/topics" `
                -H "Accept: application/vnd.github+json" `
                -H "X-GitHub-Api-Version: 2022-11-28" `
                --input $tmpTopics | Out-Null
            if ($LASTEXITCODE -ne 0) {
                [Console]::Error.WriteLine("[ERROR] gh api PUT repos/$($data.Repo)/topics failed with exit code $LASTEXITCODE.")
                exit 1
            }
        } finally {
            if (Test-Path -LiteralPath $tmpPatch) { Remove-Item -LiteralPath $tmpPatch -Force -ErrorAction SilentlyContinue }
            if (Test-Path -LiteralPath $tmpTopics) { Remove-Item -LiteralPath $tmpTopics -Force -ErrorAction SilentlyContinue }
        }

        Write-Host "[OK] Updated GitHub About description, homepage, and $($data.Topics.Count) topics for $($data.Repo)." -ForegroundColor Green
        exit 0
    }

    if (-not [string]::IsNullOrWhiteSpace($token)) {
        Write-Host "Applying metadata to $($data.Repo) via GitHub REST API (Invoke-RestMethod)..." -ForegroundColor Cyan
        try {
            [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
            $headers = @{
                "Accept"               = "application/vnd.github+json"
                "Authorization"        = "Bearer $token"
                "X-GitHub-Api-Version" = "2022-11-28"
                "User-Agent"           = "HoverDict-Metadata-Sync"
            }

            $patchBytes = [System.Text.Encoding]::UTF8.GetBytes($patchPayload)
            Invoke-RestMethod -Method Patch `
                -Uri "https://api.github.com/repos/$($data.Repo)" `
                -Headers $headers `
                -ContentType "application/json; charset=utf-8" `
                -Body $patchBytes | Out-Null

            $topicsBytes = [System.Text.Encoding]::UTF8.GetBytes($topicsPayload)
            Invoke-RestMethod -Method Put `
                -Uri "https://api.github.com/repos/$($data.Repo)/topics" `
                -Headers $headers `
                -ContentType "application/json; charset=utf-8" `
                -Body $topicsBytes | Out-Null
        } catch {
            [Console]::Error.WriteLine("[ERROR] GitHub REST API update failed for $($data.Repo): $($_.Exception.Message)")
            exit 1
        }

        Write-Host "[OK] Updated GitHub About description, homepage, and $($data.Topics.Count) topics for $($data.Repo)." -ForegroundColor Green
        exit 0
    }

    [Console]::Error.WriteLine("[ERROR] Cannot apply GitHub repository metadata: no authenticated GitHub CLI or API token found.")
    [Console]::Error.WriteLine("Action required — choose one of the following:")
    [Console]::Error.WriteLine("  1. Connect the Antigravity GitHub plugin or sign in with GitHub CLI: gh auth login")
    [Console]::Error.WriteLine("  2. Or set `$env:GITHUB_TOKEN (or `$env:GH_TOKEN) with repository administration write access, then re-run:")
    [Console]::Error.WriteLine("     .\scripts\sync_github_metadata.ps1 -Apply")
    exit 1
}
