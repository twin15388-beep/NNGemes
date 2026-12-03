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

# Порядок нельзя нарушать: kdmapper отображает драйвер в уже работающую систему,
# а оверлей открывает канал через HKLM\SYSTEM\NaCoreFilter. Если драйвера нет,
# узнать об этом надо ДО того, как Steam поднял игру за 20 секунд, иначе человек
# видит "игра запущена" и через 12 секунд "FAIL: драйвер не загружен" - и
# вынужден закрывать игру, чтобы загрузить драйвер. Ровно это и случилось
# 2026-12-02. Поэтому сначала проверка, и только потом игра.
$reg = "HKLM:\SYSTEM\NaCoreFilter"
$driverReady = $false
if (Test-Path $reg) {
    $loaded = Get-ItemProperty $reg -ErrorAction SilentlyContinue
    if ($loaded.Key -and -not [string]::IsNullOrWhiteSpace([string]$loaded.Shm)) {
        $driverReady = $true
        Write-Nzl "драйвер загружен в этой сессии (Key=$($loaded.Key), Shm=$($loaded.Shm))"
    } else {
        Write-Nzl "FAIL: HKLM\SYSTEM\NaCoreFilter есть, но Key/Shm неполные."
        Write-Nzl "Второй экземпляр поверх остатка не гружу: перезагрузи Windows и повтори .\NZL.bat load."
        exit 5
    }
}
if (-not $driverReady) {
    $mapper = ""
    foreach ($c in @((Join-Path $root "nzl\driver\kdmapper.exe"), (Join-Path $root "kdmapper.exe"),
                     "C:\kdmapper\kdmapper.exe", "$env:USERPROFILE\Downloads\kdmapper.exe")) {
        if (Test-Path $c) { $mapper = $c; break }
    }
    Write-Nzl "Драйвер не загружен - игру НЕ запускаю, это сэкономит тебе перезапуск."
    if (-not $mapper) {
        Write-Nzl "Причина: kdmapper.exe не найден ни в nzl\driver, ни в C:\kdmapper, ни в Downloads."
        Write-Nzl "Один раз получи маппер (собирается твоим Visual Studio из исходников):"
        Write-Nzl "    .\NZL.bat getkdmapper"
        Write-Nzl "Потом, В PowerShell ОТ АДМИНИСТРАТОРА, при выключенной игре:"
        Write-Nzl "    .\NZL.bat load"
        Write-Nzl "И только затем:  .\NZL.bat play"
    } else {
        Write-Nzl "Причина: kdmapper.exe на месте ($mapper), но драйвер не отображён"
        Write-Nzl "(manual-map не переживает перезагрузку Windows - это ожидаемо)."
        Write-Nzl "В PowerShell ОТ АДМИНИСТРАТОРА, при выключенной игре:"
        Write-Nzl "    .\NZL.bat load"
        Write-Nzl "И только затем:  .\NZL.bat play"
    }
    exit 5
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
