# openmediavault-fanctl

A small, self-contained fan controller and thermal alarm for **OpenMediaVault**
running on the **ECS GLKD-I2-N4120** (Intel Celeron N4120) board, whose system
fan is wired to an **ITE IT8625E** Super I/O chip.

The stock `it87` kernel driver cannot bind to this chip: ACPI claims the I/O
range (`ECIO` OperationRegion starting at `0xA20`) and the driver aborts with
`Device or resource busy`. Disabling ACPI resource checking is not an option
for a NAS, so this project talks to the very same index/data registers that
the firmware itself uses — through a tiny helper, serialised with a lock, and
without loading any kernel module.

```
┌──────────────┐   RPC    ┌──────────────┐  fork/exec  ┌──────────────┐
│  OMV web UI  │ ───────► │   fanctld    │ ──────────► │    fanreg    │ ──► IT8625E
│  dashboard   │          │  (python3)   │             │     (C)      │     ports
└──────────────┘          └──────┬───────┘             └──────────────┘
                                 │ writes /run/fanctl/status.json
                                 ▼
                          OMV dashboard widget
```

## Features

* **Two independent fan curves** — one for the CPU (hottest core/package
  sensor) and one for the hottest disk. The higher duty cycle wins, each with
  its own hysteresis.
* **Thermal alarm** — PC speaker siren when the CPU or any disk exceeds a
  configurable threshold, with a distinct long-beep pattern.
* **SMART alarm** — `SMART FAILED`, any `FAILING_NOW` attribute, or configurable
  limits on the key ATA attributes: `Reallocated_Sector_Ct`,
  `Current_Pending_Sector`, `Offline_Uncorrectable`, `Reported_Uncorrect`,
  `Command_Timeout`, `Reallocated_Event_Count`, `End-to-End_Error`; growth of
  `UDMA_CRC_Error_Count` (cable problems) and remaining SSD endurance.
* **Standby-safe disk polling** — SMART is queried only for disks that are
  already doing I/O; sleeping disks are never woken up and are reported as
  `(sleeping)`.
* **Fail-safe by design** — any fatal error restores the motherboard's own
  automatic fan control, so the fan keeps spinning even if the daemon dies.
* **Everything is configurable in the OMV UI** — a settings page, three
  dashboard widgets and a graphical curve editor.
* **Localized** — the OMV page, widgets and the curve editor follow the
  browser/system language (English and Russian are included).

## Localization

The web UI strings are plain gettext `msgid`s; the bundled translations live in
`omv/usr/share/openmediavault/locale/<lang>/openmediavault-fanctl.po` and are
merged into the OMV language files by `omv-mkworkbench i18n` (the package
post-install step does this automatically).

Currently included: `en` (source strings) and `ru_RU`.

To add a language, copy the `.po` to a new locale directory, translate the
`msgstr` entries and run:

```sh
sudo omv-mkworkbench i18n
sudo systemctl restart openmediavault-engined
```

The dashboard widgets and the curve editor are not rendered by the OMV
workbench, so they translate their own strings. The widgets are served by a
small read-only RPC service (`FanCtlWeb` in `/var/www/openmediavault/rpc/`)
that runs inside the web backend and therefore sees the browser's
`Accept-Language` header — calls forwarded to the `omv-engined` daemon do not
carry any HTTP headers. The curve editor uses `navigator.language`.

## Requirements

* OpenMediaVault 7 or 8 (tested on 8.7) on Debian 12/13.
* `python3`, `smartmontools` and `hdparm` (installed automatically as
  dependencies).
* Root access: the helper needs `ioperm()` on ports `0xA20`–`0xB1F`.
* An IT8625E-based board with the fan on channel 1. Other Super I/O models are
  not supported.

## Installation

### From a .deb package

```sh
sudo dpkg -i openmediavault-fanctl_0.1.0_amd64.deb
sudo apt-get install -f        # pull in dependencies if needed
```

The package builds the C helper during packaging, so the `.deb` is
architecture specific (`amd64`, `arm64`, …).

### From source

