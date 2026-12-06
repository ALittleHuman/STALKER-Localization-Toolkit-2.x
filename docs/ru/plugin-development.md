# Разработка плагинов

> API плагинов — экспериментальный Python API. `PLUGIN_API` — версия контракта (сейчас 2), не бинарный ABI.

## Загрузка и каталоги

```text
plugins/
  hello.py                однофайловый плагин
  multi/                  плагин-каталог
    plugin.py             точка входа
    __init__.py
    helper.py
```

- Загрузчик просматривает только верхний уровень `plugins\`.
- Для одного файла ключ — имя файла.
- Для каталога ключ — имя каталога; вход `plugin.py` или `__init__.py`.
- Отключённые плагины не загружаются; причина видна в менеджере плагинов.
- Межплагинный import разрешён после объявления в `PLUGIN_INFO["depends"]`; в runtime-колбэках используйте `api.services.call`.

## Минимальный плагин

```python
PLUGIN_API = 2
PLUGIN_INFO = {
    "name": "Hello",
    "version": "1.0",
    "description": "Пример плагина",
}

def register(api):
    api.log("Hello: зарегистрирован")

    def build():
        api.ui.label(None, "Страница плагина")
        api.ui.button(None, "Запуск", lambda: api.log("clicked"))

    api.register_tool("hello", build, 100, "", "Пример", "Hello")
```

- `register(api)` вызывается в главном потоке UI; не выполняйте там тяжёлую работу.
- `register_tool(name, build, order=0, replaces="", subtitle="", title="")` регистрирует страницу.
- `replaces` заменяет существующую страницу; пустое значение создаёт новую.
- `build()` также вызывается в главном потоке UI.
- Необязательный `headless(api, args)` используется `xrkit_cli --py-plugin-call`; не обращайтесь к виджетам.

## API и потоки

| Часть | Назначение | Поток |
|---|---|---|
| `api.ui` | Виджеты, диалоги, задачи, деревья и списки | В основном главный поток |
| `api.engine` | Распаковка, упаковка, текст, шрифты, XML, видео, патчи | Можно из worker |
| `api.host` | Настройки, процессы, пути, HTTP | См. ниже |

### UI

- Виджеты: `label`, `button`, `row`, `checkbox`, `entry`, `text`, `combo`, `list`, `tree`, `tabs`, `drop_box`
- Чтение и запись: `set_text`, `get_text`, `set_enabled`, `set_checked`, `set_progress`, `log`
- Дерево: `tree_set_columns`, `tree_set_root`, `tree_set_children`, `tree_on_expand`, `tree_on_check`, `tree_set_filter`, `tree_selected_keys`
- Список: `list_set_row_count`, `list_set_row_text`, `list_selected_rows`
- Меню: `button_on_menu`, `context_menu`
- Диалоги: `ask_directory`, `ask_open_file`, `ask_save_file`, `ask_yes_no`, `pick_font`
- Задачи: `task_panel`, `task_run`, `task_status`, `task_cancel`, `task_on_message`

Полный список — в `xrkit_cli --ui-facade`.

### Потоки

- В worker разрешены `ui.task_cancel_requested`, `ui.on_ui_thread`, `ui.post`.
- `ui.post(fn, *args)` можно вызывать из любого потока; колбэк выполняется в UI-потоке.
- Рекомендуемый порядок: главный поток читает значения → worker вызывает движок → сообщение возвращается в главный поток → обновление виджетов.
- При отсутствии heartbeat 30 секунд срабатывает watchdog; долгие задачи выполняйте в worker.

### Жизненный цикл

```python
def shutdown(api):
    ...  # остановить потоки, процессы и таймеры

def register(api):
    api.on_unload(lambda: ...)
```

Перед reload, обновлением, отключением и выходом вызывается `shutdown(api)`, затем `on_unload`. В колбэках не трогайте виджеты.

## `api.host`

- `pref_get` / `pref_set`: чтение и запись `xrkit_user.ltx`
- `data_dir` / `cache_dir`: каталоги плагина
- `run_process`: запуск внешней программы
- `start_process` / `stop_process` / `process_alive`: долгоживущие процессы
- `http_get` / `http_post`: блокирующий HTTP
- `http_download` / `http_download_async`: загрузка через общий менеджер, с частями, отменой и докачкой
- `http_download_status` / `http_cancel`: состояние и отмена
- `api.supports(...)`: проверка возможностей хоста

Синхронные сетевые вызовы выполняйте в worker. При выключенной сети запросы плагинов отклоняются или требуют подтверждения.

## Сеть и SQLite

- В архив входят Python SSL и sqlite3.
- Задавайте свои таймауты и ограничения размера.
- Файлы SQLite храните в каталоге данных плагина.
- Не используйте одно соединение SQLite из разных потоков.

## Условия, drag & drop и расширения

- `when` поддерживает словари, вызываемые объекты и истинные значения.
- `ui.drop_box(parent, on_file, placeholder, width)` принимает локальные файлы.
- `register_decryptor(check, decrypt)`: `check` должен быть дешёвым, `decrypt` выполняется в worker.
- `register_format(name, handler)`: пользовательский формат пакета.
- `register_compare_mode(spec, compare)`: режим сравнения.

## Отладка

| Средство | Назначение |
|---|---|
| `xrkit_cli --py-plugins <dir>` | Состояние загрузки, ошибки и причины отключения |
| `xrkit_cli --ui-facade` | Доступные методы UI |
| `logs/log_*.txt` | Журнал хоста |
| `xrkit_plugin_manager.exe` | Просмотр и включение/отключение плагинов |

Плагины работают в процессе хоста. Падение, побочные эффекты import и бесконечный цикл влияют на программу; тяжёлую работу лучше выносить в worker или отдельный процесс.
