#!/usr/bin/env python3
"""fanctld - system fan controller for ECS GLKD-I2-N4120 (ITE IT8625E).

The daemon reads temperatures (CPU + every SATA disk) and drives the SYS_FAN
channel of the IT8625E Super I/O chip.  All register accesses are performed by
the small ``fanreg`` helper, which serialises access to the index/data pair
owned by ACPI (the OpRegion ``ECIO`` starts at port 0xA20), so no kernel
driver and no ACPI conflict workaround is required.

Modes
-----
manual   the daemon owns the PWM channel (0x15 bit7 = 0) and writes the duty
         cycle (0x63) according to one of two independent curves:
         ``curve`` is evaluated against the hottest CPU sensor and
         ``curve_disk`` against the hottest disk; the higher result wins.
auto     the channel is left to the firmware/BIOS curve (0x15 bit7 = 1); this
         is the state used before the daemon starts and right after it stops.

Safety
------
* every failure path restores the BIOS ``auto`` mode, so the fan keeps
  spinning even if this daemon dies;
* the thermal alarm uses the PC speaker (pcspkr) and falls back to the IT8625E
  beeper, which is not wired to a buzzer on this board but may be elsewhere;
* disks in standby are never spun up: SMART is only queried for disks that are
  already active, and ``hdparm -C`` is used to detect sleep state.
"""

from __future__ import annotations

import configparser
import json
import logging
import logging.handlers
import os
import re
import signal
import subprocess
import sys
import threading
import time
from typing import Any, Dict, List, Optional, Tuple

# --------------------------------------------------------------------------- #
# Paths and hardware constants
# --------------------------------------------------------------------------- #

REG_TOOL = "/usr/sbin/fanreg"
BEEP_TOOL = "/usr/local/sbin/fanbeep"
CONF_FILE = "/etc/fanctl.conf"
STATE_FILE = "/run/fanctl/status.json"
MUTE_FILE = "/run/fanctl/mute"
OVERRIDE_FILE = "/run/fanctl/override"
FORCE_SMART_FILE = "/run/fanctl/force-smart"
LOG_FILE = "/var/log/fanctl.log"

# IT8625E registers, bank 0, accessed through index/data 0xA25/0xA26.
REG_FAN1_CTRL = "0x15"      # bit7: 1 = automatic, 0 = software controlled
REG_FAN1_DUTY = "0x63"      # PWM duty in software mode (0..255)
REG_FAN1_TACH_HI = "0x18"   # tachometer, high byte
REG_FAN1_TACH_LO = "0x0d"   # tachometer, low byte
REG_BEEP_CTRL = "0x5C"      # beeper source mask (bit2 = temperature alarm)
REG_TEMP1_MAX = "0x40"      # temp1 alarm limit, used to force the beeper

VAL_CTRL_AUTO = "0x88"      # BIOS state: automatic curve, temp map 1
VAL_CTRL_MANUAL = "0x08"    # software mode, temp map preserved

TACH_CONST = 0xA8000        # RPM = TACH_CONST / (hi << 8 | lo)

DEFAULT_CURVE = "40:0x40,45:0x66,50:0x80,55:0x99,60:0xB4,65:0xCC,70:0xE5,75:0xFF"
DEFAULT_CURVE_DISK = "35:0x40,40:0x66,45:0x80,50:0x99,55:0xB4,60:0xCC,65:0xE5"

log = logging.getLogger("fanctld")


# --------------------------------------------------------------------------- #
# Hardware access helpers
# --------------------------------------------------------------------------- #

def run(*args: str, timeout: int = 20) -> subprocess.CompletedProcess:
    """Run an external command and capture its output."""
    return subprocess.run(args, capture_output=True, text=True, timeout=timeout)


def setreg(register: str, value: str) -> None:
    """Write one IT8625E register (raises on failure or read-back mismatch)."""
    proc = run(REG_TOOL, "set", register, value)
    if proc.returncode != 0:
        raise RuntimeError("setreg %s=%s failed: %s" % (register, value,
                                                       (proc.stderr or proc.stdout).strip()))


def getreg(register: str) -> int:
    """Read one IT8625E register."""
    proc = run(REG_TOOL, "get", register)
    if proc.returncode != 0:
        raise RuntimeError("getreg %s failed: %s" % (register,
                                                     (proc.stderr or proc.stdout).strip()))
    return int(proc.stdout.strip(), 16)


def read_rpm() -> Optional[int]:
    """Current fan speed in RPM.

    ``None`` means "no tachometer signal": the chip returns 0xFFFF when the fan
    is unplugged or stopped, and 0x0000 when it has not seen a pulse yet.
    """
    raw = (getreg(REG_FAN1_TACH_HI) << 8) | getreg(REG_FAN1_TACH_LO)
    if raw in (0x0000, 0xFFFF):
        return None
    return TACH_CONST // raw


