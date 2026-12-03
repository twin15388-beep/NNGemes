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

# Каждый exe собран из СВОЕГО набора исходников, и сравнивать его надо именно с
# этим набором, а не со всем деревом.
#
# Раньше здесь был один общий "самый свежий исходник" по всему nzl\src,
# nzl\include, nzl\client и nzl\driver. Владелец 2026-12-02 получил из-за этого
# красный вердикт на ЗДОРОВОЙ сборке: game_profile.h (его переписал repin) стал
# новее nzl_launcher.exe, хотя лаунчер этот заголовок вообще не включает и
# cmake его не пересобирает - время сборки у него старое совершенно законно.
# Итог был тот самый, против которого этот скрипт и написан: настоящий статус
# утонул в ложной тревоге, а build вернул exit 3 после успешной сборки.
# Какие исходники реально входят в цель, решает не каталог, а #include: после
# переноса discovery (Round 25j) каталог nzl\include стал новее main_windows.cpp,
# и studio был объявлен устаревшим только за то, что лежит в том же проекте.
# Теперь для каждого .cpp собирается замыкание по его #include, и «свои
# исходники» = только они. Это ровно то, что делает компилятор.
$projectRoot = $root
$headerIndex = @{}
foreach ($dir in @("nzl\include", "nzl\client", "nzl\src", "nzl\driver")) {
    $full = Join-Path $projectRoot $dir
    if (-not (Test-Path $full)) { continue }
    foreach ($file in Get-ChildItem -Path $full -Recurse -Include *.h, *.hpp) {
        $headerIndex[$file.Name] = $file.FullName
    }
}
function Get-IncludeClosure([string[]]$roots) {
    $seen = New-Object System.Collections.Generic.HashSet[string]
    $queue = New-Object System.Collections.Generic.Queue[string]
    foreach ($r in $roots) {
        $full = Join-Path $projectRoot $r
        if (-not (Test-Path $full)) { continue }
        if ($seen.Add($full)) { $queue.Enqueue($full) }
        # каталог без конкретного файла - берём всё, что в нём лежит
        if ((Get-Item $full).PSIsContainer) {
            foreach ($f in Get-ChildItem -Path $full -Recurse -Include *.cpp, *.h) {
                if ($seen.Add($f.FullName)) { $queue.Enqueue($f.FullName) }
            }
        }
    }
    $result = New-Object System.Collections.Generic.List[string]
    while ($queue.Count -gt 0) {
        $file = $queue.Dequeue()
        $result.Add($file)
        if ($file -notmatch '\.(cpp|h|hpp)$') { continue }
        $text = Get-Content -LiteralPath $file -Raw -ErrorAction SilentlyContinue
        if (-not $text) { continue }
        foreach ($m in [regex]::Matches($text, '#\s*include\s+"([^"]+)"')) {
            $inc = $m.Groups[1].Value -replace '/', '\'
            $name = Split-Path $inc -Leaf
            if ($headerIndex.ContainsKey($name)) {
                $dep = $headerIndex[$name]
                if ($seen.Add($dep)) { $queue.Enqueue($dep) }
            }
        }
    }
    return $result
}

$exeSources = [ordered]@{
    "nzl_overlay.exe"  = @("nzl\src\overlay_windows.cpp")
    "nzl_probe.exe"    = @("nzl\src\probe_windows.cpp")
    "nzl_studio.exe"   = @("nzl\src\main_windows.cpp")
    "nzl_launcher.exe" = @("nzl\src\nzl_launcher.cpp")
}

$stale = $false
$missing = 0
$checked = 0
foreach ($name in $exeSources.Keys) {
    $rel = "build-nzl\Release\$name"
    $path = Join-Path $root $rel
    $closure = Get-IncludeClosure $exeSources[$name]
    $newest = ($closure | ForEach-Object { Get-Item $_ } |
               Sort-Object LastWriteTime -Descending | Select-Object -First 1)
    if (-not (Test-Path $path)) {
        Write-Nzl "НЕТ:      $rel"
        ++$missing
        continue
    }
    $item = Get-Item $path
    $verdict = "ок"
    if ($newest -and $item.LastWriteTime -lt $newest.LastWriteTime) {
        $verdict = "СТАРШЕ СВОИХ ИСХОДНИКОВ ($($newest.Name)) - пересобери: .\NZL.bat build"
        $stale = $true
    }
    ++$checked
    Write-Nzl ("{0}  {1,-16} [{2}]" -f $item.LastWriteTime, $name, $verdict)
}
if ($checked -eq 0 -and $missing -eq 0) {
    Write-Nzl "в build-nzl\Release нет ни одного exe - сначала .\NZL.bat build"
    exit 1
}

if ($stale -or $missing) {
    Write-Nzl "этот exe не соответствует ветке, которую ты тянешь - строки из его лога ничего не доказывают"
    exit 1
}
Write-Nzl "все exe свежее ИХ СОБСТВЕННЫХ исходников"
Write-Nzl "(файлы, которые в цель не входят, намеренно не учитываются: game_profile.h "
Write-Nzl " обновляет repin, и лаунчер от него не зависит)"
exit 0
