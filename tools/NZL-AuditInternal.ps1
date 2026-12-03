<#
NZL Studio - аудит internal-бинарника без запуска (Windows, PowerShell).
Читает PE заголовок, секции, imports/exports (через .NET PE парсер без внешних зависимостей),
строки (ASCII/UTF-16, первые 200), SHA-256 и размеры. Ничего не запускает.
Использование:
  powershell -ExecutionPolicy Bypass -File tools\NZL-AuditInternal.ps1 -Dll "D:\NZL Rob run v2\RobRunInternal.dll"
  powershell -ExecutionPolicy Bypass -File tools\NZL-AuditInternal.ps1 -Dll "D:\NZL Rob run v2\builds\orelia-ioctl.sys"
#>
param(
    [string]$Dll = "",
    [string]$Out = ""
)
$ErrorActionPreference = "Continue"
try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch {}
function Write-Nzl([string]$m) { Write-Host "[NZL-AUDIT] $m" -ForegroundColor Magenta }
if ($Dll -eq "") { Write-Nzl "FAIL: укажи -Dll путь к файлу"; exit 2 }
if (-not (Test-Path -LiteralPath $Dll)) { Write-Nzl "FAIL: файл не найден: $Dll"; exit 3 }
$full = (Get-Item -LiteralPath $Dll).FullName
$info = Get-Item -LiteralPath $Dll
Write-Nzl "File: $full"
Write-Nzl "Size: $($info.Length) bytes"
$hash = Get-FileHash -LiteralPath $full -Algorithm SHA256
Write-Nzl "SHA256: $($hash.Hash)"
$bytes = [IO.File]::ReadAllBytes($full)
if ($bytes.Length -lt 64 -or $bytes[0] -ne 0x4D -or $bytes[1] -ne 0x5A) {
    Write-Nzl "FAIL: не PE (нет MZ)"
    exit 4
}
function U16([int]$o) { return [BitConverter]::ToUInt16($bytes, $o) }
function U32([int]$o) { return [BitConverter]::ToUInt32($bytes, $o) }
function U64([int]$o) { return [BitConverter]::ToUInt64($bytes, $o) }
$peOff = U32 0x3C
if ($peOff -le 0 -or $peOff + 24 -ge $bytes.Length) { Write-Nzl "FAIL: битый PE offset"; exit 5 }
$sig = [Text.Encoding]::ASCII.GetString($bytes, $peOff, 4)
Write-Nzl "PE sig: $sig (off 0x$($peOff.ToString('X')))"
$machine = U16 ($peOff + 4)
$numSec = U16 ($peOff + 6)
$timeStamp = U32 ($peOff + 8)
$optSize = U16 ($peOff + 20)
$optOff = $peOff + 24
$magic = U16 $optOff
$is64 = ($magic -eq 0x20b)
Write-Nzl "Machine: 0x$($machine.ToString('X4')) NumSections: $numSec TimeDateStamp: $timeStamp (0x$($timeStamp.ToString('X8'))) OptMagic: 0x$($magic.ToString('X4')) Is64: $is64"
$secOff = $optOff + $optSize
Write-Nzl "Sections:"
for ($i = 0; $i -lt $numSec; $i++) {
    $o = $secOff + $i * 40
    if ($o + 40 -gt $bytes.Length) { break }
    $name = [Text.Encoding]::ASCII.GetString($bytes, $o, 8).Trim([char]0)
    $vSize = U32 ($o + 8); $vAddr = U32 ($o + 12); $rawSize = U32 ($o + 16); $rawPtr = U32 ($o + 20)
    Write-Nzl "  $name VSize=0x$($vSize.ToString('X')) VAddr=0x$($vAddr.ToString('X')) RawSize=0x$($rawSize.ToString('X')) RawPtr=0x$($rawPtr.ToString('X'))"
}
# Data directories: import (1), export (0) - offset depends on PE32/PE32+
$ddOff = if ($is64) { $optOff + 112 } else { $optOff + 96 }
$expRva = U32 $ddOff; $expSize = U32 ($ddOff + 4)
$impRva = U32 ($ddOff + 8); $impSize = U32 ($ddOff + 12)
Write-Nzl "Export RVA=0x$($expRva.ToString('X')) Size=$expSize Import RVA=0x$($impRva.ToString('X')) Size=$impSize"
function RvaToOff([uint32]$rva) {
    for ($i = 0; $i -lt $numSec; $i++) {
        $o = $secOff + $i * 40
        $vSize = U32 ($o + 8); $vAddr = U32 ($o + 12); $rawSize = U32 ($o + 16); $rawPtr = U32 ($o + 20)
        $span = [Math]::Max($vSize, $rawSize)
        if ($rva -ge $vAddr -and $rva -lt ($vAddr + $span)) { return [int]($rawPtr + ($rva - $vAddr)) }
    }
    return -1
}
function CStr([int]$off) {
    if ($off -lt 0 -or $off -ge $bytes.Length) { return "" }
    $end = $off
    while ($end -lt $bytes.Length -and $bytes[$end] -ne 0) { $end++ }
    return [Text.Encoding]::ASCII.GetString($bytes, $off, ($end - $off))
}
if ($impRva -ne 0) {
    $impOff = RvaToOff $impRva
    Write-Nzl "Imports:"
    $idx = 0
    while ($impOff -ge 0 -and ($impOff + $idx * 20 + 20) -le $bytes.Length -and $idx -lt 64) {
        $o = $impOff + $idx * 20
        $ilt = U32 $o; $ts = U32 ($o + 4); $fwd = U32 ($o + 8); $nameRva = U32 ($o + 12); $iat = U32 ($o + 16)
        if ($ilt -eq 0 -and $ts -eq 0 -and $fwd -eq 0 -and $nameRva -eq 0 -and $iat -eq 0) { break }
        $nameOff = RvaToOff $nameRva
        $dllName = if ($nameOff -ge 0) { CStr $nameOff } else { "<bad rva>" }
        Write-Nzl "  $dllName"
        $idx++
    }
}
if ($expRva -ne 0) {
    $expOff = RvaToOff $expRva
    if ($expOff -ge 0) {
        $numNames = U32 ($expOff + 24)
        $addrNames = U32 ($expOff + 32)
        Write-Nzl "Exports: numNames=$numNames"
        $namesOff = RvaToOff $addrNames
        $shown = 0
        for ($i = 0; $i -lt $numNames -and $shown -lt 64; $i++) {
            $rva = U32 ($namesOff + $i * 4)
            $no = RvaToOff $rva
            if ($no -ge 0) { Write-Nzl "  $(CStr $no)"; $shown++ }
        }
    }
} else {
    Write-Nzl "Exports: none"
}
# Strings: ASCII >=4, first 200, filter interesting
Write-Nzl "Strings (ASCII, first 200, len>=4):"
$cur = ""
$count = 0
for ($i = 0; $i -lt $bytes.Length -and $count -lt 200; $i++) {
    $b = $bytes[$i]
    if ($b -ge 32 -and $b -le 126) { $cur += [char]$b }
    else {
        if ($cur.Length -ge 4) {
            if ($cur -match "Present|SwapChain|D3D|ImGui|GameAssembly|Unity|il2cpp|EAC|EasyAntiCheat|OBS|graphics-hook|RobRun|NZL|INSERT|ESP|AIM|Radar") {
                Write-Nzl "  $cur"
                $count++
            }
        }
        $cur = ""
    }
}
if ($count -eq 0) { Write-Nzl "  (no interesting strings in first pass)" }
Write-Nzl "Audit done. Nothing was executed."
if ($Out -ne "") { Write-Nzl "Note: output above is the audit; copy it to a file if needed: *> '$Out'" }
exit 0