def cpu_temperatures() -> List[Tuple[str, float]]:
    """All usable readings from /sys/class/thermal."""
    readings: List[Tuple[str, float]] = []
    base = "/sys/class/thermal"
    try:
        zones = [z for z in os.listdir(base) if z.startswith("thermal_zone")]
    except OSError:
        return readings
    for zone in zones:
        try:
            with open(os.path.join(base, zone, "type")) as handle:
                name = handle.read().strip()
            with open(os.path.join(base, zone, "temp")) as handle:
                value = int(handle.read().strip()) / 1000.0
            if -20 < value < 150:
                readings.append((name, value))
        except (OSError, ValueError):
            continue
    return readings


def disk_sectors(device: str) -> int:
    """Sectors read + written; a change means the disk is doing I/O."""
    name = os.path.basename(device)
    try:
        with open("/sys/block/%s/stat" % name) as handle:
            fields = handle.read().split()
        return int(fields[2]) + int(fields[6])
    except (OSError, IndexError, ValueError):
        return -1


def detect_disks() -> List[str]:
    """Every non-removable /dev/sdX device."""
    devices: List[str] = []
    try:
        names = sorted(n for n in os.listdir("/sys/block") if re.fullmatch(r"sd[a-z]+", n))
    except OSError:
        return devices
    for name in names:
        try:
            with open("/sys/block/%s/removable" % name) as handle:
                if handle.read().strip() == "1":
                    continue
        except OSError:
            pass
        devices.append("/dev/" + name)
    return devices


def check_power_state(device: str) -> str:
    """Detect whether a quiet disk is asleep.

    ``hdparm -C`` issues CHECK POWER MODE, which does not spin the disk up.
    """
    try:
        proc = run("hdparm", "-C", device, timeout=10)
        text = ((proc.stdout or "") + (proc.stderr or "")).lower()
        if "standby" in text or "sleeping" in text:
            return "standby"
        if "active/idle" in text or "idle" in text:
            return "active"
    except (OSError, subprocess.SubprocessError):
        pass
    return "idle"


# SMART attribute IDs are stable across vendors while the names are not: the
# Samsung SSD reports attribute 199 as "CRC_Error_Count" and 187 as
# "Uncorrectable_Error_Cnt", Toshiba uses the classic "UDMA_CRC_Error_Count"
# and "Reported_Uncorrect".  All checks below therefore use the numeric ID.
SMART_ATTR_REALLOC = 5
SMART_ATTR_END_TO_END = 184
SMART_ATTR_REPORTED_UNCORRECT = 187
SMART_ATTR_COMMAND_TIMEOUT = 188
SMART_ATTR_REALLOC_EVENT = 196
SMART_ATTR_PENDING = 197
SMART_ATTR_OFFLINE_UNCORRECTABLE = 198
SMART_ATTR_CRC = 199

# Attributes that expose the remaining SSD endurance as a normalised value
# (100 = new).  Media_Wearout_Indicator (233) is used by Intel/Micron, Samsung
# reports Wear_Leveling_Count (177), some drives use SSD_Life_Left (231).
SMART_ATTR_WEAR_IDS = (233, 177, 231)

# UDMA_CRC_Error_Count is a cumulative counter, so the last value seen for each
# device is stored here to detect an increase even across daemon restarts and
# reboots.  Any growth means SATA link problems (cable, connector).
SMART_CRC_STATE_FILE = "/var/lib/fanctl/smart-crc.json"


def _attribute_by_id(table: List[Dict[str, Any]],
                     attribute_id: int) -> Optional[Dict[str, Any]]:
    for attribute in table:
        if attribute.get("id") == attribute_id:
            return attribute
    return None


def _attribute_raw(table: List[Dict[str, Any]], attribute_id: int) -> Optional[int]:
    attribute = _attribute_by_id(table, attribute_id)
    if attribute is None:
        return None
    value = (attribute.get("raw") or {}).get("value")
    return int(value) if isinstance(value, (int, float)) else None


def _read_crc_state() -> Dict[str, int]:
    try:
        with open(SMART_CRC_STATE_FILE) as handle:
            data = json.load(handle)
        if isinstance(data, dict):
            return data
    except (OSError, ValueError):
        pass
    return {}


def _write_crc_state(state: Dict[str, int]) -> None:
    try:
        os.makedirs(os.path.dirname(SMART_CRC_STATE_FILE), exist_ok=True)
        temporary = SMART_CRC_STATE_FILE + ".tmp"
        with open(temporary, "w") as handle:
            json.dump(state, handle)
        os.replace(temporary, SMART_CRC_STATE_FILE)
    except OSError as error:
        log.warning("cannot write %s: %s", SMART_CRC_STATE_FILE, error)


