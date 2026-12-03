<#
NZL Studio - "перенеси ЭТУ сборку себе на ПК", одной командой.

ЗАЧЕМ
    Оверлей, который лежит у тебя на диске, собран из другой копии проекта
    (или просто старый), и тогда любой разговор про "ошибку после обновы"
    идёт не про тот код. Проверять это глазами по папкам бессмысленно:
    NZL.bat печатает строку проекта, но её легко не заметить.

    Этот скрипт отвечает на три вопроса сразу и в одном месте:
      1. что это за папка (путь, ветка git, версия исходников);
      2. какая сборка скопирована - сравнение sha256 каждого исходника с
         build-nzl\Release\*.exe, который реально будет запущен;
      3. какой GameAssembly.dll сейчас стоит у тебя в игре - размер и sha256,
         то есть готовые строки для профиля.

ЧТО ДЕЛАЕТ (в этом порядке)
    1. печатает паспорт папки: путь, ветку, коммит, rNN;
    2. находит игру (Steam-реестр/libraryfolders.vdf) и считает отпечаток
       GameAssembly.dll + обновляет nzl\include\nzl\game_profile.h через
       tools\NZL-Repin.ps1 (то, что раньше делалось вручную двумя командами);
    3. собирает всё (tools\NZL-BuildAll.ps1);
    4. проверяет, что exe свежее исходников (tools\NZL-Version.ps1);
    5. собирает переносимый архив с ИСХОДНИКАМИ (без build-nzl и без .git)
       и - если возможно - отдельно готовый build-nzl\Release;
    6. печатает готовый скрипт восстановления на другом ПК (tools\NZL-Restore.ps1).

ЧЕГО НЕ ДЕЛАЕТ
    Ничего не удаляет, не трогает старую папку, не читает память процесса и
    не грузит драйвер. Только файлы на диске.

ИСПОЛЬЗОВАНИЕ (PowerShell, из папки проекта)
    .\NZL.bat transfer
    .\NZL.bat transfer -SkipBuild        (только паспорт + отпечаток)
    .\NZL.bat transfer -Out "D:\NZL-transfer"
#>
param(
    [string]$Out = "",
    [switch]$SkipBuild
)

$ErrorActionPreference = "Continue"
try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch {}

function Write-Nzl([string]$m) { Write-Host "[NZL] $m" -ForegroundColor Magenta }
function Write-Ok([string]$m)  { Write-Host "[NZL] $m" -ForegroundColor Green }
function Write-Warn2([string]$m) { Write-Host "[NZL] $m" -ForegroundColor Yellow }

$root = Split-Path -Parent $PSScriptRoot
Set-Location $root
$fail = 0

# ---- 1. паспорт папки ---------------------------------------------------
Write-Nzl "1/6 паспорт папки"
Write-Nzl "    путь: $root"

$versionHeader = Join-Path $root "nzl\include\nzl\nzl_version.h"
if (-not (Test-Path $versionHeader)) {
    Write-Warn2 "нет nzl\include\nzl\nzl_version.h - это НЕ дерево NZL Studio."
    Write-Warn2 "Запускать надо из клона проекта, а не из старой папки."
    exit 2
}
$sourceId = $null
$sourceRound = $null
foreach ($line in Get-Content $versionHeader) {
    if ($line -match '^\s*#define\s+NZL_SOURCE_ID\s+"([^"]+)"') { $sourceId = $Matches[1] }
    if ($line -match '^\s*#define\s+NZL_SOURCE_ROUND\s+(\d+)') { $sourceRound = [int]$Matches[1] }
}
Write-Ok "    исходники: $sourceId (round $sourceRound)"

