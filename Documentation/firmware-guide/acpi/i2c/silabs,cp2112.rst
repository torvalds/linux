.. SPDX-License-Identifier: GPL-2.0

================================================
Silicon Labs CP2112 HID USB to SMBus/I2C Bridge
================================================

The CP2112 is a USB HID device which includes an integrated I2C controller
and 8 GPIO pins. When the CP2112 is permanently attached to a USB port, it
can be described in ACPI so that devices connected to its I2C bus or GPIO
pins can be enumerated and reference it like any other I2C or GPIO
controller.

The CP2112 is described by a Device () node under the USB port to which it
is attached, with its ``_ADR`` set to the USB port number. The USB HID
driver shares this firmware node with the hid-cp2112 driver.

The I2C controller and GPIO controller are each described by a child
Device () node of the CP2112, identified by their ``_ADR``:

========  ====================
``_ADR``  Function
========  ====================
0         I2C controller
1         GPIO controller
========  ====================

I2C controller
==============

The I2C controller node (``_ADR`` 0) acts as the parent of any I2C client
devices on the CP2112 bus. I2C clients reference it as the ResourceSource
of their I2cSerialBus () resource.

The bus speed can be configured with the ``clock-frequency`` device property
in Hz, from 10000 to 400000. The default is 100000.

GPIO controller
===============

The GPIO controller node (``_ADR`` 1) is referenced as the ResourceSource of
GpioIo () and GpioInt () resources of consumer devices. The GPIO controller
is also an interrupt controller, so its pins may be used with GpioInt ().

The ``gpio-line-names`` property and GPIO hogs are supported as described in
Documentation/firmware-guide/acpi/gpio-properties.rst.

Example
=======

The following ASL describes a CP2112 attached to port 1 of the root hub of
a USB host controller, with:

- the I2C bus configured for 400 kHz,
- an LM75 temperature sensor at address 0x48 on the I2C bus,
- GPIO 7 hogged high and named "FAN_RST".

::

    Scope (\_SB.PCI0)
    {
        Device (SE9)
        {
            Name (_ADR, 0x001D0001)

            Device (RHUB)
            {
                Name (_ADR, Zero)

                Device (CP2)
                {
                    Name (_ADR, One)

                    Device (I2C0)
                    {
                        Name (_ADR, Zero)
                        Name (_DSD, Package () {
                            ToUUID ("daffd814-6eba-4d8c-8a91-bc9bbf4aa301"),
                            Package () {
                                Package () { "clock-frequency", 400000 },
                            }
                        })

                        Device (TMP0)
                        {
                            Name (_HID, "PRP0001")
                            Name (_CRS, ResourceTemplate () {
                                I2cSerialBusV2 (0x48, ControllerInitiated,
                                                400000, AddressingMode7Bit,
                                                "\\_SB.PCI0.SE9.RHUB.CP2.I2C0")
                            })
                            Name (_DSD, Package () {
                                ToUUID ("daffd814-6eba-4d8c-8a91-bc9bbf4aa301"),
                                Package () {
                                    Package () { "compatible", "national,lm75" },
                                }
                            })
                        }
                    }

                    Device (GPIO)
                    {
                        Name (_ADR, One)
                        Name (_DSD, Package () {
                            ToUUID ("dbb8e3e6-5886-4ba6-8795-1319f52a966b"),
                            Package () {
                                Package () { "fan-rst-hog", "FRST" },
                            }
                        })

                        Name (FRST, Package () {
                            ToUUID ("daffd814-6eba-4d8c-8a91-bc9bbf4aa301"),
                            Package () {
                                Package () { "gpio-hog", 1 },
                                Package () { "gpios", Package () { 7, 0 } },
                                Package () { "output-high", 1 },
                                Package () { "line-name", "FAN_RST" },
                            }
                        })
                    }
                }
            }
        }
    }