```sh
sudo apt-get install build-essential python3 smartmontools hdparm
git clone https://github.com/SVorozhbit/openmediavault-fanctl.git
cd openmediavault-fanctl
make
sudo make install
sudo systemctl daemon-reload
sudo systemctl enable --now fanctl
sudo omv-mkworkbench all
sudo systemctl restart openmediavault-engined
```

`omv-mkworkbench` registers the new page and widgets with the OMV web UI; it is
required once after installation.

## Using it

After installation open **Services → Fan Control** in the OMV UI. The page is
also reachable directly at `/#/services/fanctl`.

| Field | Meaning |
|---|---|
| Enable software fan control | When off, the fan stays on the BIOS curve and the service only monitors. |
| CPU curve | `temperature:duty` pairs, see below. |
| Disk curve | Same format, evaluated against the hottest disk. |
| Hysteresis | How far the temperature must fall before the duty is reduced. |
| Minimum RPM | Below this the fan is considered dead. |
| Disks | `auto` or an explicit list such as `/dev/sda,/dev/sdb`. |
| Disk poll / standby check | How often SMART is read and how often sleep state is checked. |
| Alarm thresholds | CPU and disk temperature that trigger the siren and force the fan to 100 %. |
| Siren | Frequency, on/off times, separate SMART pattern. |
| SMART alarm | Enable/disable and attribute limits. |

Buttons at the bottom of the page let you test the siren (temperature pattern
and SMART pattern, 10 seconds each) and drive the fan to 100 % or 0 % for ten seconds.

### Curves

A curve is a comma separated list of `temperature:duty` pairs:

```
40:0x40,45:0x66,50:0x80,55:0x99,60:0xB4,65:0xCC,70:0xE5,75:0xFF
```

For a given temperature the controller picks the **first threshold above it**,
so the rule reads as “below 40 °C use 25 %, below 45 °C use 40 %, …”. Duty is
either `0x00`–`0xFF` or decimal `0`–`255`.

Two curves are evaluated independently and the **higher** result is applied:

```
duty = max(curve(cpu_max_temperature), curve_disk(max(disk_temperatures)))
```

### Graphical editor

Open **http://<nas>/fanctl-curve.html** (or follow the link in the CPU curve
hint). Drag points, click to add, double-click to remove; both curves are
saved through the same RPC endpoint the UI uses, and the service is restarted
automatically. The page requires an active OMV session in the same browser.

### Dashboard

The following widgets can be enabled in the dashboard edit mode:

* **SYS_FAN, RPM** — a gauge with the current fan speed.
* **Fan Control** — fan speed, duty, CPU and disk temperatures, SMART summary,
  alarm state and, while a siren is active, its exact reason.
* **SMART disks** — per-disk health and temperature, `(sleeping)` for disks in
  standby.

## Configuration file

`/etc/fanctl.conf` is managed by the OMV page but can also be edited by hand
(the daemon is restarted by the UI on save):

```ini
[fan]
enabled = yes
curve = 40:0x40,45:0x66,50:0x80,55:0x99,60:0xB4,65:0xCC,70:0xE5,75:0xFF
curve_disk = 35:0x40,40:0x66,45:0x80,50:0x99,55:0xB4,60:0xCC,65:0xE5
hysteresis = 3
poll_interval = 5
hdd_poll_interval = 300
standby_check_interval = 120
min_change_interval = 20
min_rpm = 200
require_tach = yes     # set to no for a 4-wire fan without a tach wire
disks = auto

[alarm]
enabled = yes
cpu_temp = 65
disk_temp = 50
hysteresis = 3
beep = yes
freq_hz = 500
beep_on_ms = 500
beep_off_ms = 250
smart = yes
smart_max_realloc = 1
smart_max_pending = 0
smart_max_offline = 0
smart_max_reported = 0
smart_max_timeout = 0
smart_max_realloc_event = 0
smart_max_e2e = 0
smart_wear_min = 20
smart_crc_grow = yes
smart_on_ms = 800
smart_off_ms = 300
```

## Safety model

