<#
.SYNOPSIS
    NZL Studio - which source the exe was built from, and whether it is stale.

.DESCRIPTION
    On 2026-12-01 the owner pasted overlay lines whose text exists nowhere in this
    repository: the exe in D:\NZL Rob run v2 had not been built from the branch he
    pulls. A log line cannot tell you that; a version can.

        .\NZL.bat version

    Prints NZL_SOURCE_ROUND / NZL_SOURCE_ID from nzl\include\nzl\nzl_version.h,
    the exe timestamps, the newest source timestamp, and a verdict per exe.
    Exit 1 when any exe is older than the newest source file or missing.
#>
param()

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$header = Join-Path $root "nzl\include\nzl\nzl_version.h"

function Write-Nzl([string]$text) { Write-Host "[NZL] $text" }

if (-not (Test-Path $header)) {
    Write-Nzl "нет $header - это не дерево NZL Studio"
    exit 2
}
$sourceId = $null
$sourceRound = $null
foreach ($line in Get-Content $header) {
    if ($line -match '^\s*#define\s+NZL_SOURCE_ID\s+"([^"]+)"') { $sourceId = $Matches[1] }
    if ($line -match '^\s*#define\s+NZL_SOURCE_ROUND\s+(\d+)') { $sourceRound = [int]$Matches[1] }
}
if (-not $sourceId) {
    Write-Nzl "в $header нет NZL_SOURCE_ID - файл испорчен"
    exit 2
}
Write-Nzl "исходники: $sourceId (round $sourceRound)"

$sources = @()
foreach ($dir in @("nzl\src", "nzl\include", "nzl\client", "nzl\driver")) {
    $path = Join-Path $root $dir
    if (Test-Path $path) {
        $sources += Get-ChildItem -Path $path -Recurse -Include *.cpp, *.h, *.c
    }
}
$newestSource = ($sources | Sort-Object LastWriteTime -Descending | Select-Object -First 1)
if ($newestSource) {
    Write-Nzl ("самый свежий исходник: {0}  {1}" -f $newestSource.LastWriteTime, $newestSource.Name)
}

$exes = @(
    "build-nzl\Release\nzl_overlay.exe",
    "build-nzl\Release\nzl_probe.exe",
    "build-nzl\Release\nzl_studio.exe",
    "build-nzl\Release\nzl_launcher.exe"
)
$stale = $false
$missing = 0
foreach ($rel in $exes) {
    $path = Join-Path $root $rel
    if (-not (Test-Path $path)) {
        Write-Nzl "НЕТ:      $rel"
        ++$missing
        continue
    }
    $item = Get-Item $path
    $verdict = "ок"
    if ($newestSource -and $item.LastWriteTime -lt $newestSource.LastWriteTime) {
        $verdict = "СТАРШЕ ИСХОДНИКОВ - пересобери: .\NZL.bat build"
        $stale = $true
    }
    Write-Nzl ("{0,-9} {1}  {2}  [{3}]" -f "", $item.LastWriteTime, $rel, $verdict)
}

if ($stale -or $missing) {
    Write-Nzl "этот exe не соответствует ветке, которую ты тянешь - строки из его лога ничего не доказывают"
    exit 1
}
Write-Nzl "все exe свежее исходников"
exit 0
