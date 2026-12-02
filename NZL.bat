@echo off
rem ===========================================================================
rem  NZL Studio - dispatcher. Works from ANY directory, including the
rem  C:\Windows\system32 that a fresh elevated PowerShell starts in.
rem
rem  Usage, PowerShell, from the project folder:
rem    cd "D:\NZL Rob run"
rem    .\NZL.bat doctor       preflight: driver, game, build, crash dump
rem    .\NZL.bat overlay      ESP (INSERT = menu, END = exit)
rem    .\NZL.bat probe        transport + chain, game must be in a match
rem    .\NZL.bat report       full report, zipped, copied to Dropbox
rem    .\NZL.bat build        driver + apps + host tests
rem    .\NZL.bat load         map the driver, before starting the game
rem    .\NZL.bat crash        BSOD dumps and bugcheck codes
rem    .\NZL.bat clean        clean the working folder (dry run by default)
rem    .\NZL.bat update       pull the repo when "local changes" blocks it
rem    .\NZL.bat fix          game updated: pull + build + probe + store the profile
rem    .\NZL.bat cache        what the measured build profile says (-Reset: drop it)
rem    .\NZL.bat version      which source the exe was built from (stale-exe check)
rem    .\NZL.bat drop         copy the logs into the synced folder (no pasting)
rem    .\NZL.bat transfer     carry this build to another PC (source + exe + RESTORE.ps1)
rem  From any folder: PowerShell needs '& "D:\NZL Rob run\NZL.bat" overlay',
rem  cmd.exe is happy with the bare quoted path.
rem
rem    .\NZL.bat play         open the game through Steam, then the overlay
rem    .\NZL.bat one          build the single shareable file (NZL-Studio.bat)
rem    NZL-START.bat           the same as NZL-MENU.bat: an interactive menu
rem
rem  Tools: doctor overlay probe report build load crash dump package collect analyze update fix clean cache
rem  Everything runs as tools\NZL-<name>.ps1 next to this file (so 'doctor'
rem  runs tools\NZL-Doctor.ps1). Extra
rem  arguments are passed through: NZL.bat report -NoZip
rem ===========================================================================
setlocal
set "ROOT=%~dp0"
set "TOOL=%~1"

if "%TOOL%"=="" goto usage
if /i "%TOOL%"=="help" goto usage
if /i "%TOOL%"=="?" goto usage

set "PS1=%ROOT%tools\NZL-%TOOL%.ps1"
rem Verb -> script aliases. Verbs are what a human types; several scripts are
rem named after what they do rather than after the verb, and 'build' used to
rem look for tools\NZL-build.ps1 which does not exist - so the build verb had
rem never worked at all.
if /i "%TOOL%"=="build" set "PS1=%ROOT%tools\NZL-BuildAll.ps1"
if /i "%TOOL%"=="load" set "PS1=%ROOT%tools\NZL-LoadDriver.ps1"
rem getkdmapper: the ONLY way to get a mapper on a machine that never had
rem one. Without this line the file tools\NZL-GetKdmapper.ps1 existed but
rem NZL.bat answered "no such script", so .\NZL.bat getkdmapper - the command
rem the loader itself tells you to run - could never work.
if /i "%TOOL%"=="getkdmapper" set "PS1=%ROOT%tools\NZL-GetKdmapper.ps1"
rem "one" builds the single shareable file (NZL-Studio.bat).
if /i "%TOOL%"=="one" set "PS1=%ROOT%tools\NZL-Package.ps1"
if /i "%TOOL%"=="dist" set "PS1=%ROOT%tools\NZL-Package.ps1"
if /i "%TOOL%"=="crash" set "PS1=%ROOT%tools\NZL-CrashInfo.ps1"
if /i "%TOOL%"=="dump" set "PS1=%ROOT%tools\NZL-SetKernelDump.ps1"
if /i "%TOOL%"=="analyze" set "PS1=%ROOT%tools\NZL-AnalyzeDump.ps1"
rem repin: the game patched itself and GameAssembly.dll no longer matches the
rem fingerprint in game_profile.h - this re-records size + SHA-256.
if /i "%TOOL%"=="repin" set "PS1=%ROOT%tools\NZL-Repin.ps1"
rem fix: game updated - pull, build, probe, and collect the [il2cpp] / [field] /
rem [chain] lines into nzl_paste.txt. This is the "one command after a patch".
if /i "%TOOL%"=="fix" set "PS1=%ROOT%tools\NZL-Fix.ps1"
rem cache: the measured build profile - what the overlay applies on its own.
if /i "%TOOL%"=="cache" set "PS1=%ROOT%tools\NZL-Cache.ps1"
rem version: a log line proves nothing until the exe says which source it is.
if /i "%TOOL%"=="version" set "PS1=%ROOT%tools\NZL-Version.ps1"
rem drop: the diagnostics go into the folder the machine already syncs.
if /i "%TOOL%"=="drop" set "PS1=%ROOT%tools\NZL-Drop.ps1"
rem transfer: carry THIS checkout to another PC (passport, build, archives,
rem restore script) - so "the old build on my machine" stops being a guess.
if /i "%TOOL%"=="transfer" set "PS1=%ROOT%tools\NZL-Transfer.ps1"
if not exist "%PS1%" goto unknown

