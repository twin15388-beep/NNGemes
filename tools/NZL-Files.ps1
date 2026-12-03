<#
.SYNOPSIS
  Finds the files the NZL tools write, and shows the tail of the newest log.

.DESCRIPTION
  The overlay and the probe write their files next to the executable, with
  %LOCALAPPDATA%\NZL and %TEMP% as fallbacks. When a file "is not there", it is
  almost always one of: an old exe was run, the exe folder is read-only, or the
  file went to a fallback folder. This script searches all three places and
  prints what it found, newest first.

.EXAMPLE
  .\tools\NZL-Files.ps1

.EXAMPLE
  .\tools\NZL-Files.ps1 -Root 'D:\NZL Rob run' -Tail 80 -Open
#>
param(
  [string]$Root = 'D:\NZL Rob run',
  [int]$Tail = 40,
  [switch]$Open
)

$ErrorActionPreference = 'Stop'

$patterns = @('nzl_overlay.txt', 'nzl_probe*.txt', 'nzl_shot.bmp')
$folders = @(
  $Root,
  (Join-Path -Path $Root -ChildPath 'build-nzl\Release'),
  (Join-Path -Path $env:LOCALAPPDATA -ChildPath 'NZL'),
  $env:TEMP
)

$found = @()
foreach ($folder in $folders) {
  if ([string]::IsNullOrWhiteSpace($folder)) { continue }
  if (-not (Test-Path -LiteralPath $folder)) { continue }
  foreach ($pattern in $patterns) {
    $items = Get-ChildItem -LiteralPath $folder -Filter $pattern -Recurse -File -ErrorAction SilentlyContinue
    if ($items) { $found += $items }
  }
}

if ($found.Count -eq 0) {
  Write-Host 'Nothing found. Most likely causes:' -ForegroundColor Yellow
  Write-Host '  1) the exe that ran was not rebuilt after the update - run: .\NZL.bat update -Apply ; .\NZL.bat build'
  Write-Host '  2) the overlay crashed before it could open the log - start it from PowerShell so the console stays open:'
  Write-Host '     cd "D:\NZL Rob run\build-nzl\Release" ; .\nzl_overlay.exe'
  Write-Host '  3) the probe was run from a folder that no longer exists'
  exit 1
}

$found |
  Sort-Object -Property LastWriteTime -Descending |
  Select-Object -First 15 FullName, Length, LastWriteTime |
  Format-Table -AutoSize |
  Out-String -Width 200 |
  Write-Host

$newest = $found | Sort-Object -Property LastWriteTime -Descending | Select-Object -First 1
Write-Host ('newest: ' + $newest.FullName + '  (' + $newest.LastWriteTime + ')') -ForegroundColor Green

$newestLog = $found |
  Where-Object { $_.Name -like 'nzl_overlay.txt' -or $_.Name -like 'nzl_probe*.txt' } |
  Sort-Object -Property LastWriteTime -Descending |
  Select-Object -First 1

if ($newestLog -and $Tail -gt 0) {
  Write-Host ''
  Write-Host ('--- last ' + $Tail + ' lines of ' + $newestLog.FullName + ' ---') -ForegroundColor Cyan
  Get-Content -LiteralPath $newestLog.FullName -Tail $Tail
}

if ($Open -and $newest.DirectoryName) {
  Invoke-Item -LiteralPath $newest.DirectoryName
}

Write-Host ''
Write-Host 'To send the log: ' -NoNewline
Write-Host ('Compress-Archive -LiteralPath ''' + $newest.FullName + ''' -DestinationPath "$env:USERPROFILE\Desktop\nzl-files.zip" -Force')