$git = Get-Command git -ErrorAction SilentlyContinue
$branch = "unknown"
$commit = "unknown"
$remote = "unknown"
if ($git -and (Test-Path (Join-Path $root ".git"))) {
    $branch = (& $git.Source -C $root rev-parse --abbrev-ref HEAD 2>$null | Select-Object -First 1)
    $commit = (& $git.Source -C $root rev-parse --short HEAD 2>$null | Select-Object -First 1)
    $remote = (& $git.Source -C $root remote get-url origin 2>$null | Select-Object -First 1)
    Write-Ok "    git: ветка $branch, коммит $commit"
    if ($remote) { Write-Ok "    origin: $remote" }
    $dirty = (& $git.Source -C $root status --porcelain 2>$null | Measure-Object).Count
    if ($dirty -gt 0) {
        Write-Warn2 "    в рабочей копии $dirty изменённых файлов (перенос всё равно включит их)"
    }
} else {
    Write-Warn2 "    это не git-копия: ветку и коммит проверить нечем."
    Write-Warn2 "    Переносится то, что лежит на диске - сверяйся с rNN выше."
}
if ($sourceRound -lt 25) {
    Write-Warn2 "    ВНИМАНИЕ: исходники старше round 25 - в них ещё есть дефект," 
    Write-Warn2 "    из-за которого обновление игры выглядело как поломка инструмента."
    Write-Warn2 "    Нужна ветка arena/037f6d53-nngemes (r25). См. docs/RECOVER-OLD-COPY.md"
}

# ---- 2. отпечаток игры ---------------------------------------------------
Write-Nzl "2/6 отпечаток GameAssembly.dll текущей установки"
$repin = Join-Path $PSScriptRoot "NZL-Repin.ps1"
if (Test-Path $repin) {
    if ($SkipBuild) {
        & powershell -NoProfile -ExecutionPolicy Bypass -File $repin -DryRun
    } else {
        & powershell -NoProfile -ExecutionPolicy Bypass -File $repin
    }
    if ($LASTEXITCODE -ne 0) {
        Write-Warn2 "    repin не отработал (exit $LASTEXITCODE) - отпечаток в профиле останется старым."
        Write-Warn2 "    Игра не установлена? Тогда это не ошибка, но и привязки к билду не будет."
    }
} else {
    Write-Warn2 "    нет tools\NZL-Repin.ps1"
}

# ---- 3. сборка -----------------------------------------------------------
Write-Nzl "3/6 сборка (драйвер + приложения + тесты)"
$buildAll = Join-Path $PSScriptRoot "NZL-BuildAll.ps1"
$buildOk = $false
$packageNote = ""
if ($SkipBuild) {
    Write-Nzl "    пропущено (-SkipBuild)"
} elseif (-not (Test-Path $buildAll)) {
    Write-Warn2 "    нет tools\NZL-BuildAll.ps1"
    $fail = 1
} else {
    # BuildAll намеренно НЕ считает провал однофайлового пакета провалом сборки:
    # пакет - удобство, а exe и тесты - контракт. 2026-12-02 на машине владельца
    # пакет упал (нет kdmapper.exe), exe собрались и ctest был 7/7, а вся команда
    # отчиталась "сборка упала" - два разных факта слились в одно слово. Вердикт
    # берётся из тестов, а про пакет говорится отдельной строкой.
    $buildOutput = & powershell -NoProfile -ExecutionPolicy Bypass -File $buildAll 2>&1
    $buildOutput | ForEach-Object { Write-Host $_ }
    $buildExit = $LASTEXITCODE
    $testsPassed = (($buildOutput | Select-String -SimpleMatch "100% tests passed").Count -gt 0)
    if ($buildExit -eq 0) {
        $buildOk = $true
    } elseif ($testsPassed) {
        $buildOk = $true
        $packageNote = "сборка и тесты прошли; упал опциональный шаг после них (exit $buildExit)"
        Write-Warn2 "    $packageNote"
        Write-Warn2 "    обычно это NZL-Studio.exe: нет nzl\driver\kdmapper.exe."
        Write-Warn2 "    один раз: .\NZL.bat getkdmapper   (для оверлея он не нужен)"
        Write-Warn2 "    ctest зелёный, поэтому переносим собранные exe."
    } else {
        Write-Warn2 "    сборка упала (exit $buildExit) - архив с одним build-nzl не делать"
        $fail = 1
    }
}