rem The scripts locate the project through $PSScriptRoot, so the caller's
rem working directory is irrelevant - but cd anyway so relative paths that
rem the scripts print (nzl_overlay.txt, crash_info\) land in the project.
cd /d "%ROOT%"
rem Say WHICH copy is running: this project has been run from a second,
rem stale copy before, and then every fix "did not work" because it was not
rem in that copy.
rem Which source is in THIS folder, before anything runs.
rem 2026-12-01: D:\NZL Rob run v2 was a copy with no fix/version/cache verbs
rem and an exe that printed lines existing in no commit of this repository.
rem Nothing said so, and three rounds were spent on logs from that binary.
set "NZLSRC=unknown"
if exist "%ROOT%nzl\include\nzl\nzl_version.h" (
    for /f "tokens=3" %%v in ('findstr /C:"#define NZL_SOURCE_ID" "%ROOT%nzl\include\nzl\nzl_version.h"') do set "NZLSRC=%%~v"
)
echo [NZL] Project: %ROOT% source=%NZLSRC%
if "%NZLSRC%"=="unknown" (
    echo [NZL] WARNING: no nzl\include\nzl\nzl_version.h here.
    echo [NZL]          This folder is NOT a checkout of this project; its exe cannot
    echo [NZL]          report anything about the game. See docs\RECOVER-OLD-COPY.md
)

if /i "%TOOL%"=="report" if "%2"=="" (
    echo [NZL] report with -Zip -CopyToDropbox
    powershell -NoProfile -ExecutionPolicy Bypass -File "%PS1%" -Zip -CopyToDropbox
    set "RC=%ERRORLEVEL%"
    if not "%RC%"=="0" pause
    exit /b %RC%
)

rem Pre-flight: refuse to launch an exe that does not match the sources.
rem 2026-12-01: the owner pasted overlay lines whose strings exist in no commit of
rem this repository - an old exe in the same folder was answering instead of the
rem build. A tool that lets that happen wastes every round.
set "GATE=0"
if /i "%TOOL%"=="overlay" set "GATE=1"
if /i "%TOOL%"=="play" set "GATE=1"
if /i "%TOOL%"=="probe" set "GATE=1"
if "%GATE%"=="1" (
    powershell -NoProfile -ExecutionPolicy Bypass -File "%ROOT%tools\NZL-Version.ps1"
    if errorlevel 1 (
        echo.
        echo [NZL] exe does not match the sources - launch stopped.
        echo [NZL] run: .\NZL.bat build      (fix details above)
        rem cmd.exe renders UTF-8 Cyrillic as garbage under the default code
        rem page, and the two lines above used to be unreadable exactly when
        rem they mattered. Everything here stays ASCII; the PowerShell scripts
        rem keep Russian because PowerShell switches its console to UTF-8.
        exit /b 3
    )
    echo.
)

powershell -NoProfile -ExecutionPolicy Bypass -File "%PS1%" %2 %3 %4 %5 %6
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" (
    echo.
    echo [NZL] exit %RC% - read the message above.
    pause
)
exit /b %RC%

:unknown
echo [NZL] No such tool: %TOOL%
echo [NZL] Looked for: %PS1%
echo.
echo   Verbs:
echo     doctor build load overlay probe report crash dump collect package analyze repin update fix clean transfer getkdmapper
echo.
echo   Files in tools\:
for %%F in ("%ROOT%tools\NZL-*.ps1") do echo     %%~nF
pause
exit /b 2

:usage
echo NZL Studio dispatcher
echo.
echo   NZL.bat overlay   ESP overlay        (INSERT = menu, END = exit)
echo   NZL.bat probe     transport + chain  (game must be in a match)
echo   NZL.bat report    full report, zipped and copied to Dropbox
echo   NZL.bat build     driver + apps + host tests
echo   NZL.bat load      map the driver     (before starting the game)
echo   NZL.bat getkdmapper  get kdmapper.exe once (builds it from source)
echo   NZL.bat crash     collect BSOD dumps and bugcheck codes
echo   NZL.bat dump      switch to kernel memory dumps
echo   NZL.bat clean     clean the working folder (dry run; -Apply to delete)
echo   NZL.bat update    pull the repo      (fixes blocked "local changes")
echo.
echo   PowerShell from the project folder (no operator needed):
echo     .\NZL.bat overlay
echo   PowerShell with a full path (the call operator IS needed):
echo     ^& "%ROOT%NZL.bat" overlay
echo   cmd.exe with a full path (quotes are enough):
echo     "%ROOT%NZL.bat" overlay
echo.
rem Double-clicked with no tool: keep the window open so the list is readable.
pause
exit /b 1
