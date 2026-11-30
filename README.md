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
  limits on `Reallocated_Sector_Ct` / `Current_Pending_Sector`.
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
workbench, so they translate their own strings from the browser locale
(`Accept-Language` on the server side, `navigator.language` on the client).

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
| Emergency temperature | Above this value the fan is forced to 100 %. |
| Minimum RPM | Below this the fan is considered dead. |
| Disks | `auto` or an explicit list such as `/dev/sda,/dev/sdb`. |
| Disk poll / standby check | How often SMART is read and how often sleep state is checked. |
| Alarm thresholds | CPU and disk temperature that trigger the siren. |
| Siren | Frequency, on/off times, separate SMART pattern. |
| SMART alarm | Enable/disable and attribute limits. |

Buttons at the bottom of the page let you test the siren (temperature pattern
and SMART pattern) and drive the fan to 100 % or 0 % for ten seconds.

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
  alarm state.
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
panic_temp = 78
min_rpm = 200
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
smart_max_realloc = 20
smart_max_pending = 0
smart_on_ms = 800
smart_off_ms = 300
```

## Safety model

| Situation | Behaviour |
|---|---|
| Daemon stopped or crashed | `ExecStopPost` writes `0x15 = 0x88`, the BIOS curve takes over |
| Three failed control cycles | Duty forced to 100 %, then BIOS auto |
| Fan not spinning at startup | The daemon refuses to take control |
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