def smart_probe(device: str, limits: Dict[str, int],
                crc_grow: bool) -> Tuple[Optional[float], str, List[str]]:
    """Read a disk's temperature and health with a single smartctl call.

    ``-n standby`` makes smartctl exit immediately (status bit 1) when the disk
    is in standby, so sleeping disks are never woken up.

    ``limits`` maps a check name to the maximum allowed raw value; a negative
    limit disables that check.  ``crc_grow`` enables the CRC growth check,
    which alarms only when the cumulative counter increased since the last
    reading.

    :returns: ``(temperature, state, issues)``
    """
    try:
        proc = run("smartctl", "-A", "-H", "-n", "standby", "-j", device)
    except subprocess.SubprocessError:
        return None, "error", []
    if proc.returncode & 0x02:
        return None, "standby", []
    try:
        data = json.loads(proc.stdout or "{}")
    except ValueError:
        return None, "error", []

    raw_temp = (data.get("temperature") or {}).get("current")
    temperature = (float(raw_temp)
                   if isinstance(raw_temp, (int, float)) and -20 < raw_temp < 150
                   else None)

    issues: List[str] = []
    if (data.get("smart_status") or {}).get("passed") is False:
        issues.append("SMART FAILED")

    table = (data.get("ata_smart_attributes") or {}).get("table") or []
    for attribute in table:
        failed = attribute.get("when_failed") or ""
        if failed not in ("", "-", None):
            issues.append("%s: %s" % (attribute.get("name", "?"), failed))
    # Counter checks: the alarm fires when the raw value exceeds the limit.
    # A limit of 0 therefore means "any non-zero value is an alarm"; a negative
    # limit disables the check.  Missing attributes (the drive does not expose
    # them) are skipped instead of being treated as 0.
    numeric_checks = [
        ("realloc", SMART_ATTR_REALLOC, "Reallocated_Sector_Ct"),
        ("pending", SMART_ATTR_PENDING, "Current_Pending_Sector"),
        ("offline", SMART_ATTR_OFFLINE_UNCORRECTABLE, "Offline_Uncorrectable"),
        ("reported", SMART_ATTR_REPORTED_UNCORRECT, "Reported_Uncorrect"),
        ("timeout", SMART_ATTR_COMMAND_TIMEOUT, "Command_Timeout"),
        ("realloc_event", SMART_ATTR_REALLOC_EVENT, "Reallocated_Event_Count"),
        ("e2e", SMART_ATTR_END_TO_END, "End-to-End_Error"),
    ]
    for key, attribute_id, label in numeric_checks:
        limit = limits.get(key, -1)
        value = _attribute_raw(table, attribute_id)
        if limit is None or limit < 0 or value is None:
            continue
        if value > limit:
            issues.append("%s=%d" % (label, value))

    # Remaining SSD endurance (normalised value, 100 = new).  Hard disks do not
    # report any of these attributes, so the check is simply skipped for them.
    wear_limit = limits.get("wear_min", -1)
    if wear_limit is not None and wear_limit >= 0:
        wear = None
        for attribute_id in SMART_ATTR_WEAR_IDS:
            attribute = _attribute_by_id(table, attribute_id)
            if attribute is None:
                continue
            value = attribute.get("value")
            if isinstance(value, (int, float)) and 0 <= value <= 100:
                wear = int(value)
                break
        if wear is not None and wear < wear_limit:
            issues.append("SSD wear=%d%%" % wear)

    # SATA CRC errors are cumulative: compare with the last value stored for
    # this device and alarm on growth only.  The very first reading just
    # records the baseline.  A lower value means the counter was reset (e.g.
    # after a firmware update) and is accepted as the new baseline.
    if crc_grow:
        crc = _attribute_raw(table, SMART_ATTR_CRC)
        if crc is not None:
            state = _read_crc_state()
            previous = state.get(device)
            if isinstance(previous, (int, float)) and crc > previous:
                issues.append("UDMA_CRC=%d (+%d)" % (crc, crc - previous))
            state[device] = crc
            _write_crc_state(state)

    return temperature, ("ok" if temperature is not None else "no-temp"), issues


# --------------------------------------------------------------------------- #
# Disk monitoring
# --------------------------------------------------------------------------- #