| Situation | Behaviour |
|---|---|
| Daemon stopped or crashed | `ExecStopPost` writes `0x15 = 0x88`, the BIOS curve takes over |
| Three failed control cycles | Duty forced to 100 %, then BIOS auto |
| Fan not spinning at startup | The daemon refuses to take control (unless equire_tach = no) |
| Beeper used | Registers restored on exit and after every siren |
| Disks asleep | Not queried, reported as `(sleeping)`, not used for the curve |
| Temperature sensors unavailable | No control, error logged |

## Logging

Everything is logged to the journal and to `/var/log/fanctl.log`
(rotated, 3 × 512 KiB):

```sh
journalctl -u fanctl -f
```

```
ALARM ON: CPU 62>=60
BEEPER ON: reason=CPU 62>=60, pattern=temp
BEEPER: start, backend=pcspkr, 500 Hz, 500/250 ms, pattern=TEMP
ALARM OFF: reason was CPU 62>=60
BEEPER OFF: alarm cleared
BEEPER: stopped after 10.5 s
```

A diagnostic file `/run/fanctl/force-smart` simulates a SMART failure, which
is handy to verify the alarm wiring:

```sh
sudo touch /run/fanctl/force-smart   # alarm on
sudo rm /run/fanctl/force-smart      # alarm off
```

## Hardware notes

Registers used (bank 0, index/data at `0xA25`/`0xA26`):

| Register | Purpose |
|---|---|
| `0x15` | Fan 1 control: bit 7 = 1 automatic (firmware curve), 0 = software |
| `0x63` | Fan 1 PWM duty in software mode |
| `0x18` / `0x0D` | Fan 1 tachometer, `RPM = 0xA8000 / (hi << 8 \| lo)` |
| `0x5C` | Beeper source mask (bit 2 = temperature alarm) |
| `0x40` | Temp 1 alarm limit, forced to 0 to make the beeper sound |

On the GLKD-I2-N4120 the IT8625E beeper pin is not connected to a buzzer; the
audible alarm comes from the mainboard PC speaker (`pcspkr`), which is why
`fanbeep` is the primary channel. A 3-wire fan cannot be speed controlled at
all — the board needs a 4-wire PWM fan.

## Troubleshooting

| Symptom | Cause |
|---|---|
| `fanreg: ioperm: Operation not permitted` | Not running as root, or `CONFIG_X86_IOPL_IOPERM` disabled |
| Fan speed does not change | 3-wire fan, or the header's PWM pin is not wired to the IT8625E |
| No sound from the siren | No PC speaker; check `ls /dev/input/by-path/*pcspkr*` |
| Page or widgets missing | Run `omv-mkworkbench all` and reload with Ctrl+F5 |
| `Device or resource busy` from `modprobe it87` | Expected, that is the ACPI conflict this project avoids |

## Development

```sh
make            # build src/fanreg
make deb        # build a .deb via dpkg-buildpackage
sudo make install
```

The project intentionally contains no kernel module and no patches to OMV: the
integration is a PHP RPC service, three YAML dashboard widgets, one YAML route,
one navigation entry and a static HTML page.

## License

GPL-3.0-or-later, see [LICENSE](LICENSE).

---

## Русский

Небольшой контроллер системного вентилятора и тепловая сигнализация для
**OpenMediaVault** на плате **ECS GLKD-I2-N4120** (Intel Celeron N4120), где
системный вентилятор подключён к чипу **ITE IT8625E**.

Штатный драйвер `it87` к этому чипу не цепляется: ACPI занимает диапазон
портов (`ECIO`, начиная с `0xA20`), и драйвер завершается с `Device or resource
busy`. Отключать проверку ресурсов ACPI на NAS — плохая идея, поэтому проект
работает с теми же index/data-регистрами, что и сама прошивка, через маленький
helper с блокировкой и **без единого kernel-модуля**.

### Возможности

* **Две независимые кривые** — по процессору и по максимальной температуре
  любого диска; применяется большая скважность, у каждой кривой свой гистерезис.
* **Тепловая тревога** — сирена через системный PC-спикер при перегреве CPU или
  диска, для SMART-событий отдельный «длинный» звуковой паттерн.
