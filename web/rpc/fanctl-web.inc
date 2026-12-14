<?php
/**
 * fanctl - read-only RPC service used by the dashboard widgets.
 *
 * The widgets are rendered by the web UI, whose RPC calls to the engine daemon
 * (omv-engined) do not carry any HTTP headers. This service is loaded by the
 * web backend itself (/var/www/openmediavault/rpc.php), so it can read the
 * browser's Accept-Language header and return the widget text in the user's
 * language.
 *
 * It is intentionally standalone (does NOT extend/reference the engine RPC
 * service): loading the engine class into the web process would register the
 * "FanCtl" service locally, and methods that need root (setSettings, testBeep,
 * testFan) would then run as www-data and fail to write /etc/fanctl.conf and
 * to restart fanctl.service. With this separation only the read-only methods
 * are handled here; everything else is redirected to omv-engined (root).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

class OMVRpcServiceFanCtlWeb extends \OMV\Rpc\ServiceAbstract
{
    const CONF = "/etc/fanctl.conf";
    const STATE = "/run/fanctl/status.json";
    const MUTE = "/run/fanctl/mute";

    public function getName()
    {
        return "FanCtlWeb";
    }

    public function initialize()
    {
        $this->registerMethod("getStatus");
        $this->registerMethod("getRpm");
        $this->registerMethod("getDashboard");
        $this->registerMethod("getSmart");
    }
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

}