# ---- 4. exe свежее исходников? ------------------------------------------
# Спрашивать имеет смысл только когда сборка реально дала эти exe: после
# упавшей сборки вопрос превращает "компиляция остановилась" в "этот exe
# устарел", то есть в вторую, постороннюю ошибку.
Write-Nzl "4/6 проверка, что exe собран из этих исходников"
$version = Join-Path $PSScriptRoot "NZL-Version.ps1"
if (-not $buildOk) {
    Write-Warn2 "    пропущено: сборка не дала exe, проверять нечего"
} elseif (Test-Path $version) {
    & powershell -NoProfile -ExecutionPolicy Bypass -File $version
    if ($LASTEXITCODE -ne 0) {
        Write-Warn2 "    exe старше исходников (или его нет) - запускать его нельзя."
        $fail = 1
    }
} else {
    Write-Warn2 "    нет tools\NZL-Version.ps1"
}

# ---- 5. архив ------------------------------------------------------------
Write-Nzl "5/6 переносимый архив"
if (-not $Out) { $Out = Join-Path $root "transfer" }
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$stamp = Get-Date -Format "yyyyMMdd-HHmmss"
$srcZip = Join-Path $Out "nzl-src-$sourceId-$stamp.zip"

# Всё, кроме того, что всё равно пересобирается или принадлежит машине.
$exclude = @(
    "build-nzl", ".git", "transfer", "nzl_dump", "nzl_info", "crash_info",
    "__pycache__", ".vs", "data"
)
$items = Get-ChildItem -Path $root -Force | Where-Object { $exclude -notcontains $_.Name }
if ($items.Count -eq 0) {
    Write-Warn2 "    нечего архивировать"
    $fail = 1
} else {
    try {
        Compress-Archive -Path $items.FullName -DestinationPath $srcZip -Force
        $len = (Get-Item $srcZip).Length
        Write-Ok "    $srcZip ($len байт, $(($items | Measure-Object).Count) элементов верхнего уровня)"
    } catch {
        Write-Warn2 "    Compress-Archive не смог: $($_.Exception.Message)"
        $fail = 1
    }
}

$binZip = $null
$binDir = Join-Path $root "build-nzl\Release"
if ((Test-Path $binDir) -and $buildOk -and $fail -eq 0) {
    $binZip = Join-Path $Out "nzl-bin-$sourceId-$stamp.zip"
    try {
        Compress-Archive -Path (Join-Path $binDir "*") -DestinationPath $binZip -Force
        Write-Ok "    $binZip ($((Get-Item $binZip).Length) байт) - готовые exe для ЭТОГО ПК"
    } catch {
        Write-Warn2 "    build-nzl не упакован: $($_.Exception.Message)"
        $binZip = $null
    }
}

# Манифест: по нему на другой стороне видно, ЧТО именно привезли.
$manifest = [ordered]@{
    tool          = "NZL Studio transfer"
    created_utc   = (Get-Date).ToUniversalTime().ToString("o")
    source_id     = $sourceId
    source_round  = $sourceRound
    folder        = $root
    git_branch    = $branch
    git_commit    = $commit
    git_remote    = $remote
    computer      = $env:COMPUTERNAME
    user          = $env:USERNAME
    src_archive   = if (Test-Path $srcZip) { Split-Path $srcZip -Leaf } else { $null }
    bin_archive   = if ($binZip) { Split-Path $binZip -Leaf } else { $null }
    build_ok      = $buildOk
    transfer_ok   = ($fail -eq 0)
    package_note  = $packageNote
}
$manifestPath = Join-Path $Out "transfer-manifest.json"
$manifest | ConvertTo-Json -Depth 4 | Set-Content -Path $manifestPath -Encoding UTF8
Write-Ok "    $manifestPath"

# ---- 6. скрипт восстановления на другом ПК ------------------------------
Write-Nzl "6/6 скрипт восстановления на другом ПК"
$restore = Join-Path $Out "RESTORE.ps1"
$restoreText = "
<#
NZL Studio - восстановление перенесённой сборки на ЭТОМ ПК.

Кладётся рядом с nzl-src-*.zip скриптом NZL-Transfer на машине-источнике.
Ничего не скачивает: работает офлайн, из архива.

  powershell -ExecutionPolicy Bypass -File .\RESTORE.ps1
  powershell -ExecutionPolicy Bypass -File .\RESTORE.ps1 -Target `"D:\NZL Rob run v3`"