* **Тревога по SMART** — `SMART FAILED`, атрибуты `FAILING_NOW`, настраиваемые
  пороги ключевых ATA-атрибутов: `Reallocated_Sector_Ct`,
  `Current_Pending_Sector`, `Offline_Uncorrectable`, `Reported_Uncorrect`,
  `Command_Timeout`, `Reallocated_Event_Count`, `End-to-End_Error`; рост
  `UDMA_CRC_Error_Count` (проблемы кабеля) и остаточный ресурс SSD.
* **Спящие диски не будятся** — SMART читается только у дисков, которые уже
  работают; состояние сна определяется через `hdparm -C`.
* **Отказоустойчивость** — при любой фатальной ошибке возвращается штатный
  автоматический режим BIOS, вентилятор продолжает крутиться.
* **Всё настраивается в интерфейсе OMV** — страница настроек, три виджета на
  дашборде и графический редактор кривых.
* **Локализация** — русский и английский; язык берётся из браузера/системы.

### Требования

* OpenMediaVault 7 или 8 (проверено на 8.7) под Debian 12/13.
* `python3`, `smartmontools`, `hdparm` (ставятся как зависимости пакета).
* Права root: helper использует `ioperm()` на порты `0xA20`–`0xB1F`.
* Плата на IT8625E с вентилятором на канале 1. Другие модели Super I/O не
  поддерживаются.

### Установка

Из пакета:

```sh
sudo dpkg -i openmediavault-fanctl_0.1.0_amd64.deb
sudo apt-get install -f        # доставить зависимости при необходимости
```

Из исходников:

```sh
sudo apt-get install build-essential python3 smartmontools hdparm
git clone https://github.com/SVorozhbit/openmediavault-fanctl.git
cd openmediavault-fanctl
make
sudo make install
sudo systemctl daemon-reload
sudo systemctl enable --now fanctl
sudo omv-mkworkbench all
sudo systemctl restart openmediavault-engined
```

`omv-mkworkbench` регистрирует страницу и виджеты в веб-интерфейсе OMV —
достаточно выполнить один раз после установки.

### Использование

После установки откройте **Сервисы → Вентилятор**. Прямой адрес:
`/#/services/fanctl`.

| Поле | Смысл |
|---|---|
| Включить программное управление | Если выключено, вентилятор работает по кривой BIOS, сервис только наблюдает |
| Кривая по процессору | пары `температура:скважность` |
| Кривая по дискам | тот же формат, считается по самому горячему диску |
| Гистерезис | насколько температура должна упасть до снижения оборотов |
| Минимальные обороты | ниже — вентилятор считается неисправным |
| Диски | `auto` или список вида `/dev/sda,/dev/sdb` |
| Периоды опроса | температуры, дисков, проверки сна |
| Пороги тревоги | температура CPU и дисков для включения сирены и принудительных 100 % вентилятора |
| Сирена | частота, длительность сигнала и паузы, отдельный паттерн SMART |
| Тревога по SMART | включение и пороги атрибутов |

Кнопки внизу страницы проверяют сирену (перегрев и SMART, по 10 секунд) и принудительно
выставляют вентилятор на 100 % или 0 % на десять секунд.

### Кривые оборотов

Кривая — список пар `температура:скважность` через запятую:

```
40:0x40,45:0x66,50:0x80,55:0x99,60:0xB4,65:0xCC,70:0xE5,75:0xFF
```

Для текущей температуры берётся **первый порог, который её превышает**, то есть
правило читается как «ниже 40 °C — 25 %, ниже 45 °C — 40 % и так далее».
Скважность задаётся как `0x00`–`0xFF` или десятичным числом `0`–`255`.

Обе кривые считаются независимо, применяется **больший** результат:

```
duty = max(кривая_CPU(температура_CPU), кривая_дисков(max(температуры_дисков)))
```

### Графический редактор

