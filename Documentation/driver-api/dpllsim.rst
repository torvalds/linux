.. SPDX-License-Identifier: GPL-2.0

==========================
DPLL simulator (dpllsim)
==========================

The dpllsim driver provides simulated DPLL devices for testing the DPLL
subsystem and its userspace tooling without real hardware, similar to
what netdevsim provides for network devices.

Configuration interface
=======================

Devices are described in configfs under ``/sys/kernel/config/dpllsim/``.
A directory created there is a device instance, a directory created in
its ``pins/`` subdirectory is a pin. Attributes are written while the
instance is not live, then ``live`` is set to 1 to register the device
and its pins with the DPLL subsystem. Writing 0 unregisters everything
again. From the start of a live transition to the end of its take
down, a structural attribute returns ``EBUSY`` for a value it would
otherwise accept, and pins can neither be added nor removed. An
instance holds up to 128 pins, creating one more fails with ``ENOSPC``.

Device directory ``/sys/kernel/config/dpllsim/<dev>/``:

=======================  =====================================================
``clock_id``             Clock ID of the DPLL device, checked against the
                         other instances only. Writing 1 to ``live``
                         fails with ``EINVAL`` while it is 0 and with
                         ``EEXIST`` when another live instance uses it.
                         A value a hardware driver uses makes a lookup
                         by the clock id match both while both are
                         registered
``live``                 1 registers the device, 0 unregisters it
=======================  =====================================================

Pin directory ``/sys/kernel/config/dpllsim/<dev>/pins/<pin>/``:

=============  ===============================================================
``type``       ``gnss``, ``int-oscillator``, ``ext``, ``synce-eth-port`` or
               ``mux`` (default ``ext``)
``frequency``  Frequency in Hz, must be supported by the pin type
               (default 0, which is rejected)
``direction``  ``input`` or ``output`` (default ``input``), a ``mux`` pin
               must be an input
``prio``       Initial priority 0-255 of an input pin, output pins must
               keep the default (default 128)
=============  ===============================================================

The pin directory name becomes the board label of the pin. Pins are
registered in the order the directories were created.

The frequencies a pin type supports:

==================  ==========================================================
``gnss``            1 Hz
``int-oscillator``  25 MHz
``synce-eth-port``  1.544 MHz, 2.048 MHz, 10 MHz and 25 MHz
``mux``             same as ``synce-eth-port``
``ext``             1 Hz, 10 MHz, 19.44 MHz, 25 MHz, 77.76 MHz, 125 MHz and
                    156.25 MHz
==================  ==========================================================

The pin configuration is checked when 1 is written to ``live``. The
write fails with ``EINVAL`` when a pin has a frequency its type does not
support, when a ``mux`` pin is an output or when an output pin has a
priority other than the default, and with ``ENOENT`` when a pin
directory is being created or removed at the same time. An ``EINVAL``
does not name the pin, the attributes of the pins show which one it is.

Every live transition starts from the configured values, and every pin
starts disconnected and with a phase adjust of 0. A frequency or a
priority set over netlink while the instance is live is reported back
over netlink, it is not written to the ``frequency`` or ``prio``
attribute and is gone once the instance is taken down. The same holds
for the state of an input pin and for a phase adjust set over netlink,
neither has an attribute. The driver stores the priority, it does not
select a reference by it.
Input and output pins accept a phase adjust in steps of 100 ps between
-2147483600 and 2147483600 ps.

Example
=======

Create a device with a GNSS input, an external input and an external
output, then make it live::

    cd /sys/kernel/config/dpllsim
    mkdir dev0 && cd dev0
    echo 100 > clock_id
    mkdir pins/gnss0
    echo gnss > pins/gnss0/type
    echo 1 > pins/gnss0/frequency
    echo 0 > pins/gnss0/prio
    mkdir pins/ext0
    echo 10000000 > pins/ext0/frequency
    echo 1 > pins/ext0/prio
    mkdir pins/out0
    echo 10000000 > pins/out0/frequency
    echo output > pins/out0/direction
    echo 1 > live

    dpll device show
    dpll pin show

To remove the device, write 0 to ``live``, remove the pin directories
and finally the device directory.