class DiskMonitor:
    """Poll SMART data of active disks only and remember the last readings."""

    def __init__(self, devices: List[str], interval: float,
                 limits: Dict[str, int], crc_grow: bool,
                 power_interval: float) -> None:
        self.devices = devices
        self.interval = interval
        self.limits = limits
        self.crc_grow = crc_grow
        self.power_interval = power_interval
        self.last: Dict[str, Tuple[float, float]] = {}
        self.issues: Dict[str, List[str]] = {}
        self.reason: Dict[str, str] = {}
        self.power_ts: Dict[str, float] = {}
        self.seen_sectors: Dict[str, int] = {}
        self.next_poll: Dict[str, float] = {}

    def poll(self, force: bool = False) -> List[Dict[str, Any]]:
        now = time.time()
        for device in self.devices:
            if not force and now < self.next_poll.get(device, 0):
                continue
            sectors = disk_sectors(device)
            previous = self.seen_sectors.get(device)
            active = previous is None or sectors != previous or force
            self.seen_sectors[device] = sectors

            if not active:
                # Disk is quiet: do not touch SMART, only check whether it sleeps.
                self.next_poll[device] = now + self.interval
                if now - self.power_ts.get(device, 0) >= self.power_interval:
                    self.power_ts[device] = now
                    self.reason[device] = check_power_state(device)
                continue

            temperature, state, issues = smart_probe(device, self.limits,
                                                     self.crc_grow)
            self.next_poll[device] = now + self.interval
            self.power_ts[device] = now
            self.reason[device] = state
            if temperature is not None:
                self.last[device] = (temperature, now)
            if issues and issues != self.issues.get(device):
                log.warning("SMART %s: %s", os.path.basename(device), "; ".join(issues))
            self.issues[device] = issues
        return self.values()

    def problems(self) -> List[Tuple[str, List[str]]]:
        """Disks with health issues as ``[(name, issues), ...]``."""
        result = [(os.path.basename(device), issues)
                  for device, issues in self.issues.items() if issues]
        result.sort()
        return result

    def values(self) -> List[Dict[str, Any]]:
        result = []
        now = time.time()
        for device in self.devices:
            temperature, timestamp = self.last.get(device, (None, 0))
            state = self.reason.get(device, "unknown")
            # A sleeping disk has no readable temperature.  Its last measured
            # value is stale (a spun-down disk only cools down), so it must
            # not drive the fan curve or the thermal alarm; otherwise an HDD
            # that went to standby at 42 C keeps the fan at 25 % forever.
            if state == "standby":
                temperature = None
            result.append({
                "dev": os.path.basename(device),
                "temp": temperature,
                "age": int(now - timestamp) if timestamp else None,
                "state": state,
                "health": "bad" if self.issues.get(device) else "ok",
                "issues": self.issues.get(device, []),
            })
        result.sort(key=lambda item: item["dev"])
        return result


# --------------------------------------------------------------------------- #
# Alarm siren
# --------------------------------------------------------------------------- #

class Siren(threading.Thread):
    """Play the alarm tone while ``want`` is set.

    The PC speaker (pcspkr) is the primary channel; if it is not available the
    IT8625E beeper is used instead.
    """

    def __init__(self, frequency: int, on_ms: int, off_ms: int) -> None:
        super().__init__(daemon=True)
        self.frequency = frequency
        self.on_ms = on_ms
        self.off_ms = off_ms
        self.want = False
        self.reason = ""
        self.pattern = ""
        self.backend = "pcspkr"
        self.process: Optional[subprocess.Popen] = None
        self.last_start = 0.0
        self.started_at = 0.0

    def set_pattern(self, frequency: int, on_ms: int, off_ms: int, name: str) -> None:
        """Switch the tone pattern, restarting the player if it changed."""
        if (frequency, on_ms, off_ms) == (self.frequency, self.on_ms, self.off_ms):
            self.pattern = name
            return
        self.frequency, self.on_ms, self.off_ms = frequency, on_ms, off_ms
        self.pattern = name
        if self.process is not None and self.process.poll() is None:
            self.process.terminate()

    def _spawn(self) -> None:
        if self.backend == "pcspkr":
            command = [BEEP_TOOL, "3600", str(self.frequency),
                       str(self.on_ms), str(self.off_ms)]
        else:
            command = [REG_TOOL, "siren", "3600", str(self.on_ms), str(self.off_ms)]
        self.process = subprocess.Popen(command, stdout=subprocess.DEVNULL,
                                        stderr=subprocess.DEVNULL)
        self.last_start = self.started_at = time.time()
        log.warning("BEEPER: start, backend=%s, %d Hz, %d/%d ms, pattern=%s, reason=%s",
                    self.backend, self.frequency, self.on_ms, self.off_ms,
                    self.pattern or "?", self.reason or "?")

    def stop_now(self) -> None:
        self.want = False
        if self.process is not None and self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=8)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=5)
        self.process = None

    def run(self) -> None:
        while True:
            if self.want:
                finished = self.process is not None and self.process.poll() is not None
                if finished and self.backend == "pcspkr" and self.process.returncode != 0:
                    log.warning("pcspkr unavailable, falling back to the IT8625E beeper")
                    self.backend = "it87"
                if self.process is None or finished:
                    # Avoid a fork storm if the player keeps dying.
                    if time.time() - self.last_start > 3.0:
                        try:
                            self._spawn()
                        except OSError as error:
                            log.error("cannot start the siren: %s", error)
                            self.want = False
            elif self.process is not None and self.process.poll() is None:
                self.process.terminate()
                try:
                    self.process.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    self.process.kill()
                self.process = None
                if self.started_at:
                    log.warning("BEEPER: stopped after %.1f s", time.time() - self.started_at)
                    self.started_at = 0.0
            time.sleep(0.5)


