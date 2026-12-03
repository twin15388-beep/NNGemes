# nzl_internal — internal DLL (Present hook + LocalMemory)

Скелет M1: DllMain + Present hook + LocalMemory, линкуется с `nzl_core`.
ESP/ImGui — M2/M3, гейтятся по `game_profile.h`.

Сборка (Windows, MSVC):
```powershell
cmake -S nzl_internal -B build-internal -DCMAKE_BUILD_TYPE=Release
cmake --build build-internal --config Release
```
Результат: `build-internal\Release\nzl_internal.dll`.

Инжекция — orelia-ioctl (mapper → injector), не sharedmem-OBS путь.
См. `docs/INTERNAL.md` для milestones и аудита `RobRunInternal.dll`.
