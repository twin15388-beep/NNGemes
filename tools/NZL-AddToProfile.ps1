# Adds the repo root to the PowerShell profile so every new window starts there.
# Safe to re-run: the line is added only if it is missing.
# Usage:  powershell -ExecutionPolicy Bypass -File tools\NZL-AddToProfile.ps1
$repo = Split-Path -Parent $PSScriptRoot
$line = "Set-Location -LiteralPath '$repo'"

if (-not (Test-Path $PROFILE)) {
    New-Item -Path $PROFILE -ItemType File -Force | Out-Null
    Write-Host "created profile: $PROFILE"
}

$existing = Get-Content -LiteralPath $PROFILE -Raw -ErrorAction SilentlyContinue
if ($existing -and $existing.Contains($repo)) {
    Write-Host "profile already points at $repo - nothing to do"
    exit 0
}

Add-Content -LiteralPath $PROFILE -Value "`n# NZL Rob run v2`n$line"
Write-Host "added to $PROFILE :"
Write-Host "  $line"
Write-Host "New PowerShell windows will start in $repo"