# --------------------------------------------------------------------------- #
# Curves
# --------------------------------------------------------------------------- #

Curve = List[Tuple[float, int]]


def parse_curve(text: str) -> Curve:
    """Parse ``"40:0x40,45:0x66"`` into a sorted list of (temperature, duty)."""
    curve: Curve = []
    for item in text.split(","):
        item = item.strip()
        if not item:
            continue
        temperature, duty = item.split(":")
        curve.append((float(temperature), int(duty, 0)))
    curve.sort()
    if not curve:
        raise ValueError("empty curve")
    return curve


def duty_for(temperature: float, curve: Curve) -> int:
    """Duty cycle of the first threshold above ``temperature``."""
    for threshold, duty in curve:
        if temperature < threshold:
            return duty
    return curve[-1][1]


def read_override() -> Optional[Dict[str, Any]]:
    """Temporary manual duty used by the UI test buttons."""
    try:
        with open(OVERRIDE_FILE) as handle:
            data = json.load(handle)
        if time.time() >= float(data.get("until", 0)):
            os.unlink(OVERRIDE_FILE)
            return None
        return data
    except (OSError, ValueError, TypeError):
        return None


# --------------------------------------------------------------------------- #
# Controller
# --------------------------------------------------------------------------- #

class Controller:
    """Fan curve controller and alarm state machine."""

    def __init__(self, config: configparser.ConfigParser) -> None:
        self.curve = parse_curve(config.get("fan", "curve", fallback=DEFAULT_CURVE))
        self.curve_disk = parse_curve(config.get("fan", "curve_disk",
                                                 fallback=DEFAULT_CURVE_DISK))
        self.hysteresis = config.getfloat("fan", "hysteresis", fallback=3.0)
        self.poll_interval = config.getfloat("fan", "poll_interval", fallback=5.0)
        self.hdd_interval = config.getfloat("fan", "hdd_poll_interval", fallback=300.0)
        self.power_interval = config.getfloat("fan", "standby_check_interval", fallback=120.0)
        self.min_change_interval = config.getfloat("fan", "min_change_interval", fallback=20.0)
        self.min_rpm = config.getint("fan", "min_rpm", fallback=200)
        # Some 4-wire fans have no tachometer wire.  With require_tach = no the
        # daemon ignores the RPM signal and always drives the PWM output.
        self.require_tach = config.getboolean("fan", "require_tach", fallback=True)
        self.enabled = config.getboolean("fan", "enabled", fallback=True)

        self.alarm_enabled = config.getboolean("alarm", "enabled", fallback=True)
        self.alarm_cpu = config.getfloat("alarm", "cpu_temp", fallback=60.0)
        self.alarm_disk = config.getfloat("alarm", "disk_temp", fallback=50.0)
        self.alarm_hysteresis = config.getfloat("alarm", "hysteresis", fallback=3.0)
        self.beep = config.getboolean("alarm", "beep", fallback=True)
        self.beep_frequency = config.getint("alarm", "freq_hz", fallback=1200)
        self.beep_on_ms = config.getint("alarm", "beep_on_ms", fallback=400)
        self.beep_off_ms = config.getint("alarm", "beep_off_ms", fallback=250)
        self.smart_alarm = config.getboolean("alarm", "smart", fallback=True)
        # SMART attribute limits.  A check alarms when the raw counter exceeds
        # the limit; 0 therefore means "any non-zero value", -1 disables it.
        self.smart_limits = {
            "realloc": config.getint("alarm", "smart_max_realloc", fallback=1),
            "pending": config.getint("alarm", "smart_max_pending", fallback=0),
            "offline": config.getint("alarm", "smart_max_offline", fallback=0),
            "reported": config.getint("alarm", "smart_max_reported", fallback=0),
            "timeout": config.getint("alarm", "smart_max_timeout", fallback=0),
            "realloc_event": config.getint("alarm", "smart_max_realloc_event",
                                           fallback=0),
            "e2e": config.getint("alarm", "smart_max_e2e", fallback=0),
            "wear_min": config.getint("alarm", "smart_wear_min", fallback=20),
        }
        # UDMA_CRC_Error_Count is cumulative: alarm when it grows, not when it
        # exceeds an absolute limit.
        self.smart_crc_grow = config.getboolean("alarm", "smart_crc_grow",
                                                 fallback=True)
        self.smart_on_ms = config.getint("alarm", "smart_on_ms", fallback=800)
        self.smart_off_ms = config.getint("alarm", "smart_off_ms", fallback=300)

        disks = config.get("fan", "disks", fallback="auto").strip()
        self.devices = detect_disks() if disks == "auto" else [
            item.strip() for item in disks.split(",") if item.strip()
        ]
        self.disks = DiskMonitor(self.devices, self.hdd_interval,
                                 self.smart_limits, self.smart_crc_grow,
                                 self.power_interval)

        self.duty: Optional[int] = None
        self.last_change = 0.0
        # Temperatures actually used for the curves.  A rise is followed at
        # once, a fall only after the hysteresis; this prevents the duty from
        # flapping between two bands when the temperature sits on a threshold.
        self.effective_cpu: Optional[float] = None
        self.effective_disk: Optional[float] = None
        self.controlling = False
        self.lost_polls = 0
        self.alarm = False
        self.alarm_source = ""
        self.alarm_kind = ""
        self.siren = Siren(self.beep_frequency, self.beep_on_ms, self.beep_off_ms)
        self.stop = False
        self.started = time.time()
        self.beep_original: Optional[int] = None
        self.temp_limit_original: Optional[int] = None
        self.override_active = False
        self.was_override = False

    # -- one control cycle -------------------------------------------------- #

    def tick(self, force: bool = False) -> Tuple[float, List[Tuple[str, float]],
                                                 List[Dict[str, Any]],
                                                 Optional[float], Optional[float]]:
        cpus = cpu_temperatures()
        disks = self.disks.poll(force=force)
        cpu_max = max([value for _, value in cpus], default=None)
        disk_max = max([disk["temp"] for disk in disks if disk["temp"] is not None],
                       default=None)
        candidates = [value for value in (cpu_max, disk_max) if value is not None]
        if not candidates:
            raise RuntimeError("no temperature sensor available")
        hottest = max(candidates)

        self._update_alarm(cpu_max, disk_max, disks)
        self._update_duty(cpu_max, disk_max, hottest, force, cpus, disks)
        return hottest, cpus, disks, cpu_max, disk_max

    def _update_alarm(self, cpu_max: Optional[float], disk_max: Optional[float],
                      disks: List[Dict[str, Any]]) -> None:
        over_cpu = cpu_max is not None and cpu_max >= self.alarm_cpu
        over_disk = disk_max is not None and disk_max >= self.alarm_disk
        smart_bad = self.disks.problems() if self.smart_alarm else []
        if os.path.exists(FORCE_SMART_FILE):
            smart_bad = [("test", ["diagnostic force-smart"])]

        temperature_alarm = self.alarm_enabled and (over_cpu or over_disk)
        smart_alarm = self.alarm_enabled and bool(smart_bad)

        if temperature_alarm or smart_alarm:
            reasons = []
            if over_cpu:
                reasons.append("CPU %.0f>=%.0f" % (cpu_max, self.alarm_cpu))
            if over_disk:
                # Name the hot disks so the dashboard shows what triggered it.
                hot = ["%s %.0f" % (disk["dev"], disk["temp"])
                       for disk in disks
                       if disk.get("temp") is not None
                       and disk["temp"] >= self.alarm_disk]
                if hot:
                    reasons.append("disk %s>=%.0f" % (", ".join(hot),
                                                      self.alarm_disk))
                else:
                    reasons.append("disk %.0f>=%.0f" % (disk_max,
                                                        self.alarm_disk))
            for name, issues in smart_bad:
                reasons.append("SMART %s: %s" % (name, "; ".join(issues)))
            self.alarm_source = ", ".join(reasons)
            self.alarm_kind = "smart" if (smart_alarm and not temperature_alarm) else "temp"
            if not self.alarm:
                log.warning("ALARM ON: %s", self.alarm_source)
            self.alarm = True
        elif self.alarm:
            cpu_ok = cpu_max is None or cpu_max < self.alarm_cpu - self.alarm_hysteresis
            disk_ok = disk_max is None or disk_max < self.alarm_disk - self.alarm_hysteresis
            if cpu_ok and disk_ok and not smart_bad:
                log.warning("ALARM OFF: reason was %s", self.alarm_source or "?")
                self.alarm = False
                self.alarm_source = ""
                self.alarm_kind = ""

        if self.alarm:
            if self.alarm_kind == "smart":
                self.siren.set_pattern(self.beep_frequency, self.smart_on_ms,
                                       self.smart_off_ms, "SMART")
            else:
                self.siren.set_pattern(self.beep_frequency, self.beep_on_ms,
                                       self.beep_off_ms, "TEMP")
        self.siren.reason = self.alarm_source
        muted = os.path.exists(MUTE_FILE)
        was_wanted = self.siren.want
        self.siren.want = bool(self.alarm and self.beep and not muted)
        if self.siren.want and not was_wanted:
            log.warning("BEEPER ON: reason=%s, pattern=%s",
                        self.alarm_source or "?", self.alarm_kind or "?")
        elif was_wanted and not self.siren.want:
            log.warning("BEEPER OFF: %s", "muted" if muted else "alarm cleared")

    def _update_duty(self, cpu_max: Optional[float], disk_max: Optional[float],
                     hottest: float, force: bool, cpus: List[Tuple[str, float]],
                     disks: List[Dict[str, Any]]) -> None:
        if not self.enabled or not self.controlling:
            return

        override = read_override()
        self.override_active = override is not None
        bypass_limits = self.override_active or self.was_override
        self.was_override = self.override_active

        if override is not None:
            wanted = int(override.get("duty", 0)) & 0xFF
        else:
            # Apply the hysteresis to the temperature, not to the duty.  A
            # rising temperature is followed immediately; a falling one is
            # ignored until it has dropped by the hysteresis below the last
            # used value.  The previous implementation compared the curve
            # value at (temp - hysteresis) with the current duty on every
            # poll, which made the duty oscillate between two bands when the
            # temperature sat exactly on a threshold: e.g. with
            # curve_disk 40:0x00,43:0x40 at 40.0 C the "rising" value is 0x40
            # while "falling" is 0x00, so the fan switched 0 <-> 25 % every
            # min_change_interval forever.
            def effective(previous, current):
                if current is None:
                    return previous
                if previous is None or current >= previous:
                    return current
                if current <= previous - self.hysteresis:
                    return current
                return previous

            self.effective_cpu = effective(self.effective_cpu, cpu_max)
            self.effective_disk = effective(self.effective_disk, disk_max)
            wanted = 0
            if self.effective_cpu is not None:
                wanted = max(wanted, duty_for(self.effective_cpu, self.curve))
            if self.effective_disk is not None:
                wanted = max(wanted, duty_for(self.effective_disk,
                                              self.curve_disk))
            if (self.duty is not None and wanted != self.duty and not force
                    and not bypass_limits
                    and time.time() - self.last_change < self.min_change_interval):
                wanted = self.duty
            # A temperature alarm (alarm.cpu_temp / alarm.disk_temp) forces the
            # fan to 100 % immediately, regardless of the curves and limits.
            if self.alarm and self.alarm_kind == "temp":
                wanted = 0xFF

        if wanted == self.duty:
            return

        setreg(REG_FAN1_DUTY, "0x%02X" % wanted)
        if getreg(REG_FAN1_DUTY) != wanted:
            raise RuntimeError("duty read-back mismatch")
        log.info("duty 0x%02X (%.0f%%) -> %s RPM | max %.1f C (cpu %s; disk %s)",
                 wanted, wanted * 100.0 / 255.0,
                 (lambda value: "?" if value is None else str(value))(read_rpm()), hottest,
                 " ".join("%s=%.0f" % (name, value) for name, value in cpus),
                 " ".join("%s=%s%s" % (
                     disk["dev"],
                     ("%.0f" % disk["temp"])
                     if (disk["temp"] is not None and disk["state"] != "standby") else "-",
                     "" if disk["state"] == "ok" else "(%s)" % disk["state"],
                 ) for disk in disks))
        self.duty = wanted
        self.last_change = time.time()

    # -- taking and releasing the channel ----------------------------------- #

    def take_control(self) -> None:
        """Switch the channel to software mode."""
        try:
            setreg(REG_FAN1_CTRL, VAL_CTRL_MANUAL)
            if getreg(REG_FAN1_CTRL) != int(VAL_CTRL_MANUAL, 16):
                raise RuntimeError("manual mode did not stick")
        except Exception as error:  # noqa: BLE001
            log.error("cannot enter manual mode: %s", error)
            return
        self.controlling = True
        log.info("took over fan control")

    def release_control(self, reason: str) -> None:
        """Hand the channel back to the firmware curve."""
        try:
            setreg(REG_FAN1_CTRL, VAL_CTRL_AUTO)
            log.warning("released fan control (%s), the BIOS curve is active", reason)
        except Exception as error:  # noqa: BLE001
            log.error("cannot restore BIOS auto mode: %s", error)
        self.controlling = False
        self.duty = None

    def update_fan_state(self, rpm: Optional[int]) -> None:
        """Take or release the channel depending on the tachometer signal.

        A missing tachometer is not a fatal condition: the fan may simply be
        unplugged.  The daemon then keeps monitoring and takes over again as
        soon as the fan reports a speed.  With ``require_tach = no`` the
        tachometer is ignored completely and software control is always
        engaged while the plugin is enabled, so the PWM output follows the
        curves even for a 4-wire fan with the tach wire not connected.
        """
        if not self.enabled:
            return
        if not self.require_tach:
            self.lost_polls = 0
            if not self.controlling:
                self.take_control()
            return
        if rpm is not None and rpm >= self.min_rpm:
            self.lost_polls = 0
            if not self.controlling:
                self.take_control()
            return
        self.lost_polls += 1
        if self.controlling and self.lost_polls >= 3:
            self.release_control("no tachometer signal")
        elif not self.controlling and self.lost_polls % 60 == 1:
            log.warning("no tachometer signal from the fan (unplugged or stopped)")

    # -- state file --------------------------------------------------------- #

    def write_state(self, hottest: float, cpus: List[Tuple[str, float]],
                    disks: List[Dict[str, Any]], cpu_max: Optional[float],
                    disk_max: Optional[float], rpm: int) -> None:
        payload = {
            "ts": int(time.time()),
            "uptime": int(time.time() - self.started),
            "mode": "manual" if self.controlling else "auto",
            "controlling": self.controlling,
            "duty": self.duty,
            "duty_pct": round(self.duty * 100.0 / 255.0, 1) if self.duty is not None else None,
            "rpm": rpm,
            "max_temp": hottest,
            "cpu_max": cpu_max,
            "disk_max": disk_max,
            "cpu": {name: value for name, value in cpus},
            "disks": disks,
            "alarm": self.alarm,
            "alarm_src": self.alarm_source,
            "alarm_kind": self.alarm_kind,
            "override": self.override_active,
            "muted": os.path.exists(MUTE_FILE),
            "beep_enabled": self.beep,
            "thresholds": {"cpu": self.alarm_cpu, "disk": self.alarm_disk},
        }
        try:
            os.makedirs(os.path.dirname(STATE_FILE), exist_ok=True)
            temporary = STATE_FILE + ".tmp"
            with open(temporary, "w") as handle:
                json.dump(payload, handle)
            os.replace(temporary, STATE_FILE)
        except OSError as error:
            log.warning("cannot write %s: %s", STATE_FILE, error)


