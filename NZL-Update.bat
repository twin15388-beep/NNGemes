@echo off
REM Full cycle for the owner: cd to the repo, pull the current branch, rebuild,
REM stop any stale overlay, then start it. Double-click or run from anywhere.
cd /d "%~dp0"

set "BRANCH=arena/15d391fe-nngemes"

echo [NZL] git fetch origin
git fetch origin || exit /b 1
echo [NZL] git pull origin %BRANCH%
git pull origin %BRANCH% || exit /b 1

echo [NZL] stopping any running overlay
taskkill /IM nzl_overlay.exe /F >nul 2>&1

echo [NZL] build
powershell -ExecutionPolicy Bypass -File "%~dp0tools\NZL-BuildAll.ps1" || exit /b 1

echo [NZL] starting overlay
start "" "%~dp0build-nzl\Release\nzl_overlay.exe"
