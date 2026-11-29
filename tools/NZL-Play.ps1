<#
NZL Studio - "play": start the game through Steam, wait for it, start the overlay.

The owner asked for a launcher that opens the game itself instead of telling him
to do it by hand. Everything else (driver check, admin prompt, settings) is the
same as the manual path: this script only decides when the game has started.

Usage:
  powershell -ExecutionPolicy Bypass -File tools\NZL-Play.ps1
  powershell -ExecutionPolicy Bypass -File tools\NZL-Play.ps1 -NoSteam        (game started by hand)
  powershell -ExecutionPolicy Bypass -File tools\NZL-Play.ps1 -TimeoutSeconds 900
#>
param(
    [switch]$NoSteam,
    [int]$TimeoutSeconds = 420
)

$ErrorActionPreference = "Continue"
try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch {}
function Write-Nzl([string]$m) { Write-Host "[NZL] $m" -ForegroundColor Magenta }
$root = Split-Path $PSScriptRoot -Parent
Set-Location $root

# Steam AppID of ROB RUN. The package script uses the same value.
$appId = "4262460"

function Get-GameProcess {
    Get-Process -Name "ROB RUN" -ErrorAction SilentlyContinue
}

if (Get-GameProcess) {
    Write-Nzl "Игра уже запущена - ждать нечего."
} else {
    if (-not $NoSteam) {
        Write-Nzl "Открываю ROB RUN через Steam (AppID $appId)..."
        try {
            Start-Process ("steam://rungameid/" + $appId)
        } catch {
            Write-Nzl "Steam не открылся: $($_.Exception.Message)"
            Write-Nzl "Запусти игру вручную, скрипт продолжит ждать."
        }
    } else {
        Write-Nzl "Жду ROB RUN.exe (запуск вручную)."
    }
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    $printed = $false
    while ((Get-Date) -lt $deadline) {
        if (Get-GameProcess) { break }
        if (-not $printed) {
            Write-Nzl "Жду процесс ROB RUN.exe ... (Ctrl+C отменяет)"
            $printed = $true
        }
        Start-Sleep -Seconds 2
    }
    if (-not (Get-GameProcess)) {
        Write-Nzl "За $TimeoutSeconds секунд игра не появилась."
        Write-Nzl "Запусти её сам и выбери в меню пункт 2."
        exit 1
    }
}

Write-Nzl "Игра запущена. Даю ей 12 секунд на загрузку, потом включаю оверлей."
Start-Sleep -Seconds 12

$overlay = Join-Path $root "build-nzl\Release\nzl_overlay.exe"
if (-not (Test-Path $overlay)) { $overlay = Join-Path $root "build-nzl\nzl_overlay.exe" }
if (-not (Test-Path $overlay)) {
    Write-Nzl "FAIL: nzl_overlay.exe не найден. Сначала .\NZL.bat build"
    exit 3
}

# The overlay script owns the admin check, the crash-dump guard and the log path,
# so it is reused instead of duplicated here.
$overlayScript = Join-Path $PSScriptRoot "NZL-Overlay.ps1"
if (Test-Path $overlayScript) {
    & $overlayScript
    exit $LASTEXITCODE
}
& $overlay
exit $LASTEXITCODE
