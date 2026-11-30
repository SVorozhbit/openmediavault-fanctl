# Changelog

All notable changes to this project are documented in this file.
The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/)
and this project adheres to [Semantic Versioning](https://semver.org/).

## [0.1.0] - 2026-11-30

### Added

* IT8625E SYS_FAN control through the index/data pair `0xA25`/`0xA26`,
  avoiding the ACPI `ECIO` resource conflict that blocks the `it87` driver.
* Two independent fan curves (CPU and hottest disk) with hysteresis, a minimum
  change interval and an emergency 100 % threshold.
* Thermal alarm with a PC-speaker siren (`pcspkr` via evdev); the IT8625E
  beeper is used as a fallback channel.
* SMART alarm: `SMART FAILED`, `FAILING_NOW` attributes and configurable limits
  for `Reallocated_Sector_Ct` and `Current_Pending_Sector`, with a distinct
  long-beep pattern.
* Standby-aware disk polling: SMART is only read for disks doing I/O, sleep
  state is detected with `hdparm -C`, sleeping disks are shown as `(sleeping)`.
* OMV integration: settings page, RPC service, navigation entry, three
  dashboard widgets and a graphical curve editor (`/fanctl-curve.html`).
* Fail-safe behaviour: BIOS automatic mode is restored on any fatal error or
  service stop, beeper registers are restored on exit.
* A missing tachometer signal is no longer treated as a failure: the daemon
  keeps monitoring and takes over again when the fan reports a speed.
* Rotation of `/var/log/fanctl.log` and a `force-smart` diagnostic hook.
* Russian localization (`ru_RU`) for the OMV page, widgets and curve editor;
  the UI follows the browser/system language.
