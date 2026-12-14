<?php
/**
 * fanctl - OMV RPC service for the SYS_FAN controller (ITE IT8625E).
 *
 * Settings are stored in /etc/fanctl.conf (INI), the daemon runs as
 * fanctl.service and publishes its state in /run/fanctl/status.json.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
class OMVRpcServiceFanCtl extends \OMV\Rpc\ServiceAbstract
{
    const CONF = "/etc/fanctl.conf";
    const STATE = "/run/fanctl/status.json";
    const MUTE = "/run/fanctl/mute";
    const OVERRIDE = "/run/fanctl/override";
    const FANREG = "/usr/sbin/fanreg";
    const FANBEEP = "/usr/sbin/fanbeep";

    public function getName()
    {
        return "FanCtl";
    }

    public function initialize()
    {
        $this->registerMethod("getStatus");
        $this->registerMethod("getRpm");
        $this->registerMethod("getDashboard");
        $this->registerMethod("getSmart");
        $this->registerMethod("getSettings");
        $this->registerMethod("setSettings");
        $this->registerMethod("testBeep");
        $this->registerMethod("testFan");
        $this->registerMethod("setMute");
    }

    /* ------------------------------------------------------------- helpers */

    /**
     * Minimal INI reader for /etc/fanctl.conf.
     *
     * parse_ini_file() rejects the unquoted "temperature:duty" values used by
     * the curves, hence this small parser.
     */
    private function readConf()
    {
        $result = ["fan" => [], "alarm" => []];
        $lines = @file(self::CONF, FILE_IGNORE_NEW_LINES);
        if (!is_array($lines)) {
            return $result;
        }
        $section = null;
        foreach ($lines as $line) {
            $line = trim($line);
            if ($line === "" || $line[0] === "#" || $line[0] === ";") {
                continue;
            }
            if (preg_match('/^\[(.+)\]$/', $line, $matches)) {
                $section = strtolower(trim($matches[1]));
                if (!isset($result[$section])) {
                    $result[$section] = [];
                }
                continue;
            }
            if (null !== $section && false !== strpos($line, "=")) {
                list($key, $value) = explode("=", $line, 2);
                $result[$section][trim($key)] = trim($value);
            }
        }
        return $result;
    }

    private function toBool($value)
    {
        $value = strtolower(trim((string)$value));
        return in_array($value, ["1", "yes", "true", "on"], true);
    }

    /**
     * The web UI follows the browser/system language; the strings returned by
     * the dashboard widgets are translated here using the same preference.
     */
    private function isRussian()
    {
        $accept = $_SERVER["HTTP_ACCEPT_LANGUAGE"] ?? "";
        return stripos(ltrim($accept), "ru") === 0;
    }

    private function tr($english, $russian)
    {
        return $this->isRussian() ? $russian : $english;
    }

    private function isServiceActive()
    {
        $cmd = new \OMV\System\Process("systemctl", "is-active", "fanctl");
        $cmd->setQuiet(true);
        $cmd->execute($output, $exitStatus);
        $state = is_array($output) ? trim(implode("", $output)) : "";
        return in_array($state, ["active", "activating", "reloading"], true);
    }

    private function restartService()
    {
        // Clear the systemd start limit, otherwise frequent restarts from the
        // web UI eventually block the unit.
        $cmd = new \OMV\System\Process("systemctl", "reset-failed", "fanctl");
        $cmd->setQuiet(true);
        $cmd->execute($output, $exitStatus);
        $cmd = new \OMV\System\Process("systemctl", "restart", "fanctl");
        $cmd->setQuiet(true);
        $cmd->execute($output, $exitStatus);
        return $exitStatus;
    }

    private function readStatus()
    {
        $status = [
            "ts" => 0, "mode" => "unknown", "duty" => 0, "duty_pct" => 0,
            "rpm" => 0, "max_temp" => 0, "cpu_max" => 0, "disk_max" => 0,
            "cpu" => [], "disks" => [], "alarm" => false, "alarm_src" => "",
            "muted" => false, "beep_enabled" => false,
            "thresholds" => ["cpu" => 0, "disk" => 0],
            "service_active" => false
        ];
        if (file_exists(self::STATE)) {
            $raw = @file_get_contents(self::STATE);
            $data = json_decode($raw, true);
            if (is_array($data)) {
                $status = array_merge($status, $data);
            }
        }
        $status["service_active"] = $this->isServiceActive();
        $status["muted"] = file_exists(self::MUTE);
        return $status;
    }

    /* ----------------------------------------------------------------- rpc */

    public function getStatus($params, $context)
    {
        $this->validateMethodContext($context, ["role" => OMV_ROLE_EVERYONE]);
        return $this->readStatus();
    }

    public function getRpm($params, $context)
    {
        $this->validateMethodContext($context, ["role" => OMV_ROLE_EVERYONE]);
        $status = $this->readStatus();
        return ["rpm" => (int)$status["rpm"]];
    }

    public function getSmart($params, $context)
    {
        $this->validateMethodContext($context, ["role" => OMV_ROLE_EVERYONE]);
        $status = $this->readStatus();
        if (!$status["service_active"]) {
            return $this->tr("fanctl service is not running", "служба fanctl не запущена");
        }
        if (empty($status["disks"])) {
            return $this->tr("no data", "нет данных");
        }
        $lines = [];
        if (!empty($status["alarm"])) {
            // Show WHY the siren is on, even when the disk itself still reads
            // as healthy (for example a diagnostic SMART test).
            $kind = $status["alarm_kind"] ?? "";
            $label = ($kind === "smart")
                ? $this->tr("SMART ALARM", "ТРЕВОГА SMART")
                : $this->tr("TEMPERATURE ALARM", "ТРЕВОГА: перегрев");
            $line = sprintf("<b style='color:#ff3b30'>%s</b>: %s",
                $label, $status["alarm_src"]);
            if ($kind !== "smart") {
                $line .= " · " . $this->tr("fan 100%", "вентилятор 100%");
            }
            $lines[] = $line;
        }
        foreach ($status["disks"] as $disk) {
            $healthy = empty($disk["issues"]);
            $state = $healthy
                ? "<span style='color:#4cd964'>OK</span>"
                : "<span style='color:#ff3b30'>" . $this->tr("PROBLEM", "ПРОБЛЕМА") . "</span>";
            $parts = [$state];
            if ($disk["state"] !== "standby" && is_numeric($disk["temp"])) {
                $parts[] = number_format((float)$disk["temp"], 0) . "&nbsp;°C";
            }
            $line = sprintf("<b>%s</b> — %s", $disk["dev"], implode(", ", $parts));
            if (!$healthy) {
                $line .= "<br/><span style='color:#ff3b30'>" .
                    implode("; ", $disk["issues"]) . "</span>";
            } else {
                $label = $this->stateLabel($disk["state"] ?? "");
                if ($label !== "") {
                    $line .= " <i>(" . $label . ")</i>";
                }
            }
            $lines[] = $line;
        }
        return implode("<br/>", $lines);
    }

    private function stateLabel($state)
    {
        $labels = [
            "standby" => ["asleep", "сон"],
            "active" => ["not polled", "не опрашивался"],
            "idle" => ["not polled", "не опрашивался"],
            "error" => ["error", "ошибка"],
            "no-temp" => ["no temperature", "нет температуры"],
        ];
        if (!isset($labels[$state])) {
            return "";
        }
        return $this->tr($labels[$state][0], $labels[$state][1]);
    }

    public function getDashboard($params, $context)
    {
        $this->validateMethodContext($context, ["role" => OMV_ROLE_EVERYONE]);
        $status = $this->readStatus();
        if (!$status["service_active"]) {
            return "<b>SYS_FAN</b>: " .
                $this->tr("fanctl service is not running", "служба fanctl не запущена");
        }
        $fmt = function ($value) {
            return is_numeric($value) ? number_format((float)$value, 0) : "-";
        };

        $cpu = [];
        foreach ($status["cpu"] as $name => $value) {
            $cpu[] = $name . " " . $fmt($value) . "°C";
        }

        $disks = [];
        $smart = [];
        foreach ($status["disks"] as $disk) {
            $state = $disk["state"] ?? "";
            // A sleeping disk has no readable temperature: the last known value
            // is stale, so it is deliberately not shown.
            if ($state === "standby") {
                $disks[] = $disk["dev"] . " (" . $this->tr("asleep", "сон") . ")";
            } elseif (is_numeric($disk["temp"])) {
                $suffix = ($state === "error")
                    ? " (" . $this->tr("error", "ошибка") . ")" : "";
                $disks[] = $disk["dev"] . " " . $fmt($disk["temp"]) . "°C" . $suffix;
            } else {
                $disks[] = $disk["dev"] . " —";
            }
            if (!empty($disk["issues"])) {
                $smart[] = $disk["dev"] . ": " . implode("; ", $disk["issues"]);
            }
        }

        $lines = [];
        $rpm = is_numeric($status["rpm"])
            ? $fmt($status["rpm"]) . " " . $this->tr("RPM", "об/мин")
            : $this->tr("no tach signal", "нет сигнала тахометра");
        $duty = is_numeric($status["duty_pct"]) ? $fmt($status["duty_pct"]) . "%" : "-";
        $mode = ($status["mode"] === "manual")
            ? $this->tr("software", "программное управление")
            : $this->tr("BIOS auto", "авто BIOS");
        $lines[] = sprintf("<b>SYS_FAN</b>: %s (%s) — %s", $rpm, $duty, $mode);
        $lines[] = "CPU: " . (implode(", ", $cpu) ?: "-");
        $lines[] = $this->tr("Disks: ", "Диски: ") . (implode(", ", $disks) ?: "-");
        $alarmKind = $status["alarm_kind"] ?? "";
        if (!empty($smart)) {
            $lines[] = "<b style='color:#ff3b30'>SMART</b>: " . implode(" | ", $smart);
        } elseif (!($status["alarm"] && $alarmKind === "smart")) {
            // Do not claim "all disks OK" while a SMART alarm (also a
            // diagnostic one) is active.
            $lines[] = $this->tr("SMART: all disks OK", "SMART: все диски в норме");
        }
        if ($status["alarm"]) {
            // State the exact reason the siren is sounding: the value that
            // exceeded a threshold or the SMART attributes that failed.
            $label = ($alarmKind === "smart")
                ? $this->tr("SMART ALARM", "ТРЕВОГА SMART")
                : $this->tr("TEMPERATURE ALARM", "ТРЕВОГА: перегрев");
            $line = sprintf("<b style='color:#ff3b30'>%s</b>: %s",
                $label, $status["alarm_src"]);
            if ($alarmKind !== "smart") {
                $line .= " · " . $this->tr("fan 100%", "вентилятор 100%");
            }
            $lines[] = $line;
        } else {
            $lines[] = sprintf($this->tr("Alarm: none (CPU %s°C / disk %s°C)",
                                         "Тревога: нет (CPU %s°C / диск %s°C)"),
                $fmt($status["thresholds"]["cpu"]), $fmt($status["thresholds"]["disk"]));
        }
        if ($status["muted"]) {
            $lines[] = "<i>" . $this->tr("siren muted", "сирена отключена") . "</i>";
        }
        return implode("<br/>", $lines);
    }

    public function getSettings($params, $context)
    {
        $this->validateMethodContext($context, ["role" => OMV_ROLE_ADMINISTRATOR]);
        $ini = $this->readConf();
        $fan = $ini["fan"];
        $alarm = $ini["alarm"];
        if (empty($fan)) {
            throw new \OMV\Exception("Cannot read %s", self::CONF);
        }
        $int = function ($section, $key, $default) {
            return isset($section[$key]) && is_numeric($section[$key])
                ? (int)$section[$key] : $default;
        };
        return [
            "enabled" => $this->toBool($fan["enabled"] ?? "yes"),
            "curve" => (string)($fan["curve"] ?? ""),
            "curve_disk" => (string)($fan["curve_disk"] ?? ""),
            "hysteresis" => $int($fan, "hysteresis", 3),
            "poll_interval" => $int($fan, "poll_interval", 5),
            "hdd_poll_interval" => $int($fan, "hdd_poll_interval", 300),
            "standby_check_interval" => $int($fan, "standby_check_interval", 120),
            "min_change_interval" => $int($fan, "min_change_interval", 20),

            "min_rpm" => $int($fan, "min_rpm", 200),
            "require_tach" => $this->toBool($fan["require_tach"] ?? "yes"),
            "disks" => (string)($fan["disks"] ?? "auto"),
            "alarm_enabled" => $this->toBool($alarm["enabled"] ?? "yes"),
            "alarm_cpu_temp" => $int($alarm, "cpu_temp", 60),
            "alarm_disk_temp" => $int($alarm, "disk_temp", 50),
            "alarm_hysteresis" => $int($alarm, "hysteresis", 3),
            "beep" => $this->toBool($alarm["beep"] ?? "yes"),
            "freq_hz" => $int($alarm, "freq_hz", 1200),
            "beep_on_ms" => $int($alarm, "beep_on_ms", 400),
            "beep_off_ms" => $int($alarm, "beep_off_ms", 250),
            "smart" => $this->toBool($alarm["smart"] ?? "yes"),
            "smart_max_realloc" => $int($alarm, "smart_max_realloc", 1),
            "smart_max_pending" => $int($alarm, "smart_max_pending", 0),
            "smart_max_offline" => $int($alarm, "smart_max_offline", 0),
            "smart_max_reported" => $int($alarm, "smart_max_reported", 0),
            "smart_max_timeout" => $int($alarm, "smart_max_timeout", 0),
            "smart_max_realloc_event" => $int($alarm, "smart_max_realloc_event", 0),
            "smart_max_e2e" => $int($alarm, "smart_max_e2e", 0),
            "smart_wear_min" => $int($alarm, "smart_wear_min", 20),
            "smart_crc_grow" => $this->toBool($alarm["smart_crc_grow"] ?? "yes"),
            "smart_on_ms" => $int($alarm, "smart_on_ms", 800),
            "smart_off_ms" => $int($alarm, "smart_off_ms", 300)
        ];
    }

    public function setSettings($params, $context)
    {
        $this->validateMethodContext($context, ["role" => OMV_ROLE_ADMINISTRATOR]);

        $pattern = '/^\s*\d+\s*:\s*(0x[0-9a-fA-F]{1,2}|\d+)(\s*,\s*\d+\s*:\s*(0x[0-9a-fA-F]{1,2}|\d+))*\s*$/';
        $curve = trim((string)($params["curve"] ?? ""));
        if (!preg_match($pattern, $curve)) {
            throw new \OMV\Exception("Invalid CPU curve: %s", $curve);
        }
        $curveDisk = trim((string)($params["curve_disk"] ?? ""));
        if ($curveDisk === "") {
            $curveDisk = $curve;
        }
        if (!preg_match($pattern, $curveDisk)) {
            throw new \OMV\Exception("Invalid disk curve: %s", $curveDisk);
        }

        $number = function ($key, $default, $min, $max) use ($params) {
            $value = isset($params[$key]) && is_numeric($params[$key])
                ? (int)$params[$key] : $default;
            if ($value < $min || $value > $max) {
                throw new \OMV\Exception("Parameter %s is out of range %d..%d",
                    $key, $min, $max);
            }
            return $value;
        };
        $flag = function ($key) use ($params) {
            $value = $params[$key] ?? false;
            if (is_string($value)) {
                $value = $this->toBool($value);
            }
            return !empty($value) ? "yes" : "no";
        };

        $hysteresis = $number("hysteresis", 3, 0, 30);
        $poll = $number("poll_interval", 5, 2, 3600);
        $hddPoll = $number("hdd_poll_interval", 300, 30, 86400);
        $standbyCheck = $number("standby_check_interval", 120, 30, 3600);
        $minChange = $number("min_change_interval", 20, 0, 3600);

        $minRpm = $number("min_rpm", 200, 0, 10000);
        $requireTach = isset($params["require_tach"])
            ? ($this->toBool($params["require_tach"]) ? "yes" : "no") : "yes";
        $alarmCpu = $number("alarm_cpu_temp", 60, 30, 120);
        $alarmDisk = $number("alarm_disk_temp", 50, 30, 120);
        $alarmHysteresis = $number("alarm_hysteresis", 3, 0, 30);
        $frequency = $number("freq_hz", 1200, 100, 8000);
        $onMs = $number("beep_on_ms", 400, 50, 5000);
        $offMs = $number("beep_off_ms", 250, 20, 5000);
        // SMART attribute limits: alarm when the raw counter exceeds the
        // limit.  0 means "any non-zero value", -1 disables the check.
        $smartRealloc = $number("smart_max_realloc", 1, -1, 1000000);
        $smartPending = $number("smart_max_pending", 0, -1, 1000000);
        $smartOffline = $number("smart_max_offline", 0, -1, 1000000);
        $smartReported = $number("smart_max_reported", 0, -1, 1000000);
        $smartTimeout = $number("smart_max_timeout", 0, -1, 1000000);
        $smartReallocEvent = $number("smart_max_realloc_event", 0, -1, 1000000);
        $smartE2e = $number("smart_max_e2e", 0, -1, 1000000);
        $smartWearMin = $number("smart_wear_min", 20, -1, 100);
        $smartOn = $number("smart_on_ms", 800, 50, 5000);
        $smartOff = $number("smart_off_ms", 300, 20, 5000);

        $disks = trim((string)($params["disks"] ?? "auto"));
        if ($disks !== "auto" && !preg_match('#^(/dev/[a-z0-9]+)(\s*,\s*/dev/[a-z0-9]+)*$#', $disks)) {
            throw new \OMV\Exception("Invalid disk list: %s", $disks);
        }

        $conf = "# /etc/fanctl.conf - generated by OMV (Services -> Fan Control)\n\n"
            . "[fan]\n"
            . "enabled = " . $flag("enabled") . "\n"
            . "curve = " . $curve . "\n"
            . "curve_disk = " . $curveDisk . "\n"
            . "hysteresis = " . $hysteresis . "\n"
            . "poll_interval = " . $poll . "\n"
            . "hdd_poll_interval = " . $hddPoll . "\n"
            . "standby_check_interval = " . $standbyCheck . "\n"
            . "min_change_interval = " . $minChange . "\n"

            . "min_rpm = " . $minRpm . "\n"
            . "require_tach = " . $requireTach . "\n"
            . "disks = " . $disks . "\n\n"
            . "[alarm]\n"
            . "enabled = " . $flag("alarm_enabled") . "\n"
            . "cpu_temp = " . $alarmCpu . "\n"
            . "disk_temp = " . $alarmDisk . "\n"
            . "hysteresis = " . $alarmHysteresis . "\n"
            . "beep = " . $flag("beep") . "\n"
            . "freq_hz = " . $frequency . "\n"
            . "beep_on_ms = " . $onMs . "\n"
            . "beep_off_ms = " . $offMs . "\n"
            . "smart = " . $flag("smart") . "\n"
            . "smart_max_realloc = " . $smartRealloc . "\n"
            . "smart_max_pending = " . $smartPending . "\n"
            . "smart_max_offline = " . $smartOffline . "\n"
            . "smart_max_reported = " . $smartReported . "\n"
            . "smart_max_timeout = " . $smartTimeout . "\n"
            . "smart_max_realloc_event = " . $smartReallocEvent . "\n"
            . "smart_max_e2e = " . $smartE2e . "\n"
            . "smart_wear_min = " . $smartWearMin . "\n"
            . "smart_crc_grow = " . $flag("smart_crc_grow") . "\n"
            . "smart_on_ms = " . $smartOn . "\n"
            . "smart_off_ms = " . $smartOff . "\n";

        if (false === @file_put_contents(self::CONF, $conf)) {
            throw new \OMV\Exception("Cannot write %s", self::CONF);
        }
        $this->restartService();
        return $this->getSettings($params, $context);
    }

    /**
     * Play the siren for a few seconds using the configured parameters.
     *
     * @param array $params "mode" (temp|smart) and "seconds"
     */
    public function testBeep($params, $context)
    {
        $this->validateMethodContext($context, ["role" => OMV_ROLE_ADMINISTRATOR]);
        // The UI test buttons run the siren for at most 10 seconds, like the
        // fan override test; never let a test turn into a stuck alarm.
        $seconds = (isset($params["seconds"]) && is_numeric($params["seconds"]))
            ? (int)$params["seconds"] : 10;
        if ($seconds < 1) {
            $seconds = 1;
        }
        if ($seconds > 10) {
            $seconds = 10;
        }
        $alarm = $this->readConf()["alarm"];
        $number = function ($key, $default, $min, $max) use ($alarm) {
            $value = (isset($alarm[$key]) && is_numeric($alarm[$key]))
                ? (int)$alarm[$key] : $default;
            return max($min, min($max, $value));
        };
        $frequency = $number("freq_hz", 1200, 100, 8000);
        $mode = isset($params["mode"]) ? strtolower((string)$params["mode"]) : "temp";
        if ($mode === "smart") {
            $on = $number("smart_on_ms", 800, 50, 5000);
            $off = $number("smart_off_ms", 300, 20, 5000);
        } else {
            $on = $number("beep_on_ms", 400, 50, 5000);
            $off = $number("beep_off_ms", 250, 20, 5000);
            $mode = "temp";
        }

        $cmd = new \OMV\System\Process(self::FANBEEP, (string)$seconds,
            (string)$frequency, (string)$on, (string)$off);
        $cmd->setQuiet(true);
        $cmd->execute($output, $exitStatus);
        if (0 !== $exitStatus) {
            $cmd = new \OMV\System\Process(self::FANREG, "beeptest",
                (string)$seconds, (string)$on, (string)$off);
            $cmd->setQuiet(true);
            $cmd->execute($output, $exitStatus);
            return ["result" => (0 === $exitStatus) ? "ok (it87)" : "failed",
                    "pattern" => $mode, "freq_hz" => $frequency,
                    "on_ms" => $on, "off_ms" => $off, "seconds" => $seconds];
        }
        return ["result" => "ok (pcspkr)", "pattern" => $mode,
                "freq_hz" => $frequency, "on_ms" => $on, "off_ms" => $off,
                "seconds" => $seconds];
    }

    /**
     * Drive the fan to a fixed duty for a few seconds (UI test buttons).
     */
    public function testFan($params, $context)
    {
        $this->validateMethodContext($context, ["role" => OMV_ROLE_ADMINISTRATOR]);
        $duty = (isset($params["duty"]) && is_numeric($params["duty"]))
            ? (int)$params["duty"] : 255;
        $duty = max(0, min(255, $duty));
        $seconds = (isset($params["seconds"]) && is_numeric($params["seconds"]))
            ? (int)$params["seconds"] : 10;
        if ($seconds < 1 || $seconds > 60) {
            $seconds = 10;
        }
        if (!$this->isServiceActive()) {
            throw new \OMV\Exception("fanctl service is not running, cannot test");
        }
        @file_put_contents(self::OVERRIDE, json_encode([
            "duty" => $duty, "until" => time() + $seconds, "label" => "test"
        ]));
        $cmd = new \OMV\System\Process(self::FANREG, "set", "0x15", "0x08");
        $cmd->setQuiet(true);
        $cmd->execute($output, $exitStatus);
        $cmd = new \OMV\System\Process(self::FANREG, "set", "0x63",
            sprintf("0x%02X", $duty));
        $cmd->setQuiet(true);
        $cmd->execute($output, $exitStatus);
        return ["result" => "ok", "duty" => $duty, "seconds" => $seconds];
    }

    public function setMute($params, $context)
    {
        $this->validateMethodContext($context, ["role" => OMV_ROLE_ADMINISTRATOR]);
        $mute = !empty($params["mute"]);
        if ($mute) {
            @touch(self::MUTE);
        } else {
            @unlink(self::MUTE);
        }
        return ["muted" => file_exists(self::MUTE)];
    }
}
