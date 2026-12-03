<#
NZL Studio - ONE-FILE builder.

Produces a single NZL-Studio.exe in the project root. NZL-Package appends an
archive (driver.sys, kdmapper.exe, nzl_overlay.exe, default settings) to the
native launcher src/nzl_launcher.cpp, so the recipient gets one executable:

  - it asks for administrator rights itself,
  - unpacks to %LOCALAPPDATA%\NZL-Studio (settings are never overwritten) and every
    unpacked file is checked on disk, because antivirus deletes driver.sys,
  - adds the install folder to the Defender exclusions by itself,
  - switches kernel memory dumps on by itself,
  - when memory integrity (HVCI) is on, offers to switch it off and restart,
  - maps the driver with kdmapper only if it is not already loaded,
  - opens the game through Steam on Enter, waits for it, starts the overlay.

Nothing has to be configured by hand: on a fresh PC the recipient double-clicks
this file and answers at most two questions (plus one restart if HVCI was on).

The previous .bat package embedded the same files as base64 and unpacked them with
a PowerShell one-liner; that is what kept failing on other machines (code pages,
antivirus heuristics on a multi-megabyte .bat, cmd line limits). A native exe has
none of those problems.

Usage: powershell -ExecutionPolicy Bypass -File tools\NZL-Package.ps1
#>
$ErrorActionPreference = "Continue"
try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch {}
function Write-Nzl([string]$m) { Write-Host "[NZL] $m" -ForegroundColor Magenta }

$root = Split-Path $PSScriptRoot -Parent
Set-Location $root

$files = [ordered]@{
    "driver.sys"      = "nzl\driver\driver.sys"
    "kdmapper.exe"    = "nzl\driver\kdmapper.exe"
    "nzl_overlay.exe" = "build-nzl\Release\nzl_overlay.exe"
}
foreach ($name in $files.Keys) {
    if (-not (Test-Path $files[$name])) {
        Write-Nzl "FAIL: missing $($files[$name])"
        if ($name -eq "kdmapper.exe") {
            Write-Nzl "Get the mapper once:  .\NZL.bat getkdmapper"
        } else {
            Write-Nzl "Build first:  .\NZL.bat build"
        }
        exit 2
    }
}

# 1. The launcher. Built from src/nzl_launcher.cpp by the same CMake project as
# the rest, so the recipient's exe is exactly the code in this repository.
# Always rebuilt, not only when missing: packaging yesterday's launcher is how a
# fix ends up "in the repository" but not in the file the owner runs.
$launcherSource = Join-Path $root "nzl\src\nzl_launcher.cpp"
$cmake = Get-Command cmake -ErrorAction SilentlyContinue
if ($cmake -and (Test-Path "build-nzl\CMakeCache.txt")) {
    Write-Nzl "Building the launcher (nzl_launcher)..."
    & $cmake.Source --build build-nzl --config Release --target nzl_launcher | Out-Null
}
$launcher = $null
foreach ($candidate in @("build-nzl\Release\nzl_launcher.exe", "build-nzl\nzl_launcher.exe")) {
    if (Test-Path $candidate) { $launcher = (Resolve-Path $candidate).Path; break }
}
if (-not $launcher) {
    Write-Nzl "FAIL: nzl_launcher.exe is not built."
    Write-Nzl "Run:  cmake --build build-nzl --config Release --target nzl_launcher"
    exit 3
}
if ((Test-Path $launcherSource) -and
    ((Get-Item $launcher).LastWriteTime -lt (Get-Item $launcherSource).LastWriteTime)) {
    Write-Nzl "FAIL: nzl_launcher.exe is older than nzl_launcher.cpp - the package would not carry the current launcher."
    Write-Nzl "Rebuild it:  cmake --build build-nzl --config Release --target nzl_launcher"
    exit 3
}
Write-Nzl "Launcher: $launcher"

# 2. The payload, in the layout nzl_launcher.cpp reads:
#    u32 name_len, name, u64 data_len, data ... then u64 size, then "NZLPAK1\0".
$settingsDefault = @"
# NZL defaults installed by the one-file package.
# Box height and shoulder width were measured from a screenshot of the game:
# the model position is the feet point, the top of the head is 2.02 above it.
head_height=2.02
foot_offset=0
shoulder_half=0.26
fov_mode=1
settings_rev=3
"@
$tempSettings = Join-Path $env:TEMP "nzl_settings.default.ini"
[IO.File]::WriteAllText($tempSettings, $settingsDefault, [Text.Encoding]::UTF8)

