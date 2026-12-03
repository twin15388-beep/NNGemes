@echo off
REM Opens a PowerShell window already in the repo root (D:\NZL Rob run v2 on the owner build).
REM Double-click from Explorer instead of typing cd "D:\NZL Rob run v2" every time.
start "" powershell -NoExit -Command "Set-Location -LiteralPath '%~dp0'"
