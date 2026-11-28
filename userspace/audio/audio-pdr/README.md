# ADSP audio bring-up fix (SM-W737)

> **В этом репозитории** весь аудио-стек ставится из `userspace/audio/`:
> `sudo userspace/audio/install.sh`. Helper устанавливается в
> `/usr/lib/gb2-hw/gb2-audio-recover`, unit — в
> `/usr/lib/systemd/system/`. Разделы ниже описывают историю пакета `gb2-hw`
> и диагностику; пути `/usr/local/lib/gb2-audio/` относятся к старой ручной
> установке.

> **С 2026-11-22 фикс входит в пакет `gb2-hw` начиная с версии `1.1.9+valadis4`.**
> Пакет ставит те же файлы в `/etc/modprobe.d/`, `/usr/lib/gb2-hw/` и
> `/usr/lib/systemd/system/`, дописывает `qcom_pd_mapper` в
> `/etc/initramfs-tools/modules` и пересобирает initramfs. Отдельный
> `install.sh` нужен только для более старых `gb2-hw`; при наличии пакетной
> версии он сразу выходит.

## Симптом

После загрузки нет звука: `cat /proc/asound/cards` → `--- no soundcards ---`,
PipeWire показывает только `Dummy Output`, в deferred probe висит карта:

```
sound    msm-snd-sdm845: MultiMedia1: error getting cpu dai name
```

Работает нестабильно: в одной загрузке звук есть, в другой нет.

## Причина

`apr` (rpmsg-канал `apr_audio_svc`) не регистрирует сервисы `q6core`, `q6afe`,
`q6asm`, `q6adm`, потому что у них в DT стоит

```
qcom,protection-domain = "avs/audio", "msm/adsp/audio_pd";
```

Сервисы создаются только после PDR-события «домен поднялся». Домен поднимает
ADSP, но сразу после старта ADSP запрашивает у AP карту PD через SERVREG
locator. На AP её отдаёт модуль `qcom_pd_mapper` — как auxiliary-драйвер на
устройствах `qcom_common.pd-mapper.*`, которые создаёт `qcom_q6v5_pas`.

`qcom_q6v5_pas` грузится udev'ом по modalias и сразу стартует ADSP, а
`qcom_pd_mapper` udev успевает загрузить не всегда. Если ADSP спросил карту
раньше — ответа нет, аудио-PD не стартует, APR-сервисы не появляются, DAI
`MultiMedia1` не существует, карта навсегда остаётся в `deferred probe`.
Отсюда «повезло / не повезло» между загрузками.

Проверка, что дело именно в этом: при уже загруженном `qcom_pd_mapper`
рестарт ADSP возвращает звук без перезагрузки:

```bash
sudo sh -c 'echo stop > /sys/class/remoteproc/remoteproc0/state'
sudo sh -c 'echo start > /sys/class/remoteproc/remoteproc0/state'
ls /sys/bus/aprbus/devices     # появляются aprsvc:service:4:3/4/7/8
```

## Что делает фикс

1. `/etc/modprobe.d/gb2-audio-pdr.conf` — `softdep qcom_q6v5_pas pre:
   qcom_pd_mapper`: драйвер pd-mapper регистрируется **до** того, как
   `qcom_q6v5_pas` создаст aux-устройства и запустит ADSP.
2. `qcom_pd_mapper` добавлен в `/etc/initramfs-tools/modules` — модуль поднят
   ещё до rootfs/udev, гонка исключена полностью.
3. `gb2-audio-recover.service` — страховка: если через 15 с после
   `multi-user.target` APR-сервисов нет, один раз перезапускает ADSP
   (`remoteproc0`), чтобы он заново запросил PD-map. В нормальной загрузке
   скрипт выходит сразу и ничего не трогает.

PDR при этом сохраняется — при реальном крахе ADSP сервисы корректно
снимаются и поднимаются заново.

## Как это встроено в пакет

Пакет `gb2-hw_1.1.9+valadis4_arm64.deb` собран из `1.1.9+valadis3`:

* добавлены `etc/modprobe.d/gb2-audio-pdr.conf`,
  `usr/lib/gb2-hw/gb2-audio-recover`,
  `usr/lib/systemd/system/gb2-audio-recover.service`;
* `gb2-audio-pdr.conf` добавлен в `DEBIAN/conffiles`;
* в `postinst` добавлены два блока: удаление старой ручной копии
  (`/etc/systemd/system/gb2-audio-recover.service`,
  `/usr/local/lib/gb2-audio/`) с последующими `daemon-reload` и `enable`,
  и идемпотентная запись `qcom_pd_mapper` в
  `/etc/initramfs-tools/modules` перед `update-initramfs`;
* версия поднята до `1.1.9+valadis4`, добавлен `changelog.Debian.gz`.

## Установка (для старых gb2-hw)

```bash
cd fixes/audio-pdr
sudo ./install.sh
```

Скрипт идемпотентный: после обновления ядра/пакета `gb2-hw` его можно просто
запустить снова.

## Проверка

Сразу (если звук уже работает) — сервис не должен ничего делать:

```bash
systemctl status gb2-audio-recover.service
journalctl -t gb2-audio -b
```

После перезагрузки:

```bash
cat /proc/asound/cards                 # 0 [Book2]: sdm845 - Book2
ls /sys/bus/aprbus/devices             # aprsvc:service:4:3 4:4 4:7 4:8
sudo dmesg | grep -E 'Adding APR|wcd934x|msm-snd-sdm845'
wpctl status                           # Built-in Audio: speakers/mic
```

## Откат

```bash
sudo systemctl disable --now gb2-audio-recover.service
sudo rm -f /etc/systemd/system/gb2-audio-recover.service \
           /usr/local/lib/gb2-audio/gb2-audio-recover \
           /etc/modprobe.d/gb2-audio-pdr.conf
sudo sed -i '/^qcom_pd_mapper$/d' /etc/initramfs-tools/modules
sudo update-initramfs -u -k all
sudo systemctl daemon-reload
```

## Альтернатива (если PDR когда-нибудь снова начнёт мешать)

Убрать `qcom,protection-domain` у `service@3/4/7/8` в DTS — тогда `apr`
регистрирует сервисы сразу, вообще без PDR. Это надёжнее по факту
инициализации, но теряется корректная обработка краха ADSP, поэтому в этом
фиксе выбран вариант с порядком загрузки.
