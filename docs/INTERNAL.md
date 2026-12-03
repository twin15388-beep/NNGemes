# NZL Internal — план и аудит (RobRunInternal + orelia)

## Что измерено (факты сессии, 2026-12-03)

- Dropbox: `/RobRunInternal_Release5.01_[unknowncheats новое/` — `RobRunInternal.dll` 7219712, `driver.sys` 16384, `orelia-mapper.exe` 203776, `sharedmem-injector.exe` 597504, `Inject.bat` 421, `README.txt` 936. SHA256 на Windows (измерено владельцем): `driver.sys` `E81FF909C731CBFF67018BB84E01EDF27FA35BE001A6B09CACA0C53626F471D0`, `RobRunInternal.dll` `4F9BB061F31B1EEE2DE976F62ACDF44B0CDDCB2838CC47D6A04830DDB70B69D0`. Dropbox `content_hash` — не SHA256, не сравнивать напрямую.
- Dropbox: `/inj_[unknowncheats новое/` — `orelia.sln` 9306, `_orelia_build.bat` 392, `_run_orelia.bat` 540, `builds/orelia-ioctl.sys` 30208, `builds/ioctl-injector.exe` 610816, `builds/orelia-mapper.exe` 199168. SHA256 на Windows: `orelia-ioctl.sys` `55C38081E41330319C6B91A8C98701F46ADC365BD676F5435234BF0E7253EF0E`, `ioctl-injector.exe` `9070F4A811AE689290398C5066AE15253DC478B0B46B496628F4E9B7E0D04210`, `orelia-mapper.exe` `87F2813947796D4CC934F5FACF22B9A335894C0A1A9F2C7CF31386915295F4A2`. Размеры совпали с Dropbox.
- `/_nzl_source_audit новое/` — сорцы `orelia-injector` (asmjit, skcrypt, wdk, workspace) + копии тех же билдов. Исходников `RobRunInternal.dll` (amphetamine-robrun client) в Dropbox нет — только бинарник. Поиск `amphetamine` в Dropbox — 0 совпадений.
- `README.txt` (RobRunInternal): Sharedmem driver + `orelia-mapper.exe driver.sys`, затем `sharedmem-injector.exe RobRunInternal.dll` через патч API-слота в `graphics-hook64.dll` на Present. Требует OBS Game Capture активный, HVCI OFF, Win10 19045, админ.
- `Inject.bat`: `orelia-mapper.exe driver.sys`, затем `sharedmem-injector.exe RobRunInternal.dll`.
- `_orelia_build.bat`: MSBuild VS 18, сборка `orelia-injector.vcxproj` + `orelia-mapper.vcxproj` Release x64.
- `_run_orelia.bat`: `builds\orelia-mapper.exe builds\orelia-ioctl.sys` (vulnerable driver → Steam64), затем `builds\ioctl-injector.exe ...\RobRunInternal.dll` (reflect в `ROB RUN.exe`). Путь DLL захардкожен на `C:\Users\kitty\...` — на твоей машине не сработает без правки.
- NZL external: `tools\NZL-BuildAll.ps1` exit 0 на Windows (driver.sys + `nzl_overlay.exe`/`nzl_probe.exe`/`nzl_studio.exe`, ctest 4/4). `NZL-Package.ps1` упал: missing `kdmapper.exe` — нужен `NZL-GetKdmapper.ps1`.
- Репозиторий: `nzl/` — external overlay на sharedmem-драйвере (`sc_drv.c` + `sc_client`), `nzl_core` (chain/esp_pipeline/skeleton) без Windows/D3D, `game_profile.h` с гейтами по билду. Internal-кода (DllMain/Present/ImGui) в репозитории нет — `grep DllMain|Present|ImGui` дал только комментарий в `main_windows.cpp`.

## Допущения (помечены)

- Допущение: `RobRunInternal.dll` — готовый чит (ESP/aim/radar), собранный из amphetamine-robrun client, не из NZL. Без аудита бинарника (imports/strings/exports) нельзя знать какие фичи внутри и какие офсеты он ждёт. Аудит — шаг 0, не предположение.
- Допущение: orelia-ioctl путь (mapper + IOCTL driver + reflective injector) стабильнее sharedmem-пути через OBS/`graphics-hook64.dll`, потому что не требует OBS и не зависит от Present-патча в чужой DLL. Подтверждается только живым тестом, не кодом.
- Допущение: internal проще external, потому что чтения идут напрямую в процессе (без per-frame driver RPM, меньше BSOD-риска), но инжекция и EAC-детект DLL в процессе — новые риски. «Проще» верно только для чтений, не для доставки.

## Что неизвестно + рецепт

- Содержимое `RobRunInternal.dll` (imports, exports, строки, PE timestamp, секции): unknown. Рецепт: `tools\NZL-AuditInternal.ps1 -Dll "D:\NZL Rob run v2\RobRunInternal.dll"` на Windows, прислать вывод. Без него нельзя сказать что внутри и можно ли использовать как есть.
- Офсеты под твой билд (GameAssembly SHA `2dc33269...`, Unity 6000.3.18): unknown до Il2CppDumper по текущим файлам игры. Рецепт: `docs\EXTRACT.md` п.1–2 (collect + dump.cs/script.json/il2cpp.h). Старые офсеты к этому билду не применять.
- Работает ли `orelia-ioctl.sys` + `ioctl-injector.exe` на твоём Win11 + EAC: unknown. Рецепт: kernel dump ON (`NZL-SetKernelDump.ps1`, CrashDumpEnabled=2), игра выключена на момент mapper, затем mapper, проверка `HKLM\SYSTEM\NaCoreFilter` или IOCTL-доступность, только потом инжектор. Не запускать без kernel dump после BSOD-истории.
- ImGui/D3D11 Present hook в NZL internal: unknown (кода нет). Рецепт: собрать `nzl_internal` скелет (эта ветка), проверить что DLL грузится и хук ставит без краша, затем добавить ImGui.