**http://<nas>/fanctl-curve.html** (или ссылка в подсказке к полю «Кривая по
процессору»). Точки перетаскиваются мышью, клик по полю добавляет точку,
двойной клик удаляет. Сохраняются сразу обе кривые через тот же RPC, что и
интерфейс, сервис перезапускается автоматически. Нужна активная сессия OMV в
этом же браузере.

### Дашборд

В режиме редактирования дашборда можно включить виджеты:

* **SYS_FAN, об/мин** — стрелочный индикатор текущих оборотов;
* **Вентилятор** — обороты, скважность, температуры CPU и дисков, сводка SMART,
  состояние тревоги, а при активной сирене — её причину;
* **SMART дисков** — состояние и температура каждого диска, для спящих — «сон».

### Файл конфигурации

`/etc/fanctl.conf` управляется страницей OMV, но его можно править и вручную
(после сохранения в UI сервис перезапускается). Полный список параметров с
комментариями — в самом файле и в английской части выше.

### Безопасность

| Ситуация | Поведение |
|---|---|
| Сервис остановлен или упал | `ExecStopPost` пишет `0x15 = 0x88`, работает кривая BIOS |
| Три ошибки цикла подряд | Скважность принудительно 100 %, затем режим BIOS |
| Нет сигнала тахометра | Сервис не падает: наблюдает и ждёт вентилятор, затем сам перехватывает управление |
| Диски спят | Не опрашиваются, показываются как «сон», в кривой не участвуют |
| Нет датчиков температуры | Управление не берётся, ошибка в лог |

### Логи

Всё пишется в journal и в `/var/log/fanctl.log` (ротация, 3 × 512 КБ):

```sh
journalctl -u fanctl -f
```

```
ALARM ON: CPU 62>=60
BEEPER ON: reason=CPU 62>=60, pattern=temp
BEEPER: start, backend=pcspkr, 500 Hz, 500/250 ms, pattern=TEMP
ALARM OFF: reason was CPU 62>=60
BEEPER OFF: alarm cleared
BEEPER: stopped after 10.5 s
```

Проверить SMART-тревогу без больного диска:

```sh
sudo touch /run/fanctl/force-smart   # включить тревогу
sudo rm /run/fanctl/force-smart      # снять
```

### Особенности железа

Используемые регистры (банк 0, index/data `0xA25`/`0xA26`):

| Регистр | Назначение |
|---|---|
| `0x15` | управление каналом 1: бит 7 = 1 автоматический режим, 0 — программный |
| `0x63` | скважность ШИМ в программном режиме |
| `0x18` / `0x0D` | тахометр канала 1, `RPM = 0xA8000 / (hi << 8 \| lo)` |
| `0x5C` | маска источников бипера (бит 2 — тепловая тревога) |
| `0x40` | порог alarm temp1, обнуляется для принудительного писка |

На GLKD-I2-N4120 бипер IT8625E не разведён на излучатель — звук идёт через
системный PC-спикер (`pcspkr`), поэтому он и является основным каналом.
3-проводным вентилятором управлять нельзя: нужен 4-проводной с PWM.

### Устранение неполадок

| Симптом | Причина |
|---|---|
| `fanreg: ioperm: Operation not permitted` | Запуск не от root или отключён `CONFIG_X86_IOPL_IOPERM` |
| Обороты не меняются | 3-проводной вентилятор или пин PWM не разведён на IT8625E |
| Сирена не звучит | Нет PC-спикера: `ls /dev/input/by-path/*pcspkr*` |
| Нет страницы или виджетов | Выполнить `omv-mkworkbench all` и обновить браузер (Ctrl+F5) |
| `Device or resource busy` при `modprobe it87` | Ожидаемо — это и есть конфликт ACPI, который обходит проект |

### Разработка

```sh
make            # собрать src/fanreg
make deb        # собрать .deb через dpkg-buildpackage
sudo make install
```

В проекте намеренно нет kernel-модуля и патчей OMV: интеграция — это PHP
RPC-сервис, три YAML-виджета дашборда, один маршрут, один пункт меню и
статическая HTML-страница.

### Лицензия

GPL-3.0-or-later, см. [LICENSE](LICENSE).