# --------------------------------------------------------------------------- #
# Entry point
# --------------------------------------------------------------------------- #

def setup_logging() -> None:
    log.setLevel(logging.INFO)
    formatter = logging.Formatter("%(asctime)s %(levelname)s %(message)s")
    try:
        handler = logging.handlers.RotatingFileHandler(LOG_FILE, maxBytes=512 * 1024,
                                                       backupCount=3)
        handler.setFormatter(formatter)
        log.addHandler(handler)
    except OSError:
        pass
    console = logging.StreamHandler(sys.stdout)
    console.setFormatter(formatter)
    log.addHandler(console)


def main() -> int:
    setup_logging()
    config = configparser.ConfigParser()
    if not config.read(CONF_FILE):
        log.error("cannot read %s", CONF_FILE)
        return 2

    controller = Controller(config)
    log.info("start: disks=%s curve=%s curve_disk=%s hdd_poll=%.0fs alarm cpu>=%.0f disk>=%.0f beep=%s",
             controller.devices, controller.curve, controller.curve_disk,
             controller.hdd_interval, controller.alarm_cpu, controller.alarm_disk,
             controller.beep)

    def handle_stop(signum, frame):  # noqa: ANN001, ARG001
        controller.stop = True

    signal.signal(signal.SIGTERM, handle_stop)
    signal.signal(signal.SIGINT, handle_stop)

    def restore_auto(reason: str) -> None:
        try:
            setreg(REG_FAN1_CTRL, VAL_CTRL_AUTO)
            log.info("restored BIOS auto mode (%s), rpm=%s", reason, read_rpm())
        except Exception as error:  # noqa: BLE001
            log.error("cannot restore BIOS auto mode: %s", error)

    if not controller.enabled:
        log.info("fan control disabled in the configuration, monitoring only")

    controller.siren.start()
    try:
        controller.beep_original = getreg(REG_BEEP_CTRL)
        controller.temp_limit_original = getreg(REG_TEMP1_MAX)
        log.info("beeper registers saved: 0x5C=0x%02X 0x40=0x%02X",
                 controller.beep_original, controller.temp_limit_original)
    except Exception as error:  # noqa: BLE001
        log.warning("cannot read beeper registers: %s", error)

    failures = 0
    try:
        while not controller.stop:
            try:
                # A missing tachometer is not fatal: the fan may be unplugged.
                # Take or release the channel depending on the signal and keep
                # monitoring either way.
                controller.update_fan_state(read_rpm())
                hottest, cpus, disks, cpu_max, disk_max = controller.tick()
                controller.write_state(hottest, cpus, disks, cpu_max, disk_max,
                                       read_rpm())
                failures = 0
            except Exception as error:  # noqa: BLE001
                failures += 1
                log.exception("cycle error (%d/3): %s", failures, error)
                if failures >= 3:
                    restore_auto("three consecutive errors")
                    return 1
                try:
                    setreg(REG_FAN1_DUTY, "0xFF")
                    controller.duty = 0xFF
                    log.warning("emergency: duty forced to 100%%")
                except Exception:  # noqa: BLE001
                    pass
            time.sleep(1.0 if controller.override_active else controller.poll_interval)
    finally:
        controller.siren.stop_now()
        if controller.beep_original is not None:
            try:
                setreg(REG_BEEP_CTRL, "0x%02X" % controller.beep_original)
                if controller.temp_limit_original is not None:
                    setreg(REG_TEMP1_MAX, "0x%02X" % controller.temp_limit_original)
            except Exception as error:  # noqa: BLE001
                log.error("cannot restore beeper registers: %s", error)
        if controller.enabled:
            restore_auto("service stopped")
    return 0


if __name__ == "__main__":
    sys.exit(main())
