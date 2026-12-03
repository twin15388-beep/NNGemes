<#
NZL Studio - "игра обновилась, почини и собери" одной командой.

Что делает:
  1. git pull --ff-only (если репозиторий в git и есть upstream);
  2. полная сборка: драйвер + приложения + host-тесты (NZL-BuildAll.ps1);
  3. если игра запущена и драйвер загружен - probe;
  4. вытаскивает из nzl_probe.txt строки [il2cpp] / [field] / [chain]
     в файл nzl_paste.txt и печатает их.

Это и есть "фикс после апдейта": смещения классов и полей не вписываются
руками, они измеряются из самого GameAssembly, а этот файл - одна страница,
которую достаточно прислать, чтобы вписать новые значения в game_profile.h.

Использование (PowerShell от администратора, из папки проекта):
  .\NZL.bat fix
#>
$ErrorActionPreference = "Continue"
try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch {}
function Write-Nzl([string]$m) { Write-Host "[NZL] $m" -ForegroundColor Magenta }

$root = Split-Path $PSScriptRoot -Parent
Set-Location $root
Write-Nzl "Project: $root"
$exit = 0

# 1. update -------------------------------------------------------------
if (Test-Path (Join-Path $root ".git")) {
    $git = Get-Command git -ErrorAction SilentlyContinue
    if ($git) {
        Write-Nzl "1/4 git pull --ff-only"
        & $git.Source -C $root pull --ff-only 2>&1 | ForEach-Object { Write-Host "  $_" }
        if ($LASTEXITCODE -ne 0) {
            Write-Nzl "pull failed (local changes or no upstream) - continuing with the working copy"
        }
    } else {
        Write-Nzl "git not found - skipping the update, building the working copy"
    }
} else {
    Write-Nzl "not a git checkout - skipping the update"
}

# 2. build --------------------------------------------------------------
Write-Nzl "2/4 build (driver + apps + tests)"
$buildScript = Join-Path $root "tools\NZL-BuildAll.ps1"
if (-not (Test-Path $buildScript)) {
    Write-Nzl "FAIL: $buildScript not found"
    exit 3
}
& powershell -NoProfile -ExecutionPolicy Bypass -File $buildScript
$buildExit = $LASTEXITCODE
Write-Nzl "build exit=$buildExit"
if ($buildExit -ne 0) {
    Write-Nzl "build failed - send driver_build.log and the CMake output above"
    exit $buildExit
}

# 2b. proof of provenance ------------------------------------------------
# A log line only means something when the exe that printed it came from this
# source. On 2026-12-01 the owner's overlay printed lines that exist nowhere in
# this repository, and every fix written here was being tested against a binary
# nobody could name.
$versionScript = Join-Path $root "tools\NZL-Version.ps1"
if (Test-Path $versionScript) {
    & powershell -NoProfile -ExecutionPolicy Bypass -File $versionScript
    if ($LASTEXITCODE -ne 0) {
        Write-Nzl "ВНИМАНИЕ: exe в build-nzl\Release не свежее исходников - строки из его лога не доказывают ничего"
    }
}

# 3. probe --------------------------------------------------------------
$reg = "HKLM:\SYSTEM\NaCoreFilter"
$game = Get-Process "ROB RUN" -ErrorAction SilentlyContinue
$probeExe = Join-Path $root "build-nzl\Release\nzl_probe.exe"
if (-not (Test-Path $reg)) {
    Write-Nzl "3/4 probe skipped: драйвер не загружен (HKLM\SYSTEM\NaCoreFilter нет)."
    Write-Nzl "    загрузи: .\NZL.bat load   (драйвер не выживает перезагрузку), потом повтори fix"
} elseif (-not $game) {
    Write-Nzl "3/4 probe skipped: игра не запущена (нужен живой процесс в матче)."
} elseif (-not (Test-Path $probeExe)) {
    Write-Nzl "3/4 probe skipped: $probeExe не собран"
} else {
    Write-Nzl "3/4 probe (pid=$($game.Id))"
    $probeDir = Split-Path $probeExe -Parent
    Push-Location $probeDir
    try { & $probeExe; $probeExit = $LASTEXITCODE } finally { Pop-Location }
    Write-Nzl "probe exit=$probeExit"
    if ($probeExit -ne 0) { $exit = $probeExit }
}

# 3b. measured profile ---------------------------------------------------
# The point of the whole run: the numbers the probe measured are saved next to
# the exe and the overlay applies them on its next start by itself.
$cacheFiles = @(
    (Join-Path $root "build-nzl\Release\nzl_profile_cache.ini"),
    (Join-Path $root "nzl_profile_cache.ini"),
    (Join-Path $env:LOCALAPPDATA "NZL\nzl_profile_cache.ini")
)
$cachePath = $null
foreach ($candidate in $cacheFiles) {
    if (Test-Path $candidate) { $cachePath = $candidate; break }
}
if ($cachePath) {
    Write-Nzl "профиль билда сохранён: $cachePath"
    Get-Content $cachePath | Where-Object { $_ -match '^(build_size|build_timestamp|chain_resolved|flags)' } |
        ForEach-Object { Write-Nzl "    $_" }
} else {
    Write-Nzl "профиль билда НЕ сохранён: probe не дошёл до FieldInfo/chain (см. nzl_paste.txt)"
}

# 4. paste --------------------------------------------------------------
Write-Nzl "4/4 собираю диагностику в nzl_paste.txt"
$sources = @(
    (Join-Path $root "build-nzl\Release\nzl_probe.txt"),
    (Join-Path $root "build-nzl\Release\nzl_overlay.txt"),
    (Join-Path $root "nzl_probe.txt"),
    (Join-Path $root "nzl_overlay.txt")
)
$patterns = @("^\[il2cpp\]", "^\[field\]", "^\[chain\]", "^\[profile\]", "^\[klass\]",
              "^\[cache\]", "^\[probe\] RESULT", "^\[root\]", "^\[bench\]", "^\[classes\]")
$out = Join-Path $root "nzl_paste.txt"
$lines = New-Object System.Collections.Generic.List[string]
foreach ($src in $sources) {
    if (-not (Test-Path $src)) { continue }
    $lines.Add("# " + $src)
    foreach ($line in (Get-Content $src)) {
        foreach ($p in $patterns) {
            if ($line -match $p) { $lines.Add($line); break }
        }
    }
}
$lines | Set-Content -Path $out -Encoding UTF8
if ((Get-Item $out).Length -le 64) {
    Write-Nzl "в логах нет ни одной диагностической строки - probe не запускался"
} else {
    Write-Nzl "готово: $out"
    Get-Content $out | ForEach-Object { Write-Host $_ }
    if ($cachePath) {
        Write-Nzl "nzl_overlay.exe применит этот профиль сам - перезапусти оверлей, ничего присылать не надо."
    } else {
        Write-Nzl "профиль не сохранён, поэтому нужен этот файл: $out"
    }
}
exit $exit
