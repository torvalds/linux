.. SPDX-License-Identifier: GPL-2.0

Kernel driver razer_pwm_pc_fan_controller
=========================================

Supported devices:

* Razer PWM PC Fan Controller (USB HID, VID 0x1532, PID 0x0F3C)

Author: Victor Chernyakin <chernyakin.victor.j@outlook.com>

Description
-----------

This driver provides hwmon support for the Razer PWM PC Fan Controller, a USB
fan controller that supports up to 8 3-wire or 4-wire fans.

At startup, the driver queries which of the controller's ports have fans
connected, and doesn't query this again. This means that if a fan is hotplugged,
the change will not be detected until the controller itself is disconnected
and reconnected, or the system is rebooted.

Sysfs entries
-------------

================= ==== ========================================================
fan[1-8]_input    RO   Fan speed in RPM. Only exposed for those ports that
                       have a fan connected (whether 3-wire or 4-wire).
pwm[1-8]          RW   PWM duty cycle (0-255). Reads return the last
                       successfully written value. Initialized to 127.
                       Only exposed for those ports that have a 4-wire fan
                       connected. Because the controller's firmware doesn't
                       allow setting a duty cycle less than 33%, any values
                       below 85 are rounded up to 85 (expect for 0, which
                       disables the fan).
================= ==== ========================================================

Debugfs entries
---------------

================= ===== =======================================================
firmware_version  RO    The controller's firmware version in the format
                        "%u.%u.%u.%u".
serial_number     RO    The controller's serial number as an ASCII string.
================= ===== =======================================================
