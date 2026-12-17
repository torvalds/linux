.. SPDX-License-Identifier: GPL-2.0

Kernel driver raspberrypi-pmic-hwmon
=======================================

Supported boards:

  * Raspberry Pi 5 Model B
  * Raspberry Pi Compute Module 5
  * Raspberry Pi 500
  * Raspberry Pi 500+

Author: Sander Speetjens <sander.speetjens@gmail.com>

Description
-----------

The Raspberry Pi 5 uses a PMIC that monitors supply voltages,
currents and internal temperatures. These sensors are accessed
via the VideoCore firmware mailbox (property 0x0003009f).

This driver registers with the firmware device at runtime and exposes
the ADC readings through the standard hwmon sysfs interface. All
channels are read in a single mailbox transaction and cached for a
short interval so concurrent or repeated sysfs reads do not generate
excessive firmware traffic.

Sysfs entries
-------------

======================= ======================================================
curr[1-12]_input	Current in milliamps
curr[1-12]_label	Current rail name
in[0-13]_input		Voltage in millivolts
in[0-13]_label		Voltage rail name
temp[1-9]_input		Temperature in millidegrees Celsius
temp[1-9]_label		Temperature sensor name
======================= ======================================================

Current and voltage labels follow the firmware naming (e.g. 3V3_SYS,
VDD_CORE, EXT5V, BATT). Temperature labels are TEMP1–TEMP8 and TEMP_BG
(bandgap reference).

Notes
-----

The driver depends on Raspberry Pi firmware that implements the
structured PMIC ADC property (0x0003009f). Older firmware will cause
probe to fail when the property is unavailable.
