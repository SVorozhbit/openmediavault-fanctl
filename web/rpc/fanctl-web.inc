<?php
/**
 * fanctl - read-only RPC service used by the dashboard widgets.
 *
 * The widgets are rendered by the web UI, whose RPC calls to the engine daemon
 * (omv-engined) do not carry any HTTP headers. This thin subclass is loaded by
 * the web backend itself (/var/www/openmediavault/rpc.php), so it can read the
 * browser's Accept-Language header and return the widget text in the user's
 * language. Only read-only methods are exposed; everything that needs root
 * (settings, tests) stays in the engine service.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

require_once "/usr/share/openmediavault/engined/rpc/fanctl.inc";

class OMVRpcServiceFanCtlWeb extends OMVRpcServiceFanCtl
{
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
}
