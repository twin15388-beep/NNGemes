@echo off
chcp 65001 >nul
title NZL Studio - menu
setlocal EnableExtensions DisableDelayedExpansion
set "ROOT=%~dp0"
cd /d "%ROOT%"

rem --- the driver needs administrator rights, so ask once, up front ---
net session >nul 2>&1
if errorlevel 1 (
    echo [NZL] Requesting administrator rights...
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b
)

:menu
cls
echo.
echo   NZL Studio
echo   ---------------------------------------------------------------
reg query "HKLM\SYSTEM\NaCoreFilter" /v Key >nul 2>&1
if errorlevel 1 (echo     driver:  NOT loaded) else (echo     driver:  loaded)
tasklist /FI "IMAGENAME eq ROB RUN.exe" /NH 2>nul | find /I "ROB RUN.exe" >nul
if errorlevel 1 (echo     game:    closed) else (echo     game:    running)
if exist "build-nzl\Release\nzl_overlay.exe" (echo     overlay: built) else (echo     overlay: NOT built - option 4)
if exist "NZL-Studio.exe" (echo     one file: NZL-Studio.exe ready) else (echo     one file: not built - option 5)
echo   ---------------------------------------------------------------
echo     1  PLAY - open the game through Steam and start the overlay
echo     2  Overlay only (game already running)
echo     3  Load the driver (game must be CLOSED)
echo     4  Build everything (driver + apps + tests)
echo     5  Build the one file for another PC (NZL-Studio.exe)
echo     6  Doctor - environment check
echo     7  Report - full report
echo     8  Collect - files to send
echo     9  Update - pull the repository
echo    10  Fix - the game updated (pull + build + probe + store the profile)
echo    11  Cache - what the measured profile says
echo    12  Version - which source the exe was built from
echo    13  Drop - copy the logs into the synced folder
echo     0  Exit
echo.
set "PICK="
set /p "PICK=  Choice: "
if not defined PICK goto menu

if "%PICK%"=="1" goto play
if "%PICK%"=="2" goto overlay
if "%PICK%"=="3" goto load
if "%PICK%"=="4" goto build
if "%PICK%"=="5" goto onefile
if "%PICK%"=="6" goto doctor
if "%PICK%"=="7" goto report
if "%PICK%"=="8" goto collect
if "%PICK%"=="9" goto update
if "%PICK%"=="10" goto fix
if "%PICK%"=="11" goto cache
if "%PICK%"=="12" goto version
if "%PICK%"=="13" goto drop
if "%PICK%"=="0" goto done
echo   Unknown choice: %PICK%
timeout /t 2 /nobreak >nul
goto menu

:play
echo.
echo   [1] PLAY
call "%~dp0NZL.bat" load
if errorlevel 8 (
    echo.
    echo   Driver load refused: a manually mapped copy is probably still there.
    echo   Reboot Windows, then run this menu again.
    pause
    goto menu
)
call "%~dp0NZL.bat" play
echo.
pause
goto menu

:overlay
echo.
call "%~dp0NZL.bat" overlay
echo.
pause
goto menu

:load
echo.
call "%~dp0NZL.bat" load
echo.
pause
goto menu

:build
echo.
call "%~dp0NZL.bat" build
echo.
pause
goto menu

:onefile
echo.
call "%~dp0NZL.bat" one
echo.
pause
goto menu

:doctor
echo.
call "%~dp0NZL.bat" doctor
echo.
pause
goto menu

:report
echo.
call "%~dp0NZL.bat" report
echo.
pause
goto menu

:collect
echo.
call "%~dp0NZL.bat" collect
echo.
pause
goto menu

:update
echo.
call "%~dp0NZL.bat" update -Apply
echo.
pause
goto menu

:fix
echo.
call "%~dp0NZL.bat" fix
echo.
pause
goto menu

:cache
echo.
call "%~dp0NZL.bat" cache
echo.
pause
goto menu

:version
echo.
call "%~dp0NZL.bat" version
echo.
pause
goto menu

:drop
echo.
call "%~dp0NZL.bat" drop
echo.
pause
goto menu

:done
endlocal
exit /b 0
