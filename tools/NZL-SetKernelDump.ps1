<#
NZL Studio - включить Kernel memory dump (Windows, админ) перед загрузкой
драйвера. Triage-дамп прошлого BSOD дал нулевой стек, поэтому ставим
CrashDumpEnabled=2 (kernel dump -> C:\Windows\MEMORY.DMP + minidump).
Перезагрузка требуется только если эти настройки изменяются; повторный запуск
при уже настроенном dump не перезагружает ПК и не загружает драйвер.
  powershell -ExecutionPolicy Bypass -File tools\NZL-SetKernelDump.ps1
Откат на маленькие дампы: CrashDumpEnabled=3.
#>
try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch {}
function Write-Nzl([string]$m) { Write-Host "[NZL] $m" -ForegroundColor Magenta }
$p = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { Write-Nzl "FAIL: нужен администратор."; exit 2 }
$key = "HKLM:\SYSTEM\CurrentControlSet\Control\CrashControl"
$settings = Get-ItemProperty $key -ErrorAction SilentlyContinue
$cur = $settings.CrashDumpEnabled
Write-Nzl "Текущий CrashDumpEnabled: $cur (0=none, 1=complete, 2=kernel, 3=small, 7=automatic)"
# 1, 2 и 7 все дают kernel-память в C:\Windows\MEMORY.DMP - менять нечего.
# 7 (automatic) ставит Windows по умолчанию, и это полноценный kernel-дамп.
if ($cur -eq 1 -or $cur -eq 2 -or $cur -eq 7) {
    Write-Nzl "Дамп с kernel-памятью уже включён (CrashDumpEnabled=$cur)."
    Write-Nzl "Менять нечего и перезагрузка не нужна: можно сразу грузить драйвер."
    exit 0
}
Set-ItemProperty -Path $key -Name CrashDumpEnabled -Value 2 -Type DWord
Set-ItemProperty -Path $key -Name DumpFile -Value "C:\Windows\MEMORY.DMP" -Type ExpandString
Set-ItemProperty -Path $key -Name MinidumpDir -Value "C:\Windows\Minidump" -Type ExpandString
Write-Nzl "Kernel dump настройки изменены. Перезагрузи ПК один раз, чтобы применить их; при повторном запуске без изменений reboot не понадобится."