#>
param(
    [string]`$Target = (Join-Path (Split-Path -Parent `$PSScriptRoot) `"NZL Rob run v3`"),
    [switch]`$Force
)
`$ErrorActionPreference = `"Stop`"
try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch {}
function Write-Nzl([string]`$m) { Write-Host `"[NZL] `$m`" -ForegroundColor Magenta }

`$here = if (`$PSScriptRoot) { `$PSScriptRoot } else { Split-Path -Parent `$MyInvocation.MyCommand.Path }
`$zip = Get-ChildItem -Path `$here -Filter `"nzl-src-*.zip`" | Sort-Object LastWriteTime -Descending | Select-Object -First 1
if (-not `$zip) { Write-Nzl `"нет nzl-src-*.zip рядом с этим скриптом`"; exit 2 }
Write-Nzl `"источник: `$(`$zip.FullName)`"
Write-Nzl `"цель:     `$Target`"

if ((Test-Path `$Target) -and -not `$Force) {
    `$existing = Get-ChildItem -Path `$Target -Force -ErrorAction SilentlyContinue
    if (`$existing.Count -gt 0) {
        Write-Nzl `"папка уже существует и не пуста - я её не трогаю.`"
        Write-Nzl `"укажи другую: -Target ```"D:\NZL Rob run v4```"   или -Force, чтобы перезаписать`"
        exit 3
    }
}
New-Item -ItemType Directory -Force -Path `$Target | Out-Null

`$tmp = Join-Path `$env:TEMP (`"nzl-restore-`" + [Guid]::NewGuid().ToString(`"N`"))
New-Item -ItemType Directory -Force -Path `$tmp | Out-Null
try {
    Expand-Archive -Path `$zip.FullName -DestinationPath `$tmp -Force
    # Внутри архива верхний каталог - имя проекта; его содержимое и переносим.
    `$top = Get-ChildItem -Path `$tmp -Directory | Select-Object -First 1
    `$src = if (`$top) { `$top.FullName } else { `$tmp }
    Get-ChildItem -Path `$src -Force | ForEach-Object {
        Copy-Item -Path `$_.FullName -Destination `$Target -Recurse -Force
    }
} finally {
    Remove-Item -Path `$tmp -Recurse -Force -ErrorAction SilentlyContinue
}

`$versionHeader = Join-Path `$Target `"nzl\include\nzl\nzl_version.h`"
if (-not (Test-Path `$versionHeader)) {
    Write-Nzl `"распаковалось, но nzl_version.h нет - архив битый, не запускай`"
    exit 4
}
`$id = `$null
foreach (`$line in Get-Content `$versionHeader) {
    if (`$line -match '^\s*#define\s+NZL_SOURCE_ID\s+`"([^`"]+)`"') { `$id = `$Matches[1] }
}
Write-Nzl `"распаковано в `$Target`"
Write-Nzl `"исходники: `$id`"
Write-Nzl `"дальше:`"
Write-Nzl `"  cd ```"`$Target```"`"
Write-Nzl `"  .\NZL.bat transfer   (отпечаток игры + сборка + проверка exe на ЭТОМ ПК)`"
Write-Nzl `"  .\NZL.bat load`"
Write-Nzl `"  .\NZL.bat play`"
exit 0
"
# UTF8 in PS 5.1 means BOM, which is what this repo requires for .ps1:
# without it the Cyrillic comments decode as cp1251 and the parser dies.
[IO.File]::WriteAllText($restore, $restoreText, (New-Object Text.UTF8Encoding($true)))
Write-Ok "    $restore"

Write-Nzl "готово."
if ($fail -eq 0) {
    Write-Ok "Перенос: скопируй папку $Out на другой ПК и запусти RESTORE.ps1 оттуда."
} else {
    Write-Warn2 "Перенос собран не полностью (см. предупреждения выше). Архив исходников"
    Write-Warn2 "переносить можно, но exe на другой стороне надо будет собрать заново."
}
exit $fail
