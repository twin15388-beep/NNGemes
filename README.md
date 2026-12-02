# NNGemes / NZL

## Меню (для себя)

Двойной клик по **`NZL-START.bat`** (он же `NZL-MENU.bat`) — интерактивное меню:
показывает состояние (драйвер / игра / собран ли оверлей / есть ли один файл) и
предлагает действия:

```
1  PLAY - открыть игру через Steam и включить оверлей
2  оверлей (игра уже запущена)
3  загрузить драйвер (игра закрыта)
4  собрать всё
5  собрать один файл для другого ПК
6  doctor   7 report   8 collect   9 update   0 выход
```

Пункт 1 делает всё сам: грузит драйвер (если ещё не загружен), открывает
`steam://rungameid/4262460`, ждёт процесс `ROB RUN.exe`, даёт 12 секунд на
загрузку и запускает оверлей. Меню само поднимает права администратора, поэтому
ничего не нужно запускать «от имени администратора» вручную.

Русские подписи в меню не используются намеренно: cmd читает bat-файл в текущей
кодовой странице, и UTF-8 кириллица в нём ломается на части конфигураций Windows.

## Один файл для другого человека

Собрать одну переносимую сборку (Windows, из корня проекта):

```powershell
.\NZL.bat build      # драйвер + приложения + тесты, в конце сам собирает пакет
.\NZL.bat one        # только пакет: NZL-Studio.exe в корне проекта
```

Рабочая копия проекта — `D:\NZL Rob run`. Запускать надо только её: на рабочем
столе может лежать вторая, старая копия (`C:\Users\...\Desktop\NZL`), и тогда
`driver.sys`, `build-nzl` и `NZL-Studio.exe` в ней — вчерашние, поэтому «фиксы не
работают». `NZL.bat` печатает `[NZL] Project: <путь>` первой строкой, а лаунчер —
`[NZL] This file: <путь>`, чтобы это было видно сразу.

`NZL-Studio.exe` — это **для получателя один файл и больше ничего**. Внутри:
нативный лаунчер (`nzl/src/nzl_launcher.cpp`) и пришитый к нему архив с
`driver.sys`, `kdmapper.exe` и `nzl_overlay.exe`. Получателю не нужны Visual
Studio, WDK, CMake, PowerShell-скрипты и VC++ runtime (рантайм линкуется
статически).

Раньше этот же пакет был `.bat` с base64 внутри и распаковкой через однострочник
PowerShell — на чужих машинах он и не работал: кодовые страницы, эвристики
антивируса на многомегабайтном `.bat`, лимиты cmd. У нативного exe этих проблем
нет.

Что делает получатель: двойной клик по файлу.

1. Запрашивает права администратора (UAC), перезапуская себя.
2. Добавляет свой exe и папку `%LOCALAPPDATA%\NZL-Studio` в исключения Defender
   (сам, через `Add-MpPreference`), чтобы драйвер не удалили при распаковке.
3. Распаковывает архив и **проверяет каждый файл на диске**: «записан» и «лежит
   там» — разные вещи, антивирус удаляет `driver.sys` на лету. Затем ставит
   `nzl_settings.ini` с измеренными настройками, если своего ещё нет:
   `head_height=2.02`, `foot_offset=0`, `shoulder_half=0.26`, `fov_mode=1`.
4. Включает kernel dump сам, если `CrashDumpEnabled=0` (`1/2/7` — уже норма).
5. Если включена «целостность памяти» (HVCI) — предлагает выключить её и
   перезагрузить ПК, вместо того чтобы отправлять человека в настройки Windows.
6. Проверяет `HKLM\SYSTEM\NaCoreFilter`: если драйвер уже загружен в этой
   сессии — переиспользует его и не маппит второй экземпляр. Иначе отказывается
   работать при запущенной игре и грузит `driver.sys` через `kdmapper.exe`,
   ожидая публикации ключа до 30 секунд.
7. `Enter` — открывает ROB RUN через Steam (AppID 4262460), ждёт процесс и
   запускает оверлей; `2` — открыть игру вручную. Если оверлей упал сразу,
   лаунчер печатает код выхода (`0xC0000135` = не хватает DLL).

Настройки и лог получателя лежат в `%LOCALAPPDATA%\NZL-Studio`
(`nzl_settings.ini`, `nzl_overlay.txt`, `setup.txt` — журнал самого лаунчера).
Клавиши: INSERT — меню, END — выход, F6 — режим FOV, F10 — скриншот в BMP
(путь пишется в лог).

Антивирус почти наверняка ругается на такой файл: внутри лежит маппящийся
драйвер, и это не ложное срабатывание по форме — по сути так и есть.

### Дамп, по которому делаются ESP и aim

`.\NZL.bat probe` (игра в матче, драйвер загружен) пишет `nzl_probe.txt` рядом с
`nzl_probe.exe`. С версии `deep-3` в нём, кроме цепочки и камеры:

- `[walk]` — обход объектов: для лута, персонажей, машин, контейнеров и
  `AimTarget` печатается каждое вложенное поле с **именем класса**, каждая строка
  и каждый маленький int (кандидат в role/rarity enum). Именам лута и редкости
  не хватало именно этого: они лежат во вложенных объектах, а не на первом
  уровне, поэтому прежний дамп их не видел.
- `[rig]` — **все** кости (до 64) с матрицами, а не первые 12: без этого нельзя
  выбрать кость для aim.
- `[lootid]` — до 40 объектов лута: id предмета (поле `InventoryItemDescription+0x10`)
  и два соседних int — кандидаты в редкость.
