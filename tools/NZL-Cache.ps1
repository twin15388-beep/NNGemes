<#
.SYNOPSIS
    NZL Studio - what the measured build profile says, and how to drop it.

.DESCRIPTION
    After a game patch the numbers that matter (class slot RVAs, Il2CppClass::name,
    the FieldInfo layout, the seven chain offsets) are measured at runtime and
    saved as nzl_profile_cache.ini. This command shows that file and refuses to
    pretend it was applied when it is not there.

    .\NZL.bat cache            show every cache file and its contents
    .\NZL.bat cache -Reset     delete them, so the next probe measures from scratch
#>
param([switch]$Reset)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$candidates = @(
    (Join-Path $root "build-nzl\Release\nzl_profile_cache.ini"),
    (Join-Path $root "nzl_profile_cache.ini"),
    (Join-Path (Join-Path $env:LOCALAPPDATA "NZL") "nzl_profile_cache.ini"),
    (Join-Path $env:TEMP "nzl_profile_cache.ini")
)

function Write-Nzl([string]$text) { Write-Host "[NZL] $text" }

$found = @()
foreach ($path in $candidates) {
    if (Test-Path $path) { $found += $path }
}

if ($Reset) {
    if (-not $found) { Write-Nzl "кэша нет - удалять нечего"; exit 0 }
    foreach ($path in $found) {
        Remove-Item $path -Force
        Write-Nzl "удалён: $path"
    }
    Write-Nzl "следующий probe измерит билд заново; оверлей без кэша тоже меряет сам"
    exit 0
}

if (-not $found) {
    Write-Nzl "nzl_profile_cache.ini не найден."
    Write-Nzl "    это значит: ни probe, ни оверлей ещё не дошли до измерения на этом билде."
    Write-Nzl "    порядок: .\NZL.bat load  ->  запустить игру и войти в матч  ->  .\NZL.bat fix"
    exit 1
}

foreach ($path in $found) {
    $item = Get-Item $path
    Write-Nzl "$path  ($($item.Length) байт, изменён $($item.LastWriteTime))"
    Get-Content $path | ForEach-Object { Write-Host "    $_" }
}

$buildSize = $null
$buildStamp = $null
$buildSha = $null
foreach ($line in Get-Content $found[0]) {
    if ($line -match '^build_size=(0x[0-9A-Fa-f]+)') { $buildSize = [Convert]::ToUInt64($Matches[1], 16) }
    if ($line -match '^build_timestamp=(0x[0-9A-Fa-f]+)') { $buildStamp = [Convert]::ToUInt32($Matches[1], 16) }
    if ($line -match '^build_sha256=(\S*)') { $buildSha = $Matches[1] }
}
$chain = Select-String -Path $found[0] -Pattern '^chain_resolved=' | Select-Object -First 1
if ($buildSize) { Write-Nzl "ключ кэша: размер $buildSize" }
if ($buildStamp) { Write-Nzl "ключ кэша: PE TimeDateStamp 0x{0:X8} ($([DateTimeOffset]::FromUnixTimeSeconds($buildStamp)).UtcDateTime UTC)" -f $buildStamp }
if ($buildSha) {
    Write-Nzl "ключ кэша: sha256 $buildSha"
} else {
    # This is the ready-made fingerprint for .\NZL.bat repin, and it is also the
    # symptom of the old bug: a cache with no sha means the file was never hashed.
    Write-Nzl "ВНИМАНИЕ: в кэше нет sha256 - этот файл собран старой сборкой, где проверка"
    Write-Nzl "          отпечатка возвращалась ДО хэширования. .\NZL.bat fix перезапишет кэш."
}
if ($chain) { Write-Nzl "$($chain.Line)  (0x7F = все семь переходов подтверждены)" }
Write-Nzl "готовые строки для game_profile.h (gameassembly_file_size / gameassembly_sha256):"
if ($buildSize) { Write-Host "      $buildSize," }
if ($buildSha) { Write-Host "      `"$buildSha`"," }
Write-Nzl "оверлей применяет файл только при совпадении ключа билда; причина отказа - в nzl_overlay.txt, строка [cache]"
