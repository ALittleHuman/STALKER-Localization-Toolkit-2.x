# Справочник CLI (`xrkit_cli.exe`)

Ниже перечислены основные команды. Полный список параметров — в самой программе:

```bat
xrkit_cli --help
xrkit_cli --help <команда>
xrkit_cli --actions
```

## Общие правила

- Коды возврата: `0` — успех; `1` — ошибка; `3` — действие не выполнено (неверные аргументы, защита записи или ожидание подтверждения).
- Пути с пробелами и не-ASCII символами заключайте в кавычки; лучше использовать абсолютные пути.
- Названия кодировок — стандартные; при сомнении используйте `auto`.
- Список `--only`: один путь внутри пакета на строку, разделитель `/`, регистр важен.

## Просмотр ресурсов

```bat
xrkit_cli --dump <файл_пакета> [формат_DB]
```

Выводит записи DB или SquashFS; только чтение. Формат определяется автоматически, если не указан.

## Снимки и отслеживание изменений

```bat
xrkit_cli --snapshot <корень> <out.json>
xrkit_cli --diff-snapshot <старый.json> <новый.json>
xrkit_cli --track <baseline_dir> <current_dir> <out_dir> [--baseline old.json] [--rehash]
```

- `--snapshot` создаёт файловый manifest.
- `--diff-snapshot` сравнивает два manifest.
- `--track` делает файловую предварительную проверку и сравнивает текст XML по записям.

## Сравнение XML

```bat
xrkit_cli --xml-compare-dirs <каталогA> <каталогB> [--mode stats|text]
```

`stats` сравнивает количество ID и файлов; `text` сравнивает содержимое.

## Извлечение текста

```bat
xrkit_cli --extract-text <исходный_каталог> <каталог_вывода> [--prefix p] [--id-prefix p] [--lang rus] [--clean]
```

Источником может быть `scripts`, `gameplay`, корень игры или корень addons. Относительная структура сохраняется; таблицы текста записываются в `configs/text/<lang>/`.

```bat
xrkit_cli --extract-pack <исходный_корень> <корень_вывода> [--no-language-pack] [--no-rewritten]
```

Извлекает текст по веткам скриптов и конфигов и объединяет таблицы.

## Сканирование языкового пакета

```bat
xrkit_cli --langpack-scan <пакет_или_каталог>
```

Определяет языковые каталоги, конфигурацию шрифтов и ресурсы; файлы не изменяет.

## Сборка пакета локализации

```bat
xrkit_cli --font-pack ^
  --ref <эталонный_пакет|builtin> ^
  --text-root <корень_перевода|корень_пакета> ^
  --out <каталог_вывода> ^
  [--font <TTF>] [--font-weight 700] ^
  [--game SoC|ClS|CoP] [--langs chs] ^
  [--on-missing fail|warn] ^
  [--patch-offsets 3,-1] ^
  [--jsgme --jsgme-name <имя>]
```

- `--ref builtin` поддерживает SoC, ClS и CoP; для IX-Ray нужен эталонный пакет.
- `--text-root` может указывать на корень пакета, `gamedata`, каталог текстов или языковой каталог.
- Без `--font` инструмент ищет подходящий китайский шрифт.
- `--patch-offsets` создаёт патчи размера; при JSGME каталог называется `MODS\字号补丁 字号+N\`.
- `--jsgme-name` задаёт имя базового MOD; автоматический номер не добавляется.

Патч размера IX-Ray:

```bat
xrkit_cli --font-size-patch <эталонный_пакет> <offset> <каталог_вывода>
```

Изменяет только размеры в `fonts.ltx`, не перерисовывает TTF.

## Версия и упаковка

```bat
xrkit_cli --version
xrkit_cli --write-version <версия> <метка> <номер>
xrkit_cli --build-package <version.json> <версия> <метка> <номер> [--prebuilt]
xrkit_cli --exe-version <exe>
xrkit_cli --sha256 <файл>
```

## Диагностика и плагины

```bat
xrkit_cli --python-host
xrkit_cli --py-plugins <каталог>
xrkit_cli --py-plugin-call <каталог> [JSON]
xrkit_cli --ui-facade
```

`xrkit_smoke.exe` — отдельная программа самопроверки, не действие CLI и не входит в релиз.
