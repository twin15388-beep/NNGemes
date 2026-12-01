<#
NZL Studio - repin (PowerShell, Windows)

Игра обновилась, и её GameAssembly.dll больше не совпадает с отпечатком,
записанным в профиле. Оверлей раньше на этом останавливался:
  Build profile blocked: FILE_SIZE_MISMATCH size=148546048/148323840
Теперь такой случай не блокирует запуск (классы TypeInfo проверяются всё
равно), а этот скрипт записывает новый размер и SHA-256 в
nzl\include\nzl\game_profile.h - после него проверка снова строгая.

Использование (из папки проекта):
  .\NZL.bat repin
  .\NZL.bat repin -GameDir "D:\Steam\steamapps\common\ROB RUN"
  .\NZL.bat repin -DryRun          (только показать, ничего не писать)

После repin обязательно пересобрать:  .\NZL.bat build
Скрипт НЕ читает память, НЕ грузит драйвер и НЕ трогает античит - он только
считает размер и хеш файла на диске.
#>
param(
    [string]$GameDir = "",
    [switch]$DryRun
)

$ErrorActionPreference = "Stop"
try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch {}

function Write-Nzl([string]$msg) { Write-Host "[NZL] $msg" -ForegroundColor Magenta }

function Find-GameDir {
    $candidates = @()
    $steamPaths = @()
    foreach ($root in @("HKCU:\Software\Valve\Steam", "HKLM:\SOFTWARE\WOW6432Node\Valve\Steam", "HKLM:\SOFTWARE\Valve\Steam")) {
        try {
            $p = (Get-ItemProperty -Path $root -ErrorAction Stop).SteamPath
            if ($p) { $steamPaths += $p }
        } catch {}
        try {
            $p2 = (Get-ItemProperty -Path $root -ErrorAction Stop).InstallPath
            if ($p2) { $steamPaths += $p2 }
        } catch {}
    }
    $steamPaths += @(
        "C:\Program Files (x86)\Steam", "C:\Program Files\Steam",
        "D:\Steam", "E:\Steam", "D:\SteamLibrary", "E:\SteamLibrary"
    )
    $libraries = @()
    foreach ($sp in ($steamPaths | Select-Object -Unique)) {
        if (-not $sp) { continue }
        $sp = $sp -replace '/', '\'
        if (Test-Path "${sp}\steamapps") { $libraries += "${sp}\steamapps" }
        $vdf = "${sp}\steamapps\libraryfolders.vdf"
        if (Test-Path $vdf) {
            $text = Get-Content $vdf -Raw -ErrorAction SilentlyContinue
            foreach ($m in [regex]::Matches($text, '"path"\s+"([^"]+)"')) {
                $lib = $m.Groups[1].Value -replace '\\\\', '\'
                if (Test-Path "${lib}\steamapps") { $libraries += "${lib}\steamapps" }
            }
        }
    }
    foreach ($apps in ($libraries | Select-Object -Unique)) {
        Get-ChildItem -Path $apps -Directory -ErrorAction SilentlyContinue | ForEach-Object {
            if (Test-Path (Join-Path $_.FullName "GameAssembly.dll")) { $candidates += $_.FullName }
        }
    }
    if ($candidates.Count -eq 0) {
        foreach ($drive in @("C:", "D:", "E:", "F:")) {
            if (-not (Test-Path "${drive}\")) { continue }
            Get-ChildItem -Path "${drive}\" -Filter "GameAssembly.dll" -Recurse -Depth 5 -ErrorAction SilentlyContinue |
                ForEach-Object { $candidates += $_.DirectoryName }
        }
    }
    return ($candidates | Select-Object -Unique)
}

$root = Split-Path -Parent $PSScriptRoot
$header = Join-Path $root "nzl\include\nzl\game_profile.h"
if (-not (Test-Path $header)) {
    Write-Nzl "не найден ${header} - запусти скрипт из папки проекта"
    exit 2
}

$dir = $GameDir
if (-not $dir) {
    $found = @(Find-GameDir)
    if ($found.Count -eq 0) {
        Write-Nzl "не нашёл папку с GameAssembly.dll - укажи -GameDir"
        exit 3
    }
    if ($found.Count -gt 1) {
        Write-Nzl "нашёл несколько папок, беру первую:"
        $found | ForEach-Object { Write-Nzl "  $_" }
    }
    $dir = $found[0]
}

$ga = Join-Path $dir "GameAssembly.dll"
if (-not (Test-Path $ga)) {
    Write-Nzl "нет файла ${ga}"
    exit 4
}

Write-Nzl "GameAssembly: $ga"
$item = Get-Item $ga
$size = [uint64]$item.Length
$hash = (Get-FileHash $ga -Algorithm SHA256).Hash.ToLower()
Write-Nzl "размер: $size"
Write-Nzl "sha256: $hash"

$text = Get-Content $header -Raw
$lines = [System.Collections.ArrayList]::new()
foreach ($line in ($text -split "`r`n|`n")) { [void]$lines.Add($line) }

$hashIndex = -1
for ($i = 0; $i -lt $lines.Count; $i++) {
    if ($lines[$i] -match '^\s*"?[0-9a-fA-F]{64}"?\s*,?\s*$') {
        if ($hashIndex -ge 0) {
            Write-Nzl "в заголовке больше одной строки с sha256 - правлю вручную не буду"
            exit 5
        }
        $hashIndex = $i
    }
}
if ($hashIndex -lt 0) {
    Write-Nzl "не нашёл строку sha256 в game_profile.h"
    exit 6
}
$sizeIndex = $hashIndex - 1
if (-not ($lines[$sizeIndex] -match '^\s*\d+\s*,\s*$')) {
    Write-Nzl "строка перед sha256 ($($lines[$sizeIndex])) не похожа на размер - правлю вручную не буду"
    exit 7
}

$oldSize = $lines[$sizeIndex].Trim()
$oldHash = $lines[$hashIndex].Trim()
Write-Nzl "в профиле было: размер $oldSize"
Write-Nzl "в профиле было: sha256 $oldHash"

if ($oldSize -eq "$size," -and $oldHash -eq "$hash,") {
    Write-Nzl "профиль уже совпадает с файлом - делать нечего"
    exit 0
}

if ($DryRun) {
    Write-Nzl "-DryRun: писал бы размер $size, sha256 $hash"
    exit 0
}

$lines[$sizeIndex] = "      $size,"
$lines[$hashIndex] = "      `"$hash`","
# Preserve the file's own line endings: this repository keeps .h in LF, but a
# checkout on Windows may have converted them, and rewriting the whole file with
# the wrong ending turns a one-line change into a whole-file diff.
$eol = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
$newText = ($lines -join $eol)
if ($text.EndsWith("`n")) { $newText += $eol }
Set-Content -Path $header -Value $newText -NoNewline -Encoding UTF8

Write-Nzl "записал новый отпечаток в game_profile.h"
Write-Nzl "теперь: .\NZL.bat build   затем   .\NZL.bat load   и   .\NZL.bat play"
exit 0