$payloadFiles = [ordered]@{
    "driver.sys"              = $files["driver.sys"]
    "kdmapper.exe"            = $files["kdmapper.exe"]
    "nzl_overlay.exe"         = $files["nzl_overlay.exe"]
    "nzl_settings.default.ini" = $tempSettings
}

# Any runtime DLL the compiler left next to the overlay has to travel with it.
# The build links statically (MSVC /MT, gcc -static) so there should be none, but
# a missing DLL is exactly the silent "works on my machine" failure that this
# package exists to prevent - so if one appears, it is packed.
$overlayDir = Split-Path $files["nzl_overlay.exe"] -Parent
if ($overlayDir -and (Test-Path $overlayDir)) {
    foreach ($dll in @(Get-ChildItem (Join-Path $overlayDir "*.dll") -ErrorAction SilentlyContinue)) {
        $payloadFiles[$dll.Name] = $dll.FullName
        Write-Nzl "  runtime DLL found next to the overlay, packing it: $($dll.Name)"
    }
}

$memory = New-Object System.IO.MemoryStream
$writer = New-Object System.IO.BinaryWriter($memory)
$total = 0
foreach ($name in $payloadFiles.Keys) {
    $path = $payloadFiles[$name]
    if (-not [IO.Path]::IsPathRooted($path)) { $path = Join-Path $root $path }
    $bytes = [IO.File]::ReadAllBytes($path)
    $nameBytes = [Text.Encoding]::UTF8.GetBytes($name)
    $writer.Write([uint32]$nameBytes.Length)
    $writer.Write($nameBytes)
    $writer.Write([uint64]$bytes.Length)
    $writer.Write($bytes)
    $total += $bytes.Length
    Write-Nzl ("  {0,-26} {1,10:N0} bytes" -f $name, $bytes.Length)
}
$writer.Flush()
$payload = $memory.ToArray()

# 3. launcher.exe + payload + trailer
$out = Join-Path $root "NZL-Studio.exe"
if (Test-Path $out) { Remove-Item $out -Force }
$target = New-Object System.IO.FileStream($out, [IO.FileMode]::Create)
try {
    $launcherBytes = [IO.File]::ReadAllBytes($launcher)
    $target.Write($launcherBytes, 0, $launcherBytes.Length)
    $target.Write($payload, 0, $payload.Length)
    $trailerWriter = New-Object System.IO.BinaryWriter($target)
    $trailerWriter.Write([uint64]$payload.Length)
    $trailerWriter.Write([Text.Encoding]::ASCII.GetBytes("NZLPAK1"))
    $trailerWriter.Write([byte]0)
    $trailerWriter.Flush()
} finally {
    $target.Dispose()
}

# 4. Verify the way the launcher reads it: trailer, size, magic.
$check = [IO.File]::ReadAllBytes($out)
$size = $check.Length
$ok = $false
if ($size -gt 32) {
    $magic = [Text.Encoding]::ASCII.GetString($check, $size - 8, 7)
    $declared = [BitConverter]::ToUInt64($check, $size - 16)
    $ok = ($magic -eq "NZLPAK1") -and ($declared -eq [uint64]$payload.Length)
}
if (-not $ok) {
    Write-Nzl "FAIL: the built file does not carry a valid payload."
    exit 4
}

# Retired artefacts. The base64 .bat self-extractor and a zip of it are what get
# launched by mistake when they are still lying next to the exe.
foreach ($stale in @("NZL-Studio.bat", "NZL-Studio.zip")) {
    $stalePath = Join-Path $root $stale
    if (Test-Path $stalePath) {
        Remove-Item $stalePath -Force -ErrorAction SilentlyContinue
        Write-Nzl "Removed the retired ${stale}: NZL-Studio.exe replaces it."
    }
}

$mb = [math]::Round((Get-Item $out).Length / 1MB, 2)
$shaShort = ""
try { $shaShort = (git -C $root rev-parse --short HEAD 2>$null) } catch {}
Write-Nzl ("Payload: {0:N0} bytes in {1} files" -f $total, $payloadFiles.Count)
Write-Nzl "ONE FILE ready: $out ($mb MB)"
if ($shaShort) { Write-Nzl "Built from commit $shaShort." }
Write-Nzl "Send ONLY this .exe. The recipient double-clicks it: UAC, unpack, driver, game, overlay."
exit 0
