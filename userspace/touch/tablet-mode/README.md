# w737-tablet-mode

Демон, который включает «режим планшета» в GNOME на Samsung Galaxy Book2
(W737): касание экрана пальцем → `SW_TABLET_MODE=1`, движение мыши или
нажатие клавиши → `SW_TABLET_MODE=0`. Стилус **нейтрален** для tablet mode:
он не включает и не выключает его. Пока стилус в зоне действия, тачскрин
захватывается и не пропускает касания ладонью/пальцем.

У W737 нет аппаратного переключателя tablet mode, поэтому GNOME сам никогда
не переходит в режим планшета. Демон создаёт через `/dev/uinput` виртуальное
устройство `w737-tablet-switch` с переключателем `SW_TABLET_MODE`; mutter
(libinput) видит его и включает, в частности, автоматическую экранную
клавиатуру.

## Поведение

| Событие | Результат |
|---|---|
| касание пальцем: `BTN_TOUCH` / `BTN_TOOL_FINGER` = 1 или `ABS_MT_TRACKING_ID >= 0` | tablet mode **ON** |
| стилус: `BTN_TOOL_PEN` или `BTN_TOOL_RUBBER` | tablet mode **не меняется** (ни ON, ни OFF) |
| стилус в proximity (`BTN_TOOL_PEN`/`BTN_TOOL_RUBBER`) | тачскрин **отключён** через `EVIOCGRAB` |
| стилус ушёл из proximity (с debounce 150 мс) | тачскрин снова **включён** |
| нажатие любой клавиши с кодом `<= 0xff` | tablet mode **OFF** |
| `REL_X`/`REL_Y` с ненулевым значением | tablet mode **OFF** |

Устройства ищутся в `/dev/input/event*` и пересматриваются раз в 2 секунды,
поэтому горячее подключение мыши/клавиатуры подхватывается. Устройства с
именем, начинающимся на `w737-`, игнорируются — это собственный виртуальный
переключатель.

Стилус и тачскрин теперь классифицируются отдельно: тачскрин — это
`INPUT_PROP_DIRECT` + `ABS_MT_POSITION_X/Y` без pen-tool, стилус — устройство
с `BTN_TOOL_PEN`/`BTN_TOOL_RUBBER`. Пока стилус находится в proximity,
демон держит тачскрин через `EVIOCGRAB`, поэтому ладонь и пальцы не мешают
рисованию. При уходе стилуса grab снимается, и тачскрин сразу возвращается.

При старте демон сразу включает tablet mode; первое движение мыши или
нажатие клавиши его выключает.

Текущее состояние пера при старте/рестарте читается через `EVIOCGKEY`, поэтому
если перо уже висит над экраном, тачскрин захватывается сразу, не дожидаясь
следующего «ухода-прихода». Если `EVIOCGRAB` не удался (например, `EBUSY`),
демон повторяет попытку каждые 200 мс, пока перо остаётся в зоне.

## Сборка и установка

```bash
cd tablet-mode
make
sudo install -m 0755 w737-tablet-mode /usr/bin/w737-tablet-mode
sudo systemctl restart w737-tablet-mode
```

Проверка:

```bash
systemctl status w737-tablet-mode
journalctl -u w737-tablet-mode -n 30 --no-pager
```

В журнале должны быть строки вида:

```
w737-tablet-mode: device /dev/input/event0 'w9013 2D1F:005D Stylus' touchscreen=0 pen=1 kbd=0 mouse=0
w737-tablet-mode: device /dev/input/event2 'hid-over-i2c 06CB:5810' touchscreen=1 pen=0 kbd=0 mouse=0
w737-tablet-mode: tablet mode ON
w737-tablet-mode: stylus in proximity
w737-tablet-mode: touchscreen disabled /dev/input/event2 (stylus in proximity)
w737-tablet-mode: stylus out proximity
w737-tablet-mode: touchscreen enabled /dev/input/event2 (stylus away)
```

## Ручное переключение

```bash
sudo w737-tablet-mode on 5     # включить на 5 секунд
sudo w737-tablet-mode off 5    # выключить на 5 секунд
sudo w737-tablet-mode -v       # демон с подробным логом
```

`on`/`off` создают отдельный временный переключатель, поэтому их удобно
использовать для проверки реакции GNOME, не трогая основной сервис.

## Откат на бинарник из пакета

Перед установкой исходный бинарник сохраняется в
`/var/backups/w737-tablet-mode.orig`. Вернуть его можно так:

```bash
sudo install -m 0755 /var/backups/w737-tablet-mode.orig /usr/bin/w737-tablet-mode
sudo systemctl restart w737-tablet-mode
```

Либо переустановить пакет:

```bash
sudo apt install --reinstall ~/gb2-hw_1.1.9+valadis4_arm64.deb
```

## Почему не расширение GNOME Shell

Расширение может только реагировать на события внутри оболочки, но не может
создать системный переключатель `SW_TABLET_MODE`: его читает mutter через
libinput. Поэтому это отдельный демон, а не extension.
