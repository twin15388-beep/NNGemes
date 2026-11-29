<#
NZL Studio - preflight ("doctor"). Reads nothing from the game, so it can be
run at any moment: it says whether the ESP can possibly work right now and
which single command to run next.

  cd "D:\NZL Rob run"
  .\NZL.bat doctor

Checks: administrator, the manual-mapped driver key (HKLM\SYSTEM\NaCoreFilter),
driver.sys / kdmapper.exe, kernel dump setting, whether ROB RUN is running, and
whether the built exes exist.
#>
try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch {}
function Write-Nzl([string]$m) { Write-Host "[NZL] $m" -ForegroundColor Magenta }
function Write-Ok([string]$m) { Write-Host "  OK    $m" -ForegroundColor Green }
function Write-Bad([string]$m) { Write-Host "  FAIL  $m" -ForegroundColor Red }
function Write-Info([string]$m) { Write-Host "  info  $m" -ForegroundColor DarkGray }

$root = Split-Path $PSScriptRoot -Parent
$fatal = 0
$next = @()

Write-Nzl "NZL Studio doctor"

# 1. Administrator. The driver section answers win32=5 without it.
$principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if ($principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Ok "PowerShell от администратора"
} else {
    Write-Bad "PowerShell НЕ от администратора - секция драйвера даст win32=5"
    $fatal = 1
    $next += "Открой PowerShell от администратора и запусти doctor снова."
}

# 2. The driver. kdmapper images are volatile: the key dies with the session.
$reg = "HKLM:\SYSTEM\NaCoreFilter"
if (-not (Test-Path $reg)) {
    Write-Bad "драйвер не отображён в ЭТОЙ сессии Windows (нет HKLM\SYSTEM\NaCoreFilter)"
    Write-Info "manual-map (kdmapper) не выживает перезагрузку - это ожидаемо после ребута"
    $fatal = 1
    if ($game) {
        $next += "Закрой игру, потом: .\NZL.bat load  (потом заново запусти игру)"
    } else {
        $next += ".\NZL.bat load   (игра закрыта - можно грузить, потом запусти её)"
    }
} else {
    $loaded = Get-ItemProperty $reg -ErrorAction SilentlyContinue
    if ($loaded.Key -and -not [string]::IsNullOrWhiteSpace([string]$loaded.Shm)) {
        Write-Ok "драйвер загружен: Key=$($loaded.Key) Shm=$($loaded.Shm)"
    } else {
        Write-Bad "ключ есть, но Key/Shm пустые - драйвер стартовал не полностью"
        $fatal = 1
        $next += "Перезагрузи Windows и загрузи драйвер заново: .\NZL.bat load"
    }
}

# 3. Files the load path needs.
$driverSys = Join-Path $root "nzl\driver\driver.sys"
if (Test-Path $driverSys) {
    $info = Get-Item $driverSys
    Write-Ok "driver.sys есть: $($info.Length) байт"
} else {
    Write-Bad "нет nzl\driver\driver.sys - сначала .\NZL.bat build"
    $fatal = 1
    $next += ".\NZL.bat build"
}
$kdmapper = ""
foreach ($c in @((Join-Path $root "nzl\driver\kdmapper.exe"), (Join-Path $root "kdmapper.exe"), "C:\kdmapper\kdmapper.exe", "$env:USERPROFILE\Downloads\kdmapper.exe")) {
    if (Test-Path $c) { $kdmapper = $c; break }
}
if ($kdmapper -ne "") {
    Write-Ok "kdmapper: $kdmapper"
} else {
    Write-Bad "kdmapper.exe не найден - без него драйвер не отобразить"
    $fatal = 1
    $next += "Положи kdmapper.exe в nzl\driver\ (TheCruZ/kdmapper, последний release)."
}

# 4. Kernel dump: without it a third crash gives an empty stack again.
try {
    $cd = (Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Control\CrashControl" -ErrorAction Stop).CrashDumpEnabled
    if ($cd -eq 1 -or $cd -eq 2 -or $cd -eq 7) {
        Write-Ok "дампы памяти включены (CrashDumpEnabled=$cd: 1=complete, 2=kernel, 7=automatic)"
    } elseif ($cd -eq 3) {
        Write-Info "CrashDumpEnabled=3 (small dump): при BSOD стек может быть пустым; .\NZL.bat dump затем перезагрузка"
    } else {
        Write-Bad "CrashDumpEnabled=$cd - дампы памяти выключены"
        $next += ".\NZL.bat dump  и затем перезагрузка"
    }
} catch {
    Write-Info "CrashDumpEnabled прочитать не удалось: $($_.Exception.Message)"
}

# 5. The game. The driver must be mapped BEFORE the game starts.
$game = Get-Process "ROB RUN" -ErrorAction SilentlyContinue
if ($game) {
    Write-Ok "игра запущена: pid=$($game.Id)"
    if (-not (Test-Path $reg)) { $next += "Игра стартовала РАНЬШЕ драйвера: закрой её, .\NZL.bat load, запусти снова." }
} else {
    Write-Info "игра не запущена"
    if ($next.Count -eq 0) { $next += "Запусти игру через Steam, зайди в матч." }
}

# 6. Built programs.
foreach ($name in @("nzl_overlay.exe", "nzl_probe.exe")) {
    $exe = Join-Path $root (Join-Path "build-nzl\Release" $name)
    if (Test-Path $exe) {
        Write-Ok "$name собран"
    } else {
        Write-Bad "$name нет - .\NZL.bat build"
        $fatal = 1
        $next += ".\NZL.bat build"
    }
}

$settings = Join-Path $root "build-nzl\Release\nzl_settings.ini"
if (Test-Path $settings) {
    Write-Info "настройки: $settings"
} else {
    Write-Info "настроек ещё нет, оверлей создаст их сам при первом запуске"
}

Write-Nzl "---"
if ($fatal -eq 0) {
    Write-Nzl "всё на месте: .\NZL.bat overlay  (INSERT = меню, END = выход), затем .\NZL.bat probe"
    exit 0
}
Write-Nzl "чтобы это заработало, по порядку:"
$unique = $next | Select-Object -Unique
foreach ($step in $unique) { Write-Nzl "  $step" }
exit 5
