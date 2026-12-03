<#
.SYNOPSIS
    NZL Studio - send the diagnostics into the synced folder, without pasting.

.DESCRIPTION
    Copies the logs the tool itself wrote (overlay, probe, cache, paste, state)
    into the folder this machine already syncs - %USERPROFILE%\Dropbox\NZL by
    default, with OneDrive / Yandex Disk / Google Drive as fallbacks. Nothing new
    leaves the machine: the folder is one the owner already syncs, and the files
    are the ones the tool wrote under the version it prints.

        .\NZL.bat drop
#>
param()

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
function Write-Nzl([string]$text) { Write-Host "[NZL] $text" }

$names = @("Dropbox\NZL", "Dropbox (Personal)\NZL", "OneDrive\NZL", "YandexDisk\NZL",
           "Google Drive\NZL")
$target = $null
$via = $null
foreach ($name in $names) {
    $candidate = Join-Path $env:USERPROFILE $name
    $parent = Split-Path $candidate -Parent
    if (-not (Test-Path $parent)) { continue }
    if (-not (Test-Path $candidate)) { New-Item -ItemType Directory -Path $candidate -Force | Out-Null }
    $target = $candidate
    $via = $name
    break
}
if (-not $target) {
    Write-Nzl "не найдена ни папка Dropbox, ни OneDrive, ни Яндекс.Диск - синхронизировать некуда"
    Write-Nzl "логи лежат в build-nzl\Release и в %LOCALAPPDATA%\NZL"
    exit 1
}

$sources = @(
    (Join-Path $root "build-nzl\Release"),
    $root,
    (Join-Path $env:LOCALAPPDATA "NZL"),
    $env:TEMP
)
$wanted = @("nzl_overlay.txt", "nzl_probe.txt", "nzl_paste.txt", "nzl_profile_cache.ini",
            "nzl_state.txt")
$copied = 0
foreach ($name in $wanted) {
    foreach ($dir in $sources) {
        if (-not $dir) { continue }
        $path = Join-Path $dir $name
        if (-not (Test-Path $path)) { continue }
        Copy-Item -Path $path -Destination (Join-Path $target $name) -Force
        Write-Nzl ("{0}  <-  {1}" -f $name, $path)
        ++$copied
        break
    }
}
$versionFile = Join-Path $root "nzl\include\nzl\nzl_version.h"
$state = Join-Path $target "nzl_state.txt"
$stamp = Get-Date -Format "yyyy-MM-dd HH:mm:ss"
"NZL state {0}" -f $stamp | Set-Content -Path $state -Encoding UTF8
if (Test-Path $versionFile) {
    Select-String -Path $versionFile -Pattern "NZL_SOURCE_" | ForEach-Object { $_.Line.Trim() } |
        Add-Content -Path $state -Encoding UTF8
}
foreach ($rel in @("build-nzl\Release\nzl_overlay.exe", "build-nzl\Release\nzl_probe.exe")) {
    $exe = Join-Path $root $rel
    if (Test-Path $exe) {
        "{0} built {1}" -f $rel, (Get-Item $exe).LastWriteTime | Add-Content -Path $state -Encoding UTF8
    } else {
        "{0} MISSING" -f $rel | Add-Content -Path $state -Encoding UTF8
    }
}
Write-Nzl ("бумаги в {0} (через {1}); файлов: {2}" -f $target, $via, $copied + 1)
Write-Nzl "этого достаточно: логи уедут сами, присылать ничего не надо"
exit 0
