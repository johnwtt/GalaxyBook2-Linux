# gb2-led — индикатор состояния (KTD2026) на Galaxy Book2

Индикатор на боку корпуса (синий/красный/зелёный) — это RGB-светодиод
**Kinetic KTD2026** на шине **I2C3** (`0x888000`, алиас `i2c2`) по адресу
**0x30**. Windows управляет им драйвером `KTD2026_LED.sys`, который
привязывается к ACPI-устройству `\_SB.LED1` (`_HID = SAM0608`).

Описание устройства найдено в сервисном разделе **PLAT** (`/dev/sdc2`,
`ACPI/ACPI.elf` → DSDT):

```
Device (LED1)
    _HID = "SAM0608"
    _DEP = \_SB.I2C3
    _CRS: I2cSerialBusV2 (0x30, 400 kHz, 7-bit, "\\_SB.I2C3")
```

`\_SB.I2C3` — контроллер с MMIO-базой `0x00888000`, то есть DT-узел
`i2c@888000`.

## Архитектура: контроль у ядра

Пользовательского демона больше нет. Индикацией управляет штатный
**kernel power-supply LED trigger**:

```
sbs-7-000b-charging-orange-full-green
```

Он зарегистрирован ядром (`drivers/power/supply/power_supply_leds.c`) и
сам реагирует на события батареи:

| Состояние | Индикация |
|---|---|
| `Charging` | оранжевый `(255,128,0)` |
| `Full` | зелёный `(0,255,0)` |
| иначе | выключен |

Триггер включается один раз при загрузке сервисом
`gb2-led-kernel.service` (oneshot, `gb2-led-kernel`), дальше ядро
делает всё само — без опроса sysfs и без userspace.

### Ремап яркости

KTD2026 имеет 192 уровня тока (регистр 0..191), а LED-класс и
power-supply-триггеры ядра используют шкалу 0..255. Поэтому в DKMS-копии
`leds-ktd202x.c`:

- `max_brightness` выставлен в **255**;
- при записи в регистр значение масштабируется `255 → 0..191`
  (`KTD202X_HW_MAX_BRIGHTNESS`).

Так значения триггера `(255,128,0)` и `(0,255,0)` попадают в чип
корректно: оранжевый получается `(191,96,0)`, зелёный `(0,191,0)`.
`multi_intensity` и `brightness` в sysfs тоже стали 0..255.

### Ограничение штатного триггера

Он не умеет мигать красным при разряде `<= 15 %` — такого триггера в
ядре нет. Если это критично, можно добавить свой kernel-триггер
(`w737-status`), который будет считать градиент и мигать; текущая
архитектура это позволяет, но это уже отдельный драйвер.

Старый userspace-демон с градиентом и миганием сохранён в `legacy/` для
справки.

## Установка

Исходник модуля лежит в `dkms/gb2-led-1.0`, а установщик — в этом каталоге:

```bash
sudo ./install.sh
sudo reboot
```

`install.sh` собирает модуль из `../../dkms/gb2-led-1.0` (или из каталога
`$GB2_LED_DKMS`), устанавливает его и патчит установленный DTB через
`patch-dtb.py`. Если DTB ещё не содержит узла `status-led@30`, скрипт
завершится ошибкой — такой DTB нужно обновить из `kernel/dts/w737.dts`.

## Перехват управления

Штатный триггер можно временно отключить и вернуть. Для этого —
`gb2-led-claim`: он берёт `flock` на `/run/gb2-led/led.lock`, сохраняет
активный триггер, пишет `none`, выполняет команду и восстанавливает
триггер на выходе.

```bash
# Держать LED 60 секунд (ядро на это время отключено)
sudo gb2-led-claim -t 60

# Выполнить команду, удерживая LED
sudo gb2-led-claim sh -c 'echo "255 0 0" > /sys/class/leds/rgb:status/multi_intensity; sleep 30'

# Радуга на 30 секунд; триггер отключается и возвращается сам
sudo gb2-led-rainbow 30
sudo gb2-led-rainbow 0          # бесконечно, Ctrl-C
```

`gb2-led-claim` выставляет `GB2_LED_CLAIMED=1` для дочерней команды,
поэтому `gb2-led-rainbow` под ним не отключает триггер второй раз.
Если писать в sysfs напрямую без claim, ядро перезапишет значение при
следующем событии батареи.

## Проверка

```bash
sudo gb2-led-check          # модуль, сервис, триггер, лок, интенсивность
sudo gb2-led-check test     # R/G/B по 2 с (триггер снимается и возвращается)
```

## Состав

- DKMS-модуль `dkms/gb2-led-1.0` (`leds-ktd202x.c`)
- DTS: `kernel/dts/w737.dts` — узел `kinetic,ktd2026` с `multi-led`
  (в вендорном DTB ему соответствует `patch-dtb.py`)
- `/usr/lib/gb2-hw/gb2-led-kernel` + `gb2-led-kernel.service`
- `/usr/bin/gb2-led-claim`, `gb2-led-rainbow`, `gb2-led-check`
- `/usr/share/doc/gb2-hw/README.gb2-led`
- `leds_ktd202x` в `/etc/modules-load.d/gb2-hw.conf`

## Откат

```bash
sudo systemctl disable --now gb2-led-kernel
sudo rm -f /usr/lib/systemd/system/gb2-led-kernel.service \
           /usr/lib/gb2-hw/gb2-led-kernel \
           /usr/bin/gb2-led-claim /usr/bin/gb2-led-rainbow \
           /usr/bin/gb2-led-check
sudo systemctl daemon-reload
sudo cp /usr/lib/gb2-hw/dtbs/w737.dtb.bak-led-<дата> /usr/lib/gb2-hw/dtbs/w737.dtb
sudo reboot
```

## Замечание по железу

В ACPI `DeviceState` для `\_SB.LED1` (`\_SB.PEP0.OPMD`) прописана
конфигурация **PMIC GPIO 1** как цифрового выхода. На живой системе
(PM8998, `gpiochip` base 663) линия `hwirq 1` уже стоит `out high` —
её подняла прошивка/bootloader. В Linux она никем не запрошена.
