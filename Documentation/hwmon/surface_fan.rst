.. SPDX-License-Identifier: GPL-2.0-or-later

Kernel driver surface_fan
=========================

Supported Devices:

  * Microsoft Surface Pro 8
  * Microsoft Surface Pro 9
  * Microsoft Surface Pro 10
  * Microsoft Surface Pro 11

Author: Ivor Wanders <ivor@iwanders.net>

Description
-----------

This provides monitoring of the fan found in some Microsoft Surface Pro devices,
like the Surface Pro 9.  The fan is normally controlled by the onboard
controller; on devices that support it, ``fan1_min`` can request a minimum
speed floor through the EC.

Sysfs interface
---------------

======================= ======= =========================================
Name                    Perm    Description
======================= ======= =========================================
``fan1_input``          RO      Current fan speed in RPM.
``fan1_min``            RW      Requested minimum RPM floor, 0 = default.
======================= ======= =========================================

``fan1_min`` is available only where the fan node advertises support
for the FAN 0x0b minimum-speed command.  It accepts a 16-bit RPM value; 0
restores the EC default.  The EC has no command to read the floor back,
so reading it returns the last value successfully written through this
attribute by the driver (0 after probe or driver reload), not the EC's
actual floor.  A floor set through this attribute is cleared when the
driver is unbound and re-applied after resume or hibernation restore;
both are best effort.
No ``fan1_min_alarm`` attribute is provided: this is a control
setting, not an alarm threshold.

The driver also binds on Surface Laptop 5/6/7 and Laptop Studio 2, where
only ``fan1_input`` is available.