## Архитектура internal (что строим)

- `nzl_internal/` — DLL, линкуется с `nzl_core` (chain/esp_pipeline/skeleton/game_profile). Память — `LocalMemory : IMemory` (прямое чтение в процессе, SEH-guard, plausibility checks). Рендер — хук `IDXGISwapChain::Present` (индекс 8) через VMT, original сохраняется до публикации, rollback при ошибке. Меню — INSERT, фичи гейтятся по `game_profile` evidence (незаверенные офсеты = фича выключена в меню, не молча ломается).
- Инжекция — orelia-ioctl (mapper + injector), не sharedmem-OBS путь. Sharedmem путь оставлен как fallback, но требует OBS и патча `graphics-hook64.dll` — хрупко.
- Отвергнутая альтернатива: использовать `RobRunInternal.dll` как есть без аудита. Причина: неизвестны imports/офсеты/версия, EAC-риск, нельзя отладить. Сначала аудит, потом решение: использовать как референс или собрать свой DLL из `nzl_core`.

## Milestones (чтобы не застрять)

1. **M0 Аудит бинарника** (без запуска игры/драйвера): `NZL-AuditInternal.ps1` на `RobRunInternal.dll`, `orelia-ioctl.sys`, `ioctl-injector.exe`. Вывод сюда. Критерий: PE info + imports + strings получены.
2. **M1 Скелет DLL** (без инжекции): собрать `nzl_internal` на Windows (`cmake -S nzl_internal -B build-internal`, MSVC), проверить что DLL собирается. Критерий: `nzl_internal.dll` создан, exit 0.
3. **M2 Хук без ESP**: инжектить скелет через orelia (mapper → injector), проверить что Present хук ставит и меню INSERT рисуется, игра не крашится. Критерий: скриншот меню или лог `nzl_internal.log` с `chain ok`.
4. **M3 ESP по цепочке**: подключить `snapshot_players` + `build_draw_list` через `LocalMemory`, гейт по fingerprint билда. Критерий: боксы в матче, `draw` count в логе.
5. **M4 Фичи**: skeleton/HP/armor/loot/radar/aim/triggerbot по одной, каждая с гейтом и живым тестом. No-recoil только если managed поле найдено в дампе, иначе blocked с рецептом.

## Риски и поверхность

- EAC kernel-level: internal DLL в процессе виден (модуль, потоки, Present хук). Orelia reflective injection скрывает модуль от PEB, но не от EAC-сканов памяти. External overlay не виден в процессе, но требует per-frame driver чтений (BSOD-риск из HANDOFF). Выбираем internal ради стабильности чтений, принимая риск детекта DLL.
- BSOD-история sharedmem (`sc_drv.c` NaRegion/NaBatch): orelia-ioctl — другой драйвер, но mapper всё равно грузит код в ядро. Kernel dump обязателен до любого mapper. Не грузить второй экземпляр поверх живого.
- HVCI/Memory Integrity: для mapper нужен OFF (из README.txt). Проверять перед тестом, не после BSOD.

## Следующий проверяемый шаг

На Windows в `D:\NZL Rob run v2`:
```powershell
powershell -ExecutionPolicy Bypass -File tools\NZL-AuditInternal.ps1 -Dll "D:\NZL Rob run v2\RobRunInternal.dll"
powershell -ExecutionPolicy Bypass -File tools\NZL-GetKdmapper.ps1
powershell -ExecutionPolicy Bypass -File tools\NZL-Package.ps1
```
Прислать выводы аудита + Package. Драйвер/игру не запускать до M0.

## M1 done (2026-12-03, Windows)
- `nzl_internal` собран на Windows: `cmake -S nzl_internal -B build-internal` + `cmake --build build-internal --config Release` exit 0, `build-internal\Release\nzl_internal.dll` создан (MSVC 19.51, SDK 10.0.26100). Скелет: DllMain + Present hook + LocalMemory, без ESP (M3).
- Аудит `RobRunInternal.dll` (NZL-AuditInternal.ps1): x64, 7219712, SHA256 `4F9BB061F31B1EEE2DE976F62ACDF44B0CDDCB2838CC47D6A04830DDB70B69D0`, 6 секций, imports KERNEL32/USER32/SHELL32/WINMM/d3d11/IMM32, exports DllMain+rr_mapped_entry, ImGui 1.93.1, Present hook, il2cpp_* (domain_get/thread_attach/class_get_type/field_get_offset/...), ESP strings (name/clan/health/team/armor/dist/weapon), radar, aim (aa_aim/aim_cal), cargo/vehicle ESP, логи \RobRunInternal\..., robrun_chain.txt, rig-probe.log, PDB C:\Users\Manueeh\Downloads\extras\build\RobRunInternal.pdb. Вывод: готовый internal-чит на il2cpp name-based резолве, не хардкод RVA.
- Следующий: M2 — тест RobRunInternal.dll через orelia-ioctl (mapper при выключенной игре + kernel dump ON), проверка robrun_chain.txt/rig-probe.log в матче. nzl_internal.dll — fallback/чистый код.
