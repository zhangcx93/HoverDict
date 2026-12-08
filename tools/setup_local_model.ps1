<#
.SYNOPSIS
  Sets up a fast local Vision + Translation model for HoverDict (optimized for NVIDIA GPUs like RTX 4090).

.DESCRIPTION
  Option 1 (Recommended, easiest): Uses Ollama with `qwen2.5vl:3b` (single fast local VLM that extracts
  the exact hovered sentence from the screenshot AND translates it into Simplified Chinese with
  [[highlighted]] word alignment in ~200-350ms on an RTX 4090).
  Option 2 (Split pipeline): Uses `qwen2.5vl:3b` for vision sentence extraction + `qwen2.5:7b` (or `qwen3:4b`)
  for dedicated translation.
  Option 3 (Managed llama-server): Prints instructions for pointing HoverDict's `managed_llama` config directly
  to a local `llama-server.exe` + GGUF model with zero background daemon.
#>
param(
    [ValidateSet("ollama_vlm", "ollama_split", "probe")]
    [string]$Mode = "probe",
    [string]$ConfigPath = ""
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
if (-not $ConfigPath) {
    $relCfg = Join-Path $Root "release\config.json"
    $buildCfg = Join-Path $Root "build\config.json"
    if (Test-Path (Join-Path $Root "release")) { $ConfigPath = $relCfg }
    elseif (Test-Path (Join-Path $Root "build")) { $ConfigPath = $buildCfg }
    else { $ConfigPath = Join-Path $Root "config.json" }
}

Write-Host "=== HoverDict Local AI Model Helper ===" -ForegroundColor Cyan

# Check GPU
$gpu = Get-CimInstance Win32_VideoController | Select-Object -First 1 -ExpandProperty Name
Write-Host "Detected GPU: $gpu"

# Check Ollama
$ollamaCmd = Get-Command ollama -ErrorAction SilentlyContinue
if (-not $ollamaCmd) {
    $cand = Join-Path $env:LOCALAPPDATA "Programs\Ollama\ollama.exe"
    if (Test-Path $cand) { $ollamaCmd = Get-Item $cand }
}

if ($Mode -eq "probe") {
    Write-Host "`nChecking running local OpenAI-compatible servers..."
    foreach ($ep in @(
        @{ Name = "Ollama"; Url = "http://127.0.0.1:11434/v1/models" },
        @{ Name = "LM Studio"; Url = "http://127.0.0.1:1234/v1/models" },
        @{ Name = "llama-server"; Url = "http://127.0.0.1:18080/v1/models" }
    )) {
        try {
            $r = Invoke-RestMethod -Uri $ep.Url -TimeoutSec 2
            $ids = ($r.data | ForEach-Object { $_.id }) -join ", "
            Write-Host "  [ONLINE] $($ep.Name) ($($ep.Url)) -> Models: $ids" -ForegroundColor Green
        } catch {
            Write-Host "  [OFFLINE] $($ep.Name) ($($ep.Url))" -ForegroundColor DarkGray
        }
    }

    Write-Host "`nRecommended fast local models for HoverDict on RTX 4090:" -ForegroundColor Yellow
    Write-Host "  1) Single Local VLM (fastest, ~2.5 GB VRAM, ~200ms/lookup):"
    Write-Host "     .\tools\setup_local_model.ps1 -Mode ollama_vlm"
    Write-Host "     (Pulls qwen2.5vl:3b and configures config.json automatically)"
    Write-Host "  2) Split Local VLM + Dedicated Translator (~6 GB VRAM, higher translation fluency):"
    Write-Host "     .\tools\setup_local_model.ps1 -Mode ollama_split"
    Write-Host "     (Pulls qwen2.5vl:3b + qwen2.5:7b and enables local_split mode)"
    Write-Host "  3) Cloud OpenAI-Compatible API (Gemini / OpenAI / DeepSeek / OpenRouter):"
    Write-Host "     Open HoverDict Tray -> Settings -> AI Mode -> Cloud OpenAI-Compatible API"
    exit 0
}

if (-not $ollamaCmd) {
    Write-Host "Ollama is not installed. Installing via winget..." -ForegroundColor Yellow
    winget install --id Ollama.Ollama -e --accept-source-agreements --accept-package-agreements
    $ollamaExe = Join-Path $env:LOCALAPPDATA "Programs\Ollama\ollama.exe"
} else {
    $ollamaExe = if ($ollamaCmd.Source) { $ollamaCmd.Source } else { $ollamaCmd.FullName }
}

Write-Host "Pulling qwen2.5vl:3b (compact bilingual Vision-Language model)..." -ForegroundColor Cyan
& $ollamaExe pull qwen2.5vl:3b

if ($Mode -eq "ollama_split") {
    Write-Host "Pulling qwen2.5:7b (dedicated high-fluency EN->ZH translator)..." -ForegroundColor Cyan
    & $ollamaExe pull qwen2.5:7b
}

# Update config.json cleanly
$examplePath = Join-Path $Root "config.example.json"
$cfg = if (Test-Path $ConfigPath) {
    Get-Content $ConfigPath -Raw | ConvertFrom-Json
} else {
    Get-Content $examplePath -Raw | ConvertFrom-Json
}

$cfg.ai.enabled = $true
$cfg.ai.provider = "external_local"
$cfg.ai.external_endpoint = "http://127.0.0.1:11434/v1/chat/completions"
$cfg.ai.external_model = "qwen2.5vl:3b"
$cfg.ai.external_vision_enabled = $true
if ($cfg.ai.managed_llama) {
    $cfg.ai.managed_llama.auto_start = $false
    $cfg.ai.managed_llama.translate_auto_start = $false
}

if ($Mode -eq "ollama_split") {
    $cfg.ai.mode = "local_split"
    $cfg.ai.external_translate_endpoint = "http://127.0.0.1:11434/v1/chat/completions"
    $cfg.ai.external_translate_model = "qwen2.5:7b"
} else {
    $cfg.ai.mode = "local_vlm"
    $cfg.ai.external_translate_endpoint = ""
    $cfg.ai.external_translate_model = ""
}

$jsonText = ($cfg | ConvertTo-Json -Depth 8) + "`n"
$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
[System.IO.File]::WriteAllText($ConfigPath, $jsonText, $utf8NoBom)
Write-Host "`nConfigured $ConfigPath for provider '$($cfg.ai.provider)' mode '$($cfg.ai.mode)' successfully!" -ForegroundColor Green
