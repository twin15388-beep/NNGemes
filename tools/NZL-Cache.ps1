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

$key = Select-String -Path $found[0] -Pattern '^build_sha256=' | Select-Object -First 1
$chain = Select-String -Path $found[0] -Pattern '^chain_resolved=' | Select-Object -First 1
if ($key) { Write-Nzl "билд: $($key.Line)" }
if ($chain) { Write-Nzl "$($chain.Line)  (0x7F = все семь переходов подтверждены)" }
Write-Nzl "оверлей применяет файл только при совпадении ключа билда; причина отказа - в nzl_overlay.txt, строка [cache]"