- `[rolechain]` — цепочка роли по шагам
  (`char+0x40` → `+0x20` → `+0x20` → `+0x10` → `+0x18`) и обход полученного
  `PlayerRoleDescription`.
- `[aim]` — что лежит в `BattleModel+0x198` (класс объекта) и углы обзора
  `BattleModel+0x40`.
- `[views]`, `[players]`, `[loot]`, `[nicks]`, `[containers]` — как раньше.

Отправлять: `nzl_probe.txt` (или `-Zip` через `.\NZL.bat report`, он кладёт дамп
в архив).

# NZL Studio — обзор проекта и handoff

**Снимок контекста:** 2026-11-27. Этот README — сжатая рабочая запись проекта и договорённостей, не журнал переписки дословно. Основной язык общения — русский. Текущая сессия работает в ветке `arena/6d12f677-nngemes`; при продолжении не переключаться на другую ветку.

## Карта папки: где что лежит

| Путь | Что это |
|---|---|
| `NZL.bat` | единственная команда, которую надо помнить: `build`, `load`, `overlay`, `probe`, `report`, `clean` |
| `docs\LIVE-RUN.md` | порядок запуска по шагам, что должно быть в выводе, что делать при багчеке |
| `HANDOFF.md` | состояние работы: что сделано, что открыто, почему |
| `nzl\` | исходники: `src\` (оверлей, проба), `include\`, `client\` (транспорт), `driver\` (драйвер), `tests\` (хостовые тесты) |
| `tools\` | PowerShell-скрипты за `NZL.bat`: сборка, загрузка драйвера, отчёты, чистка |
| `tests\` | старые Python-тесты локального API (legacy) |
| `config.ini` | сохранённые настройки меню |
| `_trash-<дата>\` | сюда `NZL.bat clean -Apply` складывает мусор; удаляется целиком вручную |

Всё остальное в корне — артефакты прогонов (отчёты, пробы, старые сборки), их
убирает `.\NZL.bat clean -Apply`.

## Коротко

В репозитории два связанных, но разных компонента:

1. **Legacy RobRun launcher/API** — `robrun.py`, `START.bat`, `RobRun.exe`.
2. **Новый NZL Studio для ROB RUN** — C++ overlay/ESP, клиент shared-memory транспорта, kernel driver и Windows PowerShell сборка/launcher.

Новый overlay читает **живую память запущенного процесса** через driver. Это не динамический парсер файлов игры: root/TypeInfo RVAs и поля взяты из build-matched SDK dump и могут устареть после обновления игры.

> **Текущий незакрытый вопрос:** владелец сообщает, что видит лишь 2–3 игроков и ESP запаздывает. Предыдущая оптимизация чтений внесена в исходник, но результат в актуальном матче ещё не подтверждён. Последний план — собрать Windows-версию через PowerShell, проверить её в матче и прислать строку диагностики из overlay.

## Требования владельца, которые нужно сохранять

- Один компактный deliverable, предпочтительно единый `.bat`/`.exe` со встроенными необходимыми файлами, а не папка отдельных файлов.
- Launcher может запустить ROB RUN через Steam или ждать ручного запуска, затем автоматически подключить overlay.
- Меню доступно в лобби/во время загрузки; `Insert` открывает его, меню перетаскивается мышью, имеет вкладки и настройки. Курсор освобождается, клики меню не передаются игре.
- Не перезапускать overlay при каждом переходе между лобби, загрузкой и матчем; worker сам повторяет подключение и переживает PID/смену матча.
- ESP, aim, loot ESP и запрошенные визуальные настройки должны быть проверены по факту в игре, а не объявлены готовыми только потому, что соответствующий код есть.
- **Instant loot pickup исключён** — не добавлять.
- Не требовать перезагрузку ПК для каждого запуска overlay. Уже отображённый driver нужно переиспользовать; не запускать kdmapper поверх активного экземпляра.

## Как мы работаем

- Пользователь — Windows runtime-тестер: запускает PowerShell сборку и игру, присылает полный текст ошибок/логи или строку статуса ESP.
- Coding agent — меняет исходники в текущей ветке, запускает доступные sandbox-тесты и чётко отделяет **собрано**, **проверено в sandbox** и **проверено в матче**. Не обещать runtime-результат без свежего вывода владельца.
- Для проверки Windows предпочтителен имеющийся PowerShell workflow, а не длинные ручные инструкции. После изменения overlay пользователь запускает свежую сборку, заходит в матч и присылает точные `roster / pos / draw` значения.
- Не запрашивать пароли, токены или коды. Если меняется состояние Git, работать только в текущей ветке.

## Состав репозитория

- [`robrun.py`](robrun.py), [`START.bat`](START.bat) — legacy локальный API/launcher для бинарного `RobRun.exe`; исходников самого `RobRun.exe` нет.
- [`cpp/`](cpp/) — небольшое независимое C++20 math/ESP ядро и host-тесты.
- [`nzl/src/overlay_windows.cpp`](nzl/src/overlay_windows.cpp) — persistent UI, worker подключения, player/loot/car snapshots, проекция, ESP/aim.
- [`nzl/src/chain.cpp`](nzl/src/chain.cpp), [`nzl/src/esp_pipeline.cpp`](nzl/src/esp_pipeline.cpp), [`nzl/include/nzl/`](nzl/include/nzl/) — цепочки игры, reader abstraction, проекция и общая ESP-логика.
- [`nzl/client/`](nzl/client/), [`nzl/driver/`](nzl/driver/) — shared-memory клиент (`NaInit`, `NaBatchRead`, `NaScan`, `NaGetModule`), kernel driver и `build_driver.bat` (MSVC + WDK).
- [`nzl/include/nzl/na_wire.h`](nzl/include/nzl/na_wire.h) — единственное определение wire-протокола (`NA_SHM`, команды, лимиты) + compile-time assert раскладки. Включается и драйвером, и клиентом.
- [`nzl/include/nzl/na_validate.h`](nzl/include/nzl/na_validate.h), [`na_scan.h`](nzl/include/nzl/na_scan.h), [`na_pebwalk.h`](nzl/include/nzl/na_pebwalk.h) — переносимые проверки адресов, state machine kernel-скана и walk по PEB; компилируются и в ядро, и в host-тест.
- [`nzl/tests/test_protocol.cpp`](nzl/tests/test_protocol.cpp) — 300k+ host-проверок протокола; [`nzl/driver/check_driver.sh`](nzl/driver/check_driver.sh) и [`nzl/client/check_client.sh`](nzl/client/check_client.sh) — syntax-гейты для двух половин протокола без Windows.
- [`tools/NZL-BuildAll.ps1`](tools/NZL-BuildAll.ps1) — Windows build driver и NZL executables.
- [`tools/NZL-LoadDriver.ps1`](tools/NZL-LoadDriver.ps1) — первичная загрузка или безопасное переиспользование транспорта.
- [`tools/NZL-Package.ps1`](tools/NZL-Package.ps1) — генератор одного `NZL-Studio.bat` со встроенными `driver.sys`, `kdmapper.exe`, `nzl_overlay.exe`.
- [`NZL-START.bat`](NZL-START.bat) — multi-file Windows launcher; `NZL-Studio.bat` создаётся package builder.
- [`tools/NZL-Report.ps1`](tools/NZL-Report.ps1) — один txt со всем состоянием сборки (git, toolchain, `driver_build.log`, `LastTest.log`, `nzl_probe.txt`, BugCheck, хеши). `-Build` дополнительно прогоняет `NZL-BuildAll.ps1` с полным захватом вывода, `-CopyToDropbox` кладёт отчёт в Dropbox.
- [`tools/NZL-Collect.ps1`](tools/NZL-Collect.ps1), [`tools/NZL-Dump.ps1`](tools/NZL-Dump.ps1), [`docs/EXTRACT.md`](docs/EXTRACT.md) — сбор fingerprint/dump для проверки build-specific данных; [`docs/ANALYSIS.md`](docs/ANALYSIS.md) — результаты анализа и тестов.

## Build и запуск на Windows

Из PowerShell в корне проекта:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File ".\tools\NZL-BuildAll.ps1"
```

