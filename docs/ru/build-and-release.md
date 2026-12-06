# Сборка и выпуск

## Установка и откат

Установка: скопируйте каталог сборки на целевую машину и запустите `xrkit_app.exe` или `xrkit_cli.exe`. Реестр и службы не используются.

Откат: сохраните каталог предыдущей версии и верните его при необходимости. При ошибке обновления `xrkit_updater.exe` выполняет откат.

По умолчанию распаковка и упаковка пишут в каталог источника; измените путь вывода, если это не нужно. Инструмент не изменяет файлы игры автоматически.

## Требования

- Windows 10/11 x64
- Visual Studio 2022 Build Tools (C++)
- CMake ≥ 3.21, Ninja
- Qt 6.8.3 MSVC 2022 x64
- Python 3.14 (для сборки; в архив входит embeddable Python)

Переменные окружения:

```text
XRKIT_VS       корень VS Build Tools
XRKIT_QT       корень Qt
XRKIT_PYTHON   Python для сборки
```

## Сборка

```bat
scripts\build.ps1                          :: CLI + движок
scripts\build.ps1 -Preset msvc-shell       :: GUI + xrkit_smoke
```

Результаты:

```text
build\msvc-release\tools\cli\xrkit_cli.exe
build\msvc-shell\src\shell\xrkit_app.exe
build\msvc-shell\src\shell\xrkit_smoke.exe
```

## smoke

`xrkit_smoke.exe` — отдельная офскрин-самопроверка. Она не входит в основной интерфейс и не поставляется в релизе.

- `xrkit_app.exe` не содержит `--smoke`;
- при упаковке smoke временно копируется и удаляется после проверки;
- итоговая строка:

```text
SHELL-SMOKE ok checks=N failed=0 not_covered=0
```

## Упаковка

```bat
xrkit_cli --build-package version.json 2.0.0 BETA <номер_канала>
xrkit_cli --build-package version.json 2.0.0 BETA <номер_канала> --prebuilt
```

- `--prebuilt` не пересобирает программу, только считает хэши и упаковывает;
- `scripts\package.ps1` вызывается из `--build-package`; при ручном вызове нужны все параметры:

```bat
scripts\package.ps1 -BuildIndex <номер_канала> -VersionString "x.y.z.<build>" -ExeSha256 <sha256>
```

Результат — каталог:

```text
dist\<основная_версия>\<метка>\<номер_канала>\
```

В пакет входят:

- `xrkit_app.exe`, `xrkit_cli.exe`, `xrkit_plugin_manager.exe`, `xrkit_updater.exe`;
- файлы Qt, Python и ffmpeg;
- `README.txt`, `version.txt`, лицензия;
- `lang\ru.json` и `docs\ru\`, если они включены.

При упаковке выполняются smoke, Python-хост, цепочка плагинов и IX-Ray selftest. Старые каталоги не удаляются автоматически.

## Выпуск

```bat
scripts\release.ps1 -Index <номер_канала> -Version 2.0.0 -Mark BETA
```

Скрипт выполняет:

1. увеличивает `build_counter`, записывает `version.h` и ресурсы версии;
2. собирает `msvc-shell` и `msvc-release`;
3. выполняет `--build-package --prebuilt`;
4. проверяет `version.txt`, версию CLI, VERSIONINFO приложения и хэши.

Скрипт только собирает, упаковывает и проверяет; публикация выполняется отдельно.

## Модель версий

- `version.json.build_counter` — единственный номер сборки, увеличивается на единицу;
- стабильная версия: `x.y.z`;
- тестовая версия: `x.y.z.<build>`;
- канал (ALPHA/BETA/RC) — только метка;
- тестовые сборки сравниваются по build; стабильная версия выше тестовой той же версии.

## GitHub и npm

- BETA/RC публикуются как GitHub Prerelease; стабильные — как Release;
- в одном Release один zip;
- имя asset — `<build>.zip`, tag — строка версии;
- npm публикуется через `.github/workflows/publish-update-npm.yml`;
- версия npm преобразуется в допустимый `x.y.z-<build>`.

## Проверки

```bat
third_party\python-embed\python.exe tests\run_ci.py --fast
```

- `--fast`: отсутствие внешних компонентов считается предупреждением;
- release-режим: любой SKIP считается ошибкой;
- при ручной сборке задайте `XRKIT_PYTHON`.

## Частые проблемы

| Симптом | Что делать |
|---|---|
| `vcvars 环境导出失败` | Проверьте `VC\Auxiliary\Build\vcvars64.bat` в `XRKIT_VS` |
| `LNK1104` не открывает exe | Закройте запущенные `xrkit_app`, `xrkit_plugin_manager`, `xrkit_cli` |
| Ошибка самопроверки пакета | Проверьте `logs`, наличие `qoffscreen.dll` и runtime Python |
| smoke завершается с ошибкой | Используйте самопроверку через `--build-package` |
| build CLI не совпадает с `version.txt` | Проверьте, что `--write-version` выполнен и в `version.txt` есть `build=` |
