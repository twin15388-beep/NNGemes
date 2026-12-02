# Папка `D:\NZL Rob run v2` — не этот проект

## Что случилось (2026-12-01)

Владелец запустил в `D:\NZL Rob run v2`:

```
.\NZL.bat fix
[NZL] No such tool: fix
[NZL] Looked for: D:\NZL Rob run v2\tools\NZL-fix.ps1
...
    doctor build load overlay probe report crash dump collect package analyze repin update clean
```

Три факта из этого вывода:

1. В `tools\` нет `NZL-Fix.ps1`, `NZL-Version.ps1`, `NZL-Cache.ps1`,
   `NZL-Drop.ps1` — то есть вербы `fix`, `version`, `cache`, `drop` не существуют
   в этой копии.
2. Список вербов не совпадает ни с одним коммитом этого репозитория: здесь с
   Round 17 есть `fix`, `one`, `dist`, `repin`, и `NZL.bat` печатает первой
   строкой `[NZL] Project: … source=rNN`.
3. Значит `git pull`, который делает `fix`, в этой папке никогда не выполнялся:
   папка не является клоном этого репозитория (или является клоном другого).

Отсюда все «не работает после апдейта»: exe в `build-nzl\Release` собран из
кода, которого нет в этой ветке, и его строки (`[classes] run 0: rva=…`,
`[classes] relocation checked …`) не существуют ни в одном коммите здесь
(`git log --all -S` по ним пуст).

## Как переехать (5 минут, старую папку не трогать)

**Сначала про ветку.** Проект живёт не в `main`, а в рабочей ветке, и каждая
сессия — своя ветка. Пока эти строки писались, актуальна
`arena/037f6d53-nngemes` (`r25`). Старая ссылка на
`arena/2d89aa16-nngemes` — это `r24`, то есть **без** исправлений round 25:
если скачать её, получишь ровно ту «старую сборку», из-за которой всё началось.
Точное имя ветки всегда в `HANDOFF.md` (последний `## Round NN`) и в
`[NZL] Project: … source=rNN`, которое печатает `NZL.bat`.

Вариант A — если установлен `git` (правильный: ветка сама подтягивает обновления):

```powershell
cd D:\
git clone --branch arena/037f6d53-nngemes https://github.com/twin15388-beep/NNGemes "NZL Rob run v3"
cd "D:\NZL Rob run v3"
.\NZL.bat transfer
```

Вариант B — без `git`, обычным браузером:

1. Скачать архив **нужной** ветки:
   `https://codeload.github.com/twin15388-beep/NNGemes/zip/refs/heads/arena/037f6d53-nngemes`
2. Распаковать так, чтобы получилось `D:\NZL Rob run v3\NZL.bat`
   (внутри zip один каталог `NNGemes-arena-037f6d53-nngemes`, его содержимое и
   переносится в `NZL Rob run v3`).
3. В PowerShell:
   ```powershell
   cd "D:\NZL Rob run v3"
   .\NZL.bat transfer
   ```
   `transfer` (и `fix`) работают и без `.git`: шаг `git pull` пропускается.

Вариант C — перенос **с этого ПК на другой** без GitHub вообще. На машине, где
уже лежит правильная копия:

```powershell
.\NZL.bat transfer
```

Он печатает паспорт папки (путь, ветка, коммит, rNN), обновляет отпечаток
`GameAssembly.dll`, собирает всё, проверяет, что exe не старше исходников, и
кладёт в `transfer\` два архива плюс `RESTORE.ps1`. На другом ПК — распаковать
и запустить `RESTORE.ps1`, затем `.\NZL.bat transfer` уже там.

## Как убедиться, что теперь это правильная копия

```
PS> .\NZL.bat version
[NZL] исходники: r25 (round 25)
[NZL] самый свежий исходник: … nzl_version.h
[NZL] build-nzl\Release\nzl_overlay.exe  …  [ок]
```

И первая строка любой команды:

```
[NZL] Project: D:\NZL Rob run v3\ source=r25
```

`source=unknown` означает чужую папку — тогда ничего дальше запускать не нужно.

## Что делать в старой папке

Ничего. Не собирать, не запускать: её exe не умеет ни мерить новый билд, ни
сообщать версию. Данные для диагностики новая копия кладёт сама в
`%USERPROFILE%\Dropbox\NZL` (`[diag] logs mirror to …`).