Проверь в конце вывода строку `nzl_overlay.exe OK`. Затем запусти:

```powershell
.\NZL-START.bat
```

`NZL-START.bat` запросит права администратора, проверит или переиспользует транспорт, затем попросит запустить игру и подтвердить переход в матч перед запуском overlay. Сгенерированный `NZL-Studio.bat` позволяет выбрать запуск ROB RUN через Steam либо ждать ручного запуска; overlay стартует автоматически после появления процесса. Для single-file варианта после успешной сборки:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File ".\tools\NZL-Package.ps1"
.\NZL-Studio.bat
```

Нужны Windows x64, Visual Studio C++ toolset, CMake и WDK. `NZL-BuildAll.ps1` компилирует `driver.sys` и executables, но сам по себе **не отображает driver в ядро** и не заменяет экземпляр, уже находящийся в памяти.

### Повторные запуски без перезагрузки

Driver вручную отображается kdmapper и остаётся загруженным до конца сессии Windows. `NZL-LoadDriver.ps1` и сгенерированный one-file launcher проверяют `HKLM\SYSTEM\NaCoreFilter\Key` + `Shm`; при полном состоянии используют текущий экземпляр, а не запускают kdmapper повторно. Неполное состояние обрабатывается fail-closed.

- Повторный запуск overlay/launcher при уже загруженном driver не требует reboot.
- Если меняется только `nzl_overlay.exe`, достаточно пересобрать overlay и запустить его заново.
- Безопасной service-manager выгрузки/горячей замены ручного kdmapper map нет (`DriverUnload` не подключён). Для замены/снятия `driver.sys` или восстановления зависшего/неполного транспорта перезагрузка всё ещё может потребоваться.
- Ранее были BSOD при разработке driver; не загружать второй экземпляр поверх первого и не экспериментировать с ручным unmap.
- `NZL-SetKernelDump.ps1` ничего не меняет и не просит reboot, если дампы уже kernel-класса: 1 (complete), 2 (kernel) или 7 (automatic). Windows по умолчанию ставит 7 — раньше из-за этого загрузка драйвера останавливалась на ровном месте (`exit 9`), теперь блокирует только `CrashDumpEnabled=0`.

## Игра и известные build-matched данные

- ROB RUN, Steam AppID **4262460**, подтверждённый владельцем buildid **26866884**.
- Unity `6000.3.18.6209205`, metadata v39. Для одного прежнего owner dump записаны GameAssembly size `148323840`, SHA-256 `2dc3326915eb1e62e86dee32d9fd64f8020623f6220de747272cd7ade767b5cf`.
- `nzl/include/nzl/game_profile.h` содержит отдельный профиль владельца build 26866884 и provenance для каждого offset: TypeInfo RVAs включают также `BattleCharacterModel 0x823FFD0`.
- В активном профиле `Game + 0xD8` — единственное значение для `_gameModel`; старый `+0xD0` от build 26615022 сохранён только как историческая заметка, fallback-код удалён.
- Цепочка активного профиля: `Game + 0xD8` → `GameModel + 0x10` → `BattleModel + 0x90` → `BattleEntitiesModel + 0x60` → `WorldEntitiesModel + 0x18` (battle-characters dictionary); `BattleModel + 0x358` → camera. Каждый объект проверяется по runtime klass.
- Dictionary reader берёт entries/count/stride/hash/value и x64 array capacity из профиля; `Count <= capacity`, верхний предел, hash/value pointers и ожидаемый класс персонажа проверяются до snapshot. Capacity читается целиком как x64 `size_t`.
- Координаты активного owner-профиля — transform `+0x10/+0x14/+0x18`; отдельный dump `lm3684759` от 2026-11-22 использует `+0x10/+0x18/+0x20` и не является fallback. Неизвестные loot XYZ и все live-unverified HP/armor/role/loot/cars chains остаются закрыты.

Перед использованием Windows-код меряет размер **и** SHA-256 установленного `GameAssembly.dll` и сравнивает с owner fingerprint, затем проверяет PE `SizeOfImage`/TypeInfo RVA и имена классов. Несовпадение отпечатка — это статус, а не отказ: с round 25 файл хэшируется в любом случае, чтобы измеренный профиль кэшировался под правильным ключом, а решают имена TypeInfo-классов (см. `HANDOFF.md`, Round 25). Offsets другого билда не подставляются: каждый объект проверяется по runtime klass, а источник каждого значения и build-label остаются видимыми в `game_profile.h`.

## Что реализовано в исходнике и что подтверждено

| Область | Реализация в исходнике | Ограничение / статус |
|---|---|---|
| Persistent UI | Отдельное menu window, `Insert`, перетаскивание, вкладки Aim/Visuals/Loot/Radar/Misc, настройки сохраняются рядом с exe | Требует повторной проверки на Windows |
| Attach/reconnect | Worker ждёт процесс, GameAssembly, классы и активную chain; повторяет попытки между loading/lobby/match/PID | Live-переходы не проверены в каждой ситуации |
| Player ESP | Boxes, labels/distance, dead toggle, HP/armor/roles, tracers, max distance и projection FOV | Сейчас владелец сообщает, что видит 2–3 игрока; причина ещё не установлена |
| Skeleton | Screen-space stick figure остаётся приблизительной; при включённом пункте `Skeleton (approx.)` считывается и диагностируется raw `SkeletonModel`/`SkeletonConfig` pose snapshot | Реальные world-space суставы ещё не рисуются: формат hierarchy и преобразование model pose → world пока не подтверждены в live-матче |
| Aim | Hold key, FOV, smoothing, выбираемая Head/Chest/Pelvis точка, `SendInput` | Точки приближены высотами; настоящий bone targeting/visibility и live-работа не подтверждены |
| Loot ESP | Снимок loot-позиций, дистанция и экранный маркер | Generic marker; название/тип предмета и offsets не подтверждены в актуальном матче |
| Cars / radar | Снимок автомобилей, radar и настройки диапазона | Live-данные/геометрия требуют проверки |
| Друзья / команда | Список ников в `nzl_settings.ini` (`friend=...`), `F7` пометить игрока у прицела, `Shift+F7` снять, `F8` очистить; страница Team в меню. Друг зелёный (`TEAM` в подписи) и **никогда** не цель аима | Автоопределения команды нет: в памяти нет клан/пати-поля (проверено по deep-2 дампу), ключ — ник |
| Дома и защита | Дома: `BuildingModel` (+0x190), `PlotContainerModel` (+0x140), `PlotModel` (+0x150) — набор зависит от сцены. Защита: `SecurityPanelModel` (+0x0B8), `SecurityAlarmModel` (+0x030), `MetalDetectorModel` (+0x090). Рамка + дистанция, цвет по типу, точки на радаре | Позиция берётся из ребёнка `PositionModel` (+0x10, подтверждено на `PlotContainerModel`), запасной путь — поиск тройки float; в статусе `BUILD n (house .. panel .. alarm .. detect ..)` видно, сколько объектов реально получило позицию |
| Visible only | Экранный/frustum фильтр | **Не** raycast и не проверка видимости через стены |
| Instant pickup | Не включён | Явно исключён владельцем |

### Частоты чтения

В последнем варианте worker отделяет частые данные от стабильных: позиции игроков обновляются каждый render-cycle; roster проверяется примерно раз в секунду; pointer records/HP-armor-role chains — раз в 3 секунды; HP/armor/role/dead values — раз в 250 мс; cars — раз в 250 мс; loot — раз в секунду. Камера читается batch-командой, а позиции и cached сущности перепроецируются между редкими refresh; raw skeleton snapshot обновляется раз в секунду только при включённом `Skeleton (approx.)`.

Pacing нацелен примерно на 16 мс за цикл, но если чтения медленнее, дополнительный фиксированный `Sleep` не добавляется. Это целевой pacing, **не обещание 60 FPS**.

## Диагностика жалобы «2–3 игрока и ESP лагает»

Строка статуса сейчас имеет вид:

```text
DATA 58.0/s | PAINT 56.0/s | WORK 3ms
DICT 26/32 active 26 | ROSTER 26 POS 26 DRAW 3 | SKEL raw 0/26 m0 c0 n0 h-1 model
CULLED dead/far/proj/edge 0/0/23/0 | RD-FAIL 0 | CAM-FAIL 0/0/0 | FOV 90 VIEW 1920x1080 BASIS AXIS
```

- `data/s` — завершённые циклы чтения/подготовки ESP; `paint/s` — измеренные `WM_PAINT` overlay; `work` — длительность последнего цикла worker.
- `dict count/capacity` — `Dictionary.Count` и x64 array capacity; `active` — слоты с неотрицательным hash и plausibly valid value pointer; `roster` — active values, у которых runtime klass равен `BattleCharacterModel`.
- `pos` — roster entries с конечной ненулевой координатой; `draw` — сущности, прошедшие фильтры и добавленные в render list.
- `SKEL raw valid/attempted m... c... n... h... stage` — диагностический снимок настоящего managed SkeletonModel: прошедшие проверки записи / roster, совпавшие классы model/config, число костей и индекс Head1. Это проверка сырых pose данных, не подтверждение world-space положения и не доказательство точности рисунка.
- `dead` — исключены настройкой Show Dead; `far` — за Max Distance; `proj` — у сущности не прошла проекция хотя бы одной точки; `edge` — строгий экранный Visible Only; `rd-fail` — неудачные driver batch-команды на roster/hash/class чтении.
- Низкий `dict count/active` указывает на root/dictionary/build mismatch; большой `active`, но малый `roster` — на value class mismatch; большой `roster`, но малый `pos` — на transform/position чтение; нормальные `roster/pos`, но малый `draw` и большой `proj` — на camera basis/FOV/frustum/проекцию; высокий `data/s`, но низкий `paint/s` — на UI/paint bottleneck.

Ранее один probe показывал 26 dictionary entries, но это исторический результат другой проверки и **не подтверждает текущий overlay**. Нужна свежая строка статуса и, если возможно, скриншот из матча.

## Driver и безопасность разработки

- Shared-memory client читает `HKLM\SYSTEM\NaCoreFilter`; `NA_CMD_BATCH` обслуживает до 64 items, `NA_CMD_SCAN` — поиск root-кандидатов ограниченными kernel chunks.
- Driver валидирует user-space диапазоны перед копированием; известная ошибка `NaRegion`, писавшая в section view во время attach, была исправлена копированием результата после detach и затем проходила owner probe.
- Kernel driver исторически вызывал BSOD во время разработки. Это не обычный service driver; сохранять kernel dump перед новыми kernel-side изменениями и никогда не делать второй kdmapper map поверх активного.
- Не утверждать, что driver unload/reload или EAC-совместимость протестированы. Тесты и build checks не заменяют owner runtime.

## Протокол драйвера: один заголовок, две стороны, host-тест

Раскладка `NA_SHM` раньше была продублирована руками в `nzl/driver/sc.h` и `nzl/client/sc_client.h`. Любое расхождение (лишнее поле, другой pack, другая ширина `NTSTATUS`) сдвигает все последующие смещения, драйвер начинает читать VA клиента из чужого слота — это wild-адрес в `MmCopyVirtualMemory`, то есть ровно класс BSOD #1–#4. Теперь раскладка определена один раз в `na_wire.h`, а `NA_STATIC_ASSERT` внутри заголовка компилируется **обеими** сторонами: расхождение стало ошибкой сборки, а не синим экраном.

Закреплённые смещения (`NA_SHM_OFF_*`): `region 0x34`, `items 0x54`, `data 0x454`, `sizeof 0x10454`. Первые два адреса из `0x1E`-дампов (`...0034`) и адрес из `0x50`-дампа (`...0454`) попадают точно в `region` и `data` — эти два значения закреплены тестом.

Исправлено в этой итерации:

- `NA_CMD_SCAN`: при заполнении `maxcand` в середине 64-КБ чанка resume-VA возвращался как начало чанка, следующий вызов находил те же кандидаты и возвращал тот же resume-VA — клиентский `while (next)` не завершался никогда. Теперь resume-VA = первый ещё не просмотренный qword, прогресс строгий, дубликатов и пропусков нет. Проверено property-тестом против brute-force эталона.
- `NA_CMD_MODULE` был объявлен в обоих заголовках и реализован ни в одном: в `switch` воркера не было `case`, `NaGetModule()` всегда возвращал 0, выглядя рабочим API. Реализовано через PEB walk по `BaseDllName` (`na_pebwalk.h`) с чтением только через `MmCopyVirtualMemory`.
- `g_active` выставлялся **после** `PsCreateSystemThread`: поток мог увидеть 0, выйти и оставить драйвер загруженным, с ключом в реестре и без единого ответа на команду.
- `NaUnload` не был назначен в `DriverEntry` (мёртвый код). Назначен; при таймауте ожидания воркера view не размапливается, чтобы не освобождать память под работающим потоком.
- `NaPeb` и `NaAlloc` получили проверки диапазона/размера.

## Якоря IL2CPP: классы берутся у рантайма, а не сканом образа

Профиль адресует классы через RVA (`Game` = 0x81B7710 и т.д.), и после каждого
патча игры эти числа устаревают целиком. Раньше их восстанавливали перебором:
проход по всему загруженному `GameAssembly` (148 МБ), каждый похожий на
heap-указатель qword проверялся чтением имени класса по угаданному смещению.
Отсюда и `0 class pointers reachable`, и «бюджет кандидатов кончился раньше
правильного слота».

`nzl/include/nzl/na_il2cpp.h` делает это иначе. `GameAssembly.dll` экспортирует
API IL2CPP, и пять этих экспортов — однострочные геттеры:

| экспорт | что даёт |
|---|---|
| `il2cpp_class_get_name(klass)` | смещение поля `klass->name` для этого билда |
| `il2cpp_image_get_name(image)` | смещение `image->name` |
| `il2cpp_image_get_class(image, i)` | смещение массива `image->types` |
| `il2cpp_image_get_class_count(image)` | смещение `image->typeCount` |
| `il2cpp_domain_get()` | глобал с указателем на `Il2CppDomain` |

Дальше путь точный и без сканирования:

```
domain -> assemblies[] -> assembly->image -> image->name == "Assembly-CSharp.dll"
       -> image->types[] -> klass->name == "Game"
```

Смещения не берутся из форумов: они декодируются из байтов самого стаба
(`mov rax,[rcx+disp]`) и проверяются на живой памяти — валидная пара
`(name, types)` обязана дать печатаемые имена у ≥80% первых 16 записей массива
типов. Поэтому сдвиг `Il2CppClass::name` с +0x10 на +0x18 в новом билде
обнаруживается, а не гадается. Обратный проход по записываемым секциям находит
слоты `Il2CppClass* Foo_TypeInfo` и печатает строку `paste:` с готовыми RVA для
`game_profile.h`.

Если якорь не дал три обязательных класса, оверлей откатывается на старый скан
образа; `probe` печатает `[il2cpp] exports N/5`, `[il2cpp] layout: ...` и
`[il2cpp] paste: ...` до проверки RVA. Гейты и уровни доверия: `evidence=1` —
декодировано из стаба, `evidence=2` — найдено перебором и подтверждено именами.

## Апдейт игры: одна команда и один файл

После патча игры ничего не нужно вписывать руками:

```
& "D:\NZL Rob run v2\NZL.bat" fix
```

`fix` делает `git pull --ff-only`, полную сборку (драйвер + приложения + host-тесты),
затем `probe` (если драйвер загружен и игра запущена) и складывает строки
`[il2cpp]`, `[field]`, `[chain]`, `[profile]`, `[klass]`, `[cache]`, `[root]`,
`[classes]` из логов в `nzl_paste.txt`. Если `nzl_profile_cache.ini` появился,
присылать ничего не нужно: оверлей применит его сам, а `nzl_paste.txt` нужен
только когда профиль не сохранился - там будет причина.

Что при этом измеряется, а не берётся из дампа:

| строка | откуда |
|---|---|
| `[il2cpp] exports N/5`, `[il2cpp] layout: ...` | декодировано из стабов экспортов IL2CPP |
| `[il2cpp] paste: Game=0x... ...` | слоты `Il2CppClass* Foo_TypeInfo` в записываемых секциях |
| `[field] <Класс> поле=+0x.. ...` | `il2cpp_field_get_name` / `il2cpp_field_get_offset` + подобранная раскладка `klass->fields` |
| `[chain] <Стадия> = +0x.. via field "..."` | живой объект: переход подтверждён классом цели |

Цепочка собирается по идентичности классов (`nzl/include/nzl/na_il2cpp_chain.h`):

```
Game               --поле--> klass == GameModel
GameModel          --поле--> klass == BattleModel
BattleModel        --поле--> klass == BattleEntitiesModel / BattleCameraModel
BattleEntitiesModel --поле--> klass == WorldEntitiesModel
WorldEntitiesModel --поле--> Dictionary, первый value которой - BattleCharacterModel
```

Оверлей применяет найденное один раз за сессию (`retune_chain`), если профильная
цепочка не прошла валидацию; что не подтвердилось - остаётся профильным. Ни один
переход не принимается без проверки класса цели, поэтому «похожее поле» не может
подменить настоящее.

### Измеренное сохраняется: `nzl_profile_cache.ini`

`probe` складывает всё измеренное в `nzl_profile_cache.ini` рядом с
`nzl_probe.txt` (и рядом с `nzl_overlay.exe`, и в `%LOCALAPPDATA%\NZL` - оверлей
ищет там же, где лог). В файле только то, что измерено на этом билде:

```
nzl_profile_cache=1
build_size=0x8DA0000
build_timestamp=0x6543ABCD
build_sha256=2dc33269...b5cf
flags=0xF
type0=0x81B7710 ... type6=0x823FFD0
class_name_off=0x10
field_array_off=0x28 field_stride=0x20 field_name_off=0x0 field_offset_off=0x18
chain0=0x28 chain1=0xD8 ... chain6=0x50
chain_resolved=0x7F
```

Правила применения (`nzl/include/nzl/na_profile_cache.h`):

- ключ билда - `build_sha256`; совпадения SHA достаточно, `build_size` +
  `build_timestamp` (PE TimeDateStamp) достаточно вдвоём, один размер - **никогда**
  (репак сохраняет размер);
- несовпадение любой известной стороны - файл отбрасывается целиком, а не
  частично: половина профиля от другого билда хуже, чем никакого;
- каждая строка в логе оверлея начинается с `[cache]` и называет причину:
  `[cache] HIT`, `[cache] saved ...`, `[cache] not applied: GameAssembly size
  differs - the next measurement overwrites it`;
- ключ в файле пишется до первого измерения, поэтому после патча файл
  перезаписывается сам, без удаления руками.

Что это дало на практике: после `NZL.bat fix` оверлей при следующем запуске
берёт слоты классов, раскладку `FieldInfo` и переходы цепочки из файла и не
платит за скан образа; если ключ не совпал - меряет заново и сохраняет.

### `Profile class check failed: Game` - что это значит

Строка означает ровно одно: слот `Il2CppClass* Game_TypeInfo` из профиля не
приводит к классу, у которого имя `Game`. Причин две, и лечатся они по-разному:

| что сломалось | признак | что делает инструмент |
|---|---|---|
| сдвинулся `Il2CppClass::name` (слот тот же) | по профильному `+0x10` читается мусор или чужое имя, по `+0x18` - `"Game"` | лестница, ступень 0: перебор `+0x10 +0x18 +0x08 +0x20 +0x28 +0x30 +0x38 +0x40` прямо по указателю из слота; найденное смещение применяется и сохраняется в `nzl_profile_cache.ini` |
| сдвинулся сам слот (RVA) | ни одно из восьми смещений не даёт `"Game"` | `anchor_classes()` (экспорты IL2CPP → `image->types`), затем bounded-скан образа |

Что попадает в лог (`nzl_overlay.txt`, тег `[classes]`):

```
[classes] Game: slot rva 0x81B7710 (klass=0x2245A0B0B40) name at slot = "GameModel" via +0x10, expected "Game"
[classes] Il2CppClass::name is +0x18 in this build (profile says +0x10) - the TypeInfo slot is unchanged, classes are readable
```

или, если слот действительно уехал:

```
[classes] Game: slot rva 0x81B7710 (klass=0x0) slot not readable via +0x10, expected "Game"
[il2cpp] anchor incomplete (3 of 7) - falling back to the image scan
[NZL] Profile class check failed: Game (0 relocated by name; slot not readable)
```

Статус больше не печатается голым: в скобках стоит либо прочитанное имя, либо
`slot not readable`, либо число перенесённых классов.

Если не помог и скан образа, инструмент больше не верит профилю на слово о
смещении имени: каждый найденный кандидат опрашивается сам
(`na_il2cpp_class_name_any`, заголовок класса читается один раз, смещения
пробуются по очереди), а в лог идёт гистограмма:

```
[classes] candidate klass=0x2245A0B0B40 slot rva=0x81B7710 name at +0x18 = "GameModel"
[classes] relocation: 61842 candidate class pointers, 36150 pages (0 unreadable), 7 of 7 found by name (phase 1: 0, name offset +0x18)
[classes] name offsets that produced a readable name: +0x18:612
```

### Перенос сборки на другой ПК: `.\NZL.bat transfer`

`.\NZL.bat transfer` печатает паспорт папки (путь, ветка git, коммит, `rNN`),
обновляет отпечаток `GameAssembly.dll`, собирает всё, проверяет, что exe не старше
исходников, и складывает в `transfer\` архив исходников, архив собранных exe и
`RESTORE.ps1` для другого ПК. Так «на компе старая сборка» перестаёт быть
догадкой: версия, ветка и происхождение exe видны в одном месте.
Подробно — `docs/TRANSFER.md`.

### Какая сборка напечатала лог: `.\NZL.bat version`

Каждая строка статуса теперь несёт идентификатор исходников: `[NZL r21] …`
(`nzl/include/nzl/nzl_version.h`, `NZL_SOURCE_ROUND` / `NZL_SOURCE_ID`). Пролог
`nzl_overlay.txt` — `NZL overlay … build=… source=r21`, проба печатает
`[NZL Studio probe] source r21, …`.

`.\NZL.bat version` сравнивает время сборки exe с самым свежим исходником и
говорит прямо: `СТАРШЕ ИСХОДНИКОВ - пересобери: .\NZL.bat build`.

И это уже не совет: `.\NZL.bat overlay`, `play` и `probe` **не запускаются**, если
exe старше исходников или его нет —

```
[NZL] exe не соответствует исходникам - запуск остановлен.
[NZL] приведи в порядок: .\NZL.bat fix   (или .\NZL.bat build)
```

`NZL.bat build` в конце сам вызывает ту же проверку и падает с `exit 3`, если
бинарники не перезаписались (обычно их держит запущенный `nzl_overlay.exe`).
Первая строка консоли оверлея — `[NZL r23] exe …built…`, до всех статусов.

### Один апдейт не ломает всё: без экспортов IL2CPP

Раскладка `FieldInfo` до раунда 22 бралась только из двух экспортируемых
геттеров (`il2cpp_field_get_name` / `_get_offset`). Если апдейт меняет форму
стабов, геттеры не декодируются и раньше это означало «цепочки в этой сессии не
будет». Теперь при `[field] getters 0/2` раскладка доказывается самими объектами:
в классах ищется массив `FieldInfo` (смещения `+0x28 +0x30 +0x20 +0x38 …`),
страйд (`0x20 0x18 0x28 0x10 …`), поле имени (`+0x00 +0x08 +0x10 +0x18 +0x20
+0x28`) и поле смещения (`+0x18 +0x1C +0x20 +0x14`); кандидат принимается только
если шесть полей дают шесть различных печатных имён и смещения в разумных
пределах. В логе это `[field] layout probed on class slot 3`.

### Логи уезжают сами: `.\NZL.bat drop`

Каждый прогон копирует `nzl_overlay.txt` / `nzl_probe.txt` /
`nzl_profile_cache.ini` в папку, которую машина и так синхронизирует:
`%USERPROFILE%\Dropbox\NZL`, а если Dropbox нет - OneDrive, Яндекс.Диск или Google
Drive; если нет ничего - остаётся `%TEMP%`. В логе это строка
`[diag] logs mirror to … (via Dropbox)`. `.\NZL.bat drop` досылает вручную то же
самое плюс `nzl_state.txt` (версия исходников и время сборки exe). Это появилось
после случая 2026-12-01, когда присланные строки `[classes] run 0: rva=…` не
существуют ни в одном коммите этого репозитория: чинился код, который у владельца
не запускался. `probe` делает ту же
проверку до `[field]` и печатает `[klass] Il2CppClass::name +0x18 confirmed on
Game (slot 0x81B7710)` - эта строка и попадает в кэш.

## Первое, что нужно проверить: это вообще этот проект?

Первая строка любой команды:

```
[NZL] Project: D:\NZL Rob run v3\ source=r24
```

`source=unknown` означает, что в папке нет `nzl\include\nzl\nzl_version.h` — это
не клон этого репозитория, и её exe ничего осмысленного про игру сказать не
может. Именно так выглядела `D:\NZL Rob run v2` 2026-12-01: в её `tools\` не было
`NZL-Fix.ps1`, `NZL-Version.ps1`, `NZL-Cache.ps1`, вербов `fix`/`version`/`cache`,
а её оверлей печатал строки, которых нет ни в одном коммите здесь. Порядок
переезда — `docs/RECOVER-OLD-COPY.md`.

## Проверки и текущий статус

**В sandbox проверено:**

- Direct host g++ C++20 builds/runs of `test_chain`, `test_pipeline`, `test_profile`, and the new `test_skeleton` all passed. These cover the bounded raw skeleton parser with synthetic FakeMemory data; they do not validate target-game values.
- Python: `py_compile robrun.py` и `unittest discover -s tests -v`; 12 tests прошли ранее.
- `nzl_il2cpp_tests` (host, g++ 12.2 C++20): 257 проверок, 0 падений — PE32+ заголовки, export directory, thunk'и `E9`/`FF 25`, декодер `mov [rcx+disp]`, обход `domain -> assemblies -> image -> types` на шести раскладках (включая "все поля сдвинуты", "экспорты вырезаны", "геттер декодируется в чужое поле", "образ объявляет 4 типа вместо 16"), поиск слотов RVA по записываемым секциям, бюджеты чтений и отказы на мусоре, измерение `FieldInfo` и подбор `klass->fields`, полная цепочка из семи переходов на синтетическом графе объектов и её обрыв с названной стадией.
- `nzl_protocol_tests` (host, g++ 12.2 C++20): 300 272 проверки, 0 падений — раскладка `NA_SHM`, fuzz `na_user_range`/batch-предикатов, полнота скана против brute-force, отсутствие ливлока resume-VA, unreadable-страницы, byte-budget, PEB walk на синтетическом PEB. Прогнано также под ASan+UBSan.
- `sh nzl/driver/check_driver.sh` — `sc_drv.c` целиком компилируется (`-Wall -Wextra -Werror`, WDK shim) exit 0; `sh nzl/client/check_client.sh` — `sc_client.cpp` exit 0.

**На Windows владельца проверено:**

- Owner-reported Windows validation before the latest safety edits: `NZL-BuildAll.ps1` completed with exit 0 using MSVC 14.51.36231 / Windows SDK 10.0.26100.0; it built `driver.sys` without loading it, built the x64 apps, and passed all four CTest suites. `NZL-Package.ps1` exited 0 and generated package ID `63f9448734a579a296a5c3ce50e0456860d07c2fdd8fd8ae1a5b7d4370dfec62`. That BAT predates the current package safety guard and must not be run.
- Latest source-only driver/package safety edits have not yet been verified by Windows BuildAll or repackaging. This sandbox itself still lacks the Windows toolchain.

**Не проверено:** выполнение EXE в игре; live match и актуальная полнота player render; реальные data/paint rates в игре; live-раскладка `_bonesData`, hierarchy и model-to-world преобразование; точность aim/HP/armor/roles/loot/cars. Runtime-причина 2–3 видимых игроков не установлена.

## Статус и следующий шаг

Windows `BuildAll` и упаковка прошли до последних изменений; повторный `BuildAll` и repackage ещё нужны после синхронизации исправлений. Старый BAT (package ID `63f9448734a579a296a5c3ce50e0456860d07c2fdd8fd8ae1a5b7d4370dfec62`) не содержит новую preflight-проверку и запускать его нельзя.

Live-проверка скелета не выполнена. `crash_info-5.txt` показывает три BugCheck-события 2026-11-27: два `0x1E` (21:56 и 22:18) и один `0x50` (23:14); minidump-список включает ещё файл за 18:03. Все три предоставленных анализа `0x1E` — `STATUS_ACCESS_VIOLATION` при записи в user VA (`0x14dbca20034`, `0x2010bc60034`, `0x20718900454`) во время `ROB RUN.exe`. При packed layout `NA_SHM` первые два адреса — это начало `region` (`+0x34`), что сильно подтверждает ошибку `NaRegion` с записью в shared output при attach к другому процессу; такой write в текущем коде делается уже после detach. Третий адрес — начало `NA_SHM.data` (`+0x454`), но его triage stack обнулён. Анализ последнего `0x50` показывает чтение kernel VA `fffffede9deede7f` в `nt!memcpy <- MiCopyVirtualMemory <- MmCopyVirtualMemory`, возврат в неизвестный модуль `ffff8503`7b01378e`; это согласуется с неверным source VA в kernel-driver copy path. Это не ошибка декодирования костей; вручную отображённый модуль не идентифицирован WinDbg, а dump указал на 75% завершения.

В source workspace `NaBatch` теперь snapshot-ит запрос и проверяет все адреса/границы до `MmCopyVirtualMemory`; `NaBase` также проверяет диапазон PEB перед копированием. Генератор нового пакета отказывает в fresh mapping, если `CrashDumpEnabled != 2`. Эти kernel-driver/package изменения ещё не проверены нативной Windows-сборкой и не входят в уже созданный BAT. Host-тесты и статические проверки прошли, но runtime остаётся остановлен после нескольких BSOD: не запускать ни старый, ни новый BAT, игру или драйвер. После синхронизации исходников запустить `NZL-BuildAll.ps1`, затем `NZL-Package.ps1` и прислать выводы — пакет не запускать. Live Skeleton `SKEL raw`, hierarchy и world-space преобразование остаются неподтверждёнными.
